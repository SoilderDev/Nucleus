#include "isofs.h"

// Directories

int iso_next_record(struct super_block* sb, u64* pos, u64 end, struct iso_record* record, u64* found) {
    while (*pos < end) {
        u32 left = ISO_SECTOR - *pos % ISO_SECTOR;
        u8 length = 0;
        int error = iso_read(sb, *pos, &length, 1);

        if (error) return error;

        // Records do not cross sectors, and the rest is filled with zeros
        if (!length) {
            *pos += left;
            continue;
        }

        if (length < 34 || length > left) return -EIO;

        memset(record, 0, sizeof(*record));
        error = iso_read(sb, *pos, record, length);

        if (error) return error;
        if (33 + record->name_length > length) return -EIO;

        *found = *pos;
        *pos += length;

        return 1;
    }

    return 0;
}

// Names -----------------------------------------------------------------------

static usize put_char(struct iso_sb* sbi, char* out, u32 c) {
    if (c < 0x80) {
        *out = c;
        return 1;
    }

    if (!sbi->utf8) {
        *out = c < 0x100 ? c : '?';
        return 1;
    }

    usize bytes = c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;

    for (usize i = bytes; i-- > 1; c >>= 6)
        out[i] = 0x80 | (c & 0x3F);

    out[0] = (bytes == 2 ? 0xC0 : bytes == 3 ? 0xE0 : 0xF0) | c;

    return bytes;
}

// In UTF-16 with the upper byte first
static usize joliet_name(struct iso_sb* sbi, const struct iso_record* record, char* out) {
    usize count = record->name_length / 2, length = 0;

    for (usize i = 0; i < count; i++) {
        u32 c = record->name[i * 2] << 8 | record->name[i * 2 + 1];
        u32 next = i + 1 < count ? record->name[i * 2 + 2] << 8 | record->name[i * 2 + 3] : 0;

        // The version of the file, which is always 1
        if (c == ';' && i + 2 == count && next == '1') break;

        if (c >= 0xD800 && c < 0xDC00 && next >= 0xDC00 && next < 0xE000) {
            c = 0x10000 + ((c & 0x3FF) << 10 | (next & 0x3FF));
            i++;
        } else if (c >= 0xD800 && c < 0xE000) {
            c = 0xFFFD;
        }

        if (length + 4 >= ISO_NAME_SIZE) break;

        length += put_char(sbi, out + length, c);
    }

    return length;
}

// README.TXT;1 becomes readme.txt
static usize plain_name(struct iso_sb* sbi, const struct iso_record* record, char* out) {
    usize length = record->name_length;

    memcpy(out, record->name, length);

    if (!sbi->map) return length;

    if (length > 2 && out[length - 2] == ';' && out[length - 1] == '1')
        length -= 2;

    if (length > 1 && out[length - 1] == '.')
        length--;

    for (usize i = 0; i < length; i++) {
        if (out[i] >= 'A' && out[i] <= 'Z')
            out[i] += 'a' - 'A';
        else if (out[i] == ';')
            out[i] = '.';
    }

    return length;
}

// Empty if it is not to be seen
static int get_name(struct super_block* sb, const struct iso_record* record, struct iso_rock* rock, char* out) {
    struct iso_sb* sbi = ISO_SB(sb);

    out[0] = '\0';

    // The directory itself and the one above
    if (record->name_length == 1 && record->name[0] <= 1) return 0;
    if ((record->flags & ISO_HIDDEN) && !sbi->unhide) return 0;
    if ((record->flags & ISO_ASSOCIATED) && !sbi->show_associated) return 0;

    int error = iso_parse_rock(sb, record, rock, NULL, 0);

    if (error || rock->hidden) return error;

    if (rock->name[0]) {
        strcpy(out, rock->name);
    } else {
        usize length = sbi->joliet ? joliet_name(sbi, record, out) : plain_name(sbi, record, out);

        out[length] = '\0';
    }

    // Such names could lead anywhere
    if (strchr(out, '/') || !strcmp(out, ".") || !strcmp(out, ".."))
        out[0] = '\0';

    return 0;
}

struct reader {
    struct iso_record record;
    struct iso_rock rock;
    char name[ISO_NAME_SIZE];
    u64 found;                      // position of the record
};

// Like iso_next_record(), but only what has a name, and only the first record of a file
static int next_name(struct super_block* sb, struct reader* r, u64* pos, u64 end) {
    for (;;) {
        int result = iso_next_record(sb, pos, end, &r->record, &r->found);

        if (result != 1) return result;

        int error = get_name(sb, &r->record, &r->rock, r->name);

        if (error) return error;

        bool more = r->record.flags & ISO_MORE;

        while (more && *pos < end) {
            struct iso_record* next = kmalloc(sizeof(*next));
            u64 unused;

            if (!next) return -ENOMEM;

            result = iso_next_record(sb, pos, end, next, &unused);
            more = result == 1 && (next->flags & ISO_MORE);
            kfree(next);

            if (result < 0) return result;
        }

        if (r->name[0]) return 1;
    }
}

static u64 dir_start(struct inode* dir) {
    return ISO_I(dir)->sections[0].start << dir->sb->blkbits;
}

static int iso_lookup(struct inode* dir, cstr name, struct inode** out) {
    struct super_block* sb = dir->sb;
    struct reader* r = kmalloc(sizeof(*r));
    u64 pos = dir_start(dir), end = pos + dir->size;
    int result;

    if (!r) return -ENOMEM;

    while ((result = next_name(sb, r, &pos, end)) == 1) {
        if (iso_same_name(sb, r->name, name)) break;
    }

    if (result == 1)
        result = iso_iget(sb, r->found, out);
    else if (!result)
        result = -ENOENT;

    kfree(r);

    return result;
}

static u32 type_of(const struct reader* r) {
    if (r->rock.child) return S_IFDIR >> 12;
    if (r->rock.has_mode) return (r->rock.mode & S_IFMT) >> 12;

    return (r->record.flags & ISO_DIRECTORY ? S_IFDIR : S_IFREG) >> 12;
}

static int iso_iterate(struct file* file, struct dirent* out) {
    struct inode* dir = file->inode;

    memset(out, 0, sizeof(*out));

    // On the disc, these have no usual names. No record ends at 1 or 2.
    if (file->pos < 2) {
        struct dentry* dentry = file->path.dentry;

        strcpy(out->d_name, file->pos ? ".." : ".");
        out->d_ino = file->pos && dentry->parent ? dentry->parent->inode->ino : dir->ino;
        out->d_type = S_IFDIR >> 12;
        file->pos++;

        return 1;
    }

    struct reader* r = kmalloc(sizeof(*r));
    if (!r) return -ENOMEM;

    u64 start = dir_start(dir), pos = start + (file->pos == 2 ? 0 : file->pos);
    int result = next_name(dir->sb, r, &pos, start + dir->size);

    if (result == 1) {
        strcpy(out->d_name, r->name);
        out->d_ino = r->found / 32;
        out->d_type = type_of(r);
        file->pos = pos - start;
    }

    kfree(r);

    return result;
}

const struct inode_operations iso_dir_iops = { .lookup = iso_lookup };
const struct file_operations iso_dir_fops = { .iterate = iso_iterate };

#include "fat.h"

// Reads the entries of a directory in order
struct fat_reader {
    struct inode* dir;
    struct buffer b;
    u64 block;                      // in the directory, of the buffer
    u16 units[FAT_LONG_SLOTS * FAT_CHARS_PER_SLOT];
    char long_name[VFS_NAME_MAX + 1];
    char short_name[VFS_NAME_MAX + 1];
};

static bool is_long(const struct fat_dirent* entry) {
    return (entry->attr & 0x3F) == ATTR_LONG;
}

static bool is_dot(const struct fat_dirent* entry) {
    return !memcmp(entry->name, ".          ", FAT_NAME) || !memcmp(entry->name, "..         ", FAT_NAME);
}

static int read_dir_block(struct inode* dir, u64 block, struct buffer* b) {
    struct super_block* sb = dir->sb;
    struct block_map map = { 0 };

    b->page = NULL;

    if (FAT_I(dir)->fixed) {
        map.phys = FAT_SB(sb)->root_start + block;
    } else {
        int error = fat_map_blocks(dir, block, 1, false, &map);
        if (error) return error;
    }

    return sb_bread(sb, map.phys, b);
}

// The slot at an offset, or an error. It is valid until the next call.
static int get_slot(struct fat_reader* r, off_t offset, struct fat_dirent** out) {
    struct super_block* sb = r->dir->sb;
    u64 block = offset >> sb->blkbits;

    if (!r->b.page || r->block != block) {
        brelse(&r->b);

        int error = read_dir_block(r->dir, block, &r->b);
        if (error) return error;

        r->block = block;
    }

    *out = (struct fat_dirent*)(r->b.data + offset % sb->blocksize);

    return 0;
}

static u64 slot_position(struct fat_reader* r, off_t offset) {
    struct super_block* sb = r->dir->sb;

    return (r->b.block << sb->blkbits) + offset % sb->blocksize;
}

struct fat_reader* fat_reader_open(struct inode* dir) {
    struct fat_reader* r = kmalloc(sizeof(*r));

    if (r) {
        r->dir = dir;
        r->b.page = NULL;
    }

    return r;
}

void fat_reader_close(struct fat_reader* r) {
    if (!r) return;

    brelse(&r->b);
    kfree(r);
}

const char* fat_long_name(struct fat_reader* r) {
    return r->long_name;
}

const char* fat_short_name(struct fat_reader* r) {
    return r->short_name;
}

u8 fat_checksum(const u8* name) {
    u8 sum = 0;

    for (int i = 0; i < FAT_NAME; i++)
        sum = (sum << 7 | sum >> 1) + name[i];

    return sum;
}

static void make_short_name(struct fat_reader* r, const struct fat_dirent* entry) {
    struct fat_sb* sbi = FAT_SB(r->dir->sb);
    char* bytes = r->short_name;
    u16 units[FAT_NAME + 1];
    usize count = 0;

    for (int i = 0; i < FAT_NAME; i++) {
        u8 c = entry->name[i];
        int end = i < 8 ? 8 : FAT_NAME;
        bool rest_is_empty = true;

        for (int j = i; j < end; j++)
            rest_is_empty = rest_is_empty && entry->name[j] == ' ';

        if (rest_is_empty) {
            i = end - 1;
            continue;
        }

        if (i >= 8 && (i == 8 || !count))
            units[count++] = '.';

        // 0xE5 at the start means that it is deleted
        if (!i && c == 0x05)
            c = 0xE5;

        bool lower = (sbi->shortname & SHORT_SHOW_LOWER) ||
                     ((sbi->shortname & SHORT_SHOW_WINNT) && (entry->lcase & (i < 8 ? LCASE_BASE : LCASE_EXT)));

        if (!sbi->vfat)
            units[count++] = c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c;
        else
            units[count++] = fat_from_codepage(sbi->codepage, lower ? fat_lower(sbi->codepage, c) : c);
    }

    if (sbi->vfat) {
        if (!fat_utf16_to_name(sbi, units, count, bytes, sizeof(r->short_name)))
            bytes[0] = '\0';

        return;
    }

    for (usize i = 0; i < count; i++)
        bytes[i] = units[i];

    bytes[count] = '\0';
}

static void make_long_name(struct fat_reader* r, u32 slots) {
    usize length = 0;

    while (length < slots * FAT_CHARS_PER_SLOT && r->units[length])
        length++;

    if (!length || length > FAT_MAX_LONG ||
        !fat_utf16_to_name(FAT_SB(r->dir->sb), r->units, length, r->long_name, sizeof(r->long_name)))
        r->long_name[0] = '\0';

    // A name with a slash could not be used
    if (strchr(r->long_name, '/'))
        r->long_name[0] = '\0';
}

int fat_read_entry(struct fat_reader* r, off_t* offset, struct fat_found* out) {
    u32 slots = 0, left = 0;        // of the long name, and those that must follow
    u8 checksum = 0;

    for (;; *offset += sizeof(struct fat_dirent)) {
        struct fat_dirent* entry;

        if ((u64)*offset + sizeof(*entry) > r->dir->size) return 0;

        int error = get_slot(r, *offset, &entry);

        if (error) return error;
        if (!entry->name[0]) return 0;

        if (entry->name[0] != DELETED && is_long(entry)) {
            const struct fat_long* slot = (const struct fat_long*)entry;
            u32 number = slot->id & 0x3F;

            if ((slot->id & 0x40) && number && number <= FAT_LONG_SLOTS) {
                slots = left = number;
                checksum = slot->checksum;
            } else if (!slots || !left || number != left || slot->checksum != checksum) {
                slots = 0;
                continue;
            }

            u16* units = &r->units[(number - 1) * FAT_CHARS_PER_SLOT];

            memcpy(units, slot->name0_4, sizeof(slot->name0_4));
            memcpy(units + 5, slot->name5_10, sizeof(slot->name5_10));
            memcpy(units + 11, slot->name11_12, sizeof(slot->name11_12));
            left--;
            continue;
        }

        if (entry->name[0] == DELETED || (entry->attr & ATTR_VOLUME) || is_dot(entry)) {
            slots = 0;
            continue;
        }

        // Programs that know nothing of long names may have changed the short one
        if (left || (slots && fat_checksum(entry->name) != checksum))
            slots = 0;

        out->offset = *offset - slots * sizeof(*entry);
        out->slots = slots + 1;
        out->pos = slot_position(r, *offset);
        out->entry = *entry;
        r->long_name[0] = '\0';

        if (slots && FAT_SB(r->dir->sb)->vfat)
            make_long_name(r, slots);

        make_short_name(r, entry);
        *offset += sizeof(*entry);

        return 1;
    }
}

int fat_find_raw(struct inode* dir, const u8* name, struct fat_found* out) {
    struct fat_reader* r = fat_reader_open(dir);
    off_t offset = 0;
    int result = -ENOMEM;

    while (r && (result = fat_read_entry(r, &offset, out)) == 1) {
        if (!memcmp(out->entry.name, name, FAT_NAME)) break;
    }

    fat_reader_close(r);

    return result == 1 ? 0 : result ? result : -ENOENT;
}

bool fat_dir_is_empty(struct inode* dir) {
    struct fat_reader* r = fat_reader_open(dir);
    struct fat_found found;
    off_t offset = 0;
    bool empty = r && !fat_read_entry(r, &offset, &found);

    fat_reader_close(r);

    return empty;
}

u32 fat_count_subdirs(struct inode* dir) {
    struct fat_reader* r = fat_reader_open(dir);
    struct fat_found found;
    off_t offset = 0;
    u32 count = 0;

    while (r && fat_read_entry(r, &offset, &found) == 1)
        count += !!(found.entry.attr & ATTR_DIR);

    fat_reader_close(r);

    return count;
}

// Adds a cluster of empty entries
static int grow(struct inode* dir) {
    struct super_block* sb = dir->sb;
    struct fat_sb* sbi = FAT_SB(sb);
    u32 known;

    if (FAT_I(dir)->fixed || dir->size + sbi->cluster_size > FAT_MAX_DIR_SIZE) return -ENOSPC;

    int error = fat_count_clusters(dir, &known);

    // An earlier attempt may have failed half way
    if (!error && (u64)known * sbi->cluster_size <= dir->size)
        error = fat_add_clusters(dir, 1);

    for (u32 i = 0; !error && i < sbi->sectors_per_cluster; i++) {
        struct block_map map = { 0 };
        struct buffer b;

        error = fat_map_blocks(dir, (dir->size >> sb->blkbits) + i, 1, false, &map);

        if (!error)
            error = sb_getblk(sb, map.phys, &b);

        if (!error)
            brelse(&b);
    }

    if (!error)
        dir->size += sbi->cluster_size;

    return error;
}

int fat_add_entries(struct inode* dir, const struct fat_dirent* slots, u32 count, struct fat_found* out) {
    const off_t step = sizeof(struct fat_dirent);
    struct fat_reader* r = fat_reader_open(dir);
    struct fat_dirent* slot;
    off_t offset = 0, start = 0;
    u32 room = 0;
    bool at_end = false;            // nothing after this has been used yet
    int error = r ? 0 : -ENOMEM;

    while (!error && room < count) {
        if ((u64)offset >= dir->size) {
            error = grow(dir);
            continue;
        }

        if (!at_end) {
            error = get_slot(r, offset, &slot);

            if (error) break;

            at_end = !slot->name[0];
        }

        if (at_end || slot->name[0] == DELETED) {
            if (!room++)
                start = offset;
        } else {
            room = 0;
        }

        offset += step;
    }

    // What follows the end can be anything, so it has to move first
    if (!error && at_end && (u64)offset < dir->size) {
        error = get_slot(r, offset, &slot);

        if (!error) {
            memset(slot, 0, sizeof(*slot));
            mark_buffer_dirty(dir->sb, &r->b);
        }
    }

    for (u32 i = 0; !error && i < count; i++) {
        error = get_slot(r, start + i * step, &slot);

        if (error) break;

        *slot = slots[i];
        mark_buffer_dirty(dir->sb, &r->b);
        out->pos = slot_position(r, start + i * step);
    }

    out->offset = start;
    out->slots = count;
    out->entry = slots[count - 1];
    fat_reader_close(r);

    return error;
}

int fat_remove_entries(struct inode* dir, const struct fat_found* found) {
    struct fat_reader* r = fat_reader_open(dir);
    int error = r ? 0 : -ENOMEM;

    // The short entry first: without it, the long name means nothing
    for (u32 i = found->slots; !error && i-- > 0;) {
        struct fat_dirent* slot;

        error = get_slot(r, found->offset + i * sizeof(*slot), &slot);

        if (!error) {
            slot->name[0] = DELETED;
            mark_buffer_dirty(dir->sb, &r->b);
        }
    }

    fat_reader_close(r);

    return error;
}

static u32 parent_start(struct inode* parent) {
    // The root directory is always 0 here, also on FAT32
    return FAT_I(parent)->pos ? FAT_I(parent)->start : 0;
}

int fat_init_dir(struct inode* dir, struct inode* parent, const struct fat_dirent* entry) {
    int error = grow(dir);
    struct buffer b;

    if (!error)
        error = read_dir_block(dir, 0, &b);

    if (error) return error;

    struct fat_dirent* dots = (struct fat_dirent*)b.data;

    dots[0] = dots[1] = *entry;
    memcpy(dots[0].name, ".          ", FAT_NAME);
    memcpy(dots[1].name, "..         ", FAT_NAME);
    fat_set_start(&dots[0], FAT_I(dir)->start);
    fat_set_start(&dots[1], parent_start(parent));
    mark_buffer_dirty(dir->sb, &b);
    brelse(&b);

    return 0;
}

int fat_set_dotdot(struct inode* dir, struct inode* parent) {
    struct buffer b;
    int error = read_dir_block(dir, 0, &b);

    if (error) return error;

    struct fat_dirent* dots = (struct fat_dirent*)b.data;

    if (memcmp(dots[1].name, "..         ", FAT_NAME)) {
        fat_error(dir->sb, "a directory has no \"..\"");
        error = -EIO;
    } else {
        fat_set_start(&dots[1], parent_start(parent));
        mark_buffer_dirty(dir->sb, &b);
    }

    brelse(&b);

    return error;
}

int fat_entry_at(struct super_block* sb, u64 pos, struct buffer* b, struct fat_dirent** out) {
    int error = sb_bread(sb, pos >> sb->blkbits, b);

    if (!error)
        *out = (struct fat_dirent*)(b->data + pos % sb->blocksize);

    return error;
}

static int fat_iterate(struct file* file, struct dirent* out) {
    struct inode* dir = file->inode;
    struct super_block* sb = dir->sb;

    memset(out, 0, sizeof(*out));

    // Not all directories have these on the disk. An entry never ends at 1 or 2.
    if (file->pos < 2) {
        struct dentry* dentry = file->path.dentry;

        strcpy(out->d_name, file->pos ? ".." : ".");
        out->d_ino = file->pos && dentry->parent ? dentry->parent->inode->ino : dir->ino;
        out->d_type = S_IFDIR >> 12;
        file->pos++;

        return 1;
    }

    if (!dir->nlink) return 0;

    struct fat_reader* r = fat_reader_open(dir);
    if (!r) return -ENOMEM;

    off_t offset = file->pos == 2 ? 0 : file->pos & ~(off_t)(sizeof(struct fat_dirent) - 1);
    struct fat_found found;
    int result;

    // Names that cannot be shown are left out
    do
        result = fat_read_entry(r, &offset, &found);
    while (result == 1 && !r->long_name[0] && !r->short_name[0]);

    if (result == 1) {
        struct inode* inode = ilookup(sb, found.pos);

        strcpy(out->d_name, r->long_name[0] ? r->long_name : r->short_name);
        out->d_type = (found.entry.attr & ATTR_DIR ? S_IFDIR : S_IFREG) >> 12;

        // There are no inode numbers on the disk
        out->d_ino = inode ? inode->ino : __atomic_fetch_add(&sb->next_ino, 1, __ATOMIC_RELAXED);
        iput(inode);
        file->pos = offset;
    } else if (!result) {
        file_accessed(file);
    }

    fat_reader_close(r);

    return result;
}

const struct file_operations fat_dir_fops = {
    .iterate = fat_iterate,
    .ioctl = fat_ioctl,
    .fsync = generic_file_fsync,
};

#include <nucleus/util/utf.h>
#include "exfat.h"

// Reads the entries of a directory in order
struct exfat_reader {
    struct inode* dir;
    struct buffer b;
    u64 position;                   // of the buffer, in the directory
};

struct exfat_reader* exfat_reader_open(struct inode* dir) {
    struct exfat_reader* r = kzalloc(sizeof(*r));

    if (r)
        r->dir = dir;

    return r;
}

void exfat_reader_close(struct exfat_reader* r) {
    if (!r) return;

    brelse(&r->b);
    kfree(r);
}

int exfat_read_entry(struct exfat_reader* r, u32 index, union exfat_entry** out) {
    struct inode* dir = r->dir;
    struct super_block* sb = dir->sb;
    u64 offset = (u64)index * sizeof(union exfat_entry), position = offset & ~(u64)(sb->blocksize - 1);

    if (offset >= dir->size) return 0;

    if (!r->b.page || r->position != position) {
        struct block_map map = { 0 };

        brelse(&r->b);
        r->b.page = NULL;

        int error = exfat_map_blocks(dir, position >> sb->blkbits, 1, false, &map);

        if (!error)
            error = map.phys ? sb_bread(sb, map.phys, &r->b) : -EIO;

        if (error) return error;

        r->position = position;
    }

    *out = (union exfat_entry*)(r->b.data + offset % sb->blocksize);

    return 1;
}

// Adds the entry in the buffer to a place
static void add_to_place(struct exfat_reader* r, u32 index, struct exfat_place* place) {
    u32 offset = index * sizeof(union exfat_entry) % r->dir->sb->blocksize;

    if (!place->count++)
        place->offset = offset;

    place->blocks[(place->offset + (place->count - 1) * sizeof(union exfat_entry)) >> r->dir->sb->blkbits] = r->b.block;
}

// Sets ----------------------------------------------------------------------------

static u16 sum_entries(const struct exfat_set* set) {
    const u8* bytes = (const u8*)set->entries;
    u16 sum = 0;

    for (u32 i = 0; i < set->count * sizeof(union exfat_entry); i++) {
        // Where the sum itself is
        if (i != 2 && i != 3)
            sum = (u16)(sum << 15 | sum >> 1) + bytes[i];
    }

    return sum;
}

void exfat_sum_set(struct exfat_set* set) {
    set->entries[0].file.checksum = sum_entries(set);
}

static bool check_set(struct exfat_set* set) {
    u32 length = set->entries[1].stream.name_length;
    u32 names = (length + EXFAT_CHARS_PER_ENTRY - 1) / EXFAT_CHARS_PER_ENTRY;

    if (set->entries[1].type != ENTRY_STREAM || !length || set->count < 2 + names ||
        set->entries[0].file.checksum != sum_entries(set))
        return false;

    for (u32 i = 0; i < length; i++) {
        const union exfat_entry* entry = &set->entries[2 + i / EXFAT_CHARS_PER_ENTRY];

        if (entry->type != ENTRY_NAME) return false;

        set->name[i] = entry->name.text[i % EXFAT_CHARS_PER_ENTRY];
    }

    set->name_length = length;

    return true;
}

int exfat_read_set(struct exfat_reader* r, u32* index, struct exfat_set* out) {
    union exfat_entry* entry;
    int result;

    for (;; ++*index) {
        result = exfat_read_entry(r, *index, &entry);

        if (result != 1 || !entry->type) return result == 1 ? 0 : result;
        if (entry->type != ENTRY_FILE) continue;

        u32 count = entry->file.more + 1;

        out->count = 0;
        out->place.count = 0;

        while (count <= EXFAT_MAX_SET && out->count < count) {
            result = exfat_read_entry(r, *index + out->count, &entry);

            if (result < 0) return result;
            if (!result || !(entry->type & ENTRY_USED)) break;

            add_to_place(r, *index + out->count, &out->place);
            out->entries[out->count++] = *entry;
        }

        if (out->count == count && check_set(out)) break;

        pr_warn("exfat: %s: a directory entry is damaged, run fsck.exfat\n", r->dir->sb->bdev->dev.name);
    }

    *index += out->count;

    return 1;
}

typedef void (*entry_fn)(union exfat_entry* on_disk, union exfat_entry* entry);

static int for_each_entry(struct super_block* sb, const struct exfat_place* place, union exfat_entry* entries,
                          bool dirty, entry_fn fn) {
    struct buffer b = { 0 };

    for (u32 i = 0; i < place->count; i++) {
        u32 offset = place->offset + i * sizeof(*entries);

        if (!i || !(offset % sb->blocksize)) {
            brelse(&b);
            b.page = NULL;

            int error = sb_bread(sb, place->blocks[offset >> sb->blkbits], &b);

            if (error) return error;
            if (dirty) mark_buffer_dirty(sb, &b);
        }

        fn((union exfat_entry*)(b.data + offset % sb->blocksize), entries ? &entries[i] : NULL);
    }

    // The first mark may have been written before all of it was there
    if (dirty && b.page)
        mark_buffer_dirty(sb, &b);

    brelse(&b);

    return 0;
}

static void load_entry(union exfat_entry* on_disk, union exfat_entry* entry) {
    *entry = *on_disk;
}

static void store_entry(union exfat_entry* on_disk, union exfat_entry* entry) {
    *on_disk = *entry;
}

static void remove_entry(union exfat_entry* on_disk, union exfat_entry* entry) {
    (void)entry;
    on_disk->type &= ~ENTRY_USED;
}

int exfat_load_set(struct super_block* sb, const struct exfat_place* place, struct exfat_set* out) {
    out->count = place->count;
    out->place = *place;

    return for_each_entry(sb, place, out->entries, false, load_entry);
}

int exfat_store_set(struct super_block* sb, const struct exfat_set* set) {
    return for_each_entry(sb, &set->place, (union exfat_entry*)set->entries, true, store_entry);
}

int exfat_remove_set(struct super_block* sb, const struct exfat_place* place) {
    return for_each_entry(sb, place, NULL, true, remove_entry);
}

u64 exfat_place_key(struct super_block* sb, const struct exfat_place* place) {
    return place->blocks[0] << sb->blkbits | place->offset;
}

// Names -----------------------------------------------------------------------

// As on Linux, dots at the end do not count
static int to_utf16(struct super_block* sb, cstr name, u16* out) {
    int length = utf8_to_utf16(name, out, EXFAT_MAX_NAME);

    while (length > 0 && out[length - 1] == '.' && !EXFAT_SB(sb)->keep_last_dots)
        length--;

    return length;
}

static bool same_text(struct super_block* sb, const u16* a, const u16* b, u32 length) {
    const u16* upcase = EXFAT_SB(sb)->upcase;

    for (u32 i = 0; i < length; i++) {
        if (upcase[a[i]] != upcase[b[i]]) return false;
    }

    return true;
}

bool exfat_same_name(struct super_block* sb, cstr a, cstr b) {
    const u16* upcase = EXFAT_SB(sb)->upcase;

    // Most names differ early. Two characters that do are never both among the last dots.
    for (; *a && (u8)*a < 0x80 && (u8)*b < 0x80 && *b; a++, b++) {
        if (upcase[(u8)*a] != upcase[(u8)*b]) return false;
    }

    if (!*a && !*b) return true;

    u16* text = kmalloc(2 * EXFAT_MAX_NAME * sizeof(u16));

    if (!text) return false;

    int length = to_utf16(sb, a, text);
    bool same = length >= 0 && to_utf16(sb, b, text + EXFAT_MAX_NAME) == length &&
                same_text(sb, text, text + EXFAT_MAX_NAME, length);

    kfree(text);

    return same;
}

static u16 hash_name(struct super_block* sb, const u16* name, u32 length) {
    u16 hash = 0;

    for (u32 i = 0; i < length; i++) {
        u16 c = EXFAT_SB(sb)->upcase[name[i]];

        hash = (u16)(hash << 15 | hash >> 1) + (c & 0xFF);
        hash = (u16)(hash << 15 | hash >> 1) + (c >> 8);
    }

    return hash;
}

// Gives a set, whose first two entries are complete, its name
int exfat_set_name(struct super_block* sb, struct exfat_set* set, cstr name) {
    int length = to_utf16(sb, name, set->name);

    if (length < 0) return length;
    if (!length) return -EINVAL;

    for (int i = 0; i < length; i++) {
        if (set->name[i] < 0x20 || (set->name[i] < 0x80 && strchr("\"*/:<>?\\|", set->name[i]))) return -EINVAL;
    }

    u32 names = (length + EXFAT_CHARS_PER_ENTRY - 1) / EXFAT_CHARS_PER_ENTRY;

    memset(&set->entries[2], 0, names * sizeof(union exfat_entry));

    for (u32 i = 0; i < names; i++)
        set->entries[2 + i].type = ENTRY_NAME;

    for (int i = 0; i < length; i++)
        set->entries[2 + i / EXFAT_CHARS_PER_ENTRY].name.text[i % EXFAT_CHARS_PER_ENTRY] = set->name[i];

    set->name_length = length;
    set->count = 2 + names;
    set->entries[0].file.more = 1 + names;
    set->entries[1].stream.name_length = length;
    set->entries[1].stream.name_hash = hash_name(sb, set->name, length);

    return 0;
}

// Skips files whose name has another hash or length. 1, 0 at the end, or an error.
static int skip_others(struct exfat_reader* r, u32* index, u16 hash, u32 length) {
    union exfat_entry* entry;
    int result;

    while ((result = exfat_read_entry(r, *index, &entry)) == 1 && entry->type) {
        if (entry->type != ENTRY_FILE) {
            ++*index;
            continue;
        }

        u32 more = entry->file.more;

        result = exfat_read_entry(r, *index + 1, &entry);

        if (result != 1) return result;
        if (entry->type != ENTRY_STREAM || (entry->stream.name_hash == hash && entry->stream.name_length == length))
            return 1;

        *index += more >= 2 && more < EXFAT_MAX_SET ? 1 + more : 1;
    }

    return result == 1 ? 0 : result;
}

int exfat_find(struct inode* dir, cstr name, struct exfat_set* out) {
    struct super_block* sb = dir->sb;
    u16* wanted = kmalloc(EXFAT_MAX_NAME * sizeof(u16));
    struct exfat_reader* r = exfat_reader_open(dir);
    int result = -ENOMEM, length = wanted ? to_utf16(sb, name, wanted) : 0;

    if (wanted && r) {
        u16 hash = length > 0 ? hash_name(sb, wanted, length) : 0;
        u32 index = 0;

        // What is no valid name cannot be there
        result = length > 0 ? 1 : length == -ENAMETOOLONG ? length : 0;

        while (result == 1 && (result = skip_others(r, &index, hash, length)) == 1 &&
               (result = exfat_read_set(r, &index, out)) == 1) {
            if (out->entries[1].stream.name_hash == hash && out->name_length == (u32)length &&
                same_text(sb, out->name, wanted, length))
                break;
        }
    }

    exfat_reader_close(r);
    kfree(wanted);

    return result == 1 ? 0 : result ? result : -ENOENT;
}

// Changing directories --------------------------------------------------------------

static int grow(struct inode* dir) {
    struct super_block* sb = dir->sb;
    struct exfat_sb* sbi = EXFAT_SB(sb);
    struct exfat_inode* ei = EXFAT_I(dir);
    u32 index = dir->size >> sbi->cluster_bits, cluster, count;

    if (dir->size + sbi->cluster_size > EXFAT_MAX_DIR_SIZE) return -ENOSPC;

    mutex_lock(&ei->lock);

    int error = exfat_add_clusters(sb, &ei->chain, 1);

    if (!error)
        error = exfat_find_cluster(sb, &ei->chain, index, &cluster, &count);

    for (u32 i = 0; !error && i < sbi->blocks_per_cluster; i++) {
        struct buffer b;

        error = sb_getblk(sb, exfat_cluster_block(sbi, cluster) + i, &b);

        if (error) break;

        mark_buffer_dirty(sb, &b);
        brelse(&b);
    }

    if (error) {
        exfat_cut_chain(sb, &ei->chain, index, true);
    } else {
        dir->size += sbi->cluster_size;
        dir->blocks = dir->size / SECTOR_SIZE;
        ei->valid = dir->size;
    }

    mutex_unlock(&ei->lock);
    mark_inode_dirty(dir);

    return error;
}

int exfat_init_dir(struct inode* dir) {
    return grow(dir);
}

int exfat_add_set(struct inode* dir, struct exfat_set* set) {
    struct exfat_reader* r = exfat_reader_open(dir);
    union exfat_entry* entry;
    bool after_end = false, any_free = false;
    int result = r ? 1 : -ENOMEM;

    set->place.count = 0;

    for (u32 index = EXFAT_I(dir)->first_free; result == 1 && set->place.count < set->count; index++) {
        result = exfat_read_entry(r, index, &entry);

        if (!result) {
            result = grow(dir);

            if (!result)
                result = exfat_read_entry(r, index, &entry);
        }

        if (result != 1) break;

        after_end |= !entry->type;

        if (after_end || !(entry->type & ENTRY_USED)) {
            // There can be gaps that are too small
            if (!any_free)
                EXFAT_I(dir)->first_free = index;

            any_free = true;
            add_to_place(r, index, &set->place);
        } else {
            set->place.count = 0;
        }

        // The end moves behind the new entries
        if (after_end && set->place.count == set->count && exfat_read_entry(r, index + 1, &entry) == 1 && entry->type) {
            entry->type = 0;
            mark_buffer_dirty(dir->sb, &r->b);
        }
    }

    exfat_reader_close(r);

    if (result != 1) return result ? result : -EIO;

    exfat_sum_set(set);

    return exfat_store_set(dir->sb, set);
}

// Going through them ------------------------------------------------------------------

// How many files there are, up to `max`
static u32 count_files(struct inode* dir, bool only_dirs, u32 max) {
    struct exfat_reader* r = exfat_reader_open(dir);
    struct exfat_set* set = kmalloc(sizeof(*set));
    u32 index = 0, count = 0;

    while (r && set && count < max && exfat_read_set(r, &index, set) == 1)
        count += !only_dirs || (set->entries[0].file.attr & ATTR_DIR);

    exfat_reader_close(r);
    kfree(set);

    return count;
}

bool exfat_dir_is_empty(struct inode* dir) {
    return !count_files(dir, false, 1);
}

u32 exfat_count_subdirs(struct inode* dir) {
    return count_files(dir, true, UINT32_MAX);
}

static int exfat_iterate(struct file* file, struct dirent* out) {
    struct inode* dir = file->inode;
    struct super_block* sb = dir->sb;

    memset(out, 0, sizeof(*out));

    // These are not on the disk
    if (file->pos < 2) {
        struct dentry* dentry = file->path.dentry;

        strcpy(out->d_name, file->pos ? ".." : ".");
        out->d_ino = file->pos && dentry->parent ? dentry->parent->inode->ino : dir->ino;
        out->d_type = S_IFDIR >> 12;
        file->pos++;

        return 1;
    }

    if (!dir->nlink || file->pos > EXFAT_MAX_DIR_SIZE) return 0;

    struct exfat_reader* r = exfat_reader_open(dir);
    struct exfat_set* set = kmalloc(sizeof(*set));
    u32 index = file->pos - 2;
    int result = r && set ? 1 : -ENOMEM;

    // Names that are too long in UTF-8 are left out
    while (result == 1 && (result = exfat_read_set(r, &index, set)) == 1) {
        if (utf16_to_utf8(set->name, set->name_length, out->d_name, VFS_NAME_MAX + 1)) break;
    }

    if (result == 1) {
        struct inode* inode = ilookup(sb, exfat_place_key(sb, &set->place));

        // There are no inode numbers on the disk
        out->d_ino = inode ? inode->ino : __atomic_fetch_add(&sb->next_ino, 1, __ATOMIC_RELAXED);
        out->d_type = (set->entries[0].file.attr & ATTR_DIR ? S_IFDIR : S_IFREG) >> 12;
        iput(inode);
        file->pos = index + 2;
    } else if (!result) {
        file_accessed(file);
    }

    exfat_reader_close(r);
    kfree(set);

    return result;
}

const struct file_operations exfat_dir_fops = {
    .iterate = exfat_iterate,
    .ioctl = exfat_ioctl,
    .fsync = generic_file_fsync,
};

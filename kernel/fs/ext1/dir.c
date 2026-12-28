#include "ext1.h"

// A position in a directory. The block stays in memory until it is left.
struct cursor {
    struct inode* dir;
    u32 position;
    struct buffer b;
    struct ext1_dirent* previous;   // in the same block, or NULL
};

// 1, 0 at the end, or an error
static int current_entry(struct cursor* c, struct ext1_dirent** out) {
    u32 offset = c->position % EXT1_BLOCK_SIZE;

    if (c->position >= c->dir->size) return 0;

    if (!c->b.page) {
        int error = ext1_bread(c->dir, c->position / EXT1_BLOCK_SIZE, false, &c->b);

        if (error) return error;
    }

    struct ext1_dirent* entry = (struct ext1_dirent*)(c->b.data + offset);

    if (offset + sizeof(*entry) > EXT1_BLOCK_SIZE || entry->rec_len < sizeof(*entry) || entry->rec_len % 4 ||
        entry->rec_len > EXT1_BLOCK_SIZE - offset || entry->name_len + sizeof(*entry) > entry->rec_len) {
        ext1_error(c->dir->sb, "directory %llu is damaged at %u", c->dir->ino, c->position);
        return -EIO;
    }

    *out = entry;

    return 1;
}

static void advance(struct cursor* c, struct ext1_dirent* entry) {
    c->position += entry->rec_len;
    c->previous = entry;

    if (c->position % EXT1_BLOCK_SIZE) return;

    brelse(&c->b);
    c->b.page = NULL;
    c->previous = NULL;
}

static int find(struct cursor* c, cstr name, struct ext1_dirent** out) {
    usize length = strlen(name);
    int result;

    while ((result = current_entry(c, out)) == 1) {
        if ((*out)->inode && (*out)->name_len == length && !memcmp((*out)->name, name, length)) return 1;

        advance(c, *out);
    }

    return result ? result : -ENOENT;
}

int ext1_find_name(struct inode* dir, cstr name, u32* ino) {
    struct cursor c = { .dir = dir };
    struct ext1_dirent* entry;
    int result = find(&c, name, &entry);

    if (result == 1)
        *ino = entry->inode;

    brelse(&c.b);

    return result == 1 ? 0 : result;
}

int ext1_set_name(struct inode* dir, cstr name, u32 ino) {
    struct cursor c = { .dir = dir };
    struct ext1_dirent* entry;
    int result = find(&c, name, &entry);

    if (result == 1) {
        entry->inode = ino;
        mark_buffer_dirty(dir->sb, &c.b);
    }

    brelse(&c.b);

    return result == 1 ? 0 : result;
}

static void fill_entry(struct ext1_dirent* entry, cstr name, usize length, u32 ino) {
    entry->inode = ino;
    entry->name_len = length;
    memset(entry->name, 0, EXT1_DIR_REC_LEN(length) - sizeof(*entry));
    memcpy(entry->name, name, length);
}

// A directory ends where its last entry does, which can be anywhere in a block
static int append_name(struct inode* dir, cstr name, usize length, u32 ino) {
    struct super_block* sb = dir->sb;
    u32 needed = EXT1_DIR_REC_LEN(length), used = dir->size % EXT1_BLOCK_SIZE;
    struct buffer b;
    int error;

    if (dir->size + EXT1_BLOCK_SIZE > sb->max_bytes) return -ENOSPC;

    if (used && EXT1_BLOCK_SIZE - used < needed) {
        // The rest of the block is too small and becomes a free entry
        error = ext1_bread(dir, dir->size / EXT1_BLOCK_SIZE, false, &b);

        if (error) return error;

        struct ext1_dirent* rest = (struct ext1_dirent*)(b.data + used);

        *rest = (struct ext1_dirent) { .rec_len = EXT1_BLOCK_SIZE - used };
        mark_buffer_dirty(sb, &b);
        brelse(&b);
        dir->size += EXT1_BLOCK_SIZE - used;
        mark_inode_dirty(dir);
        used = 0;
    }

    error = ext1_bread(dir, dir->size / EXT1_BLOCK_SIZE, !used, &b);

    if (error) {
        ext1_trim(dir);
        return error;
    }

    struct ext1_dirent* entry = (struct ext1_dirent*)(b.data + used);

    entry->rec_len = needed;
    fill_entry(entry, name, length, ino);
    mark_buffer_dirty(sb, &b);
    brelse(&b);
    dir->size += needed;
    mark_inode_dirty(dir);

    return 0;
}

int ext1_add_name(struct inode* dir, cstr name, u32 ino) {
    struct cursor c = { .dir = dir };
    struct ext1_dirent* entry;
    usize length = strlen(name), needed = EXT1_DIR_REC_LEN(length);
    int result;

    if (length > 255) return -ENAMETOOLONG;

    while ((result = current_entry(&c, &entry)) == 1 && (entry->inode || entry->rec_len < needed))
        advance(&c, entry);

    if (result == 1) {
        if (entry->rec_len - needed >= EXT1_DIR_MIN_SIZE) {
            struct ext1_dirent* rest = (struct ext1_dirent*)((u8*)entry + needed);

            *rest = (struct ext1_dirent) { .rec_len = entry->rec_len - needed };
            entry->rec_len = needed;
        }

        fill_entry(entry, name, length, ino);
        mark_buffer_dirty(dir->sb, &c.b);
    }

    brelse(&c.b);

    return result == 1 ? 0 : result ? result : append_name(dir, name, length, ino);
}

int ext1_delete_name(struct inode* dir, cstr name) {
    struct cursor c = { .dir = dir };
    struct ext1_dirent* entry;
    int result = find(&c, name, &entry);

    if (result == 1) {
        u32 end = c.position + entry->rec_len;

        entry->inode = 0;
        entry->name_len = 0;

        // Joins what is free
        if (end < dir->size && end % EXT1_BLOCK_SIZE) {
            struct ext1_dirent* next = (struct ext1_dirent*)((u8*)entry + entry->rec_len);

            if (!next->inode && next->rec_len <= EXT1_BLOCK_SIZE - end % EXT1_BLOCK_SIZE)
                entry->rec_len += next->rec_len;
        }

        if (c.previous && !c.previous->inode)
            c.previous->rec_len += entry->rec_len;

        mark_buffer_dirty(dir->sb, &c.b);
    }

    brelse(&c.b);

    return result == 1 ? 0 : result;
}

int ext1_make_empty(struct inode* inode, struct inode* parent) {
    int error = append_name(inode, ".", 1, inode->ino);

    if (!error)
        error = append_name(inode, "..", 2, parent->ino);

    inode->nlink = 2;

    return error;
}

bool ext1_is_empty(struct inode* dir) {
    struct cursor c = { .dir = dir };
    struct ext1_dirent* entry;
    int result;

    while ((result = current_entry(&c, &entry)) == 1) {
        bool dots = (entry->name_len == 1 || entry->name_len == 2) && entry->name[0] == '.' &&
                    entry->name[entry->name_len - 1] == '.';

        if (entry->inode && !dots) break;

        advance(&c, entry);
    }

    brelse(&c.b);

    return !result;
}

static int ext1_iterate(struct file* file, struct dirent* out) {
    struct inode* dir = file->inode;
    u32 wanted = file->pos > INT32_MAX ? INT32_MAX : file->pos;
    struct cursor c = { .dir = dir, .position = wanted & ~(EXT1_BLOCK_SIZE - 1) };
    struct ext1_dirent* entry;
    int result;

    // From the start of the block, as the entry that was here may have become a part of
    // another one
    while ((result = current_entry(&c, &entry)) == 1) {
        if (entry->inode && entry->name_len && entry->name_len <= 255 && c.position >= wanted) break;

        advance(&c, entry);
    }

    if (result == 1) {
        memset(out, 0, sizeof(*out));
        out->d_ino = entry->inode;
        out->d_type = 0;              // unknown
        memcpy(out->d_name, entry->name, entry->name_len);
        file->pos = c.position + entry->rec_len;
    } else if (!result) {
        file_accessed(file);
    }

    brelse(&c.b);

    return result;
}

const struct file_operations ext1_dir_fops = {
    .iterate = ext1_iterate,
    .fsync = generic_file_fsync,
};

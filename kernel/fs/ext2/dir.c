#include "ext2.h"

// A position in a directory. The block stays in memory until it is left.
struct cursor {
    struct inode* dir;
    u64 block;
    struct buffer b;
    u32 offset;                     // in the block
    struct ext2_dirent* previous;   // in the same block, or NULL
};

static u8 file_type(struct super_block* sb, mode_t mode) {
    if (!ext2_has(sb, EXT2_FEATURE_INCOMPAT_FILETYPE)) return 0;

    switch (mode & S_IFMT) {
    case S_IFREG: return 1;
    case S_IFDIR: return 2;
    case S_IFCHR: return 3;
    case S_IFBLK: return 4;
    case S_IFIFO: return 5;
    case S_IFSOCK: return 6;
    case S_IFLNK: return 7;
    default: return 0;
    }
}

static u32 dirent_type(u8 type) {
    static const mode_t modes[] = { 0, S_IFREG, S_IFDIR, S_IFCHR, S_IFBLK, S_IFIFO, S_IFSOCK, S_IFLNK };

    return type < 8 ? modes[type] >> 12 : 0;
}

static struct cursor start_at(struct inode* dir, u64 block) {
    return (struct cursor) { .dir = dir, .block = block };
}

// The entry at the cursor: 1, 0 at the end of the directory, or an error
static int current_entry(struct cursor* c, struct ext2_dirent** out) {
    struct super_block* sb = c->dir->sb;
    u32 size = sb->blocksize;

    if (c->b.page && c->offset >= size) {
        brelse(&c->b);
        c->block++;
        c->offset = 0;
        c->previous = NULL;
    }

    if (!c->b.page) {
        if (c->block << sb->blkbits >= c->dir->size) return 0;

        int error = ext2_bread(c->dir, c->block, false, &c->b);
        if (error) return error;
    }

    struct ext2_dirent* entry = (struct ext2_dirent*)(c->b.data + c->offset);

    // A damaged entry must not lead anywhere else
    if (c->offset > size - EXT2_DIR_REC_LEN(1) || entry->rec_len < EXT2_DIR_REC_LEN(1) || entry->rec_len % 4 ||
        entry->rec_len > size - c->offset || (entry->inode && entry->rec_len < EXT2_DIR_REC_LEN(entry->name_len)) ||
        entry->inode > EXT2_SB(sb)->es->inodes_count) {
        ext2_err(sb, "directory %llu has a bad entry at %llu", c->dir->ino,
                 (c->block << sb->blkbits) + c->offset);
        brelse(&c->b);
        return -EIO;
    }

    *out = entry;
    return 1;
}

static void advance(struct cursor* c, struct ext2_dirent* entry) {
    c->previous = entry;
    c->offset += entry->rec_len;
}

// Leaves the cursor at the entry, if the result is 1
static int find(struct cursor* c, cstr name, struct ext2_dirent** out) {
    usize length = strlen(name);
    int result;

    while ((result = current_entry(c, out)) == 1) {
        if ((*out)->inode && (*out)->name_len == length && !memcmp((*out)->name, name, length)) return 1;

        advance(c, *out);
    }

    return result;
}

static void changed(struct cursor* c) {
    mark_buffer_dirty(c->dir->sb, &c->b);

    // The hash tree would be wrong now. Without the flag nobody uses it, and
    // e2fsck builds a new one.
    EXT2_I(c->dir)->flags &= ~EXT2_INDEX_FL;
    mark_inode_dirty(c->dir);
}

int ext2_find_name(struct inode* dir, cstr name, u32* ino) {
    struct cursor c = start_at(dir, 0);
    struct ext2_dirent* entry;
    int result = find(&c, name, &entry);

    if (result == 1)
        *ino = entry->inode;

    brelse(&c.b);

    return result == 1 ? 0 : result ? result : -ENOENT;
}

static void fill_entry(struct super_block* sb, struct ext2_dirent* entry, cstr name, usize length, struct inode* inode) {
    entry->inode = inode->ino;
    entry->name_len = length;
    entry->file_type = file_type(sb, inode->mode);
    memcpy(entry->name, name, length);
}

int ext2_add_name(struct inode* dir, cstr name, struct inode* inode) {
    struct super_block* sb = dir->sb;
    struct ext2_inode* ei = EXT2_I(dir);
    usize length = strlen(name);
    u32 needed = EXT2_DIR_REC_LEN(length);
    struct cursor c = start_at(dir, ei->room_hint);
    struct ext2_dirent* entry;
    int result;

    if (length > 255) return -ENAMETOOLONG;

    while ((result = current_entry(&c, &entry)) == 1) {
        u32 used = entry->inode ? EXT2_DIR_REC_LEN(entry->name_len) : 0;

        if (entry->rec_len >= used + needed) {
            // The new entry gets what the old one does not need
            if (used) {
                struct ext2_dirent* new = (struct ext2_dirent*)((u8*)entry + used);

                new->rec_len = entry->rec_len - used;
                entry->rec_len = used;
                entry = new;
            }

            break;
        }

        advance(&c, entry);
    }

    if (result < 0) return result;

    if (!result) {
        if (dir->size + sb->blocksize > INT32_MAX) return -ENOSPC;

        c = start_at(dir, dir->size >> sb->blkbits);
        result = ext2_bread(dir, c.block, true, &c.b);

        if (result) {
            ext2_trim(dir);
            return result;
        }

        entry = (struct ext2_dirent*)c.b.data;
        entry->rec_len = sb->blocksize;
        dir->size += sb->blocksize;
    }

    fill_entry(sb, entry, name, length, inode);
    ei->room_hint = c.block;
    changed(&c);
    brelse(&c.b);

    return 0;
}

int ext2_delete_name(struct inode* dir, cstr name) {
    struct cursor c = start_at(dir, 0);
    struct ext2_dirent* entry;
    int result = find(&c, name, &entry);

    if (result == 1) {
        if (c.previous)
            c.previous->rec_len += entry->rec_len;

        entry->inode = 0;
        changed(&c);

        if (EXT2_I(dir)->room_hint > c.block)
            EXT2_I(dir)->room_hint = c.block;
    }

    brelse(&c.b);

    return result == 1 ? 0 : result ? result : -ENOENT;
}

int ext2_set_name(struct inode* dir, cstr name, struct inode* inode) {
    struct cursor c = start_at(dir, 0);
    struct ext2_dirent* entry;
    int result = find(&c, name, &entry);

    if (result == 1) {
        entry->inode = inode->ino;
        entry->file_type = file_type(dir->sb, inode->mode);
        changed(&c);
    }

    brelse(&c.b);

    return result == 1 ? 0 : result ? result : -ENOENT;
}

int ext2_make_empty(struct inode* inode, struct inode* parent) {
    struct super_block* sb = inode->sb;
    struct buffer b;
    int error = ext2_bread(inode, 0, true, &b);

    if (error) return error;

    struct ext2_dirent* entry = (struct ext2_dirent*)b.data;

    fill_entry(sb, entry, ".", 1, inode);
    entry->rec_len = EXT2_DIR_REC_LEN(1);
    entry = (struct ext2_dirent*)(b.data + entry->rec_len);
    fill_entry(sb, entry, "..", 2, parent);
    entry->rec_len = sb->blocksize - EXT2_DIR_REC_LEN(1);
    mark_buffer_dirty(sb, &b);
    brelse(&b);
    inode->size = sb->blocksize;
    mark_inode_dirty(inode);

    return 0;
}

static bool is_dot(const struct ext2_dirent* entry) {
    return entry->name[0] == '.' && (entry->name_len == 1 || (entry->name_len == 2 && entry->name[1] == '.'));
}

bool ext2_is_empty(struct inode* dir) {
    struct cursor c = start_at(dir, 0);
    struct ext2_dirent* entry;
    int result;

    while ((result = current_entry(&c, &entry)) == 1) {
        if (entry->inode && !is_dot(entry)) break;

        advance(&c, entry);
    }

    brelse(&c.b);

    return !result;
}

static int ext2_iterate(struct file* file, struct dirent* out) {
    struct inode* dir = file->inode;
    u32 size = dir->sb->blocksize;
    struct cursor c = start_at(dir, file->pos / size);
    struct ext2_dirent* entry;
    u32 wanted = file->pos % size;
    int result;

    // From the start of the block, as the entry that was here may have become a
    // part of another one
    while ((result = current_entry(&c, &entry)) == 1) {
        if (entry->inode && entry->name_len && (c.offset >= wanted || c.block > (u64)file->pos / size)) break;

        advance(&c, entry);
    }

    if (result == 1) {
        memset(out, 0, sizeof(*out));
        out->d_ino = entry->inode;
        out->d_type = dirent_type(entry->file_type);
        memcpy(out->d_name, entry->name, entry->name_len);
        file->pos = c.block * size + c.offset + entry->rec_len;
    } else if (!result) {
        file_accessed(file);
    }

    brelse(&c.b);

    return result;
}

const struct file_operations ext2_dir_fops = {
    .iterate = ext2_iterate,
    .ioctl = ext2_ioctl,
    .fsync = generic_file_fsync,
};

#include "ext4.h"

static u8 file_type(struct super_block* sb, mode_t mode) {
    if (!ext4_has(sb, INCOMPAT_FILETYPE)) return 0;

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

static struct ext4_cursor start_at(struct inode* dir, u64 block) {
    return (struct ext4_cursor) { .dir = dir, .block = block };
}

// The entry at the cursor: 1, 0 at the end of the directory, or an error
int ext4_current_entry(struct ext4_cursor* c, struct ext4_dirent** out) {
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

        int error = ext4_bread(c->dir, c->block, false, &c->b);
        if (error) return error;

        if (!ext4_check_dir_block(c->dir, &c->b)) {
            ext4_err(sb, "directory %llu has a wrong checksum in block %llu", c->dir->ino, c->block);
            brelse(&c->b);
            return -EIO;
        }
    }

    struct ext4_dirent* entry = (struct ext4_dirent*)(c->b.data + c->offset);

    // A damaged entry must not lead anywhere else
    if (c->offset > size - EXT4_DIR_REC_LEN(1) || entry->rec_len < EXT4_DIR_REC_LEN(1) || entry->rec_len % 4 ||
        entry->rec_len > size - c->offset || (entry->inode && entry->rec_len < EXT4_DIR_REC_LEN(entry->name_len)) ||
        entry->inode > EXT4_SB(sb)->es->inodes_count) {
        ext4_err(sb, "directory %llu has a bad entry at %llu", c->dir->ino,
                 (c->block << sb->blkbits) + c->offset);
        brelse(&c->b);
        return -EIO;
    }

    *out = entry;
    return 1;
}

void ext4_advance(struct ext4_cursor* c, struct ext4_dirent* entry) {
    c->previous = entry;
    c->offset += entry->rec_len;
}

// Leaves the cursor at the entry, if the result is 1
static int find(struct ext4_cursor* c, cstr name, struct ext4_dirent** out) {
    usize length = strlen(name);
    int result;

    while ((result = ext4_current_entry(c, out)) == 1) {
        if ((*out)->inode && (*out)->name_len == length && !memcmp((*out)->name, name, length)) return 1;

        ext4_advance(c, *out);
    }

    return result;
}

// Uses the index, if there is one
static int find_name(struct ext4_cursor* c, struct inode* dir, cstr name, struct ext4_dirent** out) {
    *c = start_at(dir, 0);

    // "." and ".." are only at the start
    if ((EXT4_I(dir)->flags & EXT4_INDEX_FL) && strcmp(name, ".") && strcmp(name, "..")) {
        int result = ext4_htree_find(c, name, out);

        if (result != -EAGAIN) return result;

        *c = start_at(dir, 0);
    }

    return find(c, name, out);
}

int ext4_find_name(struct inode* dir, cstr name, u32* ino) {
    struct ext4_cursor c;
    struct ext4_dirent* entry;
    int result = find_name(&c, dir, name, &entry);

    if (result == 1)
        *ino = entry->inode;

    brelse(&c.b);

    return result == 1 ? 0 : result ? result : -ENOENT;
}

static void fill_entry(struct super_block* sb, struct ext4_dirent* entry, cstr name, usize length,
                       struct inode* inode) {
    entry->inode = inode->ino;
    entry->name_len = length;
    entry->file_type = file_type(sb, inode->mode);
    memcpy(entry->name, name, length);
}

u32 ext4_dir_room(struct super_block* sb) {
    return sb->blocksize - (ext4_has_csum(sb) ? sizeof(struct ext4_dir_tail) : 0);
}

void ext4_init_dir_tail(struct super_block* sb, u8* block) {
    if (!ext4_has_csum(sb)) return;

    *(struct ext4_dir_tail*)(block + ext4_dir_room(sb)) =
        (struct ext4_dir_tail) { .rec_len = sizeof(struct ext4_dir_tail), .file_type = DIR_TAIL_TYPE };
}

bool ext4_insert_entry(struct inode* dir, u8* block, cstr name, struct inode* inode) {
    struct super_block* sb = dir->sb;
    usize length = strlen(name);
    u32 needed = EXT4_DIR_REC_LEN(length), room = ext4_dir_room(sb);

    for (u32 offset = 0; offset < room;) {
        struct ext4_dirent* entry = (struct ext4_dirent*)(block + offset);
        u32 used = entry->inode ? EXT4_DIR_REC_LEN(entry->name_len) : 0;

        if (entry->rec_len < EXT4_DIR_REC_LEN(1) || entry->rec_len > room - offset) return false;

        if (entry->rec_len >= used + needed) {
            // The new entry gets what the old one does not need
            if (used) {
                struct ext4_dirent* new = (struct ext4_dirent*)((u8*)entry + used);

                new->rec_len = entry->rec_len - used;
                entry->rec_len = used;
                entry = new;
            }

            fill_entry(sb, entry, name, length, inode);
            return true;
        }

        offset += entry->rec_len;
    }

    return false;
}

int ext4_append_dir_block(struct inode* dir, u64* block, struct buffer* b) {
    struct super_block* sb = dir->sb;

    if (dir->size + sb->blocksize > INT32_MAX) return -ENOSPC;

    *block = dir->size >> sb->blkbits;

    int error = ext4_bread(dir, *block, true, b);

    if (error) {
        ext4_trim(dir);
        return error;
    }

    ((struct ext4_dirent*)b->data)->rec_len = ext4_dir_room(sb);
    ext4_init_dir_tail(sb, b->data);
    dir->size += sb->blocksize;

    return 0;
}

static int add_linear(struct inode* dir, cstr name, struct inode* inode) {
    struct super_block* sb = dir->sb;
    struct ext4_inode* ei = EXT4_I(dir);
    u64 blocks = dir->size >> sb->blkbits, block = ei->room_hint;
    struct ext4_cursor c;
    struct ext4_dirent* entry;
    int result;

    for (; block < blocks; block++) {
        c = start_at(dir, block);

        // Looks at all entries, so that a damaged block is not changed
        while ((result = ext4_current_entry(&c, &entry)) == 1 && c.block == block)
            ext4_advance(&c, entry);

        brelse(&c.b);

        if (result < 0) return result;

        result = ext4_bread(dir, block, false, &c.b);

        if (result) return result;
        if (ext4_insert_entry(dir, c.b.data, name, inode)) break;

        brelse(&c.b);
    }

    if (block == blocks) {
        // It is worth having an index from now on
        if (blocks == 1 && ext4_has_compat(sb, COMPAT_DIR_INDEX) && !ext4_htree_create(dir)) {
            result = ext4_htree_add(dir, name, inode);

            if (result != -EAGAIN) return result;

            result = ext4_htree_remove(dir);

            if (result) return result;
        }

        result = ext4_append_dir_block(dir, &block, &c.b);

        if (result) return result;

        ext4_insert_entry(dir, c.b.data, name, inode);
    }

    ei->room_hint = block;
    ext4_dirty_dir_block(dir, &c.b);
    brelse(&c.b);

    return 0;
}

int ext4_add_name(struct inode* dir, cstr name, struct inode* inode) {
    if (strlen(name) > 255) return -ENAMETOOLONG;

    if (EXT4_I(dir)->flags & EXT4_INDEX_FL) {
        int result = ext4_htree_add(dir, name, inode);

        if (result != -EAGAIN) return result;

        // Nobody uses the index without its flag, and e2fsck can build a new one
        result = ext4_htree_remove(dir);

        if (result) return result;
    }

    return add_linear(dir, name, inode);
}

int ext4_delete_name(struct inode* dir, cstr name) {
    struct ext4_cursor c;
    struct ext4_dirent* entry;
    int result = find_name(&c, dir, name, &entry);

    if (result == 1) {
        if (c.previous)
            c.previous->rec_len += entry->rec_len;

        entry->inode = 0;
        ext4_dirty_dir_block(dir, &c.b);

        if (EXT4_I(dir)->room_hint > c.block)
            EXT4_I(dir)->room_hint = c.block;
    }

    brelse(&c.b);

    return result == 1 ? 0 : result ? result : -ENOENT;
}

int ext4_set_name(struct inode* dir, cstr name, struct inode* inode) {
    struct ext4_cursor c;
    struct ext4_dirent* entry;
    int result = find_name(&c, dir, name, &entry);

    if (result == 1) {
        entry->inode = inode->ino;
        entry->file_type = file_type(dir->sb, inode->mode);
        ext4_dirty_dir_block(dir, &c.b);
    }

    brelse(&c.b);

    return result == 1 ? 0 : result ? result : -ENOENT;
}

int ext4_make_empty(struct inode* inode, struct inode* parent) {
    struct super_block* sb = inode->sb;
    struct buffer b;
    int error = ext4_bread(inode, 0, true, &b);

    if (error) return error;

    struct ext4_dirent* entry = (struct ext4_dirent*)b.data;

    fill_entry(sb, entry, ".", 1, inode);
    entry->rec_len = EXT4_DIR_REC_LEN(1);
    entry = (struct ext4_dirent*)(b.data + entry->rec_len);
    fill_entry(sb, entry, "..", 2, parent);
    entry->rec_len = ext4_dir_room(sb) - EXT4_DIR_REC_LEN(1);
    ext4_init_dir_tail(sb, b.data);
    ext4_dirty_dir_block(inode, &b);
    brelse(&b);
    inode->size = sb->blocksize;

    return 0;
}

static bool is_dot(const struct ext4_dirent* entry) {
    return entry->name[0] == '.' && (entry->name_len == 1 || (entry->name_len == 2 && entry->name[1] == '.'));
}

bool ext4_is_empty(struct inode* dir) {
    struct ext4_cursor c = start_at(dir, 0);
    struct ext4_dirent* entry;
    int result;

    while ((result = ext4_current_entry(&c, &entry)) == 1) {
        if (entry->inode && !is_dot(entry)) break;

        ext4_advance(&c, entry);
    }

    brelse(&c.b);

    return !result;
}

static int ext4_iterate(struct file* file, struct dirent* out) {
    struct inode* dir = file->inode;
    u32 size = dir->sb->blocksize;
    struct ext4_cursor c = start_at(dir, file->pos / size);
    struct ext4_dirent* entry;
    u32 wanted = file->pos % size;
    int result;

    // From the start of the block, as the entry that was here may have become a
    // part of another one
    while ((result = ext4_current_entry(&c, &entry)) == 1) {
        if (entry->inode && entry->name_len && (c.offset >= wanted || c.block > (u64)file->pos / size)) break;

        ext4_advance(&c, entry);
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

const struct file_operations ext4_dir_fops = {
    .iterate = ext4_iterate,
    .ioctl = ext4_ioctl,
    .fsync = ext4_fsync,
};

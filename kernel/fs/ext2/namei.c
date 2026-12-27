#include "ext2.h"

static int ext2_lookup(struct inode* dir, cstr name, struct inode** out) {
    u32 ino;
    int error = ext2_find_name(dir, name, &ino);

    if (error) return error;

    error = ext2_iget(dir->sb, ino, out);

    if (error == -ESTALE) {
        ext2_err(dir->sb, "directory %llu points to the deleted inode %u", dir->ino, ino);
        return -EIO;
    }

    return error;
}

// Undoes ext2_new_inode() if the file cannot get its name
static int discard(struct inode* inode, int error) {
    inode->nlink = 0;
    iput(inode);

    return error;
}

static int ext2_mknod(struct inode* dir, cstr name, mode_t mode, dev_t rdev, struct inode** out) {
    struct inode* inode;
    int error = ext2_new_inode(dir, mode, &inode);

    if (error) return error;

    inode->rdev = rdev;
    error = ext2_add_name(dir, name, inode);

    if (error) return discard(inode, error);

    *out = inode;
    return 0;
}

static int ext2_create(struct inode* dir, cstr name, mode_t mode, struct inode** out) {
    return ext2_mknod(dir, name, mode, 0, out);
}

static int ext2_mkdir(struct inode* dir, cstr name, mode_t mode, struct inode** out) {
    struct inode* inode;

    if (dir->nlink >= EXT2_LINK_MAX) return -EMLINK;

    int error = ext2_new_inode(dir, mode, &inode);

    if (error) return error;

    error = ext2_make_empty(inode, dir);

    if (!error)
        error = ext2_add_name(dir, name, inode);

    if (error) return discard(inode, error);

    dir->nlink++;
    mark_inode_dirty(dir);
    *out = inode;

    return 0;
}

static int ext2_symlink(struct inode* dir, cstr name, cstr target, struct inode** out) {
    usize length = strlen(target);
    struct inode* inode;

    if (length + 1 > dir->sb->blocksize) return -ENAMETOOLONG;

    int error = ext2_new_inode(dir, S_IFLNK | 0777, &inode);

    if (error) return error;

    inode->size = length;

    if (length < EXT2_FAST_SYMLINK) {
        memcpy(EXT2_I(inode)->data, target, length);
    } else {
        struct buffer b;

        error = ext2_bread(inode, 0, true, &b);

        if (!error) {
            memcpy(b.data, target, length);
            mark_buffer_dirty(dir->sb, &b);
            brelse(&b);
        }
    }

    if (!error)
        error = ext2_add_name(dir, name, inode);

    if (error) return discard(inode, error);

    *out = inode;
    return 0;
}

static ssize_t ext2_readlink(struct inode* inode, char* buf, usize size) {
    usize length = inode->size < size ? inode->size : size;

    if (inode->size < EXT2_FAST_SYMLINK) {
        memcpy(buf, EXT2_I(inode)->data, length);
        return length;
    }

    struct buffer b;
    int error = ext2_bread(inode, 0, false, &b);

    if (error) return error;

    memcpy(buf, b.data, length);
    brelse(&b);

    return length;
}

static int ext2_link(struct inode* dir, cstr name, struct inode* target) {
    if (target->nlink >= EXT2_LINK_MAX) return -EMLINK;

    int error = ext2_add_name(dir, name, target);

    if (error) return error;

    target->nlink++;
    mark_inode_dirty(target);

    return 0;
}

static int ext2_unlink(struct inode* dir, cstr name, struct inode* inode) {
    int error = ext2_delete_name(dir, name);

    if (error) return error;

    inode->nlink--;
    mark_inode_dirty(inode);

    return 0;
}

static int ext2_rmdir(struct inode* dir, cstr name, struct inode* inode) {
    if (!ext2_is_empty(inode)) return -ENOTEMPTY;

    int error = ext2_delete_name(dir, name);

    if (error) return error;

    inode->nlink = 0;
    dir->nlink--;
    mark_inode_dirty(inode);
    mark_inode_dirty(dir);

    return 0;
}

static int ext2_rename(struct inode* old_dir, cstr old_name, struct inode* new_dir, cstr new_name,
                       struct inode* inode, struct inode* replaced) {
    bool directory = S_ISDIR(inode->mode);
    int error;

    if (replaced && S_ISDIR(replaced->mode) && !ext2_is_empty(replaced)) return -ENOTEMPTY;
    if (directory && !replaced && new_dir != old_dir && new_dir->nlink >= EXT2_LINK_MAX) return -EMLINK;

    // The new name first: with two names nothing is lost
    error = replaced ? ext2_set_name(new_dir, new_name, inode) : ext2_add_name(new_dir, new_name, inode);

    if (!error)
        error = ext2_delete_name(old_dir, old_name);

    if (error) return error;

    if (replaced) {
        replaced->nlink = S_ISDIR(replaced->mode) ? 0 : replaced->nlink - 1;
        mark_inode_dirty(replaced);

        if (directory)
            new_dir->nlink--;
    }

    if (directory) {
        old_dir->nlink--;
        new_dir->nlink++;

        if (old_dir != new_dir)
            error = ext2_set_name(inode, "..", new_dir);
    }

    mark_inode_dirty(old_dir);
    mark_inode_dirty(new_dir);

    return error;
}

const struct inode_operations ext2_dir_iops = {
    .lookup = ext2_lookup,
    .create = ext2_create,
    .mkdir = ext2_mkdir,
    .mknod = ext2_mknod,
    .symlink = ext2_symlink,
    .link = ext2_link,
    .unlink = ext2_unlink,
    .rmdir = ext2_rmdir,
    .rename = ext2_rename,
};

const struct inode_operations ext2_file_iops = { .truncate = generic_truncate };
const struct inode_operations ext2_link_iops = { .readlink = ext2_readlink };
const struct inode_operations ext2_special_iops = { 0 };

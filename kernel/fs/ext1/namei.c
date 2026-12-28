#include "ext1.h"

static int ext1_lookup(struct inode* dir, cstr name, struct inode** out) {
    u32 ino;
    int error = ext1_find_name(dir, name, &ino);

    return error ? error : ext1_iget(dir->sb, ino, out);
}

// Undoes ext1_new_inode() if the file cannot get its name
static int discard(struct inode* inode, int error) {
    inode->nlink = 0;
    iput(inode);

    return error;
}

static int ext1_mknod(struct inode* dir, cstr name, mode_t mode, dev_t rdev, struct inode** out) {
    struct inode* inode;

    // There is no room for larger numbers
    if (MAJOR(rdev) > 0xFF || MINOR(rdev) > 0xFF) return -EINVAL;

    int error = ext1_new_inode(dir, mode, &inode);

    if (error) return error;

    inode->rdev = rdev;
    error = ext1_add_name(dir, name, inode->ino);

    if (error) return discard(inode, error);

    *out = inode;

    return 0;
}

static int ext1_create(struct inode* dir, cstr name, mode_t mode, struct inode** out) {
    return ext1_mknod(dir, name, mode, 0, out);
}

static int ext1_mkdir(struct inode* dir, cstr name, mode_t mode, struct inode** out) {
    struct inode* inode;

    if (dir->nlink >= EXT1_LINK_MAX) return -EMLINK;

    int error = ext1_new_inode(dir, mode, &inode);

    if (error) return error;

    error = ext1_make_empty(inode, dir);

    if (!error)
        error = ext1_add_name(dir, name, inode->ino);

    if (error) return discard(inode, error);

    dir->nlink++;
    mark_inode_dirty(dir);
    *out = inode;

    return 0;
}

// The target is always in a block, with a zero at its end
static int ext1_symlink(struct inode* dir, cstr name, cstr target, struct inode** out) {
    usize length = strlen(target);
    struct inode* inode;
    struct buffer b;

    if (length >= EXT1_BLOCK_SIZE) return -ENAMETOOLONG;

    int error = ext1_new_inode(dir, S_IFLNK | 0777, &inode);

    if (error) return error;

    inode->size = length;
    error = ext1_bread(inode, 0, true, &b);

    if (!error) {
        memcpy(b.data, target, length);
        mark_buffer_dirty(dir->sb, &b);
        brelse(&b);
        error = ext1_add_name(dir, name, inode->ino);
    }

    if (error) return discard(inode, error);

    *out = inode;

    return 0;
}

static ssize_t ext1_readlink(struct inode* inode, char* buf, usize size) {
    usize length = inode->size < size ? inode->size : size;
    struct buffer b;

    if (length > EXT1_BLOCK_SIZE) return -EIO;

    int error = ext1_bread(inode, 0, false, &b);

    if (error) return error;

    memcpy(buf, b.data, length);
    brelse(&b);

    return length;
}

static int ext1_link(struct inode* dir, cstr name, struct inode* target) {
    if (target->nlink >= EXT1_LINK_MAX) return -EMLINK;

    int error = ext1_add_name(dir, name, target->ino);

    if (error) return error;

    target->nlink++;
    mark_inode_dirty(target);

    return 0;
}

static int ext1_unlink(struct inode* dir, cstr name, struct inode* inode) {
    int error = ext1_delete_name(dir, name);

    if (error) return error;

    inode->nlink--;
    mark_inode_dirty(inode);

    return 0;
}

static int ext1_rmdir(struct inode* dir, cstr name, struct inode* inode) {
    if (!ext1_is_empty(inode)) return -ENOTEMPTY;

    int error = ext1_delete_name(dir, name);

    if (error) return error;

    inode->nlink = 0;
    dir->nlink--;
    mark_inode_dirty(inode);
    mark_inode_dirty(dir);

    return 0;
}

static int ext1_rename(struct inode* old_dir, cstr old_name, struct inode* new_dir, cstr new_name,
                       struct inode* inode, struct inode* replaced) {
    bool directory = S_ISDIR(inode->mode);
    int error;

    if (replaced && S_ISDIR(replaced->mode) && !ext1_is_empty(replaced)) return -ENOTEMPTY;
    if (directory && !replaced && new_dir != old_dir && new_dir->nlink >= EXT1_LINK_MAX) return -EMLINK;

    // The new name first: with two names nothing is lost
    error = replaced ? ext1_set_name(new_dir, new_name, inode->ino) : ext1_add_name(new_dir, new_name, inode->ino);

    if (!error)
        error = ext1_delete_name(old_dir, old_name);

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
            error = ext1_set_name(inode, "..", new_dir->ino);
    }

    mark_inode_dirty(old_dir);
    mark_inode_dirty(new_dir);

    return error;
}

// Owners have 16 bits
static int ext1_setattr(struct inode* inode, mode_t mode, uid_t uid, gid_t gid) {
    (void)mode;

    return (uid > 0xFFFF && uid != inode->uid) || (gid > 0xFFFF && gid != inode->gid) ? -EOVERFLOW : 0;
}

const struct inode_operations ext1_dir_iops = {
    .lookup = ext1_lookup,
    .create = ext1_create,
    .mkdir = ext1_mkdir,
    .mknod = ext1_mknod,
    .symlink = ext1_symlink,
    .link = ext1_link,
    .unlink = ext1_unlink,
    .rmdir = ext1_rmdir,
    .rename = ext1_rename,
    .setattr = ext1_setattr,
};

const struct inode_operations ext1_file_iops = { .truncate = generic_truncate, .setattr = ext1_setattr };
const struct inode_operations ext1_link_iops = { .readlink = ext1_readlink, .setattr = ext1_setattr };
const struct inode_operations ext1_special_iops = { .setattr = ext1_setattr };

#include "ext4.h"

static int ext4_lookup(struct inode* dir, cstr name, struct inode** out) {
    u32 ino;
    int error = ext4_find_name(dir, name, &ino);

    if (error) return error;

    error = ext4_iget(dir->sb, ino, false, false, out);

    if (error == -ESTALE) {
        ext4_err(dir->sb, "directory %llu points to the deleted inode %u", dir->ino, ino);
        return -EIO;
    }

    return error;
}

// Changes that belong together are made by functions that run inside of a handle, and say
// which inodes have changed. If there is no room, some may come back with a commit.
#define IN_TRANSACTION(sb, call) ({             \
    int error_;                                 \
                                                \
    do {                                        \
        ext4_start(sb, true);                   \
        error_ = (call);                        \
        ext4_stop(sb);                          \
    } while (error_ == -ENOSPC && (sb)->s_op->reclaim_space(sb)); \
                                                \
    error_;                                     \
})

// Undoes ext4_new_inode() if the file cannot get its name
static int discard(struct inode* inode, int error) {
    inode->nlink = 0;
    iput(inode);

    return error;
}

static bool can_link(struct inode* inode) {
    struct super_block* sb = inode->sb;

    if (S_ISDIR(inode->mode) && ext4_has_ro(sb, RO_COMPAT_DIR_NLINK)) return true;

    return inode->nlink < (ext4_has(sb, INCOMPAT_EXTENTS) ? EXT4_LINK_MAX : EXT2_LINK_MAX);
}

// A directory with too many others inside does not count them any more, and has 1
static void add_subdir(struct inode* dir) {
    if (dir->nlink == 1) return;

    dir->nlink = dir->nlink + 1 >= EXT4_LINK_MAX ? 1 : dir->nlink + 1;
}

static void remove_subdir(struct inode* dir) {
    if (dir->nlink > 2)
        dir->nlink--;
}

static void remove_link(struct inode* inode) {
    inode->nlink = S_ISDIR(inode->mode) ? 0 : inode->nlink - 1;
    ext4_store_inode(inode);

    if (!inode->nlink)
        ext4_orphan_add(inode);
}

static int make_node(struct inode* dir, cstr name, mode_t mode, dev_t rdev, struct inode** out) {
    struct inode* inode;
    int error = ext4_new_inode(dir, mode, &inode);

    if (error) return error;

    inode->rdev = rdev;
    ext4_store_inode(inode);
    error = ext4_add_name(dir, name, inode);

    if (error) return discard(inode, error);

    ext4_store_inode(dir);
    *out = inode;

    return 0;
}

static int ext4_mknod(struct inode* dir, cstr name, mode_t mode, dev_t rdev, struct inode** out) {
    return IN_TRANSACTION(dir->sb, make_node(dir, name, mode, rdev, out));
}

static int ext4_create(struct inode* dir, cstr name, mode_t mode, struct inode** out) {
    return ext4_mknod(dir, name, mode, 0, out);
}

static int make_dir(struct inode* dir, cstr name, mode_t mode, struct inode** out) {
    struct inode* inode;
    int error = ext4_new_inode(dir, mode, &inode);

    if (error) return error;

    error = ext4_make_empty(inode, dir);

    if (!error)
        error = ext4_add_name(dir, name, inode);

    if (error) return discard(inode, error);

    add_subdir(dir);
    ext4_store_inode(inode);
    ext4_store_inode(dir);
    *out = inode;

    return 0;
}

static int ext4_mkdir(struct inode* dir, cstr name, mode_t mode, struct inode** out) {
    if (!can_link(dir)) return -EMLINK;

    return IN_TRANSACTION(dir->sb, make_dir(dir, name, mode, out));
}

static int make_symlink(struct inode* dir, cstr name, cstr target, struct inode** out) {
    struct super_block* sb = dir->sb;
    usize length = strlen(target);
    struct inode* inode;
    int error = ext4_new_inode(dir, S_IFLNK | 0777, &inode);

    if (error) return error;

    inode->size = length;

    if (length < EXT4_FAST_SYMLINK) {
        memcpy(EXT4_I(inode)->data, target, length);
    } else {
        struct buffer b;

        if (ext4_has(sb, INCOMPAT_EXTENTS))
            ext4_extents_init(inode);

        error = ext4_bread(inode, 0, true, &b);

        if (!error) {
            memcpy(b.data, target, length);
            ext4_dirty(sb, &b);
            brelse(&b);
        }
    }

    if (!error)
        error = ext4_add_name(dir, name, inode);

    if (error) return discard(inode, error);

    ext4_store_inode(inode);
    ext4_store_inode(dir);
    *out = inode;

    return 0;
}

static int ext4_symlink(struct inode* dir, cstr name, cstr target, struct inode** out) {
    if (strlen(target) + 1 > dir->sb->blocksize) return -ENAMETOOLONG;

    return IN_TRANSACTION(dir->sb, make_symlink(dir, name, target, out));
}

static ssize_t ext4_readlink(struct inode* inode, char* buf, usize size) {
    usize length = inode->size < size ? inode->size : size;

    if (inode->size < EXT4_FAST_SYMLINK) {
        memcpy(buf, EXT4_I(inode)->data, length);
        return length;
    }

    struct buffer b;
    int error = ext4_bread(inode, 0, false, &b);

    if (error) return error;

    memcpy(buf, b.data, length);
    brelse(&b);

    return length;
}

static int add_link(struct inode* dir, cstr name, struct inode* target) {
    int error = ext4_add_name(dir, name, target);

    if (error) return error;

    target->nlink++;
    ext4_store_inode(target);
    ext4_store_inode(dir);

    return 0;
}

static int ext4_link(struct inode* dir, cstr name, struct inode* target) {
    if (!can_link(target)) return -EMLINK;

    return IN_TRANSACTION(dir->sb, add_link(dir, name, target));
}

static int remove_name(struct inode* dir, cstr name, struct inode* inode) {
    int error = ext4_delete_name(dir, name);

    if (error) return error;

    if (S_ISDIR(inode->mode))
        remove_subdir(dir);

    remove_link(inode);
    ext4_store_inode(dir);

    return 0;
}

static int ext4_unlink(struct inode* dir, cstr name, struct inode* inode) {
    return IN_TRANSACTION(dir->sb, remove_name(dir, name, inode));
}

static int ext4_rmdir(struct inode* dir, cstr name, struct inode* inode) {
    if (!ext4_is_empty(inode)) return -ENOTEMPTY;

    return IN_TRANSACTION(dir->sb, remove_name(dir, name, inode));
}

static int move_name(struct inode* old_dir, cstr old_name, struct inode* new_dir, cstr new_name,
                     struct inode* inode, struct inode* replaced) {
    bool directory = S_ISDIR(inode->mode);
    // The new name first: with two names nothing is lost
    int error = replaced ? ext4_set_name(new_dir, new_name, inode) : ext4_add_name(new_dir, new_name, inode);

    if (!error)
        error = ext4_delete_name(old_dir, old_name);

    if (error) return error;

    if (replaced) {
        remove_link(replaced);

        if (directory)
            remove_subdir(new_dir);
    }

    if (directory) {
        remove_subdir(old_dir);
        add_subdir(new_dir);

        if (old_dir != new_dir) {
            error = ext4_set_name(inode, "..", new_dir);
            ext4_store_inode(inode);
        }
    }

    ext4_store_inode(old_dir);
    ext4_store_inode(new_dir);

    return error;
}

static int ext4_rename(struct inode* old_dir, cstr old_name, struct inode* new_dir, cstr new_name,
                       struct inode* inode, struct inode* replaced) {
    if (replaced && S_ISDIR(replaced->mode) && !ext4_is_empty(replaced)) return -ENOTEMPTY;
    if (S_ISDIR(inode->mode) && !replaced && new_dir != old_dir && !can_link(new_dir)) return -EMLINK;

    return IN_TRANSACTION(old_dir->sb, move_name(old_dir, old_name, new_dir, new_name, inode, replaced));
}

const struct inode_operations ext4_dir_iops = {
    .lookup = ext4_lookup,
    .create = ext4_create,
    .mkdir = ext4_mkdir,
    .mknod = ext4_mknod,
    .symlink = ext4_symlink,
    .link = ext4_link,
    .unlink = ext4_unlink,
    .rmdir = ext4_rmdir,
    .rename = ext4_rename,
};

const struct inode_operations ext4_file_iops = { .truncate = generic_truncate };
const struct inode_operations ext4_link_iops = { .readlink = ext4_readlink };
const struct inode_operations ext4_special_iops = { 0 };

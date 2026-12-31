#include <nucleus/kernel.h>
#include <nucleus/string.h>
#include <nucleus/mem/slab.h>
#include <nucleus/fs/vfs.h>
#include <nucleus/proc/sched.h>
#include <nucleus/fs/fsnotify.h>
#include "internal.h"

#define MAX_LINK_DEPTH 8

bool in_group(gid_t gid) {
    const struct cred* cred = &current->cred;

    if (cred->fsgid == gid) return true;

    for (u32 i = 0; i < cred->ngroups; i++) {
        if (cred->groups[i] == gid)
            return true;
    }

    return false;
}

int inode_permission(struct inode* inode, int mask) {
    if (inode->i_op && inode->i_op->permission) return inode->i_op->permission(inode, mask);

    mode_t bits = inode->mode;

    if ((mask & MAY_WRITE) && (inode->flags & S_IMMUTABLE)) return -EPERM;

    if (current->cred.fsuid == inode->uid)
        bits >>= 6;
    else if (in_group(inode->gid))
        bits >>= 3;

    if ((bits & mask) == (mode_t)mask) return 0;

    // Some may do anything, except run a file nobody may run
    bool runnable = S_ISDIR(inode->mode) || (inode->mode & 0111);

    if ((!(mask & MAY_EXEC) || runnable) && capable_wrt_inode(inode, CAP_DAC_OVERRIDE)) return 0;

    // Or at least look at it
    if (!(mask & MAY_WRITE) && (S_ISDIR(inode->mode) || !(mask & MAY_EXEC)) &&
        capable_wrt_inode(inode, CAP_DAC_READ_SEARCH))
        return 0;

    return -EACCES;
}

// In a directory with the sticky bit, only owners may remove or rename a file
static bool is_sticky(struct inode* dir, struct inode* inode) {
    uid_t uid = current->cred.fsuid;

    return (dir->mode & S_ISVTX) && uid != inode->uid && uid != dir->uid && !capable_wrt_inode(inode, CAP_FOWNER);
}

// Whether the entry of a directory can go away or get another name
static int may_delete(struct inode* dir, struct inode* inode) {
    if (is_sticky(dir, inode)) return -EPERM;

    return (dir->flags & S_APPEND) || (inode->flags & (S_APPEND | S_IMMUTABLE)) ? -EPERM : 0;
}

static void touch_dir(struct inode* dir) {
    dir->mtime = dir->ctime = current_time();
    mark_inode_dirty(dir);
}

static void touch_inode(struct inode* inode) {
    inode->ctime = current_time();
    mark_inode_dirty(inode);
}

void inode_init_owner(struct inode* inode, struct inode* dir) {
    bool from_dir = (dir->mode & S_ISGID) || (dir->sb->flags & SB_DIR_GROUP);

    inode->uid = current->cred.fsuid;
    inode->gid = from_dir ? dir->gid : current->cred.fsgid;

    // Directories pass this rule on to those inside
    if ((dir->mode & S_ISGID) && S_ISDIR(inode->mode))
        inode->mode |= S_ISGID;
}

static void follow_dotdot(struct path* path) {
    struct fs_struct* fs = current->fs;

    for (;;) {
        if (path->dentry == fs->root.dentry && path->mnt == fs->root.mnt)
            break;

        if (path->dentry != path->mnt->root) {
            path->dentry = path->dentry->parent;
            break;
        }

        if (!path->mnt->parent)
            break;

        path->dentry = path->mnt->mountpoint;
        path->mnt = path->mnt->parent;
    }

    follow_mounts(path);
}

// On FAT, files can also be found by their short name. That must not lead to a
// second entry for the same file.
static struct dentry* find_alias(struct dentry* dir, struct inode* inode) {
    const struct super_operations* s_op = inode->sb->s_op;
    struct dentry* child;

    if (!s_op || !s_op->same_name) return NULL;

    list_for_each_entry(child, &dir->children, sibling) {
        if (child->inode == inode) return child;
    }

    return NULL;
}

static int lookup_child(struct dentry* dir, cstr name, struct dentry** out) {
    struct dentry* child = d_find(dir, name);
    const struct inode_operations* ops = dir->inode->i_op;

    if (child && ops && ops->revalidate && !child->mounts && !ops->revalidate(dir->inode, name, child->inode)) {
        d_drop_tree(child);
        child = NULL;
    }

    if (!child) {
        struct inode* inode = NULL;

        if (!dir->inode->i_op || !dir->inode->i_op->lookup) return -ENOENT;

        int result = dir->inode->i_op->lookup(dir->inode, name, &inode);
        if (result < 0) return result;
        if (!inode) return -ENOENT;

        child = find_alias(dir, inode);

        if (child)
            iput(inode);
        else
            child = d_alloc(dir, name, inode);

        if (!child) {
            iput(inode);
            return -ENOMEM;
        }
    }

    d_touch(child);
    *out = child;
    return 0;
}

static int walk(const struct path* base, cstr name, bool follow, int depth, struct path* out) {
    if (!name || !*name) return -ENOENT;
    if (depth > MAX_LINK_DEPTH) return -ELOOP;

    struct path path = *name == '/' ? current->fs->root : *base;
    char component[VFS_NAME_MAX + 1];

    follow_mounts(&path);

    while (*name) {
        while (*name == '/')
            name++;

        if (!*name) break;

        usize length = 0;

        while (name[length] && name[length] != '/')
            length++;

        if (length > VFS_NAME_MAX) return -ENAMETOOLONG;

        memcpy(component, name, length);
        component[length] = '\0';
        name += length;

        if (!S_ISDIR(path.dentry->inode->mode)) return -ENOTDIR;

        int result = inode_permission(path.dentry->inode, MAY_EXEC);
        if (result < 0) return result;

        if (!strcmp(component, "."))
            continue;

        if (!strcmp(component, "..")) {
            follow_dotdot(&path);
            continue;
        }

        struct dentry* child;
        result = lookup_child(path.dentry, component, &child);
        if (result < 0) return result;

        struct inode* inode = child->inode;

        if (S_ISLNK(inode->mode) && (*name || follow)) {
            if (inode->i_op && inode->i_op->get_link) {
                struct path next;

                result = inode->i_op->get_link(inode, &next);
                if (result < 0) return result;

                vfs_hold_path(&next);
                path = next;

                if (*name && !S_ISDIR(path.dentry->inode->mode)) return -ENOTDIR;

                continue;
            }

            if (!inode->i_op || !inode->i_op->readlink) return -EINVAL;

            char* target = kmalloc(VFS_PATH_MAX);
            if (!target) return -ENOMEM;

            ssize_t size = inode->i_op->readlink(inode, target, VFS_PATH_MAX - 1);
            struct path next;

            if (size >= 0) {
                target[size] = '\0';
                result = walk(&path, target, true, depth + 1, &next);
            } else {
                result = size;
            }

            kfree(target);

            if (result < 0) return result;

            path = next;
        } else {
            path.dentry = child;
            follow_mounts(&path);
        }

        if (*name == '/' && !S_ISDIR(path.dentry->inode->mode)) return -ENOTDIR;
    }

    *out = path;
    return 0;
}

int path_lookup(const struct path* base, cstr name, bool follow, struct path* out) {
    return walk(base, name, follow, 0, out);
}

int path_parent(const struct path* base, cstr name, struct path* parent, char* last) {
    if (!name || !*name) return -ENOENT;

    usize end = strlen(name);

    if (end >= VFS_PATH_MAX) return -ENAMETOOLONG;

    while (end && name[end - 1] == '/')
        end--;

    if (!end) return -EBUSY;

    usize start = end;

    while (start && name[start - 1] != '/')
        start--;

    if (end - start > VFS_NAME_MAX) return -ENAMETOOLONG;

    memcpy(last, name + start, end - start);
    last[end - start] = '\0';

    if (!strcmp(last, ".") || !strcmp(last, "..")) return -EINVAL;

    char* dir = kmalloc(start + 2);
    if (!dir) return -ENOMEM;

    if (start) {
        memcpy(dir, name, start);
        dir[start] = '\0';
    } else {
        strcpy(dir, ".");
    }

    int result = walk(base, dir, true, 0, parent);

    kfree(dir);

    if (!result && !S_ISDIR(parent->dentry->inode->mode))
        result = -ENOTDIR;

    return result;
}

int path_create(const struct path* base, cstr name, mode_t mode, dev_t rdev, cstr target, struct path* out) {
    struct path parent;
    char last[VFS_NAME_MAX + 1];

    int result = path_parent(base, name, &parent, last);

    // "/", "." and ".." always exist
    if (result == -EBUSY || result == -EINVAL) return -EEXIST;
    if (result < 0) return result;

    if (d_find(parent.dentry, last)) return -EEXIST;

    struct inode* dir = parent.dentry->inode;
    const struct inode_operations* ops = dir->i_op;
    struct inode* inode = NULL;

    if (ops && ops->lookup) {
        result = ops->lookup(dir, last, &inode);

        if (!result && inode) {
            iput(inode);
            return -EEXIST;
        }

        inode = NULL;
    }

    result = mnt_want_write(&parent);
    if (result < 0) return result;

    result = inode_permission(dir, MAY_WRITE | MAY_EXEC);
    if (result < 0) return result;

    // Linux has a different error for regular files
    if (!ops) return S_ISREG(mode) ? -EACCES : -EPERM;

    if (S_ISDIR(mode))
        result = ops->mkdir ? ops->mkdir(dir, last, mode, &inode) : -EPERM;
    else if (S_ISLNK(mode))
        result = ops->symlink ? ops->symlink(dir, last, target, &inode) : -EPERM;
    else if (S_ISREG(mode))
        result = ops->create ? ops->create(dir, last, mode, &inode) : -EACCES;
    else
        result = ops->mknod ? ops->mknod(dir, last, mode, rdev, &inode) : -EPERM;

    if (result < 0) return result;

    if (!(dir->sb->flags & SB_FIXED_OWNER))
        inode_init_owner(inode, dir);

    mark_inode_dirty(inode);

    struct dentry* dentry = d_alloc(parent.dentry, last, inode);

    if (!dentry) {
        iput(inode);
        return -ENOMEM;
    }

    touch_dir(dir);
    fsnotify(dir, IN_CREATE | (S_ISDIR(mode) ? IN_ISDIR : 0), dentry->name, 0);

    if (out) {
        out->mnt = parent.mnt;
        out->dentry = dentry;
    }

    return 0;
}

static int create_at(int dirfd, cstr name, mode_t mode, dev_t dev, cstr target) {
    struct file* dir;
    int result = dir_get(dirfd, name, &dir);
    if (result < 0) return result;

    vfs_lock_acquire();

    struct path base = dir_path(dir);

    result = path_create(&base, name, mode, dev, target, NULL);

    vfs_lock_release();
    fput(dir);

    return result;
}

int vfs_mkdirat(int dirfd, cstr path, mode_t mode) {
    return create_at(dirfd, path, S_IFDIR | (mode & 01777 & ~current->fs->umask), 0, NULL);
}

int vfs_mkdir(cstr path, mode_t mode) {
    return vfs_mkdirat(AT_FDCWD, path, mode);
}

int vfs_mknodat(int dirfd, cstr path, mode_t mode, dev_t dev) {
    mode_t type = mode & S_IFMT;

    if (!type)
        type = S_IFREG;

    if (type == S_IFDIR) return -EPERM;
    if (type != S_IFREG && type != S_IFCHR && type != S_IFBLK && type != S_IFIFO && type != S_IFSOCK)
        return -EINVAL;
    if ((type == S_IFCHR || type == S_IFBLK) && !capable(CAP_MKNOD)) return -EPERM;

    return create_at(dirfd, path, type | (mode & 07777 & ~current->fs->umask), dev, NULL);
}

int vfs_mknod(cstr path, mode_t mode, dev_t dev) {
    return vfs_mknodat(AT_FDCWD, path, mode, dev);
}

int vfs_symlinkat(cstr target, int dirfd, cstr path) {
    if (!target || !*target) return -ENOENT;
    if (strlen(target) >= VFS_PATH_MAX) return -ENAMETOOLONG;

    return create_at(dirfd, path, S_IFLNK | 0777, 0, target);
}

int vfs_symlink(cstr target, cstr path) {
    return vfs_symlinkat(target, AT_FDCWD, path);
}

static int remove_locked(const struct path* base, cstr name, bool directory) {
    struct path parent;
    char last[VFS_NAME_MAX + 1];

    int result = path_parent(base, name, &parent, last);

    if (!directory && (result == -EBUSY || result == -EINVAL)) return -EISDIR;
    if (result < 0) return result;

    struct inode* dir = parent.dentry->inode;
    struct dentry* child;

    result = lookup_child(parent.dentry, last, &child);
    if (result < 0) return result;

    result = mnt_want_write(&parent);
    if (result < 0) return result;

    result = inode_permission(dir, MAY_WRITE | MAY_EXEC);
    if (result < 0) return result;

    result = may_delete(dir, child->inode);
    if (result < 0) return result;

    if (child->mounts) return -EBUSY;

    if (directory) {
        if (!S_ISDIR(child->inode->mode)) return -ENOTDIR;
        if (!list_empty(&child->children)) return -ENOTEMPTY;
        if (!dir->i_op || !dir->i_op->rmdir) return -EPERM;

        result = dir->i_op->rmdir(dir, last, child->inode);
    } else {
        if (S_ISDIR(child->inode->mode)) return -EISDIR;
        if (!dir->i_op || !dir->i_op->unlink) return -EPERM;

        result = dir->i_op->unlink(dir, last, child->inode);
    }

    if (!result) {
        touch_dir(dir);
        touch_inode(child->inode);

        struct inode* inode = ihold(child->inode);

        if (!directory)
            fsnotify(inode, IN_ATTRIB, NULL, 0);

        d_drop(child);
        fsnotify_deleted(inode);
        iput(inode);
        fsnotify(dir, IN_DELETE | (directory ? IN_ISDIR : 0), last, 0);
    }

    return result;
}

int vfs_unlinkat(int dirfd, cstr path, int flags) {
    struct file* dir;
    int result = dir_get(dirfd, path, &dir);
    if (result < 0) return result;

    vfs_lock_acquire();

    struct path base = dir_path(dir);

    result = remove_locked(&base, path, flags & AT_REMOVEDIR);

    vfs_lock_release();
    fput(dir);

    return result;
}

int vfs_unlink(cstr path) {
    return vfs_unlinkat(AT_FDCWD, path, 0);
}

int vfs_rmdir(cstr path) {
    return vfs_unlinkat(AT_FDCWD, path, AT_REMOVEDIR);
}

static int link_locked(const struct path* old_base, cstr old_path, const struct path* new_base,
                       cstr new_path, int flags) {
    struct path old, parent;
    char last[VFS_NAME_MAX + 1];

    int result = 0;

    if (*old_path || !(flags & AT_EMPTY_PATH))
        result = path_lookup(old_base, old_path, flags & AT_SYMLINK_FOLLOW, &old);
    else
        old = *old_base;

    if (result < 0) return result;

    result = path_parent(new_base, new_path, &parent, last);
    if (result == -EBUSY || result == -EINVAL) return -EEXIST;
    if (result < 0) return result;

    struct inode* inode = old.dentry->inode;
    struct inode* dir = parent.dentry->inode;

    if (S_ISDIR(inode->mode)) return -EPERM;
    if (old.mnt != parent.mnt) return -EXDEV;

    struct dentry* existing;

    result = lookup_child(parent.dentry, last, &existing);
    if (!result) return -EEXIST;
    if (result != -ENOENT) return result;
    if (inode->flags & (S_APPEND | S_IMMUTABLE)) return -EPERM;

    // A file whose last name is gone cannot come back
    if (!inode->nlink) return -ENOENT;

    result = mnt_want_write(&parent);
    if (result < 0) return result;

    result = inode_permission(dir, MAY_WRITE | MAY_EXEC);
    if (result < 0) return result;

    if (!dir->i_op || !dir->i_op->link) return -EPERM;

    result = dir->i_op->link(dir, last, inode);
    if (result < 0) return result;

    fsnotify(inode, IN_ATTRIB, NULL, 0);
    ihold(inode);

    if (!d_alloc(parent.dentry, last, inode)) {
        iput(inode);
        return -ENOMEM;
    }

    touch_dir(dir);
    touch_inode(inode);
    fsnotify(dir, IN_CREATE, last, 0);

    return 0;
}

int vfs_linkat(int old_dirfd, cstr old_path, int new_dirfd, cstr new_path, int flags) {
    struct file* old_dir;
    struct file* new_dir;
    int result = dir_get(old_dirfd, old_path, &old_dir);
    if (result < 0) return result;

    result = dir_get(new_dirfd, new_path, &new_dir);

    if (result < 0) {
        fput(old_dir);
        return result;
    }

    vfs_lock_acquire();

    struct path old_base = dir_path(old_dir);
    struct path new_base = dir_path(new_dir);

    result = link_locked(&old_base, old_path, &new_base, new_path, flags);

    vfs_lock_release();
    fput(old_dir);
    fput(new_dir);

    return result;
}

int vfs_link(cstr old_path, cstr new_path) {
    return vfs_linkat(AT_FDCWD, old_path, AT_FDCWD, new_path, 0);
}

static int rename_locked(const struct path* old_base, cstr old_path, const struct path* new_base,
                         cstr new_path, u32 flags) {
    struct path old_parent, new_parent;
    char old_name[VFS_NAME_MAX + 1];
    char new_name[VFS_NAME_MAX + 1];

    int result = path_parent(old_base, old_path, &old_parent, old_name);
    if (result == -EINVAL) return -EBUSY;
    if (result < 0) return result;

    result = path_parent(new_base, new_path, &new_parent, new_name);
    if (result == -EINVAL) return -EBUSY;
    if (result < 0) return result;

    if (old_parent.mnt != new_parent.mnt) return -EXDEV;

    struct inode* old_dir = old_parent.dentry->inode;
    struct inode* new_dir = new_parent.dentry->inode;
    struct dentry* source;
    struct dentry* target = NULL;

    result = lookup_child(old_parent.dentry, old_name, &source);
    if (result < 0) return result;

    result = lookup_child(new_parent.dentry, new_name, &target);
    if (result < 0 && result != -ENOENT) return result;

    result = mnt_want_write(&old_parent);
    if (result < 0) return result;

    result = inode_permission(old_dir, MAY_WRITE | MAY_EXEC);
    if (result < 0) return result;

    result = inode_permission(new_dir, MAY_WRITE | MAY_EXEC);
    if (result < 0) return result;

    if (target && (flags & RENAME_NOREPLACE)) return -EEXIST;

    // The same file in another spelling, where that makes no difference
    if (target == source) {
        if (!strcmp(source->name, new_name)) return 0;

        target = NULL;
    }

    result = may_delete(old_dir, source->inode);
    if (result < 0) return result;

    result = target ? may_delete(new_dir, target->inode) : 0;
    if (result < 0) return result;

    if (source->mounts || (target && target->mounts)) return -EBUSY;

    for (struct dentry* d = new_parent.dentry; d; d = d->parent) {
        if (d == source) return -EINVAL;
    }

    if (target) {
        if (target->inode == source->inode) return 0;

        bool source_dir = S_ISDIR(source->inode->mode);
        bool target_dir = S_ISDIR(target->inode->mode);

        if (source_dir && !target_dir) return -ENOTDIR;
        if (!source_dir && target_dir) return -EISDIR;
        if (target_dir && !list_empty(&target->children)) return -ENOTEMPTY;
    }

    if (!old_dir->i_op || !old_dir->i_op->rename) return -EPERM;

    char* name = kstrdup(new_name);
    if (!name) return -ENOMEM;

    result = old_dir->i_op->rename(old_dir, old_name, new_dir, new_name,
                                   source->inode, target ? target->inode : NULL);

    if (result < 0) {
        kfree(name);
        return result;
    }

    struct inode* replaced = target ? ihold(target->inode) : NULL;

    if (target) {
        touch_inode(target->inode);
        d_drop(target);
    }

    list_del(&source->sibling);
    dget(new_parent.dentry);

    struct dentry* old_dentry = source->parent;
    char* old = source->name;
    u64 irq = fsnotify_rename_begin();

    source->parent = new_parent.dentry;
    source->name = name;
    fsnotify_rename_end(irq);
    dput(old_dentry);
    kfree(old);
    source->cookie = new_parent.dentry->next_cookie++;
    list_add_tail(&source->sibling, &new_parent.dentry->children);

    touch_dir(old_dir);
    touch_dir(new_dir);
    touch_inode(source->inode);

    u32 cookie = fsnotify_cookie();
    u32 kind = S_ISDIR(source->inode->mode) ? IN_ISDIR : 0;

    fsnotify(old_dir, IN_MOVED_FROM | kind, old_name, cookie);
    fsnotify(new_dir, IN_MOVED_TO | kind, source->name, cookie);
    fsnotify(source->inode, IN_MOVE_SELF, NULL, 0);

    if (replaced) {
        fsnotify(replaced, IN_ATTRIB, NULL, 0);
        fsnotify_deleted(replaced);
        iput(replaced);
    }

    return 0;
}

int vfs_renameat(int old_dirfd, cstr old_path, int new_dirfd, cstr new_path, u32 flags) {
    struct file* old_dir;
    struct file* new_dir;
    int result = dir_get(old_dirfd, old_path, &old_dir);
    if (result < 0) return result;

    result = dir_get(new_dirfd, new_path, &new_dir);

    if (result < 0) {
        fput(old_dir);
        return result;
    }

    vfs_lock_acquire();

    struct path old_base = dir_path(old_dir);
    struct path new_base = dir_path(new_dir);

    result = rename_locked(&old_base, old_path, &new_base, new_path, flags);

    vfs_lock_release();
    fput(old_dir);
    fput(new_dir);

    return result;
}

int vfs_rename(cstr old_path, cstr new_path) {
    return vfs_renameat(AT_FDCWD, old_path, AT_FDCWD, new_path, 0);
}

ssize_t vfs_readlinkat(int dirfd, cstr name, char* buf, usize size) {
    if (!buf || !size) return -EINVAL;

    struct file* dir;
    int error = dir_get(dirfd, name, &dir);
    if (error < 0) return error;

    vfs_lock_acquire();

    struct path base = dir_path(dir);
    struct path path = base;
    ssize_t result = 0;

    // An empty name reads a link opened with O_PATH | O_NOFOLLOW
    if (*name || !dir)
        result = path_lookup(&base, name, false, &path);

    if (!result) {
        struct inode* inode = path.dentry->inode;

        if (S_ISLNK(inode->mode) && inode->i_op && inode->i_op->readlink)
            result = inode->i_op->readlink(inode, buf, size);
        else
            result = *name ? -EINVAL : -ENOENT;
    }

    vfs_lock_release();
    fput(dir);

    return result;
}

ssize_t vfs_readlink(cstr name, char* buf, usize size) {
    return vfs_readlinkat(AT_FDCWD, name, buf, size);
}

int vfs_create_socket(cstr name, struct path* out) {
    vfs_lock_acquire();

    int result = path_create(&current->fs->pwd, name, S_IFSOCK | (0777 & ~current->fs->umask), 0, NULL, out);

    if (!result)
        path_get(out);

    vfs_lock_release();

    return result == -EEXIST ? -EADDRINUSE : result;
}

int vfs_lookup_socket(cstr name, struct path* out) {
    vfs_lock_acquire();

    int result = path_lookup(&current->fs->pwd, name, true, out);

    if (!result)
        result = inode_permission(out->dentry->inode, MAY_WRITE);

    if (!result && !S_ISSOCK(out->dentry->inode->mode))
        result = -ECONNREFUSED;

    if (!result)
        path_get(out);

    vfs_lock_release();

    return result;
}

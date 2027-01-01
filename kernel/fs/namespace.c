#include <nucleus/kernel.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/block/blkdev.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/fs/vfs.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>
#include <nucleus/util/workqueue.h>
#include "internal.h"

// Which file systems are where. Every mount namespace has a tree of mounts of its own; a mount
// is one place where a file system, or a directory or file of it, can be seen.
//
// The tree has a reference to its mounts, and so have paths. A mount that was taken out of the
// tree goes away with its last path.

// What a namespace with fewer rights must not take off a mount
#define LOCKED_FLAGS (MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC)
#define MAX_MOUNTS   100000

static struct super_block pseudo_sb = { .count = 1, .next_ino = 1 };
struct mount pseudo_mount = { .sb = &pseudo_sb, .count = 1 };

// Of all namespaces. A mount is behind those it lies on.
static LIST_HEAD(mounts);

struct mnt_namespace init_mnt_ns = {
    .ns = { 1, CLONE_NEWNS, PROC_MNT_INIT_INO },
    .user_ns = &init_user_ns,
};

// Used by the kernel itself: the boot CPU and all kernel threads
struct files_struct init_files = { .count = 1 };
struct fs_struct init_fs = { .count = 1, .umask = 022 };

static u32 next_mount_id = 1;

// Mounting and unmounting. Taken before all other locks of file systems and
// block devices.
static mutex_t mount_mutex = MUTEX_INIT;

// What nobody uses any more. Paths can be given back with any lock held, so a thread cleans up.
static spinlock_t dead_lock = SPINLOCK_INIT;
static LIST_HEAD(dead_mounts);
static LIST_HEAD(dead_namespaces);

static struct mnt_namespace* current_ns(void) {
    return current->nsproxy->mnt_ns;
}

static bool may_mount(void) {
    return ns_capable(current_ns()->user_ns, CAP_SYS_ADMIN);
}

// The end of mounts

// With mount_mutex, but not vfs_lock
static void free_mount(struct mount* mnt) {
    dput(mnt->root);
    sb_put(mnt->sb);
    kfree(mnt->source);
    kfree(mnt);
}

static void cleanup(struct work_struct* work);
static struct work_struct cleanup_work = { .func = cleanup };

static void put_mount(struct mount* mnt) {
    if (__atomic_sub_fetch(&mnt->count, 1, __ATOMIC_ACQ_REL)) return;

    u64 flags = lock_acquire_irqsave(&dead_lock);

    list_add_tail(&mnt->node, &dead_mounts);
    lock_release_irqrestore(&dead_lock, flags);
    schedule_work(&cleanup_work);
}

// Takes a mount out of the tree. Its reference still has to be given back.
static void detach(struct mount* mnt) {
    list_del(&mnt->node);

    if (mnt->mountpoint) {
        mnt->mountpoint->mounts--;
        dput(mnt->mountpoint);
    }

    mnt->mountpoint = NULL;
    mnt->parent = NULL;
    mnt->ns->mounts--;
    mnt->ns = NULL;
}

static bool is_below(const struct mount* mnt, const struct mount* top) {
    while (mnt && mnt != top)
        mnt = mnt->parent;

    return mnt;
}

// Those further inside are behind it in the list, except after a move
static void detach_tree(struct mount* top) {
    struct mount* mnt;
    struct mount* next;

    list_for_each_entry_safe(mnt, next, &mounts, node) {
        mnt->marked = is_below(mnt, top);
    }

    list_for_each_entry_safe(mnt, next, &mounts, node) {
        if (!mnt->marked) continue;

        detach(mnt);
        put_mount(mnt);
    }
}

static struct list_head* pop(struct list_head* list) {
    u64 flags = lock_acquire_irqsave(&dead_lock);
    struct list_head* node = list_empty(list) ? NULL : list->next;

    if (node)
        list_del(node);

    lock_release_irqrestore(&dead_lock, flags);

    return node;
}

static void cleanup(struct work_struct* work) {
    struct list_head* node;

    (void)work;

    mutex_lock(&mount_mutex);

    while ((node = pop(&dead_namespaces))) {
        struct mnt_namespace* ns = list_entry(node, struct mnt_namespace, dead);

        vfs_lock_acquire();
        detach_tree(ns->root);
        vfs_lock_release();
        put_user_ns(ns->user_ns);
        kfree(ns);
    }

    while ((node = pop(&dead_mounts)))
        free_mount(list_entry(node, struct mount, node));

    mutex_unlock(&mount_mutex);
}

void path_get(struct path* path) {
    if (path->mnt)
        __atomic_add_fetch(&path->mnt->count, 1, __ATOMIC_RELAXED);

    if (path->dentry)
        dget(path->dentry);
}

void path_put(struct path* path) {
    if (path->dentry)
        dput(path->dentry);

    if (path->mnt)
        put_mount(path->mnt);
}

void follow_mounts(struct path* path) {
    while (path->dentry->mounts) {
        struct mount* found = NULL;
        struct mount* mnt;

        list_for_each_entry(mnt, &mounts, node) {
            if (mnt->parent == path->mnt && mnt->mountpoint == path->dentry)
                found = mnt;
        }

        if (!found) return;

        path->mnt = found;
        path->dentry = found->root;
    }
}

bool sb_type_mounted(struct file_system_type* type) {
    struct mount* mnt;

    list_for_each_entry(mnt, &mounts, node) {
        if (mnt->sb->type == type) return true;
    }

    return false;
}

// Mounting. All of this with mount_mutex, and what changes the tree also with vfs_lock.

static struct mount* alloc_mount(struct super_block* sb, struct dentry* root, cstr source, u32 flags) {
    struct mount* mnt = kzalloc(sizeof(*mnt));
    if (!mnt) return NULL;

    mnt->source = kstrdup(source);

    if (!mnt->source) {
        kfree(mnt);
        return NULL;
    }

    sb->count++;
    mnt->sb = sb;
    mnt->root = dget(root);
    mnt->flags = flags;
    mnt->count = 1;
    mnt->id = next_mount_id++;
    INIT_LIST_HEAD(&mnt->node);

    return mnt;
}

static struct mount* clone_mount(struct mount* old, struct dentry* root) {
    struct mount* mnt = alloc_mount(old->sb, root, old->source, old->flags);

    if (mnt)
        mnt->locked_flags = old->locked_flags;

    return mnt;
}

// Without a parent it is the root
static void attach(struct mount* mnt, struct mnt_namespace* ns, struct mount* parent, struct dentry* mountpoint) {
    mnt->ns = ns;
    mnt->parent = parent;
    ns->mounts++;

    if (parent) {
        mnt->mountpoint = dget(mountpoint);
        mountpoint->mounts++;
    } else {
        ns->root = mnt;
    }

    list_add_tail(&mnt->node, &mounts);
}

static int do_mount(cstr source, cstr target, cstr fstype, u32 flags, void* data, struct mount** out) {
    vfs_lock_acquire();
    struct file_system_type* type = find_filesystem(fstype);
    vfs_lock_release();

    if (!type) return -ENODEV;

    // Others could be tricked with a damaged disk
    if (target && current_ns()->user_ns != &init_user_ns && !type->userns_mount) return -EPERM;

    // Reading a disk can take long, and looks up the path of the device
    struct super_block* sb = NULL;
    int result = type->mount(type, flags, source, data, &sb);

    if (result < 0) return result;

    if (!sb->count)
        sb->user_ns = get_user_ns(target ? current->cred.user_ns : &init_user_ns);

    struct mount* mnt = alloc_mount(sb, sb->root, source && *source ? source : "none", flags & ~MS_SILENT);

    if (!mnt) {
        sb->count++;
        sb_put(sb);
        return -ENOMEM;
    }

    vfs_lock_acquire();

    struct path path = { 0 };

    if (target) {
        result = path_lookup(&current->fs->pwd, target, true, &path);

        if (!result && S_ISDIR(path.dentry->inode->mode) != S_ISDIR(mnt->root->inode->mode))
            result = -ENOTDIR;

        if (!result && (path.mnt->ns != current_ns() || current_ns()->mounts >= MAX_MOUNTS))
            result = path.mnt->ns != current_ns() ? -EINVAL : -ENOSPC;

        // The same file system twice at the same place
        if (!result && path.mnt->sb == sb && path.dentry == path.mnt->root && sb->bdev)
            result = -EBUSY;
    }

    if (!result)
        attach(mnt, current_ns(), path.mnt, path.dentry);

    vfs_lock_release();

    if (result)
        free_mount(mnt);
    else if (out)
        *out = mnt;

    return result;
}

int vfs_mount(cstr source, cstr target, cstr fstype, u32 flags, void* data) {
    if (!target || !fstype) return -EINVAL;
    if (!may_mount()) return -EPERM;

    mutex_lock(&mount_mutex);
    int result = do_mount(source, target, fstype, flags, data, NULL);
    mutex_unlock(&mount_mutex);

    return result;
}

// Binding and moving

static bool is_subdir(const struct dentry* dentry, const struct dentry* top) {
    while (dentry && dentry != top)
        dentry = dentry->parent;

    return dentry;
}

// Whether a mount can be seen below a directory
static bool is_inside(const struct mount* mnt, const struct path* top) {
    for (; mnt->parent; mnt = mnt->parent) {
        if (mnt->parent == top->mnt) return is_subdir(mnt->mountpoint, top->dentry);
    }

    return false;
}

static void free_clones(struct list_head* clones) {
    while (!list_empty(clones)) {
        struct mount* mnt = list_entry(clones->next, struct mount, node);

        list_del(&mnt->node);
        free_mount(mnt);
    }
}

// Copies the mounts that are marked, and tells in mnt->clone which one it became
static int clone_marked(struct list_head* clones) {
    struct mount* mnt;

    list_for_each_entry(mnt, &mounts, node) {
        if (!mnt->marked) continue;

        mnt->clone = clone_mount(mnt, mnt->root);
        if (!mnt->clone) return -ENOMEM;

        mnt->clone->origin = mnt;
        list_add_tail(&mnt->clone->node, clones);
    }

    return 0;
}

static void attach_clones(struct list_head* clones, struct mnt_namespace* ns) {
    struct mount* mnt;
    struct mount* next;

    list_for_each_entry_safe(mnt, next, clones, node) {
        struct mount* origin = mnt->origin;

        list_del(&mnt->node);
        mnt->locked = origin->locked;
        attach(mnt, ns, origin->parent ? origin->parent->clone : NULL, origin->mountpoint);
    }
}

static int do_bind(const struct path* from, const struct path* to, bool recursive, struct list_head* failed) {
    struct mnt_namespace* ns = current_ns();
    struct inode* inode = from->dentry->inode;
    bool pseudo = from->mnt == &pseudo_mount;       // from /proc/PID/ns
    struct mount* mnt;

    if (to->mnt->ns != ns || (pseudo ? !ns_can_mount(inode) : from->mnt->ns != ns)) return -EINVAL;
    if (S_ISDIR(from->dentry->inode->mode) != S_ISDIR(to->dentry->inode->mode)) return -ENOTDIR;

    u32 count = 1;

    list_for_each_entry(mnt, &mounts, node) {
        mnt->marked = is_inside(mnt, from);

        // What such a mount hides must stay hidden
        if (mnt->marked && !recursive && mnt->locked) return -EINVAL;

        mnt->marked = mnt->marked && recursive;
        count += mnt->marked;
    }

    if (ns->mounts + count > MAX_MOUNTS) return -ENOSPC;

    struct mount* top = pseudo ? alloc_mount(inode->sb, from->dentry, "nsfs", 0) : clone_mount(from->mnt, from->dentry);
    LIST_HEAD(clones);

    if (!top) return -ENOMEM;

    int result = clone_marked(&clones);

    if (result) {
        list_add_tail(&top->node, failed);

        while (!list_empty(&clones)) {
            struct list_head* node = clones.next;

            list_del(node);
            list_add_tail(node, failed);
        }

        return result;
    }

    struct mount* old = from->mnt->clone;

    from->mnt->clone = top;
    attach(top, ns, to->mnt, to->dentry);
    attach_clones(&clones, ns);
    from->mnt->clone = old;

    return 0;
}

static int do_move(const struct path* from, const struct path* to) {
    struct mount* mnt = from->mnt;

    if (from->dentry != mnt->root || !mnt->parent) return -EINVAL;
    if (mnt->ns != current_ns() || to->mnt->ns != current_ns() || mnt->locked) return -EINVAL;
    if (S_ISDIR(mnt->root->inode->mode) != S_ISDIR(to->dentry->inode->mode)) return -ENOTDIR;
    if (is_below(to->mnt, mnt)) return -ELOOP;

    struct mnt_namespace* ns = mnt->ns;

    detach(mnt);
    attach(mnt, ns, to->mnt, to->dentry);

    return 0;
}

int vfs_bind_mount(cstr source, cstr target, bool recursive, bool move) {
    struct path from, to;
    LIST_HEAD(failed);

    if (!may_mount()) return -EPERM;

    mutex_lock(&mount_mutex);
    vfs_lock_acquire();

    int result = path_lookup(&current->fs->pwd, source, true, &from);

    if (!result)
        result = path_lookup(&current->fs->pwd, target, true, &to);

    if (!result)
        result = move ? do_move(&from, &to) : do_bind(&from, &to, recursive, &failed);

    vfs_lock_release();
    free_clones(&failed);
    mutex_unlock(&mount_mutex);

    return result;
}

// Mounts never spread to other namespaces, so there is nothing to change
int vfs_change_propagation(cstr target) {
    struct path path;

    if (!may_mount()) return -EPERM;

    vfs_lock_acquire();
    int result = path_lookup(&current->fs->pwd, target, true, &path);

    if (!result && (path.dentry != path.mnt->root || path.mnt->ns != current_ns()))
        result = -EINVAL;

    vfs_lock_release();

    return result;
}

static int remount_sb(struct super_block* sb, u32 flags, void* data) {
    bool read_only = flags & MS_RDONLY;

    if (!ns_capable(sb->user_ns ? sb->user_ns : &init_user_ns, CAP_SYS_ADMIN)) return -EPERM;
    if (!sb->bdev) return 0;

    if (read_only && !(sb->flags & SB_RDONLY)) {
        if (__atomic_load_n(&sb->writers, __ATOMIC_ACQUIRE) || has_deleted_inodes(sb)) return -EBUSY;

        sync_filesystems();
    }

    if (!read_only && bdev_read_only(sb->bdev)) return -EACCES;

    int result = sb->s_op->remount ? sb->s_op->remount(sb, flags, data) : 0;

    if (result) return result;

    if (read_only) {
        sb->flags |= SB_RDONLY;
        sync_blockdev(sb->bdev);
        blkdev_issue_flush(sb->bdev);
    } else {
        sb->flags &= ~SB_RDONLY;
    }

    return 0;
}

int vfs_remount(cstr target, u32 flags, void* data) {
    if (!target) return -EINVAL;
    if (!may_mount()) return -EPERM;

    mutex_lock(&mount_mutex);
    vfs_lock_acquire();

    struct path path;
    int result = path_lookup(&current->fs->pwd, target, true, &path);

    if (!result && (path.dentry != path.mnt->root || path.mnt->ns != current_ns()))
        result = -EINVAL;

    if (!result && (path.mnt->locked_flags & ~flags))
        result = -EPERM;

    vfs_lock_release();

    // The mount stays, as only the holder of mount_mutex can take it away. With
    // MS_BIND, only the flags of this place change.
    if (!result && !(flags & MS_BIND))
        result = remount_sb(path.mnt->sb, flags, data);

    if (!result)
        path.mnt->flags = flags & ~(MS_REMOUNT | MS_BIND | MS_SILENT);

    mutex_unlock(&mount_mutex);

    return result;
}

static bool has_children(const struct mount* mnt) {
    struct mount* child;

    list_for_each_entry(child, &mounts, node) {
        if (child->parent == mnt) return true;
    }

    return false;
}

// The root cannot go away, but at shutdown it has to be closed, too. As on Linux, this
// makes it read-only.
static int umount_root(struct mount* mnt) {
    int result = remount_sb(mnt->sb, MS_RDONLY, NULL);

    if (!result)
        mnt->flags |= MS_RDONLY;

    return result;
}

int vfs_umount(cstr target, bool follow, bool lazy) {
    if (!target) return -EINVAL;
    if (!may_mount()) return -EPERM;

    mutex_lock(&mount_mutex);
    vfs_lock_acquire();

    struct path path;
    int result = path_lookup(&current->fs->pwd, target, follow, &path);
    struct mount* mnt = path.mnt;

    if (!result && (path.dentry != mnt->root || mnt->ns != current_ns() || mnt->locked))
        result = -EINVAL;

    if (!result && !lazy && mnt == current->fs->root.mnt) {
        vfs_lock_release();
        result = umount_root(mnt);
        mutex_unlock(&mount_mutex);

        return result;
    }

    if (!result && !mnt->parent)
        result = -EINVAL;

    // One reference is that of the tree
    if (!result && !lazy && (__atomic_load_n(&mnt->count, __ATOMIC_ACQUIRE) > 1 || has_children(mnt)))
        result = -EBUSY;

    if (!result && lazy)
        detach_tree(mnt);
    else if (!result)
        detach(mnt);

    vfs_lock_release();

    // So that the disk can be taken away as soon as this returns
    if (!result && !lazy)
        free_mount(mnt);

    mutex_unlock(&mount_mutex);

    return result;
}

// Changing the root

// Those who had the old root as theirs, or were in it, get the new one
static void replace_root(struct path* old, struct path* new) {
    struct task_struct* p;
    struct task_struct* t;
    u64 flags = lock_acquire_irqsave(&tasklist_lock);

    for_each_process(p) {
        for_each_thread(p, t) {
            if (!t->fs) continue;

            struct path* paths[] = { &t->fs->root, &t->fs->pwd };

            for (int i = 0; i < 2; i++) {
                if (paths[i]->mnt != old->mnt || paths[i]->dentry != old->dentry) continue;

                // The tree still has a reference to the old one, so this is never the last
                path_get(new);
                path_put(paths[i]);
                *paths[i] = *new;
            }
        }
    }

    lock_release_irqrestore(&tasklist_lock, flags);
}

static int do_pivot(struct path* new, struct path* put_old) {
    struct path root = current->fs->root;
    struct mount* old_mnt = root.mnt;
    struct mount* new_mnt = new->mnt;
    struct mnt_namespace* ns = current_ns();

    if (!S_ISDIR(new->dentry->inode->mode) || !S_ISDIR(put_old->dentry->inode->mode)) return -ENOTDIR;
    if (new_mnt->ns != ns || old_mnt->ns != ns || put_old->mnt->ns != ns || new_mnt->locked) return -EINVAL;
    if (new_mnt == old_mnt || put_old->mnt == old_mnt) return -EBUSY;
    if (root.dentry != old_mnt->root || new->dentry != new_mnt->root || !new_mnt->parent) return -EINVAL;

    // The old one has to stay reachable from the new one, which has to be reachable now
    if (!is_below(put_old->mnt, new_mnt) || !is_below(new_mnt, old_mnt)) return -EINVAL;

    struct mount* parent = old_mnt->parent;
    struct dentry* mountpoint = parent ? dget(old_mnt->mountpoint) : NULL;

    new_mnt->locked = old_mnt->locked;
    old_mnt->locked = false;
    detach(new_mnt);
    detach(old_mnt);
    attach(new_mnt, ns, parent, mountpoint);
    attach(old_mnt, ns, put_old->mnt, put_old->dentry);

    if (mountpoint)
        dput(mountpoint);

    replace_root(&root, new);

    return 0;
}

int vfs_pivot_root(cstr new_root, cstr put_old) {
    struct path new, old;

    if (!may_mount()) return -EPERM;

    mutex_lock(&mount_mutex);
    vfs_lock_acquire();

    int result = path_lookup(&current->fs->pwd, new_root, true, &new);

    if (!result)
        result = path_lookup(&current->fs->pwd, put_old, true, &old);

    if (!result)
        result = do_pivot(&new, &old);

    vfs_lock_release();
    mutex_unlock(&mount_mutex);

    return result;
}

// Namespaces

static void move_to_clone(struct path* path, struct mnt_namespace* from) {
    if (!path->mnt || path->mnt->ns != from) return;

    struct path new = { path->mnt->clone, path->dentry };

    path_get(&new);
    path_put(path);
    *path = new;
}

struct mnt_namespace* copy_mnt_ns(struct mnt_namespace* old, struct user_namespace* user_ns, struct fs_struct* fs) {
    struct mnt_namespace* ns = kzalloc(sizeof(*ns));
    struct mount* mnt;
    LIST_HEAD(clones);

    if (!ns) return NULL;

    ns->ns = (struct ns_common) { 1, CLONE_NEWNS, alloc_ns_id() };
    ns->user_ns = get_user_ns(user_ns);
    mutex_lock(&mount_mutex);
    vfs_lock_acquire();

    list_for_each_entry(mnt, &mounts, node) {
        mnt->marked = mnt->ns == old;
    }

    int result = clone_marked(&clones);

    if (!result) {
        attach_clones(&clones, ns);

        // Who has fewer rights must not see what mounts hide, or get rid of their flags
        if (user_ns != old->user_ns) {
            list_for_each_entry(mnt, &mounts, node) {
                if (mnt->ns != ns) continue;

                mnt->locked = mnt->parent;
                mnt->locked_flags |= mnt->flags & LOCKED_FLAGS;
            }
        }

        move_to_clone(&fs->root, old);
        move_to_clone(&fs->pwd, old);
    }

    vfs_lock_release();
    free_clones(&clones);
    mutex_unlock(&mount_mutex);

    if (result) {
        put_user_ns(ns->user_ns);
        kfree(ns);
        return NULL;
    }

    return ns;
}

void put_mnt_ns(struct mnt_namespace* ns) {
    if (__atomic_sub_fetch(&ns->ns.count, 1, __ATOMIC_ACQ_REL)) return;

    u64 flags = lock_acquire_irqsave(&dead_lock);

    list_add_tail(&ns->dead, &dead_namespaces);
    lock_release_irqrestore(&dead_lock, flags);
    schedule_work(&cleanup_work);
}

// The caller is the only user of its directories
void enter_mnt_ns(struct mnt_namespace* ns) {
    struct fs_struct* fs = current->fs;

    vfs_lock_acquire();

    struct path root = { ns->root, ns->root->root };
    struct path old[] = { fs->root, fs->pwd };

    follow_mounts(&root);
    path_get(&root);
    path_get(&root);
    fs->root = fs->pwd = root;
    vfs_lock_release();
    path_put(&old[0]);
    path_put(&old[1]);
}

// Starting

int vfs_init(void) {
    int result = ramfs_init();
    if (result < 0) return result;

    struct mount* root = NULL;

    result = do_mount(NULL, NULL, "ramfs", 0, NULL, &root);

    if (result < 0) {
        pr_crit("vfs: cannot mount root\n");
        return result;
    }

    struct path path = { root, root->root };

    init_fs.root = path;
    init_fs.pwd = path;
    path_get(&init_fs.root);
    path_get(&init_fs.pwd);

    result = vfs_mkdir("/dev", 0755);
    if (result < 0) return result;

    result = vfs_mount(NULL, "/dev", "devtmpfs", 0, NULL);
    if (result < 0) return result;

    pr_notice("vfs: ready\n");
    return 0;
}

static int try_types(cstr source, u32 flags, void* data, struct mount** out) {
    struct file_system_type* type;

    // Types are never removed
    list_for_each_entry(type, &filesystems, node) {
        if (type->nodev) continue;

        int result = do_mount(source, NULL, type->name, flags | MS_SILENT, data, out);

        if (result != -EINVAL) return result;
    }

    return -EINVAL;
}

int vfs_mount_root(cstr source, cstr fstype, u32 flags, void* data) {
    struct mount* old_root = init_mnt_ns.root;
    struct mount* root;
    int result = fstype ? do_mount(source, NULL, fstype, flags, data, &root) : try_types(source, flags, data, &root);

    if (result < 0) return result;

    vfs_lock_acquire();

    struct path old[] = { init_fs.root, init_fs.pwd };
    struct path path = { root, root->root };

    init_fs.root = path;
    init_fs.pwd = path;
    path_get(&init_fs.root);
    path_get(&init_fs.pwd);

    // Nobody can reach the old ones any more
    detach_tree(old_root);
    vfs_lock_release();
    path_put(&old[0]);
    path_put(&old[1]);
    pr_info("vfs: %s is mounted as %s, %s\n", source, root->sb->type->name,
            root->sb->flags & SB_RDONLY ? "read-only" : "writable");

    return vfs_mount(NULL, "/dev", "devtmpfs", 0, NULL);
}

// Showing them

// Where a mount begins in its file system
static void show_root(struct seq_file* m, struct mount* mnt, char* name) {
    struct dentry* dentry = mnt->root;

    // A namespace: programs find out here which one is mounted
    if (dentry->inode && ns_can_mount(dentry->inode)) {
        seq_printf(m, "%s:[%llu]", dentry->name, dentry->inode->ino);
        return;
    }

    usize pos = VFS_PATH_MAX - 1;

    name[pos] = '\0';

    for (; dentry->parent; dentry = dentry->parent) {
        usize length = strlen(dentry->name);

        if (length + 1 > pos) break;

        pos -= length;
        memcpy(name + pos, dentry->name, length);
        name[--pos] = '/';
    }

    seq_escape(m, name[pos] ? name + pos : "/");
}

// The mounts that a task can reach from its root directory
void mounts_show(struct seq_file* m, struct task_struct* task, bool mountinfo) {
    static const struct {
        u32 flag;
        cstr name;
    } options[] = {
        { MS_NOSUID, "nosuid" }, { MS_NODEV, "nodev" }, { MS_NOEXEC, "noexec" }, { MS_NOATIME, "noatime" },
        { MS_NODIRATIME, "nodiratime" }, { MS_RELATIME, "relatime" },
    };
    char* name = kmalloc(VFS_PATH_MAX);
    struct fs_struct* fs = get_task_fs(task);
    struct mount* mnt;

    if (!name || !fs) {
        kfree(name);
        put_fs(fs);
        return;
    }

    vfs_lock_acquire();

    list_for_each_entry(mnt, &mounts, node) {
        struct path path = { mnt, mnt->root };
        cstr type = mnt->sb->type->name;
        bool reachable;

        if (mnt->ns != fs->root.mnt->ns) continue;
        if (d_path_from(&fs->root, &path, name, VFS_PATH_MAX, &reachable) < 0 || !reachable) continue;

        char* place = kstrdup(name);

        if (!place) break;

        if (mountinfo) {
            seq_printf(m, "%u %u %u:%u ", mnt->id, mnt->parent ? mnt->parent->id : 0, MAJOR(mnt->sb->dev),
                       MINOR(mnt->sb->dev));
            show_root(m, mnt, name);
        } else {
            seq_escape(m, mnt->source);
        }

        seq_putc(m, ' ');
        seq_escape(m, place);
        kfree(place);

        if (!mountinfo)
            seq_printf(m, " %s", type);

        bool read_only = mnt->sb->flags & SB_RDONLY;
        const struct super_operations* ops = mnt->sb->s_op;

        seq_puts(m, (mnt->flags & MS_RDONLY) || (read_only && !mountinfo) ? " ro" : " rw");

        for (usize i = 0; i < sizeof(options) / sizeof(options[0]); i++) {
            if (mnt->flags & options[i].flag)
                seq_printf(m, ",%s", options[i].name);
        }

        if (mountinfo) {
            seq_printf(m, " - %s ", type);
            seq_escape(m, mnt->source);
            seq_puts(m, read_only ? " ro" : " rw");
        }

        if (ops && ops->show_options)
            ops->show_options(m, mnt->sb);

        seq_puts(m, mountinfo ? "\n" : " 0 0\n");
    }

    vfs_lock_release();
    put_fs(fs);
    kfree(name);
}

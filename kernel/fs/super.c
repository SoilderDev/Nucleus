#include <nucleus/kernel.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/mem/slab.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/block/blkdev.h>
#include <nucleus/fs/vfs.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/proc/sched.h>
#include "internal.h"

// Names on disks that stay in memory: one for this many bytes of it
#define DENTRY_SHARE (32 * 1024)
#define DENTRY_MIN   1024
#define DENTRY_BATCH 64

mutex_t vfs_lock = MUTEX_INIT;

// References from magic links that end with the current lookup
#define HELD_PATHS 32
static struct path held_paths[HELD_PATHS];
static u32 held_count = 0;

// Entries that lookups found to be out of date. The same system call may still
// look at them, so they go when the lock is released.
static LIST_HEAD(dropped);

static void put_entries(struct list_head* entries) {
    while (!list_empty(entries)) {
        struct dentry* dentry = list_entry(entries->next, struct dentry, dropped);

        list_del(&dentry->dropped);
        dput(dentry);
    }
}

void vfs_lock_acquire(void) {
    mutex_lock(&vfs_lock);
}

// Names on a disk that nobody uses. The first ones have not been looked up for
// the longest time.
static LIST_HEAD(dentry_lru);
static u64 dentry_lru_count = 0;

static void lru_remove(struct dentry* dentry) {
    if (list_empty(&dentry->lru)) return;

    list_del(&dentry->lru);
    dentry_lru_count--;
}

void d_touch(struct dentry* dentry) {
    if (list_empty(&dentry->lru)) return;

    list_del(&dentry->lru);
    list_add_tail(&dentry->lru, &dentry_lru);
}

// Moves some of the oldest entries to `dropped` if there are too many
static void prune_dentries(void) {
    u64 limit = pmm_get_total_memory() / DENTRY_SHARE;

    if (limit < DENTRY_MIN)
        limit = DENTRY_MIN;

    for (u32 left = DENTRY_BATCH; left && dentry_lru_count > limit; left--) {
        struct dentry* dentry = list_entry(dentry_lru.next, struct dentry, lru);

        // Only the tree has a reference to it, and only with vfs_lock can others
        // get one
        if (__atomic_load_n(&dentry->count, __ATOMIC_ACQUIRE) == 1 && list_empty(&dentry->children) &&
            !dentry->mounts)
            d_drop_tree(dentry);
        else
            d_touch(dentry);
    }
}

void vfs_lock_release(void) {
    struct path held[HELD_PATHS];
    u32 count = held_count;

    prune_dentries();

    for (u32 i = 0; i < count; i++)
        held[i] = held_paths[i];

    held_count = 0;

    struct list_head entries;

    INIT_LIST_HEAD(&entries);

    while (!list_empty(&dropped)) {
        struct list_head* node = dropped.next;

        list_del(node);
        list_add_tail(node, &entries);
    }

    mutex_unlock(&vfs_lock);

    for (u32 i = 0; i < count; i++)
        path_put(&held[i]);

    put_entries(&entries);
}

// Takes over a reference until the lock is released
void vfs_hold_path(const struct path* path) {
    if (held_count < HELD_PATHS)
        held_paths[held_count++] = *path;
    else
        path_put((struct path*)path); // more links than any lookup may follow
}

static struct super_block pseudo_sb = { .count = 1, .next_ino = 1 };
struct mount pseudo_mount = { .sb = &pseudo_sb, .count = 1 };

static LIST_HEAD(filesystems);
static LIST_HEAD(mounts);

// Used by the kernel itself: the boot CPU and all kernel threads
struct files_struct init_files = { .count = 1 };
struct fs_struct init_fs = { .count = 1, .umask = 022 };

static u32 next_dev = 1;
static u32 next_mount_id = 1;

// Mounting and unmounting. Taken before all other locks of file systems and
// block devices.
static mutex_t mount_mutex = MUTEX_INIT;

static struct file_system_type* find_filesystem(cstr name) {
    struct file_system_type* type;

    list_for_each_entry(type, &filesystems, node) {
        if (!strcmp(type->name, name))
            return type;
    }

    return NULL;
}

int register_filesystem(struct file_system_type* type) {
    if (!type || !type->name || !type->mount) return -EINVAL;

    int result = 0;
    vfs_lock_acquire();

    if (find_filesystem(type->name))
        result = -EEXIST;
    else
        list_add_tail(&type->node, &filesystems);

    vfs_lock_release();

    return result;
}

int unregister_filesystem(struct file_system_type* type) {
    if (!type) return -EINVAL;

    int result = 0;
    vfs_lock_acquire();

    struct mount* mnt;

    list_for_each_entry(mnt, &mounts, node) {
        if (mnt->sb->type == type)
            result = -EBUSY;
    }

    if (!result)
        list_del(&type->node);

    vfs_lock_release();

    return result;
}

bool same_name(struct super_block* sb, cstr a, cstr b) {
    return sb->s_op && sb->s_op->same_name ? sb->s_op->same_name(sb, a, b) : !strcmp(a, b);
}

struct super_block* sb_alloc(struct file_system_type* type, const struct super_operations* ops) {
    struct super_block* sb = kzalloc(sizeof(*sb));
    if (!sb) return NULL;

    sb->type = type;
    sb->s_op = ops;
    sb->next_ino = 1;
    sb->dev = MKDEV(0, __atomic_fetch_add(&next_dev, 1, __ATOMIC_RELAXED));

    return sb;
}

struct inode* new_inode(struct super_block* sb, mode_t mode) {
    struct inode* inode = kzalloc(sizeof(*inode));
    if (!inode) return NULL;

    inode->sb = sb;
    inode->mode = mode;
    inode->nlink = S_ISDIR(mode) ? 2 : 1;
    inode->count = 1;
    inode->ino = __atomic_fetch_add(&sb->next_ino, 1, __ATOMIC_RELAXED);
    inode->atime = inode->mtime = inode->ctime = current_time();
    mutex_init(&inode->lock);
    INIT_LIST_HEAD(&inode->hash_node);
    INIT_LIST_HEAD(&inode->dirty_node);

    return inode;
}

struct dentry* d_alloc(struct dentry* parent, cstr name, struct inode* inode) {
    struct dentry* dentry = kzalloc(sizeof(*dentry));
    if (!dentry) return NULL;

    dentry->name = kstrdup(name);

    if (!dentry->name) {
        kfree(dentry);
        return NULL;
    }

    dentry->inode = inode;
    dentry->count = 1;
    dentry->next_cookie = 2; // after "." and ".."
    INIT_LIST_HEAD(&dentry->children);
    INIT_LIST_HEAD(&dentry->sibling);
    INIT_LIST_HEAD(&dentry->lru);

    if (parent && (inode->sb->flags & SB_PRUNE)) {
        list_add_tail(&dentry->lru, &dentry_lru);
        dentry_lru_count++;
    }

    if (parent) {
        dentry->parent = dget(parent);
        dentry->cookie = parent->next_cookie++;
        list_add_tail(&dentry->sibling, &parent->children);
    }

    return dentry;
}

struct dentry* d_make_root(struct inode* inode) {
    return d_alloc(NULL, "/", inode);
}

struct dentry* d_find(struct dentry* parent, cstr name) {
    struct dentry* child;

    list_for_each_entry(child, &parent->children, sibling) {
        if (same_name(parent->inode->sb, child->name, name))
            return child;
    }

    return NULL;
}

struct dentry* dget(struct dentry* dentry) {
    __atomic_add_fetch(&dentry->count, 1, __ATOMIC_RELAXED);
    return dentry;
}

void dput(struct dentry* dentry) {
    while (dentry && !__atomic_sub_fetch(&dentry->count, 1, __ATOMIC_ACQ_REL)) {
        struct dentry* parent = dentry->parent;

        iput(dentry->inode);
        kfree(dentry->name);
        kfree(dentry);

        dentry = parent;
    }
}

void d_drop(struct dentry* dentry) {
    lru_remove(dentry);
    list_del(&dentry->sibling);
    dput(dentry);
}

static void kill_tree(struct dentry* dentry) {
    while (!list_empty(&dentry->children)) {
        struct dentry* child = list_entry(dentry->children.next, struct dentry, sibling);

        kill_tree(child);
        d_drop(child);
    }
}

void d_drop_tree(struct dentry* dentry) {
    while (!list_empty(&dentry->children))
        d_drop_tree(list_entry(dentry->children.next, struct dentry, sibling));

    lru_remove(dentry);
    list_del(&dentry->sibling);
    list_add_tail(&dentry->dropped, &dropped);
}

void sb_put(struct super_block* sb) {
    if (--sb->count) return;

    // Most of it now, while others can still use the file system tree
    if (sb->bdev)
        sync_filesystems();

    vfs_lock_acquire();

    if (sb->root) {
        kill_tree(sb->root);
        dput(sb->root);
    }

    vfs_lock_release();
    sb_shutdown(sb);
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
        __atomic_sub_fetch(&path->mnt->count, 1, __ATOMIC_RELEASE);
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

// Reads a number like mode=755 from mount options, or leaves *value alone
bool parse_u32(cstr text, int base, u32* out) {
    u64 value = 0;

    if (!*text) return false;

    for (; *text; text++) {
        if (*text < '0' || *text >= '0' + base) return false;

        value = value * base + (*text - '0');

        if (value > UINT32_MAX) return false;
    }

    *out = value;

    return true;
}

void mount_option(cstr options, cstr name, int base, u32* value) {
    usize length = strlen(name);

    while (options && *options) {
        if (!strncmp(options, name, length) && options[length] == '=') {
            u32 number = 0;

            for (cstr c = options + length + 1; *c >= '0' && *c < '0' + base; c++)
                number = number * base + (*c - '0');

            *value = number;
        }

        options = strchr(options, ',');

        if (options)
            options++;
    }
}

static int do_mount(cstr source, cstr target, cstr fstype, u32 flags, void* data, struct mount** out) {
    vfs_lock_acquire();
    struct file_system_type* type = find_filesystem(fstype);
    vfs_lock_release();

    if (!type) return -ENODEV;

    struct mount* mnt = kzalloc(sizeof(*mnt));
    if (!mnt) return -ENOMEM;

    // Reading a disk can take long, and looks up the path of the device
    struct super_block* sb = NULL;
    int result = type->mount(type, flags, source, data, &sb);

    if (result < 0) {
        kfree(mnt);
        return result;
    }

    sb->count++;
    vfs_lock_acquire();

    struct path path = { 0 };

    if (target) {
        result = path_lookup(&current->fs->pwd, target, true, &path);

        if (!result && !S_ISDIR(path.dentry->inode->mode))
            result = -ENOTDIR;

        // The same file system twice at the same place
        if (!result && path.mnt->sb == sb && path.dentry == path.mnt->root && sb->bdev)
            result = -EBUSY;
    }

    if (result) {
        vfs_lock_release();
        sb_put(sb);
        kfree(mnt);
        return result;
    }

    mnt->sb = sb;
    mnt->id = next_mount_id++;
    mnt->source = kstrdup(source && *source ? source : "none");
    mnt->flags = flags & ~MS_SILENT;
    mnt->root = dget(sb->root);

    if (target) {
        mnt->parent = path.mnt;
        mnt->mountpoint = dget(path.dentry);
        path.dentry->mounts++;
    }

    list_add_tail(&mnt->node, &mounts);
    vfs_lock_release();

    if (out)
        *out = mnt;

    return 0;
}

int vfs_mount(cstr source, cstr target, cstr fstype, u32 flags, void* data) {
    if (!target || !fstype) return -EINVAL;
    if (!capable(CAP_SYS_ADMIN)) return -EPERM;

    mutex_lock(&mount_mutex);
    int result = do_mount(source, target, fstype, flags, data, NULL);
    mutex_unlock(&mount_mutex);

    return result;
}

static int remount_sb(struct super_block* sb, u32 flags, void* data) {
    bool read_only = flags & MS_RDONLY;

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
    if (!capable(CAP_SYS_ADMIN)) return -EPERM;

    mutex_lock(&mount_mutex);
    vfs_lock_acquire();

    struct path path;
    int result = path_lookup(&current->fs->pwd, target, true, &path);

    if (!result && path.dentry != path.mnt->root)
        result = -EINVAL;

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

int vfs_umount(cstr target) {
    if (!target) return -EINVAL;
    if (!capable(CAP_SYS_ADMIN)) return -EPERM;

    mutex_lock(&mount_mutex);
    vfs_lock_acquire();

    struct path path;
    int result = path_lookup(&current->fs->pwd, target, true, &path);

    if (!result && path.dentry != path.mnt->root)
        result = -EINVAL;

    // The root cannot go away, but at shutdown it has to be closed, too. As on Linux, this
    // makes it read-only.
    if (!result && path.mnt == current->fs->root.mnt) {
        vfs_lock_release();
        result = remount_sb(path.mnt->sb, MS_RDONLY, NULL);

        if (!result)
            path.mnt->flags |= MS_RDONLY;

        mutex_unlock(&mount_mutex);

        return result;
    }

    if (!result && !path.mnt->parent)
        result = -EINVAL;

    if (!result && __atomic_load_n(&path.mnt->count, __ATOMIC_ACQUIRE))
        result = -EBUSY;

    if (!result) {
        struct mount* child;

        list_for_each_entry(child, &mounts, node) {
            if (child->parent == path.mnt)
                result = -EBUSY;
        }
    }

    struct mount* mnt = path.mnt;

    if (!result) {
        list_del(&mnt->node);
        mnt->mountpoint->mounts--;
        dput(mnt->mountpoint);
        dput(mnt->root);
    }

    vfs_lock_release();

    if (!result) {
        sb_put(mnt->sb);
        kfree(mnt->source);
        kfree(mnt);
    }

    mutex_unlock(&mount_mutex);

    return result;
}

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
    struct mount* root;
    struct mount* mnt;
    struct mount* next;
    int result = fstype ? do_mount(source, NULL, fstype, flags, data, &root) : try_types(source, flags, data, &root);

    if (result < 0) return result;

    vfs_lock_acquire();

    // Nobody can reach the old ones any more. They stay in memory, as they are nearly empty.
    list_for_each_entry_safe(mnt, next, &mounts, node) {
        if (mnt != root)
            list_del(&mnt->node);
    }

    struct path old[] = { init_fs.root, init_fs.pwd };
    struct path path = { root, root->root };

    init_fs.root = path;
    init_fs.pwd = path;
    path_get(&init_fs.root);
    path_get(&init_fs.pwd);
    vfs_lock_release();
    path_put(&old[0]);
    path_put(&old[1]);

    return vfs_mount(NULL, "/dev", "devtmpfs", 0, NULL);
}

// The mounts that can be reached from the root directory of the caller
void mounts_show(struct seq_file* m, bool mountinfo) {
    static const struct {
        u32 flag;
        cstr name;
    } options[] = {
        { MS_NOSUID, "nosuid" }, { MS_NODEV, "nodev" }, { MS_NOEXEC, "noexec" }, { MS_NOATIME, "noatime" },
        { MS_NODIRATIME, "nodiratime" }, { MS_RELATIME, "relatime" },
    };
    char* name = kmalloc(VFS_PATH_MAX);
    struct mount* mnt;

    if (!name) return;

    vfs_lock_acquire();

    list_for_each_entry(mnt, &mounts, node) {
        struct path path = { mnt, mnt->root };
        cstr type = mnt->sb->type->name;

        if (d_path_locked(&path, name, VFS_PATH_MAX) < 0) continue;

        if (mountinfo) {
            seq_printf(m, "%u %u %u:%u / ", mnt->id, mnt->parent ? mnt->parent->id : 0, MAJOR(mnt->sb->dev),
                       MINOR(mnt->sb->dev));
        } else {
            seq_escape(m, mnt->source);
            seq_putc(m, ' ');
        }

        seq_escape(m, name);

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
    kfree(name);
}

void filesystems_show(struct seq_file* m) {
    struct file_system_type* type;

    vfs_lock_acquire();

    list_for_each_entry(type, &filesystems, node)
        seq_printf(m, "%s\t%s\n", type->nodev ? "nodev" : "", type->name);

    vfs_lock_release();
}

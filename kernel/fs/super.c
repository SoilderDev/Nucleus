#include <nucleus/kernel.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/mem/slab.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/block/blkdev.h>
#include <nucleus/fs/vfs.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/proc/sched.h>
#include <nucleus/fs/fsnotify.h>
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

LIST_HEAD(filesystems);

static u32 next_dev = 1;

struct file_system_type* find_filesystem(cstr name) {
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

    if (!result)
        pr_debug("vfs: knows the file system %s\n", type->name);

    return result;
}

int unregister_filesystem(struct file_system_type* type) {
    if (!type) return -EINVAL;

    int result = 0;
    vfs_lock_acquire();

    if (sb_type_mounted(type))
        result = -EBUSY;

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

    fsnotify_unmount(sb);
    vfs_lock_acquire();

    if (sb->root) {
        kill_tree(sb->root);
        dput(sb->root);
    }

    vfs_lock_release();
    put_user_ns(sb->user_ns);
    sb_shutdown(sb);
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

void filesystems_show(struct seq_file* m) {
    struct file_system_type* type;

    vfs_lock_acquire();

    list_for_each_entry(type, &filesystems, node)
        seq_printf(m, "%s\t%s\n", type->nodev ? "nodev" : "", type->name);

    vfs_lock_release();
}

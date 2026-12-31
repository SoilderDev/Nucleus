#include <nucleus/kernel.h>
#include <nucleus/string.h>
#include <nucleus/fs/fsnotify.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>
#include <nucleus/syscall.h>
#include <nucleus/uaccess.h>
#include "../syscall/internal.h"
#include "internal.h"

#define IN_ALL_EVENTS  0xFFF
#define IN_ONLYDIR     0x01000000
#define IN_DONT_FOLLOW 0x02000000
#define IN_EXCL_UNLINK 0x04000000
#define IN_MASK_CREATE 0x10000000
#define IN_MASK_ADD    0x20000000
#define IN_ONESHOT     0x80000000

#define NAME_STEP     16            // names are filled up to a multiple of this

#define FIONREAD 0x541B

struct inotify_event {
    int wd;
    u32 mask;
    u32 cookie;                     // connects both ends of a move
    u32 len;
};

struct queued_event {
    struct list_head node;
    struct inotify_event event;
    char name[];
};

// What inotify_init() makes
struct inotify_group {
    wait_queue_head_t wait;
    struct list_head events;
    struct list_head watches;
    u32 queued;
    u32 bytes;
    int last_wd;
};

struct inotify_watch {
    struct list_head node;          // in its group, or among those to be freed
    struct list_head all_node;
    struct inotify_watch* next;     // of the same inode
    struct inotify_group* group;
    struct inode* inode;            // with a reference
    int wd;
    u32 mask;
};

// Protects all watches and queues, and the names and parents of directory entries
static spinlock_t notify_lock = SPINLOCK_INIT;
static u32 watch_count = 0;
static LIST_HEAD(all_watches);

static bool same_event(const struct queued_event* a, int wd, u32 mask, u32 cookie, cstr name) {
    return a->event.wd == wd && a->event.mask == mask && a->event.cookie == cookie &&
           (a->event.len ? name && !strcmp(a->name, name) : !name);
}

static void queue_event(struct inotify_group* group, int wd, u32 mask, u32 cookie, cstr name) {
    if (group->queued > INOTIFY_MAX_EVENTS) return;

    if (group->queued == INOTIFY_MAX_EVENTS) {
        wd = -1;
        mask = IN_Q_OVERFLOW;
        cookie = 0;
        name = NULL;
    }

    // The same thing again says nothing new
    if (!list_empty(&group->events) &&
        same_event(list_entry(group->events.prev, struct queued_event, node), wd, mask, cookie, name)) return;

    u32 length = name ? (strlen(name) + 1 + NAME_STEP - 1) / NAME_STEP * NAME_STEP : 0;
    struct queued_event* entry = kzalloc(sizeof(*entry) + length);

    if (!entry) return;

    entry->event = (struct inotify_event) { wd, mask, cookie, length };

    if (name)
        strcpy(entry->name, name);

    list_add_tail(&entry->node, &group->events);
    group->queued++;
    group->bytes += sizeof(entry->event) + length;
    wake_up_poll(&group->wait, POLLIN | POLLRDNORM);
}

static void remove_watch(struct inotify_watch* watch, struct list_head* dead) {
    struct inotify_watch** link = &watch->inode->watches;

    while (*link != watch)
        link = &(*link)->next;

    __atomic_store_n(link, watch->next, __ATOMIC_RELEASE);
    list_del(&watch->all_node);
    list_del(&watch->node);
    list_add_tail(&watch->node, dead);
    __atomic_sub_fetch(&watch_count, 1, __ATOMIC_RELAXED);
    queue_event(watch->group, watch->wd, IN_IGNORED, 0, NULL);
}

// Without the lock, as the inode may go with its last reference
static void free_watches(struct list_head* dead) {
    while (!list_empty(dead)) {
        struct inotify_watch* watch = list_entry(dead->next, struct inotify_watch, node);

        list_del(&watch->node);
        iput(watch->inode);
        kfree(watch);
    }
}

static void notify_locked(struct inode* inode, u32 mask, cstr name, u32 cookie, struct list_head* dead) {
    struct inotify_watch* watch;
    struct inotify_watch* next;

    for (watch = inode->watches; watch; watch = next) {
        next = watch->next;

        if (!(watch->mask & mask & (IN_ALL_EVENTS | IN_UNMOUNT))) continue;

        queue_event(watch->group, watch->wd, mask, cookie, name);

        if (watch->mask & IN_ONESHOT)
            remove_watch(watch, dead);
    }
}

static bool nobody_watches(void) {
    return !__atomic_load_n(&watch_count, __ATOMIC_RELAXED);
}

void fsnotify(struct inode* inode, u32 mask, cstr name, u32 cookie) {
    LIST_HEAD(dead);

    if (!__atomic_load_n(&inode->watches, __ATOMIC_ACQUIRE)) return;

    u64 flags = lock_acquire_irqsave(&notify_lock);

    notify_locked(inode, mask, name, cookie, &dead);
    lock_release_irqrestore(&notify_lock, flags);
    free_watches(&dead);
}

void fsnotify_dentry(struct dentry* dentry, u32 mask) {
    LIST_HEAD(dead);

    if (!dentry || nobody_watches()) return;
    if (S_ISDIR(dentry->inode->mode))
        mask |= IN_ISDIR;

    u64 flags = lock_acquire_irqsave(&notify_lock);

    if (dentry->parent && dentry->parent->inode->watches)
        notify_locked(dentry->parent->inode, mask, dentry->name, 0, &dead);

    notify_locked(dentry->inode, mask, NULL, 0, &dead);
    lock_release_irqrestore(&notify_lock, flags);
    free_watches(&dead);
}

void fsnotify_file(struct file* file, u32 mask) {
    // Pipes, sockets and the like have no name
    if (nobody_watches() || !file->path.mnt || file->path.mnt == &pseudo_mount || (file->flags & O_PATH)) return;

    fsnotify_dentry(file->path.dentry, mask);
}

static void end_watches(struct inode* inode, u32 mask) {
    LIST_HEAD(dead);

    u64 flags = lock_acquire_irqsave(&notify_lock);

    while (inode->watches) {
        struct inotify_watch* watch = inode->watches;

        if ((watch->mask | IN_UNMOUNT) & mask)
            queue_event(watch->group, watch->wd, mask, 0, NULL);

        remove_watch(watch, &dead);
    }

    lock_release_irqrestore(&notify_lock, flags);
    free_watches(&dead);
}

void fsnotify_deleted(struct inode* inode) {
    if (!inode->nlink && __atomic_load_n(&inode->watches, __ATOMIC_ACQUIRE))
        end_watches(inode, IN_DELETE_SELF);
}

static struct inode* find_watched(struct super_block* sb) {
    struct inotify_watch* watch;
    struct inode* found = NULL;
    u64 flags = lock_acquire_irqsave(&notify_lock);

    list_for_each_entry(watch, &all_watches, all_node) {
        if (watch->inode->sb == sb) {
            found = ihold(watch->inode);
            break;
        }
    }

    lock_release_irqrestore(&notify_lock, flags);

    return found;
}

void fsnotify_unmount(struct super_block* sb) {
    struct inode* inode;

    while (!nobody_watches() && (inode = find_watched(sb))) {
        end_watches(inode, IN_UNMOUNT);
        iput(inode);
    }
}

u32 fsnotify_cookie(void) {
    static u32 last = 0;

    return __atomic_add_fetch(&last, 1, __ATOMIC_RELAXED);
}

u64 fsnotify_rename_begin(void) {
    return lock_acquire_irqsave(&notify_lock);
}

void fsnotify_rename_end(u64 flags) {
    lock_release_irqrestore(&notify_lock, flags);
}

// The descriptor

static bool has_events(struct inotify_group* group) {
    return __atomic_load_n(&group->queued, __ATOMIC_ACQUIRE);
}

static ssize_t inotify_read(struct file* file, void* buf, usize size, off_t* pos) {
    (void)pos;

    struct inotify_group* group = file->private_data;
    usize done = 0;

    for (;;) {
        u64 flags = lock_acquire_irqsave(&notify_lock);
        bool small = false;

        while (!list_empty(&group->events)) {
            struct queued_event* entry = list_entry(group->events.next, struct queued_event, node);
            usize needed = sizeof(entry->event) + entry->event.len;

            if (needed > size - done) {
                small = true;
                break;
            }

            memcpy((u8*)buf + done, &entry->event, sizeof(entry->event));
            memcpy((u8*)buf + done + sizeof(entry->event), entry->name, entry->event.len);
            done += needed;
            list_del(&entry->node);
            group->queued--;
            group->bytes -= needed;
            kfree(entry);
        }

        lock_release_irqrestore(&notify_lock, flags);

        if (done) return done;
        if (small) return -EINVAL;
        if (file->flags & O_NONBLOCK) return -EAGAIN;

        int error = wait_event_interruptible(group->wait, has_events(group));
        if (error) return error;
    }
}

static short inotify_poll(struct file* file, poll_table_t* table) {
    struct inotify_group* group = file->private_data;

    poll_wait(file, &group->wait, table);

    return has_events(group) ? POLLIN | POLLRDNORM : 0;
}

static int inotify_ioctl(struct file* file, u64 cmd, void* arg) {
    struct inotify_group* group = file->private_data;

    return cmd == FIONREAD ? put_user((int)group->bytes, (int*)arg) : -ENOTTY;
}

static void free_group(struct inotify_group* group) {
    LIST_HEAD(dead);

    u64 flags = lock_acquire_irqsave(&notify_lock);

    while (!list_empty(&group->watches))
        remove_watch(list_entry(group->watches.next, struct inotify_watch, node), &dead);

    lock_release_irqrestore(&notify_lock, flags);
    free_watches(&dead);

    while (!list_empty(&group->events)) {
        struct queued_event* entry = list_entry(group->events.next, struct queued_event, node);

        list_del(&entry->node);
        kfree(entry);
    }

    kfree(group);
}

static void inotify_release(struct inode* inode, struct file* file) {
    (void)inode;
    free_group(file->private_data);
}

static void inotify_show(struct seq_file* m, struct file* file) {
    struct inotify_group* group = file->private_data;
    struct inotify_watch* watch;
    u64 flags = lock_acquire_irqsave(&notify_lock);

    list_for_each_entry(watch, &group->watches, node)
        seq_printf(m, "inotify wd:%x ino:%llx sdev:%llx mask:%x ignored_mask:0\n", watch->wd, watch->inode->ino,
                   (u64)watch->inode->sb->dev, watch->mask & IN_ALL_EVENTS);

    lock_release_irqrestore(&notify_lock, flags);
}

static const struct file_operations inotify_fops = {
    .read = inotify_read,
    .poll = inotify_poll,
    .ioctl = inotify_ioctl,
    .release = inotify_release,
    .show_fdinfo = inotify_show,
};

static i64 create_group(u32 flags) {
    if (flags & ~(O_CLOEXEC | O_NONBLOCK)) return -EINVAL;

    struct inotify_group* group = kzalloc(sizeof(*group));
    if (!group) return -ENOMEM;

    init_waitqueue_head(&group->wait);
    INIT_LIST_HEAD(&group->events);
    INIT_LIST_HEAD(&group->watches);

    int fd = anon_inode_getfd("inotify", &inotify_fops, group, O_RDONLY | flags);

    if (fd < 0)
        kfree(group);

    return fd;
}

SYSCALL_DEFINE0(inotify_init) {
    return create_group(0);
}

SYSCALL_DEFINE1(inotify_init1, u32, flags) {
    return create_group(flags);
}

static struct file* get_group(int fd, struct inotify_group** group, i64* error) {
    struct file* file = fget(fd);

    *error = !file ? -EBADF : file->f_op != &inotify_fops ? -EINVAL : 0;

    if (*error) {
        fput(file);
        return NULL;
    }

    *group = file->private_data;

    return file;
}

// Takes over the reference to the inode
static i64 add_watch(struct inotify_group* group, struct inode* inode, u32 mask) {
    struct inotify_watch* fresh = kmalloc(sizeof(*fresh));
    struct inotify_watch* watch;
    i64 result;

    u64 flags = lock_acquire_irqsave(&notify_lock);

    for (watch = inode->watches; watch && watch->group != group; watch = watch->next) {}

    if (watch) {
        result = mask & IN_MASK_CREATE ? -EEXIST : watch->wd;

        if (result > 0)
            watch->mask = (mask & IN_MASK_ADD ? watch->mask : 0) | mask;
    } else if (!fresh) {
        result = -ENOMEM;
    } else if (watch_count >= INOTIFY_MAX_WATCHES) {
        result = -ENOSPC;
    } else {
        result = ++group->last_wd;
        *fresh = (struct inotify_watch) { .next = inode->watches, .group = group, .inode = inode, .wd = result, .mask = mask };
        list_add_tail(&fresh->node, &group->watches);
        list_add_tail(&fresh->all_node, &all_watches);
        __atomic_store_n(&inode->watches, fresh, __ATOMIC_RELEASE);
        __atomic_add_fetch(&watch_count, 1, __ATOMIC_RELAXED);
        fresh = NULL;
        inode = NULL;
    }

    lock_release_irqrestore(&notify_lock, flags);
    kfree(fresh);
    iput(inode);

    return result;
}

SYSCALL_DEFINE3(inotify_add_watch, int, fd, const char*, user_name, u32, mask) {
    struct inotify_group* group;
    char* name;
    i64 error;

    if (!(mask & (IN_ALL_EVENTS | IN_UNMOUNT | IN_Q_OVERFLOW | IN_IGNORED | IN_ONLYDIR | IN_DONT_FOLLOW | IN_EXCL_UNLINK |
                  IN_MASK_CREATE | IN_MASK_ADD | IN_ISDIR | IN_ONESHOT))) return -EINVAL;

    struct file* file = get_group(fd, &group, &error);
    if (!file) return error;

    if ((mask & IN_MASK_ADD) && (mask & IN_MASK_CREATE))
        error = -EINVAL;
    else
        error = getname(user_name, &name);

    if (error) {
        fput(file);
        return error;
    }

    struct inode* inode = NULL;
    struct path path;

    vfs_lock_acquire();
    error = path_lookup(&current->fs->pwd, name, !(mask & IN_DONT_FOLLOW), &path);

    if (!error && (mask & IN_ONLYDIR) && !S_ISDIR(path.dentry->inode->mode))
        error = -ENOTDIR;
    if (!error)
        error = inode_permission(path.dentry->inode, MAY_READ);
    if (!error)
        inode = ihold(path.dentry->inode);

    vfs_lock_release();
    kfree(name);

    if (inode)
        error = add_watch(group, inode, mask);

    fput(file);

    return error;
}

SYSCALL_DEFINE2(inotify_rm_watch, int, fd, int, wd) {
    struct inotify_group* group;
    struct inotify_watch* watch;
    LIST_HEAD(dead);
    i64 error;
    struct file* file = get_group(fd, &group, &error);

    if (!file) return error;

    u64 flags = lock_acquire_irqsave(&notify_lock);

    error = -EINVAL;

    list_for_each_entry(watch, &group->watches, node) {
        if (watch->wd != wd) continue;

        remove_watch(watch, &dead);
        error = 0;
        break;
    }

    lock_release_irqrestore(&notify_lock, flags);
    free_watches(&dead);
    fput(file);

    return error;
}

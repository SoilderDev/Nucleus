#include <nucleus/errno.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>
#include <nucleus/uaccess.h>

#include "internal.h"

// Locks on files. They only have an effect on others that also ask for them. There are
// two kinds, which do not see each other:
//
//  - Ranges of bytes, from fcntl(). They belong to a process, and closing any descriptor
//    of the file drops them, or to an open file ("OFD locks").
//  - Whole files, from flock(). They belong to an open file.

#define OFFSET_MAX  0x7FFFFFFFFFFFFFFFLL
#define MAX_DEPTH   64                  // of processes that wait for each other

enum lock_kind { LOCK_POSIX, LOCK_OFD, LOCK_FLOCK };

struct file_lock {
    struct file_lock* next;
    enum lock_kind kind;
    bool exclusive;
    const void* owner;                  // files_struct or file
    pid_t pid;
    i64 start, end;                     // the last byte is included
};

// Somebody waiting for a range of a process, to find circles
struct lock_waiter {
    struct list_head node;
    const void* owner;
    const void* blocker;
};

static mutex_t locks_mutex = MUTEX_INIT;    // everything here, and inode->locks
static LIST_HEAD(waiters);
static DECLARE_WAIT_QUEUE_HEAD(lock_wait);
static u32 changes = 0;                     // how often a lock has gone away

static bool same_kind(const struct file_lock* a, const struct file_lock* b) {
    return (a->kind == LOCK_FLOCK) == (b->kind == LOCK_FLOCK);
}

static bool same_owner(const struct file_lock* a, const struct file_lock* b) {
    return a->kind == b->kind && a->owner == b->owner;
}

static struct file_lock* find_conflict(struct inode* inode, const struct file_lock* wanted) {
    for (struct file_lock* lock = inode->locks; lock; lock = lock->next) {
        if (same_kind(lock, wanted) && !same_owner(lock, wanted) && (lock->exclusive || wanted->exclusive) &&
            lock->start <= wanted->end && lock->end >= wanted->start)
            return lock;
    }

    return NULL;
}

static void locks_changed(void) {
    __atomic_add_fetch(&changes, 1, __ATOMIC_RELEASE);
    wake_up_all(&lock_wait);
}

// Takes a range away from the locks of its owner. If that is in the middle of one, the
// second half goes into *spare. Returns whether anything has changed.
static bool cut_range(struct inode* inode, const struct file_lock* range, struct file_lock** spare) {
    struct file_lock** link = &inode->locks;
    bool changed = false;

    while (*link) {
        struct file_lock* lock = *link;

        if (!same_owner(lock, range) || lock->end < range->start || lock->start > range->end) {
            link = &lock->next;
            continue;
        }

        changed = true;

        if (lock->start < range->start && lock->end > range->end) {
            struct file_lock* half = *spare;

            *spare = NULL;
            *half = *lock;
            half->start = range->end + 1;
            lock->end = range->start - 1;
            lock->next = half;
            return true;
        }

        if (lock->start < range->start) {
            lock->end = range->start - 1;
            link = &lock->next;
        } else if (lock->end > range->end) {
            lock->start = range->end + 1;
            link = &lock->next;
        } else {
            *link = lock->next;
            kfree(lock);
        }
    }

    return changed;
}

// Adds a lock after cut_range(), together with its neighbours of the same type
static void add_range(struct inode* inode, struct file_lock* lock) {
    struct file_lock** link = &inode->locks;

    while (*link) {
        struct file_lock* other = *link;
        bool before = other->end != OFFSET_MAX && other->end + 1 == lock->start;
        bool behind = lock->end != OFFSET_MAX && lock->end + 1 == other->start;

        if (same_owner(other, lock) && other->exclusive == lock->exclusive && (before || behind)) {
            lock->start = before ? other->start : lock->start;
            lock->end = behind ? other->end : lock->end;
            *link = other->next;
            kfree(other);
        } else {
            link = &other->next;
        }
    }

    lock->next = NULL;
    *link = lock;
}

// Whether `owner` already waits for `self`, possibly through others
static bool would_deadlock(const void* self, const void* owner) {
    for (int depth = 0; depth < MAX_DEPTH; depth++) {
        struct lock_waiter* waiter;
        const void* next = NULL;

        if (owner == self) return true;

        list_for_each_entry(waiter, &waiters, node) {
            if (waiter->owner == owner)
                next = waiter->blocker;
        }

        if (!next) return false;

        owner = next;
    }

    return false;
}

// Takes a lock, or gives a range back
static int set_lock(struct inode* inode, const struct file_lock* wanted, bool unlock, bool wait) {
    struct file_lock* new = unlock ? NULL : kmalloc(sizeof(*new));
    struct file_lock* spare = kmalloc(sizeof(*spare));
    int result = 0;

    if ((!unlock && !new) || !spare) {
        kfree(new);
        kfree(spare);
        return -ENOMEM;
    }

    mutex_lock(&locks_mutex);

    // Changing the type of a lock on a file is not one step: it can get lost
    if (wanted->kind == LOCK_FLOCK && cut_range(inode, wanted, &spare))
        locks_changed();

    while (!unlock) {
        struct file_lock* conflict = find_conflict(inode, wanted);

        if (!conflict) break;

        if (!wait) {
            result = -EAGAIN;
            break;
        }

        struct lock_waiter waiter = { .owner = wanted->owner, .blocker = conflict->owner };
        bool tracked = wanted->kind == LOCK_POSIX && conflict->kind == LOCK_POSIX;

        if (tracked && would_deadlock(wanted->owner, conflict->owner)) {
            result = -EDEADLK;
            break;
        }

        if (tracked)
            list_add_tail(&waiter.node, &waiters);

        u32 seen = changes;

        mutex_unlock(&locks_mutex);
        result = wait_event_interruptible(lock_wait, __atomic_load_n(&changes, __ATOMIC_ACQUIRE) != seen);
        mutex_lock(&locks_mutex);

        if (tracked)
            list_del(&waiter.node);

        if (result) break;
    }

    if (!result) {
        if (cut_range(inode, wanted, &spare))
            locks_changed();

        if (new) {
            *new = *wanted;
            add_range(inode, new);
            new = NULL;
        }
    }

    mutex_unlock(&locks_mutex);
    kfree(new);
    kfree(spare);

    return result;
}

static void drop_locks(struct inode* inode, enum lock_kind kind, const void* owner) {
    struct file_lock range = { .kind = kind, .owner = owner, .end = OFFSET_MAX };

    // It covers everything, so nothing is cut in two
    if (cut_range(inode, &range, NULL))
        locks_changed();
}

void locks_remove_posix(struct file* file, struct files_struct* files) {
    if (!__atomic_load_n(&file->inode->locks, __ATOMIC_ACQUIRE)) return;

    mutex_lock(&locks_mutex);
    drop_locks(file->inode, LOCK_POSIX, files);
    mutex_unlock(&locks_mutex);
}

void locks_remove_file(struct file* file) {
    if (!file->inode || !__atomic_load_n(&file->inode->locks, __ATOMIC_ACQUIRE)) return;

    mutex_lock(&locks_mutex);
    drop_locks(file->inode, LOCK_OFD, file);
    drop_locks(file->inode, LOCK_FLOCK, file);
    mutex_unlock(&locks_mutex);
}

// fcntl() ------------------------------------------------------------------------------------

static int range_from_user(struct file* file, const struct flock* user, struct file_lock* lock) {
    i64 base = 0;

    if (user->l_whence == SEEK_CUR)
        base = file->pos;
    else if (user->l_whence == SEEK_END)
        base = file->inode->size;
    else if (user->l_whence != SEEK_SET)
        return -EINVAL;

    if (user->l_start > OFFSET_MAX - base) return -EOVERFLOW;

    lock->start = base + user->l_start;
    if (lock->start < 0) return -EINVAL;

    lock->end = OFFSET_MAX;

    if (user->l_len > 0) {
        if (user->l_len - 1 > OFFSET_MAX - lock->start) return -EOVERFLOW;

        lock->end = lock->start + user->l_len - 1;
    } else if (user->l_len < 0) {
        // The bytes in front of it
        if (lock->start + user->l_len < 0) return -EINVAL;

        lock->end = lock->start - 1;
        lock->start += user->l_len;
    }

    return 0;
}

static int get_lock(struct inode* inode, const struct file_lock* wanted, struct flock* user) {
    mutex_lock(&locks_mutex);

    struct file_lock* conflict = find_conflict(inode, wanted);

    if (conflict) {
        user->l_type = conflict->exclusive ? F_WRLCK : F_RDLCK;
        user->l_whence = SEEK_SET;
        user->l_start = conflict->start;
        user->l_len = conflict->end == OFFSET_MAX ? 0 : conflict->end - conflict->start + 1;
        user->l_pid = conflict->kind == LOCK_OFD ? -1 : pid_vnr(conflict->pid);
    } else {
        user->l_type = F_UNLCK;
    }

    mutex_unlock(&locks_mutex);

    return 0;
}

int fcntl_lock(int fd, struct file* file, int cmd, void* arg) {
    bool ofd = cmd == F_OFD_GETLK || cmd == F_OFD_SETLK || cmd == F_OFD_SETLKW;
    bool get = cmd == F_GETLK || cmd == F_OFD_GETLK;
    struct file_lock lock = {
        .kind = ofd ? LOCK_OFD : LOCK_POSIX,
        .owner = ofd ? (void*)file : (void*)current->files,
        .pid = ofd ? -1 : current->tgid,
    };
    struct flock user;

    if (copy_from_user(&user, arg, sizeof(user))) return -EFAULT;
    if (ofd && user.l_pid) return -EINVAL;
    if (get && user.l_type != F_RDLCK && user.l_type != F_WRLCK) return -EINVAL;

    int result = range_from_user(file, &user, &lock);
    if (result) return result;

    lock.exclusive = user.l_type == F_WRLCK;

    if (get) {
        get_lock(file->inode, &lock, &user);
        return copy_to_user(arg, &user, sizeof(user)) ? -EFAULT : 0;
    }

    switch (user.l_type) {
    case F_RDLCK:
        if (!(file->mode & FMODE_READ)) return -EBADF;
        break;
    case F_WRLCK:
        if (!(file->mode & FMODE_WRITE)) return -EBADF;
        break;
    case F_UNLCK:
        break;
    default:
        return -EINVAL;
    }

    result = set_lock(file->inode, &lock, user.l_type == F_UNLCK, cmd == F_SETLKW || cmd == F_OFD_SETLKW);

    // Another thread may have closed it in the meantime, and nobody would drop the lock
    if (!result && !ofd && user.l_type != F_UNLCK) {
        struct file* now = fget(fd);

        if (now != file) {
            set_lock(file->inode, &lock, true, false);
            result = -EBADF;
        }

        fput(now);
    }

    return result;
}

// flock() ------------------------------------------------------------------------------------

int vfs_flock(struct file* file, int operation) {
    struct file_lock lock = { .kind = LOCK_FLOCK, .owner = file, .pid = current->tgid, .end = OFFSET_MAX };
    bool wait = !(operation & LOCK_NB);

    switch (operation & ~LOCK_NB) {
    case LOCK_SH:
    case LOCK_EX:
        lock.exclusive = (operation & ~LOCK_NB) == LOCK_EX;
        return set_lock(file->inode, &lock, false, wait);
    case LOCK_UN:
        return set_lock(file->inode, &lock, true, false);
    default:
        return -EINVAL;
    }
}

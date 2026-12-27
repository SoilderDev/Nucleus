#include <nucleus/kernel.h>
#include <nucleus/fs/eventpoll.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>
#include <nucleus/uaccess.h>
#include "internal.h"

// Bits of an item that say how to report, not what
#define EP_PRIVATE_BITS (EPOLLWAKEUP | EPOLLONESHOT | EPOLLET | EPOLLEXCLUSIVE)
#define EXCLUSIVE_OK_BITS (POLLIN | POLLOUT | POLLERR | POLLHUP | EPOLLWAKEUP | EPOLLET | EPOLLEXCLUSIVE)

#define MAX_NESTS 4
#define MAX_ITEMS 65536

// Locks, in this order:
//  epoll_mutex  files and the instances that watch them (file->epitems)
//  ep->mutex    the items. Held while polling a file, which may be an instance
//               itself, so these nest from the watching to the watched one.
//  ep->lock     the ready list. Taken by wake-ups.
struct eventpoll {
    mutex_t mutex;
    spinlock_t lock;
    wait_queue_head_t wait;         // in epoll_wait()
    wait_queue_head_t poll_wait;    // others that poll this instance
    struct list_head items;
    struct list_head ready;
    u32 count;
    struct file* file;              // of this instance, set when it is first used
};

struct epitem {
    struct eventpoll* ep;
    struct file* file;              // not counted: the item goes away with it
    int fd;
    struct epoll_event event;
    struct list_head node;          // ep->items
    struct list_head ready;         // ep->ready
    struct list_head file_node;     // file->epitems
    struct ep_wait* waits;
};

// An entry in one of the wait queues of a file
struct ep_wait {
    wait_entry_t wait;
    wait_queue_head_t* wq;
    struct epitem* item;
    struct ep_wait* next;
};

struct ep_table {
    poll_table_t table;
    struct epitem* item;
};

static mutex_t epoll_mutex = MUTEX_INIT;
static const struct file_operations eventpoll_fops;

static void ep_wake(wait_entry_t* entry) {
    struct epitem* item = container_of(entry, struct ep_wait, wait)->item;
    struct eventpoll* ep = item->ep;
    u32 wanted = item->event.events & ~EP_PRIVATE_BITS;
    u64 flags = lock_acquire_irqsave(&ep->lock);
    bool wake = wanted && (!entry->key || (entry->key & wanted));

    if (wake && list_empty(&item->ready))
        list_add_tail(&item->ready, &ep->ready);

    lock_release_irqrestore(&ep->lock, flags);

    if (wake) {
        wake_up(&ep->wait);
        wake_up_poll(&ep->poll_wait, POLLIN | POLLRDNORM);
    }
}

static void ep_queue(struct file* file, wait_queue_head_t* wq, poll_table_t* table) {
    (void)file;

    struct epitem* item = container_of(table, struct ep_table, table)->item;
    struct ep_wait* wait = kzalloc(sizeof(*wait));

    if (!wait) {
        table->error = -ENOMEM;
        return;
    }

    init_wait_entry(&wait->wait);
    wait->wait.func = ep_wake;
    wait->wait.task = NULL;
    wait->wq = wq;
    wait->item = item;
    wait->next = item->waits;
    item->waits = wait;

    add_wait_queue(wq, &wait->wait);
}

static u32 item_poll(struct epitem* item, poll_table_t* table) {
    return (u16)item->file->f_op->poll(item->file, table) & item->event.events;
}

// The caller holds epoll_mutex and ep->mutex
static void remove_item(struct eventpoll* ep, struct epitem* item) {
    while (item->waits) {
        struct ep_wait* wait = item->waits;

        item->waits = wait->next;
        remove_wait_queue(wait->wq, &wait->wait);
        kfree(wait);
    }

    u64 flags = lock_acquire_irqsave(&ep->lock);
    list_del(&item->ready);
    lock_release_irqrestore(&ep->lock, flags);

    list_del(&item->file_node);
    list_del(&item->node);
    ep->count--;
    kfree(item);
}

// Called when the last reference to a file is gone
void eventpoll_release(struct file* file) {
    mutex_lock(&epoll_mutex);

    while (!list_empty(&file->epitems)) {
        struct epitem* item = list_entry(file->epitems.next, struct epitem, file_node);
        struct eventpoll* ep = item->ep;

        mutex_lock(&ep->mutex);
        remove_item(ep, item);
        mutex_unlock(&ep->mutex);
    }

    mutex_unlock(&epoll_mutex);
}

static void ep_release(struct inode* inode, struct file* file) {
    (void)inode;

    struct eventpoll* ep = file->private_data;

    mutex_lock(&epoll_mutex);
    mutex_lock(&ep->mutex);

    while (!list_empty(&ep->items))
        remove_item(ep, list_entry(ep->items.next, struct epitem, node));

    mutex_unlock(&ep->mutex);
    mutex_unlock(&epoll_mutex);
    kfree(ep);
}

static struct epitem* next_ready(struct eventpoll* ep, struct list_head* list) {
    u64 flags = lock_acquire_irqsave(&ep->lock);
    struct epitem* item = NULL;

    if (!list_empty(list)) {
        item = list_entry(list->next, struct epitem, ready);
        list_del(&item->ready);
    }

    lock_release_irqrestore(&ep->lock, flags);

    return item;
}

static void mark_ready(struct eventpoll* ep, struct epitem* item) {
    u64 flags = lock_acquire_irqsave(&ep->lock);

    if (list_empty(&item->ready))
        list_add_tail(&item->ready, &ep->ready);

    lock_release_irqrestore(&ep->lock, flags);
}

static void take_ready(struct eventpoll* ep, struct list_head* list) {
    INIT_LIST_HEAD(list);

    u64 flags = lock_acquire_irqsave(&ep->lock);

    if (!list_empty(&ep->ready)) {
        list->next = ep->ready.next;
        list->prev = ep->ready.prev;
        list->next->prev = list;
        list->prev->next = list;
        INIT_LIST_HEAD(&ep->ready);
    }

    lock_release_irqrestore(&ep->lock, flags);
}

// Puts back what was not looked at, in front
static void return_ready(struct eventpoll* ep, struct list_head* list) {
    u64 flags = lock_acquire_irqsave(&ep->lock);

    while (!list_empty(list)) {
        struct list_head* last = list->prev;

        list_del(last);
        list_add(last, &ep->ready);
    }

    lock_release_irqrestore(&ep->lock, flags);
}

static short ep_poll(struct file* file, poll_table_t* table) {
    struct eventpoll* ep = file->private_data;
    struct list_head list;
    struct epitem* item;
    short mask = 0;

    poll_wait(file, &ep->poll_wait, table);
    mutex_lock(&ep->mutex);
    take_ready(ep, &list);

    // An item on the list may have become unready since
    while (!mask && (item = next_ready(ep, &list))) {
        if (item_poll(item, NULL)) {
            mark_ready(ep, item);
            mask = POLLIN | POLLRDNORM;
        }
    }

    return_ready(ep, &list);
    mutex_unlock(&ep->mutex);

    return mask;
}

static void ep_show_fdinfo(struct seq_file* m, struct file* file) {
    struct eventpoll* ep = file->private_data;
    struct epitem* item;

    mutex_lock(&ep->mutex);

    list_for_each_entry(item, &ep->items, node) {
        seq_printf(m, "tfd: %8d events: %8x data: %16llx  pos:%lli ino:%llx sdev:%x\n", item->fd,
                   item->event.events, item->event.data, item->file->pos, item->file->inode->ino,
                   item->file->inode->sb->dev);
    }

    mutex_unlock(&ep->mutex);
}

static const struct file_operations eventpoll_fops = {
    .release = ep_release,
    .poll = ep_poll,
    .show_fdinfo = ep_show_fdinfo,
};

int do_epoll_create(int flags) {
    if (flags & ~EPOLL_CLOEXEC) return -EINVAL;

    struct eventpoll* ep = kzalloc(sizeof(*ep));
    if (!ep) return -ENOMEM;

    mutex_init(&ep->mutex);
    lock_init(&ep->lock);
    init_waitqueue_head(&ep->wait);
    init_waitqueue_head(&ep->poll_wait);
    INIT_LIST_HEAD(&ep->items);
    INIT_LIST_HEAD(&ep->ready);

    int fd = anon_inode_getfd("eventpoll", &eventpoll_fops, ep, O_RDWR | flags);

    if (fd < 0)
        kfree(ep);

    return fd;
}

// How deep the instances below this one are nested, or -1 if `target` is among
// them. The caller holds epoll_mutex, so no item can appear or go.
static int nesting(struct eventpoll* ep, struct eventpoll* target, int depth) {
    struct epitem* item;
    int deepest = 0;

    if (ep == target || depth > MAX_NESTS) return -1;

    list_for_each_entry(item, &ep->items, node) {
        if (item->file->f_op != &eventpoll_fops)
            continue;

        int below = nesting(item->file->private_data, target, depth + 1);

        if (below < 0) return -1;
        if (below + 1 > deepest)
            deepest = below + 1;
    }

    return deepest;
}

// How deep the instances above this one are nested
static int nesting_above(struct eventpoll* ep, int depth) {
    struct epitem* item;
    int highest = 0;

    if (!ep->file || depth > MAX_NESTS) return depth;

    list_for_each_entry(item, &ep->file->epitems, file_node) {
        int above = 1 + nesting_above(item->ep, depth + 1);

        if (above > highest)
            highest = above;
    }

    return highest;
}

static int add_item(struct eventpoll* ep, struct file* file, int fd, const struct epoll_event* event) {
    if (ep->count >= MAX_ITEMS) return -ENOSPC;

    struct epitem* item = kzalloc(sizeof(*item));
    if (!item) return -ENOMEM;

    item->ep = ep;
    item->file = file;
    item->fd = fd;
    item->event = *event;
    INIT_LIST_HEAD(&item->ready);
    list_add_tail(&item->node, &ep->items);
    list_add_tail(&item->file_node, &file->epitems);
    ep->count++;

    struct ep_table table = { .table = { .queue_proc = ep_queue }, .item = item };
    u32 events = item_poll(item, &table.table);

    if (table.table.error) {
        remove_item(ep, item);
        return table.table.error;
    }

    if (events) {
        mark_ready(ep, item);
        wake_up(&ep->wait);
        wake_up_poll(&ep->poll_wait, POLLIN | POLLRDNORM);
    }

    return 0;
}

static int modify_item(struct eventpoll* ep, struct epitem* item, const struct epoll_event* event) {
    u64 flags = lock_acquire_irqsave(&ep->lock);
    item->event = *event;
    lock_release_irqrestore(&ep->lock, flags);

    if (item_poll(item, NULL)) {
        mark_ready(ep, item);
        wake_up(&ep->wait);
        wake_up_poll(&ep->poll_wait, POLLIN | POLLRDNORM);
    }

    return 0;
}

static struct epitem* find_item(struct eventpoll* ep, struct file* file, int fd) {
    struct epitem* item;

    list_for_each_entry(item, &ep->items, node) {
        if (item->file == file && item->fd == fd)
            return item;
    }

    return NULL;
}

static int control(struct file* epfile, struct file* file, int op, int fd, struct epoll_event* event) {
    if (!file->f_op || !file->f_op->poll) return -EPERM;
    if (epfile == file || epfile->f_op != &eventpoll_fops) return -EINVAL;

    struct eventpoll* ep = epfile->private_data;
    bool nested = file->f_op == &eventpoll_fops;

    if (op != EPOLL_CTL_DEL && (event->events & EPOLLEXCLUSIVE)) {
        if (op == EPOLL_CTL_MOD || nested || (event->events & ~EXCLUSIVE_OK_BITS)) return -EINVAL;
    }

    int result;

    mutex_lock(&epoll_mutex);
    ep->file = epfile;

    if (op == EPOLL_CTL_ADD && nested) {
        int depth = nesting(file->private_data, ep, 0);

        if (depth < 0 || depth + nesting_above(ep, 0) >= MAX_NESTS) {
            mutex_unlock(&epoll_mutex);
            return -ELOOP;
        }
    }

    mutex_lock(&ep->mutex);

    struct epitem* item = find_item(ep, file, fd);

    if (event) // always reported
        event->events |= POLLERR | POLLHUP;

    switch (op) {
    case EPOLL_CTL_ADD:
        result = item ? -EEXIST : add_item(ep, file, fd, event);
        break;
    case EPOLL_CTL_DEL:
        result = item ? 0 : -ENOENT;

        if (item)
            remove_item(ep, item);
        break;
    case EPOLL_CTL_MOD:
        result = !item ? -ENOENT : item->event.events & EPOLLEXCLUSIVE ? -EINVAL : modify_item(ep, item, event);
        break;
    default:
        result = -EINVAL;
        break;
    }

    mutex_unlock(&ep->mutex);
    mutex_unlock(&epoll_mutex);

    return result;
}

int do_epoll_ctl(int epfd, int op, int fd, struct epoll_event* event) {
    struct file* epfile = fget(epfd);
    struct file* file = fget(fd);
    int result = epfile && file ? control(epfile, file, op, fd, event) : -EBADF;

    fput(file);
    fput(epfile);

    return result;
}

static int send_events(struct eventpoll* ep, struct epoll_event* user, int max) {
    struct list_head list;
    struct epitem* item;
    int count = 0;

    mutex_lock(&ep->mutex);
    take_ready(ep, &list);

    while (count < max && (item = next_ready(ep, &list))) {
        u32 events = item_poll(item, NULL);

        if (!events)
            continue;

        struct epoll_event out = { events, item->event.data };

        if (copy_to_user(&user[count], &out, sizeof(out))) {
            mark_ready(ep, item);

            if (!count)
                count = -EFAULT;
            break;
        }

        count++;

        if (item->event.events & EPOLLONESHOT) {
            u64 flags = lock_acquire_irqsave(&ep->lock);
            item->event.events &= EP_PRIVATE_BITS;
            lock_release_irqrestore(&ep->lock, flags);
        } else if (!(item->event.events & EPOLLET)) {
            // Checked again next time
            mark_ready(ep, item);
        }
    }

    return_ready(ep, &list);

    bool more = !list_empty(&ep->ready);

    mutex_unlock(&ep->mutex);

    // Another thread can take what is left
    if (more)
        wake_up(&ep->wait);

    return count;
}

static bool any_ready(struct eventpoll* ep) {
    u64 flags = lock_acquire_irqsave(&ep->lock);
    bool ready = !list_empty(&ep->ready);

    lock_release_irqrestore(&ep->lock, flags);

    return ready;
}

int do_epoll_wait(int epfd, struct epoll_event* user, int max, u64 deadline) {
    if (max <= 0 || max > (int)(0x7FFFFFFF / sizeof(struct epoll_event))) return -EINVAL;
    if (!access_ok(user, max * sizeof(*user))) return -EFAULT;

    struct file* file = fget(epfd);
    if (!file) return -EBADF;

    if (file->f_op != &eventpoll_fops) {
        fput(file);
        return -EINVAL;
    }

    struct eventpoll* ep = file->private_data;
    int result;

    for (;;) {
        result = any_ready(ep) ? send_events(ep, user, max) : 0;

        if (result || !deadline) break;

        u64 now = ktime_get_ns();

        if (now >= deadline) break;

        wait_entry_t wait;
        u64 tick = deadline == ~0ULL ? 0 : timer_ticks() + ns_to_ticks(deadline - now);

        init_wait_entry(&wait);
        add_wait_queue(&ep->wait, &wait);

        if (!any_ready(ep))
            result = wait_sleep_interruptible(&wait.woken, tick);

        remove_wait_queue(&ep->wait, &wait);

        // Never restarted, as the time that is left is not known
        if (result) {
            result = -EINTR;

            if (any_ready(ep))
                wake_up(&ep->wait);
            break;
        }
    }

    fput(file);

    return result;
}

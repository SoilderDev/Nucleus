#include "internal.h"

// /dev/snd/timer, and the clocks behind it

#define QUEUE_DEFAULT 128
#define QUEUE_MIN     32
#define QUEUE_MAX     1024
#define FILTER_ALL    ((1U << (SNDRV_TIMER_EVENT_MRESUME + 1)) - 1)

struct timer_user {                     // an open file
    mutex_t lock;                       // for its functions
    struct snd_timer* timer;            // NULL if none is selected, or it is gone
    struct list_head node;              // in timer->instances
    bool running, gone;
    bool tread;                         // reads snd_timer_tread, not snd_timer_read
    u32 flags, ticks, left, filter;
    u32 lost, overrun;
    u64 resolution, last_resolution;
    i64 time;
    struct snd_timer_tread* queue;
    u32 size, head, used;
    wait_queue_head_t wait;
};

static mutex_t timers_lock = MUTEX_INIT;    // the list, and selecting one
static LIST_HEAD(timers);                   // sorted
static spinlock_t events_lock = SPINLOCK_INIT;  // instances and queues. After the lock of a stream.

// Clocks -----------------------------------------------------------------------------------

static struct snd_timer_id timer_id(const struct snd_timer* timer) {
    return (struct snd_timer_id) { timer->tmr_class, 0, timer->card ? timer->card->number : -1, timer->tmr_device,
                                   timer->tmr_subdevice };
}

static int compare_ids(const struct snd_timer_id* a, const struct snd_timer_id* b) {
    if (a->dev_class != b->dev_class) return a->dev_class < b->dev_class ? -1 : 1;
    if (a->card != b->card) return a->card < b->card ? -1 : 1;
    if (a->device != b->device) return a->device < b->device ? -1 : 1;

    return a->subdevice == b->subdevice ? 0 : a->subdevice < b->subdevice ? -1 : 1;
}

int snd_timer_register(struct snd_timer* timer) {
    struct snd_timer_id id = timer_id(timer);
    struct snd_timer* other;
    int error = 0;

    INIT_LIST_HEAD(&timer->instances);
    mutex_lock(&timers_lock);

    struct list_head* before = &timers;

    list_for_each_entry_reverse(other, &timers, list) {
        struct snd_timer_id other_id = timer_id(other);
        int order = compare_ids(&other_id, &id);

        if (!order)
            error = -EBUSY;
        if (order <= 0) break;

        before = &other->list;
    }

    if (!error)
        list_add_tail(&timer->list, before);

    mutex_unlock(&timers_lock);

    return error;
}

void snd_timer_unregister(struct snd_timer* timer) {
    mutex_lock(&timers_lock);
    list_del(&timer->list);

    u64 flags = lock_acquire_irqsave(&events_lock);
    bool running = timer->running;

    while (!list_empty(&timer->instances)) {
        struct timer_user* user = list_entry(timer->instances.next, struct timer_user, node);

        list_del(&user->node);
        user->timer = NULL;
        user->running = false;
        user->gone = true;
        wake_up_all(&user->wait);
    }

    timer->running = 0;
    lock_release_irqrestore(&events_lock, flags);

    if (running && timer->stop)
        timer->stop(timer);

    mutex_unlock(&timers_lock);
}

static void add_event(struct timer_user* user, int event, i64 time, u32 value) {
    struct snd_timer_tread entry = { .event = event, .tstamp = snd_ns_to_timespec(time), .val = value };
    struct snd_timer_tread* last = user->used ? &user->queue[(user->head + user->used - 1) % user->size] : NULL;

    // The reader only wants to know how many
    if (last && event == SNDRV_TIMER_EVENT_TICK && last->event == event) {
        last->tstamp = entry.tstamp;
        last->val += value;
    } else if (user->used == user->size) {
        user->overrun++;
    } else {
        user->queue[(user->head + user->used++) % user->size] = entry;
    }

    wake_up_poll(&user->wait, POLLIN | POLLRDNORM);
}

// Things other than ticks are only for those who read the long form
static void tell(struct timer_user* user, int event, i64 time) {
    user->time = time;

    if (user->tread && (user->filter & 1U << event))
        add_event(user, event, time, user->resolution);
}

static void stop_user(struct timer_user* user) {
    user->running = false;
    user->timer->running--;
}

void snd_timer_interrupt(struct snd_timer* timer, u32 ticks) {
    struct timer_user* user;
    i64 now = ktime_get_ns();
    u64 flags = lock_acquire_irqsave(&events_lock);

    list_for_each_entry(user, &timer->instances, node) {
        if (!user->running) continue;

        user->time = now;
        user->resolution = timer->resolution;

        if (user->left > ticks) {
            user->left -= ticks;
            continue;
        }

        // Those that passed since the last event
        u32 passed = user->ticks - user->left + ticks;

        user->left = user->ticks;

        if (!(user->flags & SNDRV_TIMER_PSFLG_AUTO))
            stop_user(user);

        if (user->tread && user->last_resolution != user->resolution) {
            user->last_resolution = user->resolution;

            if (user->filter & 1U << SNDRV_TIMER_EVENT_RESOLUTION)
                add_event(user, SNDRV_TIMER_EVENT_RESOLUTION, now, user->resolution);
        }

        if (!user->tread || (user->filter & 1U << SNDRV_TIMER_EVENT_TICK))
            add_event(user, SNDRV_TIMER_EVENT_TICK, now, passed);
    }

    lock_release_irqrestore(&events_lock, flags);
}

void snd_timer_notify(struct snd_timer* timer, int event, i64 time) {
    struct timer_user* user;
    u64 flags = lock_acquire_irqsave(&events_lock);

    list_for_each_entry(user, &timer->instances, node) {
        user->resolution = timer->resolution;
        tell(user, event, time);
    }

    lock_release_irqrestore(&events_lock, flags);
}

// The clock of the system -------------------------------------------------------------------

static struct timer_list system_ticks;

static int system_start(struct snd_timer* timer) {
    (void)timer;

    mod_timer(&system_ticks, timer_ticks() + 1);

    return 0;
}

static void system_stop(struct snd_timer* timer) {
    (void)timer;

    del_timer_sync(&system_ticks);
}

static struct snd_timer system_timer = {
    .tmr_class = SNDRV_TIMER_CLASS_GLOBAL, .tmr_device = SNDRV_TIMER_GLOBAL_SYSTEM, .id = "system",
    .name = "system timer", .resolution = NSEC_PER_TICK, .start = system_start, .stop = system_stop,
};

static void system_tick(struct timer_list* ticks) {
    static u64 last;
    u64 now = timer_ticks();
    u64 passed = now - last;

    // It can have been off for a while
    snd_timer_interrupt(&system_timer, passed && passed < TIMER_HZ ? passed : 1);
    last = now;

    if (system_timer.running)
        mod_timer(ticks, now + 1);
}

// Files -------------------------------------------------------------------------------------

static struct snd_timer* find_timer(const struct snd_timer_id* id) {
    struct snd_timer* timer;

    list_for_each_entry(timer, &timers, list) {
        struct snd_timer_id own = timer_id(timer);

        // The card of a global one does not matter
        if (id->dev_class == SNDRV_TIMER_CLASS_GLOBAL)
            own.card = id->card;

        if (!compare_ids(&own, id)) return timer;
    }

    return NULL;
}

// The caller holds timers_lock, so that the timer stays
static void stop_timer(struct timer_user* user, int event) {
    struct snd_timer* timer = user->timer;
    u64 flags = lock_acquire_irqsave(&events_lock);
    bool last = false;

    if (timer && user->running) {
        stop_user(user);
        last = !timer->running;
        tell(user, event, ktime_get_ns());
    }

    lock_release_irqrestore(&events_lock, flags);

    if (last && timer->stop)
        timer->stop(timer);
}

static void leave_timer(struct timer_user* user) {
    mutex_lock(&timers_lock);
    stop_timer(user, SNDRV_TIMER_EVENT_STOP);

    u64 flags = lock_acquire_irqsave(&events_lock);

    if (user->timer)
        list_del(&user->node);

    user->timer = NULL;
    lock_release_irqrestore(&events_lock, flags);
    mutex_unlock(&timers_lock);
}

static int timer_open(struct inode* inode, struct file* file) {
    (void)inode;

    struct timer_user* user = kzalloc(sizeof(*user));

    if (!user) return -ENOMEM;

    user->size = QUEUE_DEFAULT;
    user->ticks = 1;
    user->queue = kmalloc_array(user->size, sizeof(*user->queue));
    mutex_init(&user->lock);
    init_waitqueue_head(&user->wait);

    if (!user->queue) {
        kfree(user);
        return -ENOMEM;
    }

    file->private_data = user;

    return 0;
}

static void timer_release(struct inode* inode, struct file* file) {
    (void)inode;

    struct timer_user* user = file->private_data;

    leave_timer(user);
    kfree(user->queue);
    kfree(user);
}

static int next_device(struct snd_timer_id* arg) {
    struct snd_timer_id id, found = { -1, 0, -1, -1, -1 };
    struct snd_timer* timer;

    if (copy_from_user(&id, arg, sizeof(id))) return -EFAULT;

    mutex_lock(&timers_lock);

    list_for_each_entry(timer, &timers, list) {
        struct snd_timer_id own = timer_id(timer);

        if (id.dev_class < 0 || compare_ids(&own, &id) > 0) {
            found = own;
            break;
        }
    }

    mutex_unlock(&timers_lock);

    return copy_to_user(arg, &found, sizeof(found)) ? -EFAULT : 0;
}

static int global_info(struct snd_timer_ginfo* arg) {
    struct snd_timer_ginfo info = { 0 };

    if (copy_from_user(&info.tid, &arg->tid, sizeof(info.tid))) return -EFAULT;

    mutex_lock(&timers_lock);

    struct snd_timer* timer = find_timer(&info.tid);

    if (timer) {
        struct timer_user* user;
        u64 flags = lock_acquire_irqsave(&events_lock);

        list_for_each_entry(user, &timer->instances, node)
            info.clients++;

        lock_release_irqrestore(&events_lock, flags);
        info.card = timer->card ? timer->card->number : -1;
        info.resolution = timer->resolution;
        strcpy(info.id, timer->id);
        strcpy(info.name, timer->name);
    }

    mutex_unlock(&timers_lock);

    return !timer ? -ENODEV : copy_to_user(arg, &info, sizeof(info)) ? -EFAULT : 0;
}

static int global_status(struct snd_timer_gstatus* arg) {
    struct snd_timer_gstatus status = { 0 };

    if (copy_from_user(&status.tid, &arg->tid, sizeof(status.tid))) return -EFAULT;

    mutex_lock(&timers_lock);

    struct snd_timer* timer = find_timer(&status.tid);

    if (timer) {
        status.resolution = timer->resolution;
        status.resolution_num = timer->resolution;
        status.resolution_den = NSEC_PER_SEC;
    }

    mutex_unlock(&timers_lock);

    return !timer ? -ENODEV : copy_to_user(arg, &status, sizeof(status)) ? -EFAULT : 0;
}

static int select_timer(struct timer_user* user, const struct snd_timer_select* arg) {
    struct snd_timer_select select;

    if (copy_from_user(&select, arg, sizeof(select))) return -EFAULT;

    leave_timer(user);
    mutex_lock(&timers_lock);

    struct snd_timer* timer = find_timer(&select.id);

    if (timer) {
        u64 flags = lock_acquire_irqsave(&events_lock);

        user->timer = timer;
        user->gone = false;
        user->used = 0;
        user->resolution = timer->resolution;
        list_add_tail(&user->node, &timer->instances);
        lock_release_irqrestore(&events_lock, flags);
    }

    mutex_unlock(&timers_lock);

    return timer ? 0 : -ENODEV;
}

static int timer_info(struct timer_user* user, struct snd_timer_info* arg) {
    struct snd_timer_info info = { 0 };

    mutex_lock(&timers_lock);

    struct snd_timer* timer = user->timer;

    if (timer) {
        info.card = timer->card ? timer->card->number : -1;
        info.resolution = timer->resolution;
        strcpy(info.id, timer->id);
        strcpy(info.name, timer->name);
    }

    mutex_unlock(&timers_lock);

    return !timer ? -EBADFD : copy_to_user(arg, &info, sizeof(info)) ? -EFAULT : 0;
}

static int set_params(struct timer_user* user, struct snd_timer_params* arg) {
    struct snd_timer_params params;
    struct snd_timer_tread* queue = NULL;

    if (copy_from_user(&params, arg, sizeof(params))) return -EFAULT;
    if (!user->timer) return -EBADFD;
    if (!params.ticks || (params.queue_size && (params.queue_size < QUEUE_MIN || params.queue_size > QUEUE_MAX)) ||
        (params.filter & ~FILTER_ALL)) return -EINVAL;

    if (params.queue_size && params.queue_size != user->size) {
        queue = kmalloc_array(params.queue_size, sizeof(*queue));

        if (!queue) return -ENOMEM;
    }

    mutex_lock(&timers_lock);
    stop_timer(user, SNDRV_TIMER_EVENT_STOP);

    u64 flags = lock_acquire_irqsave(&events_lock);
    struct snd_timer_tread* old = queue ? user->queue : NULL;

    if (queue) {
        user->queue = queue;
        user->size = params.queue_size;
    }

    user->head = user->used = 0;
    user->flags = params.flags;
    user->ticks = user->left = params.ticks;
    user->filter = params.filter ? params.filter : 1U << SNDRV_TIMER_EVENT_TICK;

    // What it would have missed otherwise
    if (user->tread && (params.flags & SNDRV_TIMER_PSFLG_EARLY_EVENT))
        tell(user, SNDRV_TIMER_EVENT_EARLY, ktime_get_ns());

    lock_release_irqrestore(&events_lock, flags);
    mutex_unlock(&timers_lock);
    kfree(old);

    return copy_to_user(arg, &params, sizeof(params)) ? -EFAULT : 0;
}

static int timer_status(struct timer_user* user, struct snd_timer_status* arg) {
    struct snd_timer_status status = { 0 };

    if (!user->timer) return -EBADFD;

    u64 flags = lock_acquire_irqsave(&events_lock);

    status.tstamp = snd_ns_to_timespec(user->time);
    status.resolution = user->resolution;
    status.lost = user->lost;
    status.overrun = user->overrun;
    status.queue = user->used;
    lock_release_irqrestore(&events_lock, flags);

    return copy_to_user(arg, &status, sizeof(status)) ? -EFAULT : 0;
}

static int start_timer(struct timer_user* user, bool from_start) {
    mutex_lock(&timers_lock);

    struct snd_timer* timer = user->timer;
    int error = !timer ? -EBADFD : user->running ? -EBUSY : 0;
    bool first = false;

    if (!error) {
        u64 flags = lock_acquire_irqsave(&events_lock);

        if (from_start) {
            user->left = user->ticks;
            user->lost = user->overrun = 0;
            user->last_resolution = 0;
        }

        user->running = true;
        user->resolution = timer->resolution;
        first = !timer->running++;
        tell(user, from_start ? SNDRV_TIMER_EVENT_START : SNDRV_TIMER_EVENT_CONTINUE, ktime_get_ns());
        lock_release_irqrestore(&events_lock, flags);
    }

    if (first && timer->start)
        timer->start(timer);

    mutex_unlock(&timers_lock);

    return error;
}

static int end_timer(struct timer_user* user, int event) {
    if (!user->timer) return -EBADFD;

    mutex_lock(&timers_lock);
    stop_timer(user, event);
    mutex_unlock(&timers_lock);

    return 0;
}

static int set_tread(struct timer_user* user, const int* arg) {
    int value;

    if (user->timer) return -EBUSY;
    if (get_user(value, arg)) return -EFAULT;

    user->tread = value;

    return 0;
}

static int locked_ioctl(struct timer_user* user, u64 cmd, void* arg) {
    switch (cmd) {
    case SNDRV_TIMER_IOCTL_PVERSION:    return put_user((int)SNDRV_TIMER_VERSION, (int*)arg);
    case SNDRV_TIMER_IOCTL_NEXT_DEVICE: return next_device(arg);
    case SNDRV_TIMER_IOCTL_TREAD:
    case SNDRV_TIMER_IOCTL_TREAD64:     return set_tread(user, arg);
    case SNDRV_TIMER_IOCTL_GINFO:       return global_info(arg);
    case SNDRV_TIMER_IOCTL_GSTATUS:     return global_status(arg);
    case SNDRV_TIMER_IOCTL_SELECT:      return select_timer(user, arg);
    case SNDRV_TIMER_IOCTL_INFO:        return timer_info(user, arg);
    case SNDRV_TIMER_IOCTL_PARAMS:      return set_params(user, arg);
    case SNDRV_TIMER_IOCTL_STATUS:      return timer_status(user, arg);
    case SNDRV_TIMER_IOCTL_START:       return start_timer(user, true);
    case SNDRV_TIMER_IOCTL_STOP:        return end_timer(user, SNDRV_TIMER_EVENT_STOP);
    case SNDRV_TIMER_IOCTL_CONTINUE:    return start_timer(user, false);
    case SNDRV_TIMER_IOCTL_PAUSE:       return end_timer(user, SNDRV_TIMER_EVENT_PAUSE);
    default:                            return -ENOTTY;
    }
}

static int timer_ioctl(struct file* file, u64 cmd, void* arg) {
    struct timer_user* user = file->private_data;

    mutex_lock(&user->lock);

    int result = locked_ioctl(user, cmd, arg);

    mutex_unlock(&user->lock);

    return result;
}

static ssize_t timer_read(struct file* file, void* buf, usize count, off_t* pos) {
    (void)pos;

    struct timer_user* user = file->private_data;
    usize done = 0;

    for (;;) {
        usize unit = user->tread ? sizeof(struct snd_timer_tread) : sizeof(struct snd_timer_read);
        u64 flags = lock_acquire_irqsave(&events_lock);

        while (user->used && done + unit <= count) {
            struct snd_timer_tread* event = &user->queue[user->head];

            if (unit == sizeof(*event))
                memcpy((u8*)buf + done, event, unit);
            else
                *(struct snd_timer_read*)((u8*)buf + done) = (struct snd_timer_read) { user->resolution, event->val };

            user->head = (user->head + 1) % user->size;
            user->used--;
            done += unit;
        }

        bool gone = user->gone;

        lock_release_irqrestore(&events_lock, flags);

        if (done) return done;
        if (count < unit) return 0;
        if (gone) return -ENODEV;
        if (file->flags & O_NONBLOCK) return -EAGAIN;

        int error = wait_event_interruptible(user->wait, user->used || user->gone);

        if (error) return error;
    }
}

static short timer_poll(struct file* file, poll_table_t* table) {
    struct timer_user* user = file->private_data;

    poll_wait(file, &user->wait, table);

    return (user->used ? POLLIN | POLLRDNORM : 0) | (user->gone ? POLLERR : 0);
}

static const struct file_operations timer_fops = {
    .open = timer_open, .release = timer_release, .read = timer_read, .poll = timer_poll, .ioctl = timer_ioctl,
};

// /proc/asound/timers
static void show_timers(struct seq_file* m, void* data) {
    (void)data;

    struct snd_timer* timer;

    mutex_lock(&timers_lock);

    list_for_each_entry(timer, &timers, list) {
        if (timer->card)
            seq_printf(m, "P%d-%d-%d: ", timer->card->number, timer->tmr_device, timer->tmr_subdevice);
        else
            seq_printf(m, "G%d: ", timer->tmr_device);

        seq_printf(m, "%s :", timer->name);

        if (timer->resolution)
            seq_printf(m, " %u.%03uus", (u32)(timer->resolution / 1000), (u32)(timer->resolution % 1000));

        seq_putc(m, '\n');
    }

    mutex_unlock(&timers_lock);
}

static int timer_init_sound(void) {
    static struct device* dev;

    timer_setup(&system_ticks, system_tick);
    snd_timer_register(&system_timer);
    proc_create_single_data("timers", 0, snd_proc_root, show_timers, NULL);

    return snd_register_device(SNDRV_MINOR_TIMER, NULL, 0, &timer_fops, NULL, "timer", &dev);
}

fs_initcall(timer_init_sound);

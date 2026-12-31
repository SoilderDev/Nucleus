#include <nucleus/kernel.h>
#include <nucleus/fs/eventfd.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>
#include <nucleus/time/timer.h>

#define CLOCK_REALTIME       0
#define CLOCK_MONOTONIC      1
#define CLOCK_BOOTTIME       7
#define CLOCK_REALTIME_ALARM 8
#define CLOCK_BOOTTIME_ALARM 9

#define TFD_TIMER_ABSTIME       1
#define TFD_TIMER_CANCEL_ON_SET 2

struct timerfd {
    spinlock_t lock;
    wait_queue_head_t wait;
    struct timer_list timer;
    int clock;
    int settime_flags;
    u64 expires;        // next expiry on the clock of the timer, 0 if disarmed
    u64 interval;
    u64 ticks;          // expirations nobody has read yet
    bool canceled;
    struct list_head node;
};

static LIST_HEAD(timerfds);
static spinlock_t timerfds_lock = SPINLOCK_INIT;

static bool is_realtime(struct timerfd* ctx) {
    return ctx->clock == CLOCK_REALTIME || ctx->clock == CLOCK_REALTIME_ALARM;
}

static u64 now_of(struct timerfd* ctx) {
    return is_realtime(ctx) ? (u64)ktime_get_real_ns() : ktime_get_ns();
}

// Counts the expirations up to now and starts the timer for the next one. The
// caller holds ctx->lock.
static void advance(struct timerfd* ctx) {
    u64 now = now_of(ctx);

    if (ctx->expires && now >= ctx->expires) {
        if (ctx->interval) {
            u64 passed = (now - ctx->expires) / ctx->interval + 1;

            ctx->ticks += passed;
            ctx->expires += passed * ctx->interval;
        } else {
            ctx->ticks++;
            ctx->expires = 0;
        }
    }

    if (ctx->expires) {
        u64 mono = ktime_get_ns() + (ctx->expires - now);

        mod_timer(&ctx->timer, mono < (u64)INT64_MAX ? ns_to_ticks(mono) : INT64_MAX);
    }
}

static void timerfd_expired(struct timer_list* timer) {
    struct timerfd* ctx = container_of(timer, struct timerfd, timer);

    lock_acquire(&ctx->lock);
    advance(ctx);
    bool wake = ctx->ticks;
    lock_release(&ctx->lock);

    if (wake)
        wake_up_poll(&ctx->wait, POLLIN);
}

static bool ready(struct timerfd* ctx) {
    return __atomic_load_n(&ctx->ticks, __ATOMIC_ACQUIRE) || __atomic_load_n(&ctx->canceled, __ATOMIC_ACQUIRE);
}

static ssize_t timerfd_read(struct file* file, void* buf, usize size, off_t* pos) {
    (void)pos;

    struct timerfd* ctx = file->private_data;

    if (size < sizeof(u64)) return -EINVAL;

    for (;;) {
        u64 flags = lock_acquire_irqsave(&ctx->lock);

        // The clock is finer than the timer behind it
        if (ctx->ticks)
            advance(ctx);

        u64 ticks = ctx->ticks;
        bool canceled = ctx->canceled;

        ctx->ticks = 0;
        ctx->canceled = false;
        lock_release_irqrestore(&ctx->lock, flags);

        if (canceled) return -ECANCELED;

        if (ticks) {
            *(u64*)buf = ticks;
            return sizeof(ticks);
        }

        if (file->flags & O_NONBLOCK) return -EAGAIN;

        int error = wait_event_interruptible(ctx->wait, ready(ctx));
        if (error) return error;
    }
}

static short timerfd_poll(struct file* file, poll_table_t* table) {
    struct timerfd* ctx = file->private_data;

    poll_wait(file, &ctx->wait, table);

    return ready(ctx) ? POLLIN : 0;
}

static void timerfd_release(struct inode* inode, struct file* file) {
    (void)inode;

    struct timerfd* ctx = file->private_data;
    u64 flags = lock_acquire_irqsave(&timerfds_lock);

    list_del(&ctx->node);
    lock_release_irqrestore(&timerfds_lock, flags);

    flags = lock_acquire_irqsave(&ctx->lock);
    ctx->expires = 0;
    lock_release_irqrestore(&ctx->lock, flags);
    del_timer_sync(&ctx->timer);
    kfree(ctx);
}

static void get_time(struct timerfd* ctx, struct itimer_ns* out) {
    u64 now = now_of(ctx);

    out->interval = ctx->interval;
    out->value = !ctx->expires ? 0 : ctx->expires > now ? ctx->expires - now : 1;
}

static void timerfd_show(struct seq_file* m, struct file* file) {
    struct timerfd* ctx = file->private_data;
    struct itimer_ns time;
    u64 flags = lock_acquire_irqsave(&ctx->lock);

    get_time(ctx, &time);

    u64 ticks = ctx->ticks;

    lock_release_irqrestore(&ctx->lock, flags);
    seq_printf(m, "clockid: %d\nticks: %llu\nsettime flags: 0%o\nit_value: (%llu, %llu)\nit_interval: (%llu, %llu)\n",
               ctx->clock, ticks, ctx->settime_flags, time.value / NSEC_PER_SEC, time.value % NSEC_PER_SEC,
               time.interval / NSEC_PER_SEC, time.interval % NSEC_PER_SEC);
}

static const struct file_operations timerfd_fops = {
    .read = timerfd_read,
    .poll = timerfd_poll,
    .release = timerfd_release,
    .show_fdinfo = timerfd_show,
};

int do_timerfd_create(int clock, int flags) {
    if (flags & ~(O_CLOEXEC | O_NONBLOCK)) return -EINVAL;

    bool alarm = clock == CLOCK_REALTIME_ALARM || clock == CLOCK_BOOTTIME_ALARM;

    if (clock != CLOCK_REALTIME && clock != CLOCK_MONOTONIC && clock != CLOCK_BOOTTIME && !alarm) return -EINVAL;
    if (alarm && !capable(CAP_WAKE_ALARM)) return -EPERM;

    struct timerfd* ctx = kzalloc(sizeof(*ctx));
    if (!ctx) return -ENOMEM;

    lock_init(&ctx->lock);
    init_waitqueue_head(&ctx->wait);
    timer_setup(&ctx->timer, timerfd_expired);
    ctx->clock = clock;

    u64 irq = lock_acquire_irqsave(&timerfds_lock);
    list_add_tail(&ctx->node, &timerfds);
    lock_release_irqrestore(&timerfds_lock, irq);

    int fd = anon_inode_getfd("timerfd", &timerfd_fops, ctx, O_RDWR | flags);

    if (fd < 0) {
        irq = lock_acquire_irqsave(&timerfds_lock);
        list_del(&ctx->node);
        lock_release_irqrestore(&timerfds_lock, irq);
        kfree(ctx);
    }

    return fd;
}

static struct file* timerfd_get(int fd, int* error) {
    struct file* file = fget(fd);

    *error = file ? -EINVAL : -EBADF;

    if (file && file->f_op != &timerfd_fops) {
        fput(file);
        file = NULL;
    }

    return file;
}

int do_timerfd_settime(int fd, int flags, const struct itimer_ns* new_time, struct itimer_ns* old) {
    int error;

    if (flags & ~(TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET)) return -EINVAL;

    struct file* file = timerfd_get(fd, &error);
    if (!file) return error;

    struct timerfd* ctx = file->private_data;
    u64 irq = lock_acquire_irqsave(&ctx->lock);

    if (ctx->expires)
        advance(ctx);

    get_time(ctx, old);
    del_timer(&ctx->timer);
    ctx->settime_flags = flags;
    ctx->ticks = 0;
    ctx->canceled = false;
    ctx->interval = new_time->interval;
    ctx->expires = new_time->value;

    if (ctx->expires && !(flags & TFD_TIMER_ABSTIME)) {
        u64 now = now_of(ctx);

        ctx->expires = ctx->expires < INT64_MAX - now ? now + ctx->expires : INT64_MAX;
    }

    advance(ctx);
    bool wake = ctx->ticks;
    lock_release_irqrestore(&ctx->lock, irq);

    if (wake)
        wake_up_poll(&ctx->wait, POLLIN);

    fput(file);

    return 0;
}

int do_timerfd_gettime(int fd, struct itimer_ns* out) {
    int error;
    struct file* file = timerfd_get(fd, &error);

    if (!file) return error;

    struct timerfd* ctx = file->private_data;
    u64 irq = lock_acquire_irqsave(&ctx->lock);

    if (ctx->expires)
        advance(ctx);

    get_time(ctx, out);
    lock_release_irqrestore(&ctx->lock, irq);
    fput(file);

    return 0;
}

void timerfd_clock_was_set(void) {
    struct timerfd* ctx;
    u64 irq = lock_acquire_irqsave(&timerfds_lock);

    list_for_each_entry(ctx, &timerfds, node) {
        if (!is_realtime(ctx))
            continue;

        lock_acquire(&ctx->lock);

        if ((ctx->settime_flags & TFD_TIMER_ABSTIME) && (ctx->settime_flags & TFD_TIMER_CANCEL_ON_SET))
            ctx->canceled = true;

        if (ctx->expires)
            advance(ctx);

        bool wake = ctx->ticks || ctx->canceled;

        lock_release(&ctx->lock);

        if (wake)
            wake_up_poll(&ctx->wait, POLLIN);
    }

    lock_release_irqrestore(&timerfds_lock, irq);
}

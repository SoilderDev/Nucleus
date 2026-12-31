#include <nucleus/errno.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/posix_timer.h>
#include <nucleus/proc/sched.h>
#include <nucleus/string.h>
#include <nucleus/uaccess.h>

// Timers that send signals (timer_create). A periodic timer is started again when its signal is
// taken, and the periods that have passed until then are its overrun. So a program that is too
// slow does not drown in signals.

#define CLOCK_REALTIME       0
#define CLOCK_MONOTONIC      1
#define CLOCK_BOOTTIME       7
#define CLOCK_REALTIME_ALARM 8
#define CLOCK_BOOTTIME_ALARM 9

#define SIGEV_SIGNAL    0
#define SIGEV_NONE      1
#define SIGEV_THREAD    2
#define SIGEV_THREAD_ID 4

#define MAX_TIMERS  4096            // of one process
#define MAX_OVERRUN 0x7FFFFFFF

struct posix_timer {
    struct list_head node;
    struct timer_list timer;
    struct signal_struct* signal;
    int id;
    int clock;
    int notify;
    int signo;
    pid_t thread;                   // that gets the signal, or 0 for the process
    sigval_t value;
    // With signal->timers_lock
    u64 expires;                    // on the clock of the timer, 0 if it is off
    u64 interval;
    u32 overrun;                    // of the signal that was taken last
    bool queued;                    // its signal waits to be taken
};

// Programs work on their timers one at a time. Not needed in interrupts, which only see timers
// that still exist.
static mutex_t timers_mutex = MUTEX_INIT;

static bool is_realtime(const struct posix_timer* t) {
    return t->clock == CLOCK_REALTIME || t->clock == CLOCK_REALTIME_ALARM;
}

static u64 now_of(const struct posix_timer* t) {
    return is_realtime(t) ? (u64)ktime_get_real_ns() : ktime_get_ns();
}

// With the lock
static void arm(struct posix_timer* t) {
    u64 now = now_of(t), left = t->expires > now ? t->expires - now : 0;

    // Somebody may set the clock, so look at it again
    if (is_realtime(t) && left > NSEC_PER_SEC)
        left = NSEC_PER_SEC;

    u64 mono = ktime_get_ns();

    mod_timer(&t->timer, left < INT64_MAX - mono ? ns_to_ticks(mono + left) : INT64_MAX);
}

// To the first time after now. Returns how many periods have passed.
static u64 advance(struct posix_timer* t) {
    u64 now = now_of(t);

    if (now < t->expires) return 0;

    u64 passed = (now - t->expires) / t->interval + 1;

    t->expires += passed * t->interval;

    return passed;
}

static bool send(struct posix_timer* t) {
    siginfo_t info;

    memset(&info, 0, sizeof(info));
    info.si_code = SI_TIMER;
    info.si_tid = t->id;
    info.si_value = t->value;

    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    struct task_struct* task = t->thread ? find_task_by_pid(t->thread) : t->signal->leader;
    bool queued = task && task->signal == t->signal && queue_signal(t->signo, &info, task, !t->thread);

    lock_release_irqrestore(&tasklist_lock, flags);

    return queued;
}

static void expired(struct timer_list* timer) {
    struct posix_timer* t = container_of(timer, struct posix_timer, timer);
    u64 flags = lock_acquire_irqsave(&t->signal->timers_lock);
    bool due = t->expires && now_of(t) >= t->expires;

    if (due && t->interval)
        t->queued = true;
    else if (due)
        t->expires = 0;
    else if (t->expires)
        arm(t);

    lock_release_irqrestore(&t->signal->timers_lock, flags);

    if (!due || t->notify == SIGEV_NONE || send(t)) return;

    // Ignored, so nobody will take it
    flags = lock_acquire_irqsave(&t->signal->timers_lock);

    if (t->queued) {
        t->queued = false;
        advance(t);
        arm(t);
    }

    lock_release_irqrestore(&t->signal->timers_lock, flags);
}

void posix_timer_taken(siginfo_t* info) {
    struct signal_struct* signal = current->signal;
    struct posix_timer* t;

    lock_acquire(&signal->timers_lock);

    list_for_each_entry(t, &signal->timers, node) {
        if (t->id != info->si_tid || t->signo != info->si_signo) continue;

        t->overrun = 0;

        if (t->queued) {
            u64 passed = advance(t);

            t->overrun = passed > MAX_OVERRUN ? MAX_OVERRUN : passed ? passed - 1 : 0;
            t->queued = false;
            arm(t);
        }

        info->si_overrun = t->overrun;
        break;
    }

    lock_release(&signal->timers_lock);
}

static struct posix_timer* find(int id) {
    struct posix_timer* t;

    list_for_each_entry(t, &current->signal->timers, node) {
        if (t->id == id) return t;
    }

    return NULL;
}

// Without other users, or with timers_mutex
static void delete(struct posix_timer* t) {
    struct signal_struct* signal = t->signal;
    u64 flags = lock_acquire_irqsave(&signal->timers_lock);

    list_del(&t->node);
    t->expires = 0;
    t->queued = false;
    lock_release_irqrestore(&signal->timers_lock, flags);
    del_timer_sync(&t->timer);
    kfree(t);
}

void exit_posix_timers(struct signal_struct* signal) {
    while (!list_empty(&signal->timers))
        delete(list_entry(signal->timers.next, struct posix_timer, node));
}

i64 posix_timer_create(int clock, const struct sigevent* event, int* user_id) {
    if (clock != CLOCK_REALTIME && clock != CLOCK_MONOTONIC && clock != CLOCK_BOOTTIME &&
        clock != CLOCK_REALTIME_ALARM && clock != CLOCK_BOOTTIME_ALARM)
        return clock < 0 || clock <= CLOCK_BOOTTIME ? -EOPNOTSUPP : -EINVAL;
    if (clock >= CLOCK_REALTIME_ALARM && !capable(CAP_WAKE_ALARM)) return -EPERM;

    pid_t thread = 0;

    if (event) {
        if (event->sigev_notify != SIGEV_SIGNAL && event->sigev_notify != SIGEV_NONE &&
            event->sigev_notify != SIGEV_THREAD && event->sigev_notify != (SIGEV_SIGNAL | SIGEV_THREAD_ID)) return -EINVAL;
        if (event->sigev_notify != SIGEV_NONE && (event->sigev_signo < 1 || event->sigev_signo > NSIG)) return -EINVAL;

        if (event->sigev_notify & SIGEV_THREAD_ID) {
            struct task_struct* task = find_get_task_by_vpid(event->sigev_tid);

            if (task && task->signal == current->signal)
                thread = task->pid;
            if (task)
                put_task_struct(task);
            if (!thread) return -EINVAL;
        }
    }

    struct posix_timer* t = kzalloc(sizeof(*t));
    if (!t) return -EAGAIN;

    struct signal_struct* signal = current->signal;
    struct posix_timer* other;
    int count = 0;

    timer_setup(&t->timer, expired);
    t->signal = signal;
    t->clock = clock;
    t->thread = thread;
    t->notify = event ? event->sigev_notify : SIGEV_SIGNAL;
    t->signo = event ? event->sigev_signo : SIGALRM;

    mutex_lock(&timers_mutex);

    list_for_each_entry(other, &signal->timers, node)
        count++;

    do {
        t->id = signal->next_timer++ & 0x7FFFFFFF;
    } while (find(t->id));

    if (event)
        t->value = event->sigev_value;
    else
        t->value.sival_int = t->id;

    i64 result = count >= MAX_TIMERS ? -EAGAIN : put_user(t->id, user_id) ? -EFAULT : 0;

    if (!result) {
        u64 flags = lock_acquire_irqsave(&signal->timers_lock);

        list_add_tail(&t->node, &signal->timers);
        lock_release_irqrestore(&signal->timers_lock, flags);
    }

    mutex_unlock(&timers_mutex);

    if (result)
        kfree(t);

    return result;
}

static void read_timer(struct posix_timer* t, u64* value, u64* interval) {
    u64 now = now_of(t), next = t->expires;

    // Also while its signal waits, or when it sends none
    if (next && next <= now)
        next = t->interval ? next + ((now - next) / t->interval + 1) * t->interval : t->notify == SIGEV_NONE ? 0 : now + 1;

    *value = next ? next - now : 0;
    *interval = t->interval;
}

i64 posix_timer_settime(int id, bool absolute, u64 value, u64 interval, u64* old_value, u64* old_interval) {
    mutex_lock(&timers_mutex);

    struct posix_timer* t = find(id);

    if (t) {
        spinlock_t* lock = &t->signal->timers_lock;
        u64 flags = lock_acquire_irqsave(lock);

        read_timer(t, old_value, old_interval);
        t->expires = 0;
        t->queued = false;
        lock_release_irqrestore(lock, flags);
        del_timer_sync(&t->timer);

        flags = lock_acquire_irqsave(lock);
        t->interval = interval;
        t->overrun = 0;

        if (value) {
            u64 now = now_of(t);

            t->expires = absolute ? value : value < INT64_MAX - now ? now + value : INT64_MAX;
            arm(t);
        }

        lock_release_irqrestore(lock, flags);
    }

    mutex_unlock(&timers_mutex);

    return t ? 0 : -EINVAL;
}

i64 posix_timer_gettime(int id, u64* value, u64* interval) {
    mutex_lock(&timers_mutex);

    struct posix_timer* t = find(id);

    if (t) {
        u64 flags = lock_acquire_irqsave(&t->signal->timers_lock);

        read_timer(t, value, interval);
        lock_release_irqrestore(&t->signal->timers_lock, flags);
    }

    mutex_unlock(&timers_mutex);

    return t ? 0 : -EINVAL;
}

i64 posix_timer_getoverrun(int id) {
    mutex_lock(&timers_mutex);

    struct posix_timer* t = find(id);
    i64 result = t ? (i64)t->overrun : -EINVAL;

    mutex_unlock(&timers_mutex);

    return result;
}

i64 posix_timer_delete(int id) {
    mutex_lock(&timers_mutex);

    struct posix_timer* t = find(id);

    if (t)
        delete(t);

    mutex_unlock(&timers_mutex);

    return t ? 0 : -EINVAL;
}

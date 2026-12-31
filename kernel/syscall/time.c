#include <nucleus/proc/posix_timer.h>
#include "internal.h"

#define CLOCK_REALTIME           0
#define CLOCK_MONOTONIC          1
#define CLOCK_PROCESS_CPUTIME_ID 2
#define CLOCK_THREAD_CPUTIME_ID  3
#define CLOCK_MONOTONIC_RAW      4
#define CLOCK_REALTIME_COARSE    5
#define CLOCK_MONOTONIC_COARSE   6
#define CLOCK_BOOTTIME           7
#define TIMER_ABSTIME 1

#define ITIMER_REAL    0
#define ITIMER_VIRTUAL 1
#define ITIMER_PROF    2

struct itimerval {
    struct timeval it_interval;
    struct timeval it_value;
};

static bool time32(void) {
#ifdef CONFIG_IA32_EMULATION
    return current->thread.time32;
#else
    return false;
#endif
}

int copy_timespec_from_user(struct timespec* to, const struct timespec* user) {
    if (time32()) return get_user_longs(to, user, 2);
    if (copy_from_user(to, user, sizeof(*to))) return -EFAULT;

    // 32-bit programs only fill one half
    if (in_ia32_syscall())
        to->tv_nsec = (u32)to->tv_nsec;

    return 0;
}

struct timespec* next_timespec(const struct timespec* user) {
    return (struct timespec*)((u8*)user + (time32() ? 2 * sizeof(i32) : sizeof(*user)));
}

int get_timespec_ns(const struct timespec* user, u64* ns) {
    struct timespec ts;

    if (copy_timespec_from_user(&ts, user)) return -EFAULT;
    if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= NSEC_PER_SEC) return -EINVAL;

    // Longer than anybody can wait
    *ns = ts.tv_sec >= INT64_MAX / NSEC_PER_SEC ? INT64_MAX : ts.tv_sec * NSEC_PER_SEC + ts.tv_nsec;

    return 0;
}

int put_timespec_ns(struct timespec* user, u64 ns) {
    struct timespec ts = { ns / NSEC_PER_SEC, ns % NSEC_PER_SEC };

    if (time32()) return put_user_words(user, &ts, 2);

    return copy_to_user(user, &ts, sizeof(ts)) ? -EFAULT : 0;
}

struct timeval ns_to_timeval(u64 ns) {
    return (struct timeval) { ns / NSEC_PER_SEC, ns % NSEC_PER_SEC / NSEC_PER_USEC };
}

// The CPU clock of another task has its pid in a negative clock number
static i64 cpu_clock(int clock, u64* ns) {
    int type = clock & 3;
    bool thread = clock & 4;
    pid_t pid = ~(clock >> 3);

    if (clock == CLOCK_PROCESS_CPUTIME_ID || clock == CLOCK_THREAD_CPUTIME_ID) {
        type = 2;
        thread = clock == CLOCK_THREAD_CPUTIME_ID;
        pid = 0;
    } else if (type == 3) {
        return -EINVAL;
    }

    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    struct task_struct* task = pid ? find_task_by_vpid(pid) : current;
    struct task_struct* t;
    i64 result = 0;

    *ns = 0;

    if (!task || (pid && thread && task->tgid != current->tgid)) {
        result = -EINVAL;
    } else if (thread) {
        *ns = task_cputime(task);
    } else {
        for_each_thread(task, t)
            *ns += task_cputime(t);

        *ns += task->signal->utime + task->signal->stime;
    }

    lock_release_irqrestore(&tasklist_lock, flags);

    return result;
}

static i64 clock_read(int clock, u64* ns) {
    switch (clock) {
    case CLOCK_REALTIME:
        *ns = ktime_get_real_ns();
        return 0;
    case CLOCK_REALTIME_COARSE:
        *ns = ktime_get_real_ns();
        *ns -= ktime_get_ns() % NSEC_PER_TICK;
        return 0;
    case CLOCK_MONOTONIC:
    case CLOCK_MONOTONIC_RAW:
    case CLOCK_BOOTTIME:
        *ns = ktime_get_ns();
        return 0;
    case CLOCK_MONOTONIC_COARSE:
        *ns = timer_ticks() * NSEC_PER_TICK;
        return 0;
    default:
        if (clock > 0 && clock != CLOCK_PROCESS_CPUTIME_ID && clock != CLOCK_THREAD_CPUTIME_ID) return -EINVAL;
        return cpu_clock(clock, ns);
    }
}

SYSCALL_DEFINE2(clock_gettime, int, clock, struct timespec*, user) {
    u64 ns;
    i64 result = clock_read(clock, &ns);

    return result ? result : put_timespec_ns(user, ns);
}

SYSCALL_DEFINE2(clock_getres, int, clock, struct timespec*, user) {
    u64 ns;
    i64 result = clock_read(clock, &ns);

    if (result) return result;

    ns = clock == CLOCK_REALTIME_COARSE || clock == CLOCK_MONOTONIC_COARSE ? NSEC_PER_TICK : 1;

    return user ? put_timespec_ns(user, ns) : 0;
}

SYSCALL_DEFINE2(clock_settime, int, clock, const struct timespec*, user) {
    u64 ns;

    if (clock != CLOCK_REALTIME) return -EINVAL;

    int error = get_timespec_ns(user, &ns);
    if (error) return error;
    if (!capable(CAP_SYS_TIME)) return -EPERM;

    ktime_set_real_ns(ns);

    return 0;
}

SYSCALL_DEFINE2(gettimeofday, struct timeval*, user, i32*, zone) {
    if (user) {
        struct timeval tv = ns_to_timeval(ktime_get_real_ns());

        if (put_user_words(user, &tv, 2)) return -EFAULT;
    }

    return zone && clear_user(zone, 2 * sizeof(*zone)) ? -EFAULT : 0;
}

SYSCALL_DEFINE2(settimeofday, const struct timeval*, user, const void*, zone) {
    struct timeval tv;

    (void)zone;

    if (user && get_user_longs(&tv, user, 2)) return -EFAULT;
    if (user && (tv.tv_sec < 0 || tv.tv_usec < 0 || tv.tv_usec >= 1000000 ||
                 tv.tv_sec >= INT64_MAX / NSEC_PER_SEC)) return -EINVAL;
    if (!capable(CAP_SYS_TIME)) return -EPERM;

    if (user)
        ktime_set_real_ns(tv.tv_sec * NSEC_PER_SEC + tv.tv_usec * NSEC_PER_USEC);

    return 0;
}

SYSCALL_DEFINE1(time, i64*, user) {
    i64 now = ktime_get_real_ns() / NSEC_PER_SEC;

    return user && put_user_words(user, &now, 1) ? -EFAULT : now;
}

// Sleeps until a monotonic time, or until a signal comes
static bool sleep_until(u64 deadline) {
    for (;;) {
        u64 now = ktime_get_ns();

        if (now >= deadline) return true;

        set_current_state(TASK_INTERRUPTIBLE);

        if (signal_pending(current)) {
            set_current_state(TASK_RUNNING);
            return false;
        }

        schedule_timeout(ns_to_ticks(deadline - now));
    }
}

// Args: deadline, address for the time that is left
static i64 restart_sleep(struct restart_block* block) {
    struct timespec* left = (struct timespec*)block->args[1];

    if (sleep_until(block->args[0])) return 0;

    u64 now = ktime_get_ns();

    if (now >= block->args[0]) return 0;
    if (left && put_timespec_ns(left, block->args[0] - now)) return -EFAULT;

    block->fn = restart_sleep;

    return -ERESTART_RESTARTBLOCK;
}

static i64 sleep_for(u64 ns, struct timespec* left) {
    struct restart_block* block = &current->restart_block;
    u64 now = ktime_get_ns();

    block->args[0] = ns < INT64_MAX - now ? now + ns : INT64_MAX;
    block->args[1] = (u64)left;

    return restart_sleep(block);
}

SYSCALL_DEFINE2(nanosleep, const struct timespec*, user, struct timespec*, left) {
    u64 ns;
    int error = get_timespec_ns(user, &ns);

    return error ? error : sleep_for(ns, left);
}

SYSCALL_DEFINE4(clock_nanosleep, int, clock, int, flags, const struct timespec*, user, struct timespec*, left) {
    u64 ns;

    if (clock == CLOCK_THREAD_CPUTIME_ID) return -EINVAL;
    if (clock == CLOCK_PROCESS_CPUTIME_ID || clock < 0 || clock == CLOCK_MONOTONIC_RAW ||
        clock == CLOCK_REALTIME_COARSE || clock == CLOCK_MONOTONIC_COARSE) return -EOPNOTSUPP;
    if (clock > CLOCK_BOOTTIME) return -EINVAL;

    int error = get_timespec_ns(user, &ns);
    if (error) return error;

    if (!(flags & TIMER_ABSTIME)) return sleep_for(ns, left);

    // The clock may be set meanwhile, so look at it again after each wait
    for (;;) {
        u64 now;

        clock_read(clock, &now);

        if (now >= ns) return 0;

        u64 step = ns - now < NSEC_PER_SEC ? ns - now : NSEC_PER_SEC;

        if (!sleep_until(ktime_get_ns() + step)) return -ERESTARTNOHAND;
    }
}

struct itimerspec {
    struct timespec interval, value;
};

SYSCALL_DEFINE3(timer_create, int, clock, const struct sigevent*, user, int*, id) {
    struct sigevent event;

    if (user && in_ia32_syscall()) {
        int words[4];

        // Only the value is shorter
        if (copy_from_user(words, user, sizeof(words))) return -EFAULT;

        memset(&event, 0, sizeof(event));
        event.sigev_value.sival_ptr = (void*)(u64)(u32)words[0];
        event.sigev_signo = words[1];
        event.sigev_notify = words[2];
        event.sigev_tid = words[3];
    } else if (user && copy_from_user(&event, user, sizeof(event))) {
        return -EFAULT;
    }

    return posix_timer_create(clock, user ? &event : NULL, id);
}

static i64 put_itimerspec(struct itimerspec* user, u64 value, u64 interval) {
    return put_timespec_ns(&user->interval, interval) ?: put_timespec_ns(next_timespec(&user->interval), value);
}

SYSCALL_DEFINE4(timer_settime, int, id, int, flags, const struct itimerspec*, user, struct itimerspec*, old) {
    u64 value, interval, old_value, old_interval;

    if (!user) return -EINVAL;

    i64 result = get_timespec_ns(&user->interval, &interval) ?: get_timespec_ns(next_timespec(&user->interval), &value);

    if (!result)
        result = posix_timer_settime(id, flags & TIMER_ABSTIME, value, interval, &old_value, &old_interval);

    return result ? result : old ? put_itimerspec(old, old_value, old_interval) : 0;
}

SYSCALL_DEFINE2(timer_gettime, int, id, struct itimerspec*, user) {
    u64 value, interval;

    return posix_timer_gettime(id, &value, &interval) ?: put_itimerspec(user, value, interval);
}

SYSCALL_DEFINE1(timer_getoverrun, int, id) {
    return posix_timer_getoverrun(id);
}

SYSCALL_DEFINE1(timer_delete, int, id) {
    return posix_timer_delete(id);
}

static u64 timeval_ns(const struct timeval* tv) {
    return tv->tv_sec >= INT64_MAX / NSEC_PER_SEC ? INT64_MAX
                                                  : tv->tv_sec * NSEC_PER_SEC + tv->tv_usec * NSEC_PER_USEC;
}

static bool valid_timeval(const struct timeval* tv) {
    return tv->tv_sec >= 0 && tv->tv_usec >= 0 && tv->tv_usec < 1000000;
}

static void read_itimer(int which, u64* value, u64* interval) {
    struct signal_struct* signal = current->signal;

    if (which == ITIMER_REAL) {
        u64 now = timer_ticks();
        u64 expires = signal->real_timer.expires;

        *interval = signal->real_incr;
        *value = !timer_pending(&signal->real_timer) ? 0 :
                 expires > now ? (expires - now) * NSEC_PER_TICK : NSEC_PER_USEC;
    } else {
        *value = signal->it[which - 1].value;
        *interval = signal->it[which - 1].interval;
    }
}

static void write_itimer(int which, u64 value, u64 interval) {
    struct signal_struct* signal = current->signal;

    if (which == ITIMER_REAL) {
        __atomic_store_n(&signal->real_incr, 0, __ATOMIC_RELEASE);
        del_timer_sync(&signal->real_timer);

        if (value) {
            __atomic_store_n(&signal->real_incr, interval, __ATOMIC_RELEASE);
            mod_timer(&signal->real_timer, timer_ticks() + ns_to_ticks(value));
        }
    } else {
        __atomic_store_n(&signal->it[which - 1].interval, interval, __ATOMIC_RELAXED);
        __atomic_store_n(&signal->it[which - 1].value, value, __ATOMIC_RELAXED);
    }
}

static i64 put_itimer(struct itimerval* user, u64 value, u64 interval) {
    struct itimerval it = { ns_to_timeval(interval), ns_to_timeval(value) };

    return put_user_words(user, &it, 4);
}

SYSCALL_DEFINE2(getitimer, int, which, struct itimerval*, user) {
    u64 value, interval;

    if (which < ITIMER_REAL || which > ITIMER_PROF) return -EINVAL;

    read_itimer(which, &value, &interval);

    return put_itimer(user, value, interval);
}

SYSCALL_DEFINE3(setitimer, int, which, const struct itimerval*, user, struct itimerval*, old) {
    struct itimerval it = { { 0 } };
    u64 value, interval;

    if (which < ITIMER_REAL || which > ITIMER_PROF) return -EINVAL;
    if (user && get_user_longs(&it, user, 4)) return -EFAULT;
    if (!valid_timeval(&it.it_value) || !valid_timeval(&it.it_interval)) return -EINVAL;

    read_itimer(which, &value, &interval);
    write_itimer(which, timeval_ns(&it.it_value), timeval_ns(&it.it_interval));

    return old ? put_itimer(old, value, interval) : 0;
}

SYSCALL_DEFINE1(alarm, u32, seconds) {
    u64 value, interval;

    read_itimer(ITIMER_REAL, &value, &interval);
    write_itimer(ITIMER_REAL, seconds * NSEC_PER_SEC, 0);

    // Never say that no alarm was set if there was one
    u64 left = value / NSEC_PER_SEC;

    if ((!left && value) || value % NSEC_PER_SEC >= NSEC_PER_SEC / 2)
        left++;

    return left;
}

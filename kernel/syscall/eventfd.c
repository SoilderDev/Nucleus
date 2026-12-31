#include <nucleus/fs/eventfd.h>
#include <nucleus/fs/eventpoll.h>
#include <nucleus/fs/signalfd.h>
#include "internal.h"

#define NO_DEADLINE (~0ULL)

SYSCALL_DEFINE1(eventfd, u32, count) {
    return do_eventfd(count, 0);
}

SYSCALL_DEFINE2(eventfd2, u32, count, int, flags) {
    return do_eventfd(count, flags);
}

static i64 make_signalfd(int fd, const sigset_t* user, usize size, int flags) {
    sigset_t set;

    if (size != sizeof(set)) return -EINVAL;

    return get_user(set, user) ? -EFAULT : do_signalfd(fd, set, flags);
}

SYSCALL_DEFINE3(signalfd, int, fd, const sigset_t*, user, usize, size) {
    return make_signalfd(fd, user, size, 0);
}

SYSCALL_DEFINE4(signalfd4, int, fd, const sigset_t*, user, usize, size, int, flags) {
    return make_signalfd(fd, user, size, flags);
}

struct itimerspec {
    struct timespec it_interval;
    struct timespec it_value;
};

static i64 put_itimerspec(struct itimerspec* user, const struct itimer_ns* time) {
    return put_timespec_ns(&user->it_interval, time->interval) || put_timespec_ns(next_timespec(&user->it_interval), time->value)
               ? -EFAULT : 0;
}

SYSCALL_DEFINE2(timerfd_create, int, clock, int, flags) {
    return do_timerfd_create(clock, flags);
}

SYSCALL_DEFINE4(timerfd_settime, int, fd, int, flags, const struct itimerspec*, user, struct itimerspec*, user_old) {
    struct itimer_ns time, old;
    int error = get_timespec_ns(&user->it_interval, &time.interval);

    if (!error)
        error = get_timespec_ns(next_timespec(&user->it_interval), &time.value);

    if (!error)
        error = do_timerfd_settime(fd, flags, &time, &old);

    return error ? error : user_old ? put_itimerspec(user_old, &old) : 0;
}

SYSCALL_DEFINE2(timerfd_gettime, int, fd, struct itimerspec*, user) {
    struct itimer_ns time;
    int error = do_timerfd_gettime(fd, &time);

    return error ? error : put_itimerspec(user, &time);
}

SYSCALL_DEFINE1(epoll_create, int, size) {
    return size > 0 ? do_epoll_create(0) : -EINVAL;
}

SYSCALL_DEFINE1(epoll_create1, int, flags) {
    return do_epoll_create(flags);
}

SYSCALL_DEFINE4(epoll_ctl, int, epfd, int, op, int, fd, struct epoll_event*, user) {
    struct epoll_event event;

    if (op != EPOLL_CTL_DEL && copy_from_user(&event, user, sizeof(event))) return -EFAULT;

    return do_epoll_ctl(epfd, op, fd, op == EPOLL_CTL_DEL ? NULL : &event);
}

static u64 deadline_of(u64 ns) {
    u64 now = ktime_get_ns();

    return !ns ? 0 : ns < INT64_MAX - now ? now + ns : NO_DEADLINE;
}

static u64 deadline_of_ms(int timeout) {
    return timeout < 0 ? NO_DEADLINE : deadline_of(timeout * 1000000ULL);
}

SYSCALL_DEFINE4(epoll_wait, int, epfd, struct epoll_event*, user, int, max, int, timeout) {
    return do_epoll_wait(epfd, user, max, deadline_of_ms(timeout));
}

static i64 masked_wait(int epfd, struct epoll_event* user, int max, u64 deadline, const sigset_t* mask, usize size) {
    sigset_t set;

    if (mask) {
        if (size != sizeof(set)) return -EINVAL;
        if (get_user(set, mask)) return -EFAULT;

        set_user_sigmask(set);
    }

    i64 result = do_epoll_wait(epfd, user, max, deadline);

    // A handler still has to run with the temporary mask
    if (result != -EINTR)
        restore_saved_sigmask();

    return result;
}

SYSCALL_DEFINE6(epoll_pwait, int, epfd, struct epoll_event*, user, int, max, int, timeout,
                const sigset_t*, mask, usize, size) {
    return masked_wait(epfd, user, max, deadline_of_ms(timeout), mask, size);
}

SYSCALL_DEFINE6(epoll_pwait2, int, epfd, struct epoll_event*, user, int, max, const struct timespec*, timeout,
                const sigset_t*, mask, usize, size) {
    u64 ns;

    if (timeout) {
        int error = get_timespec_ns(timeout, &ns);
        if (error) return error;
    }

    return masked_wait(epfd, user, max, timeout ? deadline_of(ns) : NO_DEADLINE, mask, size);
}

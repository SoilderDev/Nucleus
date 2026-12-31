#include "internal.h"

#define FD_WORDS (VFS_MAX_FDS / 64)

#define POLL_READ   (POLLIN | POLLRDNORM | POLLHUP | POLLERR)
#define POLL_WRITE  (POLLOUT | POLLWRNORM | POLLERR)
#define POLL_EXCEPT POLLPRI

#define NO_TIMEOUT (~0ULL)

// Timeouts are kept as an absolute time in ns, so that they survive a restart
static u64 deadline_after(u64 ns) {
    u64 now = ktime_get_ns();

    return ns < INT64_MAX - now ? now + ns : NO_TIMEOUT;
}

static int poll_until(pollfd_t* fds, usize count, u64 deadline) {
    if (deadline == NO_TIMEOUT) return vfs_poll(fds, count, -1);

    for (;;) {
        u64 now = ktime_get_ns();
        int ready = vfs_poll(fds, count, now < deadline ? (i64)((deadline - now + 999999) / 1000000) : 0);

        // The first tick can be a short one
        if (ready || ktime_get_ns() >= deadline) return ready;
    }
}

static i64 do_poll(pollfd_t* user, u32 count, u64 deadline) {
    if (count > rlimit(RLIMIT_NOFILE) || count > VFS_MAX_FDS) return -EINVAL;

    pollfd_t* fds = NULL;

    if (count) {
        fds = kmalloc(count * sizeof(*fds));
        if (!fds) return -ENOMEM;

        if (copy_from_user(fds, user, count * sizeof(*fds))) {
            kfree(fds);
            return -EFAULT;
        }
    }

    i64 result = poll_until(fds, count, deadline);

    // Only revents belongs to the kernel
    for (u32 i = 0; i < count && result >= 0; i++) {
        if (put_user(fds[i].revents, &user[i].revents))
            result = -EFAULT;
    }

    kfree(fds);

    return result;
}

static i64 restart_poll(struct restart_block* block) {
    i64 result = do_poll((pollfd_t*)block->args[0], block->args[1], block->args[2]);

    if (result != -ERESTARTSYS) return result;

    block->fn = restart_poll;

    return -ERESTART_RESTARTBLOCK;
}

SYSCALL_DEFINE3(poll, pollfd_t*, fds, u32, count, int, timeout) {
    u64 deadline = timeout < 0 ? NO_TIMEOUT : deadline_after(timeout * 1000000ULL);
    struct restart_block* block = &current->restart_block;

    block->args[0] = (u64)fds;
    block->args[1] = count;
    block->args[2] = deadline;

    return restart_poll(block);
}

static int install_sigmask(const sigset_t* user, usize size) {
    sigset_t mask;

    if (!user) return 0;
    if (size != sizeof(mask)) return -EINVAL;
    if (get_user(mask, user)) return -EFAULT;

    set_user_sigmask(mask);

    return 0;
}

static u64 time_left(u64 deadline) {
    u64 now = ktime_get_ns();

    return now < deadline ? deadline - now : 0;
}

// After a signal, the handler runs with the temporary mask, and the original
// one comes back when it returns
static i64 finish_sigmask(i64 result) {
    if (result == -ERESTARTSYS) return -ERESTARTNOHAND;

    restore_saved_sigmask();

    return result;
}

SYSCALL_DEFINE5(ppoll, pollfd_t*, fds, u32, count, struct timespec*, timeout, const sigset_t*, mask, usize, size) {
    u64 deadline = NO_TIMEOUT;
    u64 ns;

    if (timeout) {
        int error = get_timespec_ns(timeout, &ns);
        if (error) return error;

        deadline = deadline_after(ns);
    }

    int error = install_sigmask(mask, size);
    if (error) return error;

    i64 result = finish_sigmask(do_poll(fds, count, deadline));

    if (timeout && deadline != NO_TIMEOUT && put_timespec_ns(timeout, time_left(deadline)) &&
        result == -ERESTARTNOHAND)
        result = -EINTR;

    return result;
}

struct fd_sets {
    u64 in[3][FD_WORDS];
    pollfd_t fds[VFS_MAX_FDS];
};

static int read_sets(struct fd_sets* sets, u64* const user[3], int nfds) {
    usize bytes = (nfds + 63) / 64 * sizeof(u64);

    for (int i = 0; i < 3; i++) {
        if (user[i] && copy_from_user(sets->in[i], user[i], bytes)) return -EFAULT;
    }

    return 0;
}

static i64 do_select(int nfds, u64* const user[3], u64 deadline) {
    static const short events[3] = { POLL_READ, POLL_WRITE, POLL_EXCEPT };

    if (nfds < 0) return -EINVAL;

    if (nfds > VFS_MAX_FDS)
        nfds = VFS_MAX_FDS;

    struct fd_sets* sets = kzalloc(sizeof(*sets));
    if (!sets) return -ENOMEM;

    i64 result = read_sets(sets, user, nfds);
    usize count = 0;

    for (int fd = 0; fd < nfds && !result; fd++) {
        short wanted = 0;

        for (int i = 0; i < 3; i++) {
            if (sets->in[i][fd / 64] & (1ULL << (fd % 64)))
                wanted |= events[i];
        }

        if (!wanted)
            continue;

        struct file* file = fget(fd);

        if (!file)
            result = -EBADF;

        fput(file);
        sets->fds[count].fd = fd;
        sets->fds[count++].events = wanted;
    }

    if (!result)
        result = poll_until(sets->fds, count, deadline);

    if (result >= 0) {
        u64 (*out)[FD_WORDS] = kzalloc(sizeof(sets->in));
        usize bytes = (nfds + 63) / 64 * sizeof(u64);

        result = out ? 0 : -ENOMEM;

        for (usize n = 0; n < count && out; n++) {
            pollfd_t* p = &sets->fds[n];
            u64 bit = 1ULL << (p->fd % 64);

            for (int i = 0; i < 3; i++) {
                if ((sets->in[i][p->fd / 64] & bit) && (p->revents & events[i])) {
                    out[i][p->fd / 64] |= bit;
                    result++;
                }
            }
        }

        for (int i = 0; i < 3 && out; i++) {
            if (user[i] && copy_to_user(user[i], out[i], bytes))
                result = -EFAULT;
        }

        kfree(out);
    }

    kfree(sets);

    return result;
}

SYSCALL_DEFINE5(select, int, nfds, u64*, in, u64*, out, u64*, except, struct timeval*, timeout) {
    u64* const user[3] = { in, out, except };
    u64 deadline = NO_TIMEOUT;

    if (timeout) {
        struct timeval tv;

        if (get_user_longs(&tv, timeout, 2)) return -EFAULT;
        if (tv.tv_sec < 0 || tv.tv_usec < 0) return -EINVAL;

        if (tv.tv_sec < INT64_MAX / NSEC_PER_SEC / 2 && tv.tv_usec < INT64_MAX / NSEC_PER_USEC / 2)
            deadline = deadline_after(tv.tv_sec * NSEC_PER_SEC + tv.tv_usec * NSEC_PER_USEC);
    }

    i64 result = do_select(nfds, user, deadline);

    if (result == -ERESTARTSYS)
        result = -ERESTARTNOHAND;

    if (timeout && deadline != NO_TIMEOUT) {
        struct timeval left = ns_to_timeval(time_left(deadline));

        if (put_user_words(timeout, &left, 2) && result == -ERESTARTNOHAND)
            result = -EINTR;
    }

    return result;
}

// The last argument points to a pair, as there is no seventh register
SYSCALL_DEFINE6(pselect6, int, nfds, u64*, in, u64*, out, u64*, except, struct timespec*, timeout, void*, sig) {
    u64* const user[3] = { in, out, except };
    u64 deadline = NO_TIMEOUT;
    struct { const sigset_t* mask; usize size; } arg = { NULL, 0 };
    u64 ns;

    if (sig && get_user_words(&arg, sig, 2)) return -EFAULT;

    if (timeout) {
        int error = get_timespec_ns(timeout, &ns);
        if (error) return error;

        deadline = deadline_after(ns);
    }

    int error = install_sigmask(arg.mask, arg.size);
    if (error) return error;

    i64 result = finish_sigmask(do_select(nfds, user, deadline));

    if (timeout && deadline != NO_TIMEOUT && put_timespec_ns(timeout, time_left(deadline)) &&
        result == -ERESTARTNOHAND)
        result = -EINTR;

    return result;
}

#include <nucleus/kernel.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/fs/signalfd.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>

// Signals that are read from a file instead of running a handler. It gives the signals of whoever
// reads it, not of whoever has created it.

struct signalfd {
    sigset_t set;
};

// One for all of them. There are few, and a process can be gone long before the epoll that
// watches its signals.
static DECLARE_WAIT_QUEUE_HEAD(readers);

void signalfd_notify(void) {
    wake_up_poll(&readers, POLLIN | POLLRDNORM);
}

static sigset_t wanted(const struct signalfd* ctx) {
    return __atomic_load_n(&ctx->set, __ATOMIC_ACQUIRE);
}

static bool any_pending(const struct signalfd* ctx) {
    u64 flags = lock_acquire_irqsave(&current->sighand->siglock);
    sigset_t pending = current->pending.signal | current->signal->shared_pending.signal;

    lock_release_irqrestore(&current->sighand->siglock, flags);

    return pending & wanted(ctx);
}

static void fill(struct signalfd_siginfo* out, const siginfo_t* info) {
    *out = (struct signalfd_siginfo) {
        .ssi_signo = info->si_signo, .ssi_errno = info->si_errno, .ssi_code = info->si_code,
    };

    if (info->si_code == SI_KERNEL) return;

    if (info->si_code > 0 && (sigmask(info->si_signo) & (sigmask(SIGSEGV) | sigmask(SIGBUS) | sigmask(SIGILL) |
                                                         sigmask(SIGFPE) | sigmask(SIGTRAP)))) {
        out->ssi_addr = (u64)info->si_addr;
        return;
    }

    out->ssi_pid = info->si_pid;
    out->ssi_uid = info->si_uid;

    if (info->si_code > 0 && info->si_signo == SIGCHLD) {
        out->ssi_status = info->si_status;
        out->ssi_utime = info->si_utime;
        out->ssi_stime = info->si_stime;
    } else if (info->si_code < 0) {
        out->ssi_ptr = (u64)info->si_value.sival_ptr;
        out->ssi_int = info->si_value.sival_int;
    }
}

static ssize_t signalfd_read(struct file* file, void* buf, usize size, off_t* pos) {
    struct signalfd* ctx = file->private_data;
    struct signalfd_siginfo* out = buf;
    usize count = size / sizeof(*out), done = 0;

    (void)pos;

    if (!count) return -EINVAL;

    while (done < count) {
        siginfo_t info;

        if (dequeue_signal(~wanted(ctx), &info)) {
            fill(&out[done++], &info);
            continue;
        }

        if (done) break;
        if (file->flags & O_NONBLOCK) return -EAGAIN;

        int error = wait_event_interruptible(readers, any_pending(ctx));

        if (error) return error;
    }

    return done * sizeof(*out);
}

static short signalfd_poll(struct file* file, poll_table_t* table) {
    poll_wait(file, &readers, table);

    return any_pending(file->private_data) ? POLLIN : 0;
}

static void signalfd_release(struct inode* inode, struct file* file) {
    (void)inode;
    kfree(file->private_data);
}

static void signalfd_show(struct seq_file* m, struct file* file) {
    seq_printf(m, "sigmask:\t%016llx\n", wanted(file->private_data));
}

static const struct file_operations signalfd_fops = {
    .read = signalfd_read, .poll = signalfd_poll, .release = signalfd_release, .show_fdinfo = signalfd_show,
};

int do_signalfd(int fd, sigset_t set, int flags) {
    if (flags & ~(SFD_CLOEXEC | SFD_NONBLOCK)) return -EINVAL;

    set &= ~(sigmask(SIGKILL) | sigmask(SIGSTOP));

    if (fd != -1) {
        struct file* file = fget(fd);

        if (!file) return -EBADF;

        bool ours = file->f_op == &signalfd_fops;

        if (ours)
            __atomic_store_n(&((struct signalfd*)file->private_data)->set, set, __ATOMIC_RELEASE);

        fput(file);
        signalfd_notify();

        return ours ? fd : -EINVAL;
    }

    struct signalfd* ctx = kzalloc(sizeof(*ctx));

    if (!ctx) return -ENOMEM;

    ctx->set = set;
    fd = anon_inode_getfd("signalfd", &signalfd_fops, ctx, O_RDWR | flags);

    if (fd < 0)
        kfree(ctx);

    return fd;
}

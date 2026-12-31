#include <nucleus/proc/pidfd.h>
#include "internal.h"

static void user_siginfo(siginfo_t* info, int sig, int code) {
    memset(info, 0, sizeof(*info));
    info->si_signo = sig;
    info->si_code = code;
    info->si_pid = pid_vnr(current->tgid);
    info->si_uid = from_kuid_munged(current->cred.user_ns, current->cred.uid);
}

static bool may_signal(struct task_struct* task, int sig) {
    struct cred* self = &current->cred;
    struct cred* cred = &task->cred;

    return ns_capable(cred->user_ns, CAP_KILL) || self->euid == cred->suid || self->euid == cred->uid ||
           self->uid == cred->suid || self->uid == cred->uid ||
           (sig == SIGCONT && task->signal->session == current->signal->session);
}

// Signal 0 only checks. The caller holds tasklist_lock.
static int signal_task(struct task_struct* task, int sig, const siginfo_t* info, bool group) {
    if (!may_signal(task, sig)) return -EPERM;

    if (!sig) return 0;

    siginfo_t copy = *info;

    // The receiver has to understand who it was
    if (task->pid_ns != current->pid_ns)
        copy.si_pid = pid_nr_ns(current->tgid, task->pid_ns);

    if (task->cred.user_ns != current->cred.user_ns)
        copy.si_uid = from_kuid_munged(task->cred.user_ns, current->cred.uid);

    return send_sig_info(sig, &copy, task, group);
}

static i64 kill_many(pid_t pid, int sig, const siginfo_t* info) {
    pid_t pgrp = pid ? vpid_to_pid(-pid) : current->signal->pgrp;
    struct task_struct* p;
    i64 result = -ESRCH;

    for_each_process(p) {
        if (pid == -1 ? pid_vnr(p->pid) <= 1 || p == current->group_leader : p->signal->pgrp != pgrp) continue;
        if (p->flags & PF_KTHREAD) continue;

        int error = signal_task(p, sig, info, true);

        // One success is enough
        if (!error || result == -ESRCH)
            result = error;
    }

    return result;
}

SYSCALL_DEFINE2(kill, pid_t, pid, int, sig) {
    siginfo_t info;

    if (sig < 0 || sig > NSIG) return -EINVAL;
    if (pid == -0x7FFFFFFF - 1) return -ESRCH;

    user_siginfo(&info, sig, SI_USER);

    i64 result;
    u64 flags = lock_acquire_irqsave(&tasklist_lock);

    if (pid > 0) {
        struct task_struct* task = find_task_by_vpid(pid);
        result = task ? signal_task(task, sig, &info, true) : -ESRCH;
    } else {
        result = kill_many(pid, sig, &info);
    }

    lock_release_irqrestore(&tasklist_lock, flags);

    return result;
}

// tgid 0 stands for any
static i64 signal_thread(pid_t tgid, pid_t pid, int sig, const siginfo_t* info) {
    if (sig < 0 || sig > NSIG) return -EINVAL;

    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    struct task_struct* task = find_task_by_vpid(pid);
    i64 result = task && (!tgid || task->tgid == vpid_to_pid(tgid)) ? signal_task(task, sig, info, false) : -ESRCH;

    lock_release_irqrestore(&tasklist_lock, flags);

    return result;
}

SYSCALL_DEFINE3(tgkill, pid_t, tgid, pid_t, pid, int, sig) {
    siginfo_t info;

    if (tgid <= 0 || pid <= 0) return -EINVAL;

    user_siginfo(&info, sig, SI_TKILL);

    return signal_thread(tgid, pid, sig, &info);
}

SYSCALL_DEFINE2(tkill, pid_t, pid, int, sig) {
    siginfo_t info;

    if (pid <= 0) return -EINVAL;

    user_siginfo(&info, sig, SI_TKILL);

    return signal_thread(0, pid, sig, &info);
}

// Programs must not pretend that a signal comes from the kernel or kill()
static int get_siginfo(siginfo_t* info, const siginfo_t* user, int sig, pid_t pid) {
    if (get_user_siginfo(info, user)) return -EFAULT;
    if ((info->si_code >= 0 || info->si_code == SI_TKILL) && pid != pid_vnr(current->tgid)) return -EPERM;

    info->si_signo = sig;

    return 0;
}

SYSCALL_DEFINE4(pidfd_send_signal, int, pidfd, int, sig, const siginfo_t*, user, u32, options) {
    siginfo_t info;

    if (options) return -EINVAL;

    struct file* file = fget(pidfd);
    struct signal_struct* signal = file ? pidfd_process(file) : NULL;
    i64 result = signal ? 0 : -EBADF;

    if (result) {
        fput(file);
        return result;
    }

    user_siginfo(&info, sig, SI_USER);

    if (user) {
        if (get_user_siginfo(&info, user))
            result = -EFAULT;
        else if (info.si_signo != sig)
            result = -EINVAL;
        else if ((info.si_code >= 0 || info.si_code == SI_TKILL) && signal != current->signal)
            result = -EPERM;
    }

    if (!result && (sig < 0 || sig > NSIG))
        result = -EINVAL;

    if (!result) {
        u64 flags = lock_acquire_irqsave(&tasklist_lock);
        struct task_struct* task = signal->leader;

        result = !task ? -ESRCH : !pid_vnr(task->pid) ? -EINVAL : signal_task(task, sig, &info, true);
        lock_release_irqrestore(&tasklist_lock, flags);
    }

    fput(file);

    return result;
}

SYSCALL_DEFINE3(rt_sigqueueinfo, pid_t, pid, int, sig, const siginfo_t*, user) {
    siginfo_t info;
    int error = get_siginfo(&info, user, sig, pid);

    if (error) return error;
    if (sig < 0 || sig > NSIG) return -EINVAL;

    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    struct task_struct* task = find_task_by_vpid(pid);
    i64 result = task ? signal_task(task, sig, &info, true) : -ESRCH;

    lock_release_irqrestore(&tasklist_lock, flags);

    return result;
}

SYSCALL_DEFINE4(rt_tgsigqueueinfo, pid_t, tgid, pid_t, pid, int, sig, const siginfo_t*, user) {
    siginfo_t info;
    int error = get_siginfo(&info, user, sig, tgid);

    if (error) return error;
    if (tgid <= 0 || pid <= 0) return -EINVAL;

    return signal_thread(tgid, pid, sig, &info);
}

SYSCALL_DEFINE4(rt_sigaction, int, sig, const struct sigaction*, action, struct sigaction*, old, usize, size) {
    struct sigaction new_action, old_action;
    usize word = in_ia32_syscall() ? sizeof(u32) : sizeof(u64);

    if (size != sizeof(sigset_t)) return -EINVAL;
    // The mask is last, and has the same size in all programs
    const sigset_t* mask = action ? (const sigset_t*)((const u8*)action + 3 * word) : NULL;

    if (action && (get_user_words(&new_action, action, 3) || get_user(new_action.sa_mask, mask))) return -EFAULT;

    int result = do_sigaction(sig, action ? &new_action : NULL, &old_action);

    if (!result && old && (put_user_words(old, &old_action, 3) ||
                           copy_to_user((u8*)old + 3 * word, &old_action.sa_mask, sizeof(sigset_t)))) return -EFAULT;

    return result;
}

SYSCALL_DEFINE4(rt_sigprocmask, int, how, const sigset_t*, set, sigset_t*, old, usize, size) {
    sigset_t previous = current->blocked;
    sigset_t value;

    if (size != sizeof(sigset_t)) return -EINVAL;

    if (set) {
        if (get_user(value, set)) return -EFAULT;

        switch (how) {
        case SIG_BLOCK:
            value |= previous;
            break;
        case SIG_UNBLOCK:
            value = previous & ~value;
            break;
        case SIG_SETMASK:
            break;
        default:
            return -EINVAL;
        }

        set_current_blocked(value);
    }

    return old && put_user(previous, old) ? -EFAULT : 0;
}

SYSCALL_DEFINE2(rt_sigpending, void*, user, usize, size) {
    if (size > sizeof(sigset_t)) return -EINVAL;

    u64 flags = lock_acquire_irqsave(&current->sighand->siglock);
    sigset_t set = (current->pending.signal | current->signal->shared_pending.signal) & current->blocked;

    lock_release_irqrestore(&current->sighand->siglock, flags);

    return copy_to_user(user, &set, size) ? -EFAULT : 0;
}

SYSCALL_DEFINE4(rt_sigtimedwait, const sigset_t*, user_set, siginfo_t*, user_info,
                const struct timespec*, timeout, usize, size) {
    sigset_t set;
    siginfo_t info;
    u64 ns;
    u64 ticks = SCHEDULE_FOREVER;

    if (size != sizeof(set)) return -EINVAL;
    if (get_user(set, user_set)) return -EFAULT;

    if (timeout) {
        int error = get_timespec_ns(timeout, &ns);
        if (error) return error;

        ticks = ns_to_ticks(ns);
    }

    int sig = do_sigtimedwait(set, &info, ticks);

    if (sig > 0 && user_info && put_siginfo(user_info, &info)) return -EFAULT;

    return sig;
}

static i64 wait_for_signal(void) {
    for (;;) {
        set_current_state(TASK_INTERRUPTIBLE);

        if (signal_pending(current)) break;

        schedule();
    }

    set_current_state(TASK_RUNNING);

    return -ERESTARTNOHAND;
}

SYSCALL_DEFINE2(rt_sigsuspend, const sigset_t*, user, usize, size) {
    sigset_t set;

    if (size != sizeof(set)) return -EINVAL;
    if (get_user(set, user)) return -EFAULT;

    set_user_sigmask(set);

    return wait_for_signal();
}

SYSCALL_DEFINE0(pause) {
    return wait_for_signal();
}

// Continues a call with a timeout after a stop, for the time that was left
SYSCALL_DEFINE0(restart_syscall) {
    struct restart_block* block = &current->restart_block;

    return block->fn ? block->fn(block) : -EINTR;
}

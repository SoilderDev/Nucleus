#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/proc/sched.h>
#include <nucleus/tty/tty.h>
#include <nucleus/uaccess.h>

// Controlling terminals. A session can have one, whose foreground process group
// may read and gets the signals of the keyboard. tasklist_lock protects
// signal->tty and the session and group of a terminal.

struct tty_struct* get_current_tty(void) {
    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    struct tty_struct* tty = current->signal->tty;

    if (tty)
        tty_get(tty);

    lock_release_irqrestore(&tasklist_lock, flags);

    return tty;
}

void session_clear_tty(pid_t session) {
    struct task_struct* p;

    if (!session) return;

    for_each_process(p) {
        if (p->signal->session == session && p->signal->tty) {
            tty_put(p->signal->tty);
            p->signal->tty = NULL;
        }
    }
}

static void set_tty_locked(struct tty_struct* tty) {
    struct signal_struct* signal = current->signal;

    tty_put(signal->tty);
    signal->tty = tty_get(tty);
    tty->session = signal->session;
    tty->pgrp = signal->pgrp;
}

void tty_open_proc_set_tty(struct file* file, struct tty_struct* tty) {
    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    struct signal_struct* signal = current->signal;

    // Only a file that can be read counts, or a write-only open could take a
    // terminal that the process has no right to
    if (signal->session == current->tgid && !signal->tty && !tty->session && (file->flags & O_ACCMODE) != O_WRONLY)
        set_tty_locked(tty);

    lock_release_irqrestore(&tasklist_lock, flags);
}

static bool sig_blocked_or_ignored(int sig) {
    return (current->blocked & sigmask(sig)) || current->sighand->action[sig - 1].sa_handler == SIG_IGN;
}

// Stops a background process that wants to use its terminal
int tty_check_change(struct tty_struct* tty, int sig) {
    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    struct signal_struct* signal = current->signal;
    pid_t pgrp = signal->pgrp;
    bool background = signal->tty == tty && tty->pgrp && tty->pgrp != pgrp;
    bool orphaned = background && is_orphaned_pgrp(pgrp, NULL);

    lock_release_irqrestore(&tasklist_lock, flags);

    if (!background) return 0;

    if (sig_blocked_or_ignored(sig)) return sig == SIGTTIN ? -EIO : 0;
    if (orphaned) return -EIO;

    signal_pgrp(pgrp, sig);
    current->sigpending = true;

    return -ERESTARTSYS;
}

static int set_controlling_tty(struct tty_struct* tty, struct file* file, bool steal) {
    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    struct signal_struct* signal = current->signal;
    int result = 0;

    if (signal->session == current->tgid && tty->session == signal->session) {
        // It is already
    } else if (signal->session != current->tgid || signal->tty) {
        result = -EPERM;
    } else if (tty->session && !(steal && capable(CAP_SYS_ADMIN))) {
        result = -EPERM;
    } else if ((file->flags & O_ACCMODE) == O_WRONLY && !capable(CAP_SYS_ADMIN)) {
        result = -EPERM;
    } else {
        session_clear_tty(tty->session);
        set_tty_locked(tty);
    }

    lock_release_irqrestore(&tasklist_lock, flags);

    return result;
}

static struct task_struct* find_in_group(pid_t pgrp) {
    struct task_struct* p;

    for_each_process(p) {
        if (p->signal->pgrp == pgrp)
            return p;
    }

    return NULL;
}

static int set_foreground_group(struct tty_struct* tty, struct tty_struct* real, pid_t* arg) {
    pid_t pgrp;
    int result = tty_check_change(real, SIGTTOU);

    if (result) return result == -EIO ? -ENOTTY : result;
    if (get_user(pgrp, arg)) return -EFAULT;
    if (pgrp < 0) return -EINVAL;

    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    struct signal_struct* signal = current->signal;

    if (!signal->tty || (tty == real && signal->tty != real) || real->session != signal->session) {
        result = -ENOTTY;
    } else {
        struct task_struct* p = find_in_group(pgrp = vpid_to_pid(pgrp));

        if (!p)
            result = -ESRCH;
        else if (p->signal->session != signal->session)
            result = -EPERM;
        else
            real->pgrp = pgrp;
    }

    lock_release_irqrestore(&tasklist_lock, flags);

    return result;
}

int tty_jobctl_ioctl(struct tty_struct* tty, struct tty_struct* real, struct file* file, u32 cmd, void* arg) {
    u64 flags;
    bool mine;
    pid_t value;

    switch (cmd) {
    case TIOCSCTTY:
        return set_controlling_tty(real, file, (u64)arg == 1);
    case TIOCNOTTY:
        if (current->signal->tty != tty) return -ENOTTY;

        disassociate_ctty(false);
        return 0;
    case TIOCSPGRP:
        return set_foreground_group(tty, real, arg);
    case TIOCGPGRP:
    case TIOCGSID:
        flags = lock_acquire_irqsave(&tasklist_lock);
        mine = tty != real || current->signal->tty == real;
        value = cmd == TIOCGSID ? real->session : real->pgrp;
        lock_release_irqrestore(&tasklist_lock, flags);

        if (!mine || (cmd == TIOCGSID && !value)) return -ENOTTY;

        return put_user(pid_vnr(value), (pid_t*)arg);
    default:
        return -ENOIOCTLCMD;
    }
}

static void signal_leader(struct task_struct* leader) {
    siginfo_t info = { .si_signo = SIGHUP, .si_code = SI_KERNEL };

    send_sig_info(SIGHUP, &info, leader, true);
    info.si_signo = SIGCONT;
    send_sig_info(SIGCONT, &info, leader, true);
}

// The terminal is gone: tells the leader of the session. The foreground group
// hears of it when the leader exits.
void tty_signal_session(struct tty_struct* tty) {
    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    pid_t session = tty->session;
    struct task_struct* p;

    if (session) {
        for_each_process(p) {
            if (p->signal->session == session && p->tgid == session && !p->exit_state)
                signal_leader(p);
        }

        session_clear_tty(session);
    }

    tty->session = tty->pgrp = 0;
    lock_release_irqrestore(&tasklist_lock, flags);
}

// Gives up the controlling terminal. If the leader of a session does, or exits,
// everybody in the session loses it.
void disassociate_ctty(bool exiting) {
    struct tty_struct* tty = get_current_tty();
    bool leader = current->signal->session == current->tgid;

    if (leader && tty) {
        pid_t pgrp = __atomic_load_n(&tty->pgrp, __ATOMIC_ACQUIRE);

        if (exiting && !tty->driver->is_pty)
            tty_hangup(tty);

        signal_pgrp(pgrp, SIGHUP);

        if (!exiting)
            signal_pgrp(pgrp, SIGCONT);
    }

    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    struct tty_struct* old = current->signal->tty;

    if (leader) {
        if (tty && tty->session == current->signal->session)
            tty->session = tty->pgrp = 0;

        session_clear_tty(current->signal->session);
    } else {
        current->signal->tty = NULL;
        tty_put(old);
    }

    lock_release_irqrestore(&tasklist_lock, flags);
    tty_put(tty);
}

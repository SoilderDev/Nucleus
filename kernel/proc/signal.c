#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/string.h>
#include <nucleus/fs/signalfd.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/posix_timer.h>
#include <nucleus/proc/ptrace.h>
#include <nucleus/proc/sched.h>
#include "internal.h"

#define STOP_SIGNALS (sigmask(SIGSTOP) | sigmask(SIGTSTP) | sigmask(SIGTTIN) | sigmask(SIGTTOU))
#define IGNORED_SIGNALS (sigmask(SIGCONT) | sigmask(SIGCHLD) | sigmask(SIGWINCH) | sigmask(SIGURG))
#define KERNEL_ONLY (sigmask(SIGKILL) | sigmask(SIGSTOP))
#define SYNCHRONOUS (sigmask(SIGSEGV) | sigmask(SIGBUS) | sigmask(SIGILL) | sigmask(SIGTRAP) | \
                     sigmask(SIGFPE) | sigmask(SIGSYS))

struct sigqueue {
    struct list_head node;
    siginfo_t info;
};

void init_sigpending(struct sigpending* pending) {
    INIT_LIST_HEAD(&pending->queue);
    pending->signal = 0;
}

static void remove_signals(struct sigpending* pending, sigset_t set) {
    struct sigqueue* entry;
    struct sigqueue* next;

    if (!(pending->signal & set)) return;

    pending->signal &= ~set;

    list_for_each_entry_safe(entry, next, &pending->queue, node) {
        if (set & sigmask(entry->info.si_signo)) {
            list_del(&entry->node);
            kfree(entry);
        }
    }
}

void flush_sigqueue(struct sigpending* pending) {
    remove_signals(pending, ~0ULL);
}

// On exec, handlers cannot survive but ignored signals stay ignored
void flush_signal_handlers(struct task_struct* task, bool force_default) {
    for (int i = 0; i < NSIG; i++) {
        struct sigaction* action = &task->sighand->action[i];

        if (force_default || action->sa_handler != SIG_IGN)
            action->sa_handler = SIG_DFL;

        action->sa_flags = 0;
        action->sa_restorer = 0;
        action->sa_mask = 0;
    }
}

static bool has_pending(struct task_struct* task) {
    return ((task->pending.signal | task->signal->shared_pending.signal) & ~task->blocked) ||
           task->stop_pending || task->trap_stop || task->trap_notify || (task->signal->flags & SIGNAL_GROUP_EXIT);
}

void recalc_sigpending_locked(void) {
    current->sigpending = has_pending(current);
}

void recalc_sigpending(void) {
    u64 flags = lock_acquire_irqsave(&current->sighand->siglock);
    recalc_sigpending_locked();
    lock_release_irqrestore(&current->sighand->siglock, flags);
}

static void signal_wake_up(struct task_struct* task, u32 extra) {
    __atomic_store_n(&task->sigpending, true, __ATOMIC_SEQ_CST);

    // A running task notices when it leaves the kernel, for which it has to
    // enter it first
    if (!try_to_wake_up(task, TASK_INTERRUPTIBLE | extra))
        kick_process(task);
}

static bool sig_ignored(struct task_struct* task, int sig) {
    u64 handler = task->sighand->action[sig - 1].sa_handler;

    // A blocked signal may get a handler before it is unblocked
    if ((task->blocked | task->real_blocked) & sigmask(sig)) return false;

    // A tracer sees all signals
    if (task->tracer && sig != SIGKILL) return false;

    if ((task->signal->flags & SIGNAL_UNKILLABLE) && handler == SIG_DFL)
        return true;

    return handler == SIG_IGN || (handler == SIG_DFL && (IGNORED_SIGNALS & sigmask(sig)));
}

static bool sig_fatal(struct task_struct* task, int sig) {
    return task->sighand->action[sig - 1].sa_handler == SIG_DFL &&
           !((IGNORED_SIGNALS | STOP_SIGNALS) & sigmask(sig));
}

static bool wants_signal(struct task_struct* task, int sig) {
    if (task->flags & PF_EXITING) return false;
    if (sig == SIGKILL) return true;

    return !(task->blocked & sigmask(sig)) && !(task->state & (__TASK_STOPPED | __TASK_TRACED));
}

// Ends all threads of a process. siglock is held.
void wake_group_for_kill(struct task_struct* task) {
    struct task_struct* t;

    for_each_thread(task, t) {
        if (t->exit_state)
            continue;

        t->stop_pending = false;
        t->pending.signal |= sigmask(SIGKILL);
        signal_wake_up(t, TASK_WAKEKILL);
    }
}

// Picks a thread for a new signal and wakes it. siglock is held.
static void complete_signal(int sig, struct task_struct* task, bool group) {
    struct task_struct* target = NULL;
    struct signal_struct* signal = task->signal;

    if (wants_signal(task, sig)) {
        target = task;
    } else if (group) {
        struct task_struct* t;

        for_each_thread(task, t) {
            if (wants_signal(t, sig)) {
                target = t;
                break;
            }
        }
    }

    if (!target) return;

    // A fatal signal ends the process now, without waiting for the thread
    if (sig_fatal(task, sig) && !(signal->flags & (SIGNAL_GROUP_EXIT | SIGNAL_UNKILLABLE)) &&
        (sig == SIGKILL || (!target->tracer && !(target->real_blocked & sigmask(sig))))) {
        signal->flags = (signal->flags & SIGNAL_UNKILLABLE) | SIGNAL_GROUP_EXIT;
        signal->group_exit_code = sig;
        signal->group_stop_count = 0;
        wake_group_for_kill(task);
        return;
    }

    signal_wake_up(target, sig == SIGKILL ? TASK_WAKEKILL : 0);
}

// Tells a tracer that uses PTRACE_SEIZE about the start or end of a stop
static void trap_notify(struct task_struct* task) {
    task->trap_notify = true;
    signal_wake_up(task, task->listening ? __TASK_TRACED : 0);
}

// SIGCONT and stop signals cancel each other when they are sent. Returns
// whether the parent has to learn that the process continued.
static bool prepare_signal(int sig, struct task_struct* task) {
    struct signal_struct* signal = task->signal;
    struct task_struct* t;

    if (STOP_SIGNALS & sigmask(sig)) {
        remove_signals(&signal->shared_pending, sigmask(SIGCONT));

        for_each_thread(task, t)
            remove_signals(&t->pending, sigmask(SIGCONT));
    } else if (sig == SIGCONT) {
        bool stopped = signal->flags & SIGNAL_STOP_STOPPED;

        remove_signals(&signal->shared_pending, STOP_SIGNALS);
        signal->group_stop_count = 0;
        signal->stop_dequeued = false;

        for_each_thread(task, t) {
            remove_signals(&t->pending, STOP_SIGNALS);
            t->stop_pending = false;
            t->stop_signal = 0;

            if (t->ptrace_seized)
                trap_notify(t);
            else
                try_to_wake_up(t, __TASK_STOPPED);
        }

        if (stopped) {
            signal->flags = (signal->flags & ~SIGNAL_STOP_STOPPED) | SIGNAL_STOP_CONTINUED;
            signal->stop_code = 0;
        }

        return stopped;
    }

    return false;
}

// With tasklist_lock held, or for the current task
// Returns 1 if there is nothing new to take.
static int send_locked(int sig, const siginfo_t* info, struct task_struct* task, bool group, bool* continued) {
    // The first process of a namespace is safe from those inside, but not from us and those above
    if (sig == SIGKILL && task->pid_ns->level && (!info || !pid_nr_ns(current->tgid, task->pid_ns)))
        task->signal->flags &= ~SIGNAL_UNKILLABLE;

    *continued = prepare_signal(sig, task);

    if (task->signal->flags & SIGNAL_GROUP_EXIT) return 1;
    if (sig_ignored(task, sig)) return 1;

    struct sigpending* pending = group ? &task->signal->shared_pending : &task->pending;

    // Only real-time signals are queued more than once
    if (sig < SIGRTMIN && (pending->signal & sigmask(sig))) return 1;

    struct sigqueue* entry = kmalloc(sizeof(*entry));

    if (entry) {
        if (info) {
            entry->info = *info;
        } else {
            memset(&entry->info, 0, sizeof(entry->info));
            entry->info.si_code = SI_KERNEL;
        }

        entry->info.si_signo = sig;
        list_add_tail(&entry->node, &pending->queue);
    } else if (sig >= SIGRTMIN && info && info->si_code != SI_USER) {
        return -EAGAIN;
    }

    pending->signal |= sigmask(sig);
    complete_signal(sig, task, group);

    return 0;
}

static int send_info(int sig, const siginfo_t* info, struct task_struct* task, bool group) {
    struct sighand_struct* sighand = task->sighand;

    // Exited, and only waiting to be reaped or freed
    if (!sighand || (task->flags & PF_KTHREAD)) return 1;

    bool continued;
    u64 flags = lock_acquire_irqsave(&sighand->siglock);
    int result = send_locked(sig, info, task, group, &continued);

    lock_release_irqrestore(&sighand->siglock, flags);
    signalfd_notify();

    if (continued)
        notify_stopped(task->group_leader, false, CLD_CONTINUED);

    return result;
}

int send_sig_info(int sig, const siginfo_t* info, struct task_struct* task, bool group) {
    int result = send_info(sig, info, task, group);

    return result > 0 ? 0 : result;
}

bool queue_signal(int sig, const siginfo_t* info, struct task_struct* task, bool group) {
    return !send_info(sig, info, task, group);
}

int send_sig(int sig, struct task_struct* task, bool group) {
    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    int result = send_sig_info(sig, NULL, task, group);

    lock_release_irqrestore(&tasklist_lock, flags);

    return result;
}

void force_sig_info(const siginfo_t* info) {
    int sig = info->si_signo;
    struct sigaction* action = &current->sighand->action[sig - 1];
    bool continued;
    u64 flags = lock_acquire_irqsave(&current->sighand->siglock);

    if ((current->blocked & sigmask(sig)) || action->sa_handler == SIG_IGN) {
        action->sa_handler = SIG_DFL;
        current->blocked &= ~sigmask(sig);
    }

    // Even init does not survive its own faults
    if (action->sa_handler == SIG_DFL && !current->tracer)
        current->signal->flags &= ~SIGNAL_UNKILLABLE;

    send_locked(sig, info, current, false, &continued);
    recalc_sigpending_locked();
    lock_release_irqrestore(&current->sighand->siglock, flags);
}

void force_sig_fault(int sig, int code, u64 address) {
    siginfo_t info;

    memset(&info, 0, sizeof(info));
    info.si_signo = sig;
    info.si_code = code;
    info.si_addr = (void*)address;
    force_sig_info(&info);
}

void force_sig(int sig) {
    siginfo_t info;

    memset(&info, 0, sizeof(info));
    info.si_signo = sig;
    info.si_code = SI_KERNEL;
    force_sig_info(&info);
}

void signal_pgrp(pid_t pgrp, int sig) {
    siginfo_t info = { .si_signo = sig, .si_code = SI_KERNEL };
    u64 flags = lock_acquire_irqsave(&tasklist_lock);

    if (pgrp > 0)
        kill_pgrp(pgrp, sig, &info);

    lock_release_irqrestore(&tasklist_lock, flags);
}

int kill_pgrp(pid_t pgrp, int sig, const siginfo_t* info) {
    struct task_struct* p;
    int result = -ESRCH;

    for_each_process(p) {
        if (p->signal->pgrp != pgrp)
            continue;

        int error = sig ? send_sig_info(sig, info, p, true) : 0;

        if (result)
            result = error;
    }

    return result;
}

static int next_signal(sigset_t set) {
    if (!set) return 0;

    // Faults of the current instruction go before anything else
    if (set & SYNCHRONOUS)
        set &= SYNCHRONOUS;

    return __builtin_ctzll(set) + 1;
}

static int take_signal(struct sigpending* pending, sigset_t mask, siginfo_t* info) {
    int sig = next_signal(pending->signal & ~mask);

    if (!sig) return 0;

    struct sigqueue* entry;
    struct sigqueue* found = NULL;
    bool more = false;

    list_for_each_entry(entry, &pending->queue, node) {
        if (entry->info.si_signo != sig)
            continue;

        if (found) {
            more = true;
            break;
        }

        found = entry;
    }

    if (!more)
        pending->signal &= ~sigmask(sig);

    if (found) {
        *info = found->info;
        list_del(&found->node);
        kfree(found);
    } else {
        memset(info, 0, sizeof(*info));
        info->si_signo = sig;
        info->si_code = SI_USER;
    }

    return sig;
}

static int dequeue_locked(sigset_t mask, siginfo_t* info) {
    int sig = take_signal(&current->pending, mask, info);

    if (!sig)
        sig = take_signal(&current->signal->shared_pending, mask, info);

    if (sig && info->si_code == SI_TIMER)
        posix_timer_taken(info);

    recalc_sigpending_locked();

    return sig;
}

// Takes a pending signal that is not in the mask. Returns 0 if there is none.
sigset_t dequeue_signal(sigset_t mask, siginfo_t* info) {
    u64 flags = lock_acquire_irqsave(&current->sighand->siglock);
    int sig = dequeue_locked(mask, info);

    lock_release_irqrestore(&current->sighand->siglock, flags);

    return sig;
}

bool peek_signal(struct sigpending* pending, u64 index, siginfo_t* info) {
    struct sigqueue* entry;

    list_for_each_entry(entry, &pending->queue, node) {
        if (index--) continue;

        *info = entry->info;
        return true;
    }

    return false;
}

void notify_stopped(struct task_struct* task, bool tracer, int why) {
    struct task_struct* parent = tracer ? task->tracer : task->group_leader->real_parent;
    siginfo_t info;

    if (!parent->sighand) return;

    if (!tracer)
        task = task->group_leader;

    memset(&info, 0, sizeof(info));
    info.si_signo = SIGCHLD;
    info.si_code = why;
    info.si_pid = pid_nr_ns(task->pid, parent->pid_ns);
    info.si_uid = from_kuid_munged(parent->cred.user_ns, task->cred.uid);
    info.si_status = why == CLD_CONTINUED ? SIGCONT :
                     why == CLD_TRAPPED ? task->stop_report & 0x7F : task->signal->stop_code & 0x7F;

    struct sigaction* action = &parent->sighand->action[SIGCHLD - 1];

    if (action->sa_handler != SIG_IGN && !(action->sa_flags & SA_NOCLDSTOP))
        send_sig_info(SIGCHLD, &info, parent, true);

    wake_up_all(&parent->signal->wait_chldexit);
}

bool take_part_in_stop(void) {
    struct signal_struct* signal = current->signal;

    current->stop_pending = false;

    if (!signal->group_stop_count || --signal->group_stop_count) return false;

    signal->flags = (signal->flags & ~SIGNAL_STOP_CONTINUED) | SIGNAL_STOP_STOPPED;

    return true;
}

// Asks all threads of the process to stop
static void start_group_stop(int sig) {
    struct signal_struct* signal = current->signal;
    struct task_struct* t;

    signal->stop_code = sig;

    for_each_thread(current, t) {
        if (t->exit_state || (t->flags & PF_EXITING) || (t->state & __TASK_STOPPED)) continue;

        t->stop_signal = sig;
        t->stop_pending = true;
        signal->group_stop_count++;

        if (t == current) continue;

        if (t->ptrace_seized)
            trap_notify(t);
        else
            signal_wake_up(t, 0);
    }
}

// Stops the current thread, and with `sig` asks all others to do so too.
// Called with siglock held, and releases it.
static void do_signal_stop(int sig) {
    if (sig && !current->signal->group_stop_count)
        start_group_stop(sig);

    if (current->tracer) {
        // Stops in the way that the tracer can see, on the next round
        current->trap_stop = true;
        recalc_sigpending_locked();
        lock_release(&current->sighand->siglock);
        __asm__ volatile("sti" ::: "memory");
        return;
    }

    bool last = current->stop_pending && take_part_in_stop();

    set_current_state(TASK_STOPPED);
    lock_release(&current->sighand->siglock);
    __asm__ volatile("sti" ::: "memory");

    if (last) {
        u64 flags = lock_acquire_irqsave(&tasklist_lock);
        notify_stopped(current, false, CLD_STOPPED);
        lock_release_irqrestore(&tasklist_lock, flags);
    }

    schedule();
}

// Stops for the tracer: as part of a group stop, or because it asked for it.
// siglock is held.
static void do_trap_stop(void) {
    struct signal_struct* signal = current->signal;
    bool stopped = signal->group_stop_count || (signal->flags & SIGNAL_STOP_STOPPED);
    int sig = stopped && current->stop_signal ? current->stop_signal : SIGTRAP;

    if (!current->tracer) {
        current->trap_stop = current->trap_notify = false;
        recalc_sigpending_locked();
        return;
    }

    if (!current->ptrace_seized) {
        // Without a tracer that knows about it, only group stops come here
        ptrace_stop(stopped && current->stop_signal ? current->stop_signal : SIGSTOP, CLD_STOPPED, 0, NULL);
        return;
    }

    siginfo_t info;

    memset(&info, 0, sizeof(info));
    info.si_signo = sig;
    info.si_code = sig | PTRACE_EVENT_STOP << 8;
    info.si_pid = pid_vnr(current->pid);
    info.si_uid = from_kuid_munged(current->cred.user_ns, current->cred.uid);
    ptrace_stop(info.si_code, CLD_STOPPED, 0, &info);
}

// Lets the tracer see, change or drop a signal. siglock is held.
static int trace_signal(int sig, siginfo_t* info) {
    // SIGCONT has to be noticed while the tracer decides
    current->signal->stop_dequeued = true;
    sig = ptrace_stop(sig, CLD_TRAPPED, 0, info);

    if (!sig) return 0;

    if (sig != info->si_signo) {
        memset(info, 0, sizeof(*info));
        info->si_signo = sig;
        info->si_code = SI_USER;

        if (current->real_parent) {
            info->si_pid = pid_vnr(current->real_parent->tgid);
            info->si_uid = from_kuid_munged(current->cred.user_ns, current->real_parent->cred.uid);
        }
    }

    if (current->blocked & sigmask(sig)) {
        bool continued;

        send_locked(sig, info, current, false, &continued);
        return 0;
    }

    return sig;
}

// SIGKILL has been noticed. PTRACE_EVENT_EXIT can still stop the thread.
static void die(int code, bool group) {
    remove_signals(&current->pending, sigmask(SIGKILL));
    lock_release(&current->sighand->siglock);
    __asm__ volatile("sti" ::: "memory");

    if (group)
        do_group_exit(code);

    do_exit(code);
}

// The keys and terminals only stop what a shell can continue. siglock is held,
// but released in between. Returns whether to stop.
static bool may_stop(int sig) {
    struct signal_struct* signal = current->signal;

    if (sig == SIGSTOP) return true;

    signal->stop_dequeued = true;
    lock_release(&current->sighand->siglock);
    lock_acquire(&tasklist_lock);
    bool orphaned = is_orphaned_pgrp(signal->pgrp, NULL);
    lock_release(&tasklist_lock);
    lock_acquire(&current->sighand->siglock);

    // SIGCONT or SIGKILL may have come in between
    return !orphaned && !(signal->flags & SIGNAL_GROUP_EXIT) && signal->stop_dequeued;
}

static void unlock_signals(void) {
    lock_release(&current->sighand->siglock);
    __asm__ volatile("sti" ::: "memory");
}

// Finds the next signal that has a handler, and carries out the default action
// of the others
bool get_signal(struct ksignal* ksig) {
    struct sighand_struct* sighand = current->sighand;
    struct signal_struct* signal = current->signal;

    for (;;) {
        lock_acquire_irqsave(&sighand->siglock);

        if (signal->flags & SIGNAL_GROUP_EXIT)
            die(signal->group_exit_code, true);

        // Another thread that runs exec ends this one
        if (current->pending.signal & sigmask(SIGKILL))
            die(SIGKILL, false);

        if (current->stop_pending && !current->trap_stop) {
            do_signal_stop(0);
            continue;
        }

        if (current->trap_stop || current->trap_notify) {
            do_trap_stop();
            unlock_signals();
            continue;
        }

        int sig = dequeue_locked(current->blocked, &ksig->info);

        if (sig && current->tracer && sig != SIGKILL) {
            sig = trace_signal(sig, &ksig->info);

            if (!sig) {
                unlock_signals();
                continue;
            }
        }

        if (!sig) {
            unlock_signals();
            return false;
        }

        struct sigaction* action = &sighand->action[sig - 1];
        sigset_t bit = sigmask(sig);

        if (action->sa_handler != SIG_DFL && action->sa_handler != SIG_IGN) {
            ksig->ka = *action;
            ksig->sig = sig;

            if (action->sa_flags & SA_RESETHAND)
                action->sa_handler = SIG_DFL;

            unlock_signals();
            return true;
        }

        if (action->sa_handler == SIG_IGN || (bit & IGNORED_SIGNALS) || (signal->flags & SIGNAL_UNKILLABLE)) {
            unlock_signals();
        } else if (bit & STOP_SIGNALS) {
            if (may_stop(sig))
                do_signal_stop(sig);
            else
                unlock_signals();
        } else {
            unlock_signals();
            do_group_exit(sig);
        }
    }
}

// `action` and `old` may be NULL
int do_sigaction(int sig, const struct sigaction* action, struct sigaction* old) {
    if (sig < 1 || sig > NSIG || (action && (sigmask(sig) & KERNEL_ONLY))) return -EINVAL;

    struct sighand_struct* sighand = current->sighand;
    u64 flags = lock_acquire_irqsave(&sighand->siglock);
    struct sigaction* slot = &sighand->action[sig - 1];

    if (old) {
        *old = *slot;
        old->sa_flags &= ~(u64)SA_IA32_ABI;
    }

    if (action) {
        *slot = *action;
        slot->sa_flags = (slot->sa_flags & SA_FLAGS) | (in_ia32_syscall() ? SA_IA32_ABI : 0);
        slot->sa_mask &= ~KERNEL_ONLY;

        // POSIX: ignoring a signal discards it if it is pending
        if (slot->sa_handler == SIG_IGN || (slot->sa_handler == SIG_DFL && (sigmask(sig) & IGNORED_SIGNALS))) {
            struct task_struct* t;

            remove_signals(&current->signal->shared_pending, sigmask(sig));

            for_each_thread(current, t)
                remove_signals(&t->pending, sigmask(sig));
        }
    }

    lock_release_irqrestore(&sighand->siglock, flags);

    return 0;
}

// Waits for one of the signals in the set, which the caller has normally
// blocked, and takes it without running a handler
int do_sigtimedwait(sigset_t set, siginfo_t* info, u64 ticks) {
    set &= ~KERNEL_ONLY;

    int sig = dequeue_signal(~set, info);

    if (sig || !ticks) return sig ? sig : -EAGAIN;

    // Unblock them, so that they wake this thread, but remember that they do
    // not count as unblocked for anything else
    sigset_t saved = current->blocked;

    current->real_blocked = saved;
    set_current_blocked(saved & ~set);

    for (;;) {
        set_current_state(TASK_INTERRUPTIBLE);
        sig = dequeue_signal(~set, info);

        if (sig || !ticks || signal_pending(current)) break;

        ticks = schedule_timeout(ticks);
    }

    set_current_state(TASK_RUNNING);
    set_current_blocked(saved);
    current->real_blocked = 0;

    if (sig) return sig;

    return ticks ? -EINTR : -EAGAIN;
}

void set_current_blocked(sigset_t set) {
    u64 flags = lock_acquire_irqsave(&current->sighand->siglock);
    sigset_t newly = set & ~current->blocked;

    current->blocked = set & ~KERNEL_ONLY;

    // Signals that were meant for this thread can go to another one
    sigset_t moved = current->signal->shared_pending.signal & newly;

    if (moved) {
        struct task_struct* t;

        for_each_thread(current, t) {
            if (t != current && !(t->flags & PF_EXITING) && (moved & ~t->blocked))
                signal_wake_up(t, 0);
        }
    }

    recalc_sigpending_locked();
    lock_release_irqrestore(&current->sighand->siglock, flags);
}

// The handler runs with its own signal and the ones it asked for blocked
void signal_delivered(struct ksignal* ksig) {
    sigset_t blocked = current->blocked | ksig->ka.sa_mask;

    if (!(ksig->ka.sa_flags & SA_NODEFER))
        blocked |= sigmask(ksig->sig);

    set_current_blocked(blocked);
}

void set_user_sigmask(sigset_t set) {
    current->saved_sigmask = current->blocked;
    current->restore_sigmask = true;
    set_current_blocked(set);
}

void restore_saved_sigmask(void) {
    if (!current->restore_sigmask) return;

    current->restore_sigmask = false;
    set_current_blocked(current->saved_sigmask);
}

// Tells the parent, or the tracer, about an exited process. Returns whether the process can be
// freed at once, because the parent does not want to wait for it. The caller
// holds tasklist_lock.
bool do_notify_parent(struct task_struct* task, int sig) {
    struct task_struct* parent = task->tracer ? task->tracer : task->real_parent;
    siginfo_t info;
    bool autoreap = false;

    wake_up_all(&task->signal->wait_exit);

    if (parent == &init_task) return true;
    if (!parent->sighand) return false;

    memset(&info, 0, sizeof(info));
    info.si_signo = sig;
    info.si_pid = pid_nr_ns(task->pid, parent->pid_ns);
    info.si_uid = from_kuid_munged(parent->cred.user_ns, task->cred.uid);

    if (task->exit_code & 0x7F) {
        info.si_code = CLD_KILLED;
        info.si_status = task->exit_code & 0x7F;
    } else {
        info.si_code = CLD_EXITED;
        info.si_status = (task->exit_code >> 8) & 0xFF;
    }

    u64 user, system;

    account_cputime(task, &user, &system);
    info.si_utime = (user + task->signal->utime) / (NSEC_PER_SEC / 100);
    info.si_stime = (system + task->signal->stime) / (NSEC_PER_SEC / 100);

    // A tracer always has to wait
    if (sig == SIGCHLD && !task->tracer) {
        struct sigaction* action = &parent->sighand->action[SIGCHLD - 1];

        if (action->sa_handler == SIG_IGN || (action->sa_flags & SA_NOCLDWAIT))
            autoreap = true;

        if (action->sa_handler == SIG_IGN)
            sig = 0;
    }

    if (sig > 0)
        send_sig_info(sig, &info, parent, true);

    wake_up_all(&parent->signal->wait_chldexit);

    return autoreap;
}

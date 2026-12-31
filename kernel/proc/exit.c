#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/ipc.h>
#include <nucleus/string.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/posix_timer.h>
#include <nucleus/proc/ptrace.h>
#include <nucleus/proc/sched.h>
#include <nucleus/proc/wait.h>
#include <nucleus/smp/panic.h>
#include <nucleus/syscall.h>
#include <nucleus/tty/tty.h>
#include "internal.h"

// Exact run time, split by the ratio of ticks seen in user and kernel mode
void account_cputime(struct task_struct* task, u64* user, u64* system) {
    u64 total = task->sum_exec_runtime;
    u64 ticks = task->utime + task->stime;

    *user = ticks ? total / ticks * task->utime + total % ticks * task->utime / ticks : total;
    *system = total - *user;
}

u64 task_cputime(struct task_struct* task) {
    u64 total = task->sum_exec_runtime;
    u64 now = ktime_get_ns();
    u64 start = task->exec_start;

    return task->on_cpu && now > start ? total + (now - start) : total;
}

static void run_itimer(struct cpu_itimer* timer, int sig, struct task_struct* task) {
    u64 value = __atomic_load_n(&timer->value, __ATOMIC_RELAXED);

    if (!value) return;

    if (value > (u64)NSEC_PER_TICK) {
        __atomic_store_n(&timer->value, value - NSEC_PER_TICK, __ATOMIC_RELAXED);
        return;
    }

    __atomic_store_n(&timer->value, timer->interval, __ATOMIC_RELAXED);
    send_sig(sig, task, true);
}

void account_tick(struct task_struct* task, bool user) {
    if (user)
        task->utime++;
    else
        task->stime++;

    if (task->exit_state || (task->flags & PF_KTHREAD)) return;

    if (user)
        run_itimer(&task->signal->it[0], SIGVTALRM, task);

    run_itimer(&task->signal->it[1], SIGPROF, task);
}

static void real_timer_expired(struct timer_list* timer) {
    struct signal_struct* signal = container_of(timer, struct signal_struct, real_timer);

    send_sig(SIGALRM, signal->leader, true);

    u64 interval = __atomic_load_n(&signal->real_incr, __ATOMIC_ACQUIRE);

    if (interval)
        mod_timer(timer, timer->expires + ns_to_ticks(interval));
}

void itimers_init(struct signal_struct* signal) {
    timer_setup(&signal->real_timer, real_timer_expired);
}

void exit_itimers(struct signal_struct* signal) {
    __atomic_store_n(&signal->real_incr, 0, __ATOMIC_RELEASE);
    del_timer_sync(&signal->real_timer);
}

// Asks all other threads of a process to exit. siglock is held.
void zap_other_threads(struct task_struct* task) {
    struct task_struct* t;

    task->signal->group_stop_count = 0;

    for_each_thread(task, t) {
        if (t == task || t->exit_state)
            continue;

        t->stop_pending = false;
        t->pending.signal |= sigmask(SIGKILL);
        t->sigpending = true;

        if (!try_to_wake_up(t, TASK_INTERRUPTIBLE | TASK_WAKEKILL))
            kick_process(t);
    }
}

// Takes an exited task out of all lists. The caller holds tasklist_lock and
// drops the reference that belongs to them afterwards.
static void unlink_task(struct task_struct* task) {
    struct signal_struct* signal = task->signal;
    struct sighand_struct* sighand = task->sighand;

    if (task->tracer)
        ptrace_unlink(task);

    detach_pid(task);

    // Either lock is enough to look at the threads, so it takes both to change
    // the list
    u64 flags = lock_acquire_irqsave(&sighand->siglock);

    list_del(&task->thread_node);
    signal->nr_threads--;

    if (thread_group_leader(task)) {
        signal->leader = NULL;
        list_del(&task->tasks);
        list_del(&task->sibling);
        flush_sigqueue(&signal->shared_pending);
        release_pid(signal->pgrp);
        release_pid(signal->session);
    } else {
        u64 user, system;

        account_cputime(task, &user, &system);
        signal->utime += user;
        signal->stime += system;
        signal->min_flt += task->min_flt;
        signal->maj_flt += task->maj_flt;
        signal->nvcsw += task->nvcsw;
        signal->nivcsw += task->nivcsw;
    }

    flush_sigqueue(&task->pending);
    task->sighand = NULL;
    lock_release_irqrestore(&sighand->siglock, flags);
    put_sighand(sighand);
    task->exit_state = EXIT_DEAD;
    wake_up_all(&signal->wait_exit);

    if (signal->group_exec_task)
        try_to_wake_up(signal->group_exec_task, TASK_NORMAL);

    // The last use of the namespace pointer, which its number may have kept
    pid_t pid = task->pid;

    task->pid_ns = &init_pid_ns;
    release_pid(pid);
}

void release_task(struct task_struct* task) {
    u64 flags = lock_acquire_irqsave(&tasklist_lock);

    unlink_task(task);
    lock_release_irqrestore(&tasklist_lock, flags);
    put_task_struct(task);
}

// Also reports the leader, if it only waited for this thread to go
void release_task_locked(struct task_struct* task, struct list_head* dead) {
    struct task_struct* leader = task->group_leader;

    unlink_task(task);
    list_add_tail(&task->tasks, dead);

    if (task != leader && leader->exit_state == EXIT_ZOMBIE && leader->signal->nr_threads == 1 &&
        do_notify_parent(leader, leader->exit_signal)) {
        unlink_task(leader);
        list_add_tail(&leader->tasks, dead);
    }
}

void put_dead_tasks(struct list_head* dead) {
    while (!list_empty(dead)) {
        struct task_struct* task = list_entry(dead->next, struct task_struct, tasks);

        list_del(&task->tasks);
        put_task_struct(task);
    }
}

// The parent of a member that is in the same session, but outside of the group,
// is a shell that can continue it
bool is_orphaned_pgrp(pid_t pgrp, struct task_struct* ignored) {
    struct task_struct* p;

    for_each_process(p) {
        struct task_struct* parent = p->real_parent;

        if (p->signal->pgrp != pgrp || p == ignored || (p->exit_state && p->signal->nr_threads == 1)) continue;
        if (parent->pid <= 1 || parent->signal->session != p->signal->session) continue;
        if (parent->signal->pgrp != pgrp) return false;
    }

    return true;
}

static bool has_stopped_jobs(pid_t pgrp) {
    struct task_struct* p;

    for_each_process(p) {
        if (p->signal->pgrp == pgrp && (p->signal->flags & SIGNAL_STOP_STOPPED)) return true;
    }

    return false;
}

// When a process exits, the group of a child, or its own, may be left without
// anybody who could continue it. If something is stopped there, it is told.
static void kill_orphaned_pgrp(struct task_struct* task, struct task_struct* parent, bool exiting) {
    struct task_struct* ignored = exiting ? task : NULL;

    if (parent->signal->pgrp == task->signal->pgrp || parent->signal->session != task->signal->session) return;
    if (!is_orphaned_pgrp(task->signal->pgrp, ignored) || !has_stopped_jobs(task->signal->pgrp)) return;

    siginfo_t info = { .si_signo = SIGHUP, .si_code = SI_KERNEL };

    kill_pgrp(task->signal->pgrp, SIGHUP, &info);
    info.si_signo = SIGCONT;
    kill_pgrp(task->signal->pgrp, SIGCONT, &info);
}

// Gives the children of a dead process to init, or to a process above that wants them
static void reparent_children(struct signal_struct* signal, struct list_head* dead) {
    struct task_struct* init = list_empty(&signal->children) ? NULL : find_reaper(current->group_leader);

    while (!list_empty(&signal->children)) {
        struct task_struct* child = list_entry(signal->children.next, struct task_struct, sibling);
        struct task_struct* t;

        list_del(&child->sibling);
        kill_orphaned_pgrp(child, current, false);

        for_each_thread(child, t)
            t->real_parent = init;

        child->real_parent = init;
        child->exit_signal = SIGCHLD;

        for_each_thread(child, t) {
            if (t->pdeath_signal) send_sig_info(t->pdeath_signal, NULL, t, true);
        }

        list_add_tail(&child->sibling, &init->signal->children);

        // Nobody waits for what ended with its namespace
        if (child->exit_state == EXIT_ZOMBIE && child->signal->nr_threads == 1 && !child->tracer &&
            (child->pid_ns->dead || do_notify_parent(child, child->exit_signal))) {
            unlink_task(child);
            list_add_tail(&child->tasks, dead);
        }
    }
}

static void exit_notify(bool group_dead) {
    struct signal_struct* signal = current->signal;
    struct task_struct* leader = current->group_leader;
    LIST_HEAD(dead);

    u64 flags = lock_acquire_irqsave(&tasklist_lock);

    if (group_dead) {
        struct pid_namespace* ns = current->pid_ns;

        if (ns->reaper == leader)
            ns->reaper = NULL;

        reparent_children(signal, &dead);
        kill_orphaned_pgrp(leader, leader->real_parent, true);
    }

    exit_ptrace(current, &dead);
    current->exit_state = EXIT_ZOMBIE;

    if (signal->group_exec_task)
        try_to_wake_up(signal->group_exec_task, TASK_NORMAL);

    // A tracer waits for threads too. Otherwise they disappear at once. The
    // leader stays until the parent has waited for it, which is possible once it
    // is the only one left.
    bool alone = signal->nr_threads == 1;
    bool gone = current != leader;

    if (current->tracer)
        gone = do_notify_parent(current, current == leader && alone && !ptrace_reparented(current)
                                             ? current->exit_signal : SIGCHLD);
    else if (current == leader)
        gone = alone && do_notify_parent(current, current->exit_signal);

    // Somebody may wait for all processes of a namespace to be gone, or only this one
    for (struct pid_namespace* ns = current->pid_ns; ns; ns = ns->parent) {
        if (ns->zapping)
            try_to_wake_up(ns->zapping, TASK_NORMAL);
    }

    if (gone)
        release_task_locked(current, &dead);

    lock_release_irqrestore(&tasklist_lock, flags);
    put_dead_tasks(&dead);
}

void do_exit(int code) {
    struct signal_struct* signal = current->signal;

    if (current->flags & PF_IDLE)
        kernel_panic("attempted to kill the idle task");

    ptrace_event(PTRACE_EVENT_EXIT, signal->flags & SIGNAL_GROUP_EXIT ? signal->group_exit_code : code);

    current->flags |= PF_EXITING;
    current->exit_code = code;

    bool group_dead = !__atomic_sub_fetch(&signal->live, 1, __ATOMIC_ACQ_REL);

    if (group_dead) {
        if (current->tgid == 1) {
            int status = signal->group_exit_code ? signal->group_exit_code : code;
            kernel_panic("attempted to kill init! exitcode=0x%x", status);
        }

        if (current->pid_ns->reaper == current->group_leader)
            zap_pid_ns(current->group_leader);

        exit_itimers(signal);
        exit_posix_timers(signal);
    }

    // The other threads that exit in a group exit all report the same status
    if (signal->flags & SIGNAL_GROUP_EXIT)
        current->exit_code = signal->group_exit_code;

    exit_robust_list(current);
    mm_release(current);

    struct mm_struct* mm = current->mm;

    if (mm) {
        // Leave these page tables before they are freed
        arch_use_mm(NULL);
        mmput(mm);
    }

#ifdef CONFIG_SYSVIPC
    exit_sem(current);
#endif

    task_set_files(NULL);
    task_set_fs(NULL);
    switch_task_namespaces(NULL);

    if (group_dead)
        disassociate_ctty(true);

    exit_notify(group_dead);

    __asm__ volatile("cli" ::: "memory");
    current->state = TASK_DEAD;
    schedule();
    kernel_panic("a dead task was scheduled");
}

void do_group_exit(int code) {
    struct signal_struct* signal = current->signal;
    u64 flags = lock_acquire_irqsave(&current->sighand->siglock);

    if (signal->flags & SIGNAL_GROUP_EXIT) {
        code = signal->group_exit_code;
    } else {
        signal->flags |= SIGNAL_GROUP_EXIT;
        signal->group_exit_code = code;
        zap_other_threads(current);
    }

    lock_release_irqrestore(&current->sighand->siglock, flags);
    do_exit(code);
}

static bool eligible(struct task_struct* p, int type, pid_t id, int options, bool traced) {
    if (type == P_PID && p->pid != id) return false;
    if (type == P_PGID && p->signal->pgrp != id) return false;

    // __WALL is implied for tracers
    if (traced) return true;

    bool clone_child = p->exit_signal != SIGCHLD;

    return (options & __WALL) || clone_child == !!(options & __WCLONE);
}

static void add_usage(struct task_struct* p, struct rusage* usage) {
    struct signal_struct* s = p->signal;
    u64 user, system;

    account_cputime(p, &user, &system);
    memset(usage, 0, sizeof(*usage));
    usage->ru_utime = ns_to_timeval(user + s->utime + s->cutime);
    usage->ru_stime = ns_to_timeval(system + s->stime + s->cstime);
    usage->ru_minflt = p->min_flt + s->min_flt + s->cmin_flt;
    usage->ru_majflt = p->maj_flt + s->maj_flt + s->cmaj_flt;
    usage->ru_nvcsw = p->nvcsw + s->nvcsw + s->cnvcsw;
    usage->ru_nivcsw = p->nivcsw + s->nivcsw + s->cnivcsw;
}

// Moves the resource use of a child that is waited for to the parent
static void add_child_times(struct task_struct* p) {
    struct signal_struct* to = current->signal;
    struct signal_struct* from = p->signal;
    u64 user, system;

    account_cputime(p, &user, &system);
    to->cutime += user + from->utime + from->cutime;
    to->cstime += system + from->stime + from->cstime;
    to->cmin_flt += p->min_flt + from->min_flt + from->cmin_flt;
    to->cmaj_flt += p->maj_flt + from->maj_flt + from->cmaj_flt;
    to->cnvcsw += p->nvcsw + from->nvcsw + from->cnvcsw;
    to->cnivcsw += p->nivcsw + from->nivcsw + from->cnivcsw;
}

// A tracer has seen the end of a process of somebody else. Now it is the turn of
// the real parent.
static bool hand_over(struct task_struct* p) {
    if (!ptrace_reparented(p) || !thread_group_leader(p)) return false;

    ptrace_unlink(p);

    return !do_notify_parent(p, p->exit_signal);
}

// Checks one child, or tracee. Returns whether there is something to report.
// Zombies that have been consumed are added to `dead`.
static bool wait_task(struct task_struct* p, int options, struct wait_result* out, struct rusage* usage, bool traced,
                      struct list_head* dead) {
    struct signal_struct* signal = p->signal;
    bool delayed = thread_group_leader(p) && signal->nr_threads > 1;

    // The real parent sees what the tracer sees if they are the same process,
    // and otherwise only group stops
    if (p->tracer && !traced && !ptrace_reparented(p))
        traced = true;

    out->pid = pid_vnr(p->pid);
    out->uid = from_kuid_munged(current->cred.user_ns, p->cred.uid);

    if (p->exit_state == EXIT_ZOMBIE && !delayed && (traced || !p->tracer)) {
        if (!(options & WEXITED)) return false;

        int status = signal->flags & SIGNAL_GROUP_EXIT ? signal->group_exit_code : p->exit_code;

        out->status = status;
        out->code = status & 0x7F ? CLD_KILLED : CLD_EXITED;

        if (usage)
            add_usage(p, usage);

        if (!(options & WNOWAIT) && !(p->tracer && hand_over(p))) {
            if (thread_group_leader(p) && p->real_parent->signal == current->signal)
                add_child_times(p);

            release_task_locked(p, dead);
        }

        return true;
    }

    if (traced && (p->state & __TASK_TRACED) && !p->listening && p->stop_report) {
        out->status = (p->stop_report << 8) | 0x7F;
        out->code = CLD_TRAPPED;

        if (!(options & WNOWAIT))
            p->stop_report = 0;
    } else if (!traced && (options & WSTOPPED) && (signal->flags & SIGNAL_STOP_STOPPED) && signal->stop_code) {
        out->status = (signal->stop_code << 8) | 0x7F;
        out->code = CLD_STOPPED;

        if (!(options & WNOWAIT))
            signal->stop_code = 0;
    } else if ((options & WCONTINUED) && (signal->flags & SIGNAL_STOP_CONTINUED)) {
        out->status = 0xFFFF;
        out->code = CLD_CONTINUED;

        if (!(options & WNOWAIT))
            signal->flags &= ~SIGNAL_STOP_CONTINUED;
    } else {
        return false;
    }

    if (usage)
        add_usage(p, usage);

    return true;
}

struct wait_request {
    int type;
    pid_t id;
    int options;
    struct wait_result* out;
    struct rusage* usage;
    struct list_head dead;
};

// Returns 1 if something was found, 0 if there is something to wait for, or
// -ECHILD
static i64 look_at_children(struct wait_request* w) {
    struct task_struct* p;
    struct task_struct* t;
    i64 result = -ECHILD;

    list_for_each_entry(p, &current->signal->children, sibling) {
        if (!eligible(p, w->type, w->id, w->options, false)) continue;

        result = 0;

        if (wait_task(p, w->options, w->out, w->usage, false, &w->dead)) return 1;
    }

    for_each_thread(current, t) {
        if (t != current && (w->options & __WNOTHREAD)) continue;

        list_for_each_entry(p, &t->ptraced, ptrace_node) {
            if (!eligible(p, w->type, w->id, w->options, true)) continue;

            result = 0;

            if (wait_task(p, w->options, w->out, w->usage, true, &w->dead)) return 1;
        }
    }

    return result;
}

// Returns the pid of a child that changed state, 0 with WNOHANG if there is
// none yet, or an error
i64 do_wait(int type, pid_t id, int options, struct wait_result* out, struct rusage* usage) {
    struct signal_struct* signal = current->signal;
    wait_entry_t wait;
    struct wait_request request = { .type = type, .id = id, .options = options, .out = out, .usage = usage };
    i64 result = 0;

    INIT_LIST_HEAD(&request.dead);
    init_wait_entry(&wait);
    add_wait_queue(&signal->wait_chldexit, &wait);

    for (;;) {
        // Set first, so that a child that exits during the search wakes us
        set_current_state(TASK_INTERRUPTIBLE);

        u64 flags = lock_acquire_irqsave(&tasklist_lock);

        result = look_at_children(&request);
        lock_release_irqrestore(&tasklist_lock, flags);
        put_dead_tasks(&request.dead);

        if (result > 0)
            result = out->pid;

        if (result || (options & WNOHANG)) break;

        if (signal_pending(current)) {
            result = -ERESTARTSYS;
            break;
        }

        schedule();
    }

    set_current_state(TASK_RUNNING);
    remove_wait_queue(&signal->wait_chldexit, &wait);

    return result;
}

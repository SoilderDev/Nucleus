#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/string.h>
#include <nucleus/arch/cpu.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/ptrace.h>
#include <nucleus/proc/seccomp.h>
#include <nucleus/proc/wait.h>
#include <nucleus/syscall.h>
#include <nucleus/uaccess.h>
#include "internal.h"

// A tracer is the parent of its tracees for wait(). They stop for it at signals,
// system calls and other events, in TASK_TRACED. tasklist_lock protects who
// traces whom, and siglock the state of a stop.

#define PEEK_SHARED 1
#define SYSCALL_INFO_HEADER 24

struct ptrace_syscall_info {
    u8 op;
    u8 pad[3];
    u32 arch;
    u64 instruction_pointer;
    u64 stack_pointer;

    union {
        struct {
            u64 nr;
            u64 args[6];
        } entry;

        struct {
            i64 rval;
            u8 is_error;
        } exit;
    };
};

struct peek_siginfo_args {
    u64 off;
    u32 flags;
    i32 nr;
};

bool ptrace_may_access(struct task_struct* task, int mode) {
    struct cred* self = &current->cred;
    struct cred* cred = &task->cred;
    uid_t uid = mode & PTRACE_MODE_FSCREDS ? self->fsuid : self->uid;
    gid_t gid = mode & PTRACE_MODE_FSCREDS ? self->fsgid : self->gid;

    if (task->tgid == current->tgid) return true;
    if (ns_capable(cred->user_ns, CAP_SYS_PTRACE)) return true;

    if (uid != cred->euid || uid != cred->suid || uid != cred->uid || gid != cred->egid || gid != cred->sgid ||
        gid != cred->gid)
        return false;

    // It may have more rights than its user
    if (cred->user_ns != self->user_ns || (cred->cap_permitted & ~self->cap_permitted)) return false;

    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    bool dumpable = !task->mm || task->mm->dumpable;

    lock_release_irqrestore(&tasklist_lock, flags);

    return dumpable;
}

// Relations

bool ptrace_reparented(struct task_struct* child) {
    return child->tracer->signal != child->real_parent->signal;
}

void ptrace_link(struct task_struct* child, struct task_struct* tracer, bool seized, u32 options) {
    child->tracer = tracer;
    child->ptrace_seized = seized;
    child->ptrace_options = options;
    list_add_tail(&child->ptrace_node, &tracer->ptraced);
}

static void wake_traced(struct task_struct* child, bool from_stop) {
    __atomic_store_n(&child->sigpending, true, __ATOMIC_SEQ_CST);

    if (!try_to_wake_up(child, TASK_INTERRUPTIBLE | (from_stop ? __TASK_TRACED : 0)))
        kick_process(child);
}

void ptrace_unlink(struct task_struct* child) {
    struct sighand_struct* sighand = child->sighand;

    list_del(&child->ptrace_node);
    child->tracer = NULL;
    __atomic_and_fetch(&child->syscall_work, ~SYSCALL_WORK_PTRACE, __ATOMIC_RELEASE);
    if (!sighand) return;

    u64 flags = lock_acquire_irqsave(&sighand->siglock);

    child->ptrace_options = 0;
    child->ptrace_seized = child->trap_stop = child->trap_notify = child->listening = false;

    // If the rest of the process is stopped, this thread has to join it
    if (!(child->flags & PF_EXITING) &&
        ((child->signal->flags & SIGNAL_STOP_STOPPED) || child->signal->group_stop_count)) {
        bool joins = !child->stop_pending && !(child->state & __TASK_STOPPED);

        if (joins && child->signal->group_stop_count)
            child->signal->group_stop_count++;

        child->stop_pending |= joins;
    }

    if (child->stop_pending || (child->state & __TASK_TRACED))
        wake_traced(child, true);

    lock_release_irqrestore(&sighand->siglock, flags);
}

// Traces the child of a traced task from its start
void ptrace_init_child(struct task_struct* child) {
    ptrace_link(child, current->tracer, current->ptrace_seized, current->ptrace_options);

    if (current->ptrace_seized)
        child->trap_stop = true;
    else
        child->pending.signal |= sigmask(SIGSTOP);

    child->sigpending = true;
}

// Returns whether the task is a zombie that nobody is going to wait for
static bool detach(struct task_struct* child, struct task_struct* tracer) {
    bool same_parent = child->real_parent->signal == tracer->signal;

    ptrace_unlink(child);

    if (child->exit_state != EXIT_ZOMBIE) return false;
    if (!thread_group_leader(child)) return true;
    if (child->signal->nr_threads != 1) return false;
    if (!same_parent) return do_notify_parent(child, child->exit_signal);

    struct sigaction* action = &tracer->sighand->action[SIGCHLD - 1];

    return action->sa_handler == SIG_IGN || (action->sa_flags & SA_NOCLDWAIT);
}

// The tracer exits. Its tracees go on, or die if it asked for that.
void exit_ptrace(struct task_struct* tracer, struct list_head* dead) {
    while (!list_empty(&tracer->ptraced)) {
        struct task_struct* child = list_entry(tracer->ptraced.next, struct task_struct, ptrace_node);

        if (child->ptrace_options & PTRACE_O_EXITKILL)
            send_sig_info(SIGKILL, NULL, child, true);

        if (detach(child, tracer))
            release_task_locked(child, dead);
    }
}

// Stops

int ptrace_stop(int code, int why, u64 message, siginfo_t* info) {
    struct sighand_struct* sighand = current->sighand;
    bool group_stop_done = false;

    if (!current->tracer || (current->pending.signal & sigmask(SIGKILL))) return code;

    current->ptrace_message = message;
    current->last_siginfo = info;
    current->stop_report = code;

    if (why == CLD_STOPPED && current->stop_pending)
        group_stop_done = take_part_in_stop();

    current->trap_stop = false;

    if (info && info->si_code >> 8 == PTRACE_EVENT_STOP)
        current->trap_notify = false;

    set_current_state(TASK_TRACED);
    lock_release(&sighand->siglock);
    lock_acquire(&tasklist_lock);

    if (current->tracer) {
        notify_stopped(current, true, why);

        if (group_stop_done && ptrace_reparented(current))
            notify_stopped(current, false, why);
    } else {
        // It went away in the meantime
        if (group_stop_done)
            notify_stopped(current, false, why);

        set_current_state(TASK_RUNNING);
    }

    lock_release(&tasklist_lock);
    schedule();
    lock_acquire(&sighand->siglock);

    code = current->stop_report;
    current->stop_report = 0;
    current->last_siginfo = NULL;
    current->ptrace_message = 0;
    current->listening = false;

    // For what the tracer has sent. It is only cleared by get_signal(): if this
    // stop is at the end of a system call that was interrupted for it, that one
    // still has to be restarted.
    __atomic_store_n(&current->sigpending, true, __ATOMIC_SEQ_CST);

    return code;
}

int ptrace_notify(int code, u64 message) {
    siginfo_t info;

    memset(&info, 0, sizeof(info));
    info.si_signo = SIGTRAP;
    info.si_code = code;
    info.si_pid = pid_vnr(current->pid);
    info.si_uid = from_kuid_munged(current->cred.user_ns, current->cred.uid);

    u64 flags = lock_acquire_irqsave(&current->sighand->siglock);
    int sig = ptrace_stop(code, CLD_TRAPPED, message, &info);

    lock_release_irqrestore(&current->sighand->siglock, flags);

    return sig;
}

bool ptrace_event_enabled(struct task_struct* task, int event) {
    return task->tracer && (task->ptrace_options & (1U << event));
}

// The tracer gets the number of its own namespace
void ptrace_event_pid(int event, pid_t pid) {
    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    pid_t nr = current->tracer ? pid_nr_ns(pid, current->tracer->pid_ns) : 0;

    lock_release_irqrestore(&tasklist_lock, flags);
    ptrace_event(event, nr);
}

void ptrace_event(int event, u64 message) {
    if (ptrace_event_enabled(current, event))
        ptrace_notify(event << 8 | SIGTRAP, message);
    else if (event == PTRACE_EVENT_EXEC && current->tracer && !current->ptrace_seized)
        send_sig(SIGTRAP, current, false);
}

static void report_syscall(u64 message) {
    if (!current->tracer) return;

    int sig = ptrace_notify(SIGTRAP | (current->ptrace_options & PTRACE_O_TRACESYSGOOD ? 0x80 : 0), message);

    if (sig)
        send_sig(sig, current, false);
}

i32 syscall_trace_enter(interrupt_frame_t* regs) {
    u32 work = current->syscall_work;

    if (work & (SYSCALL_WORK_TRACE | SYSCALL_WORK_EMU)) {
        report_syscall(PTRACE_EVENTMSG_SYSCALL_ENTRY);

        if ((work & SYSCALL_WORK_EMU) || fatal_signal_pending(current)) return -1;
    }

    return work & SYSCALL_WORK_SECCOMP ? seccomp_enter(regs) : (i32)regs->error;
}

void syscall_trace_exit(interrupt_frame_t* regs) {
    if (current->syscall_work & SYSCALL_WORK_TRACE)
        report_syscall(PTRACE_EVENTMSG_SYSCALL_EXIT);
    else if (current->syscall_work & SYSCALL_WORK_STEP)
        force_sig_fault(SIGTRAP, TRAP_BRKPT, regs->rip);
}

// Requests

static i64 trace_me(void) {
    i64 result = -EPERM;
    u64 flags = lock_acquire_irqsave(&tasklist_lock);

    if (!current->tracer) {
        struct task_struct* parent = current->real_parent;
        struct task_struct* creator = find_task_by_pid(current->creator);

        // The thread that called fork(), if it still exists
        if (creator && creator->signal == parent->signal)
            parent = creator;

        if (!(parent->flags & (PF_EXITING | PF_KTHREAD)))
            ptrace_link(current, parent, false, 0);

        result = 0;
    }

    lock_release_irqrestore(&tasklist_lock, flags);

    return result;
}

static i64 attach(struct task_struct* task, bool seize, u64 address, u64 options) {
    if (seize && (address || (options & ~(u64)PTRACE_O_MASK))) return -EIO;
    if ((task->flags & PF_KTHREAD) || task->tgid == current->tgid) return -EPERM;
    if (!ptrace_may_access(task, PTRACE_MODE_ATTACH | PTRACE_MODE_REALCREDS)) return -EPERM;

    i64 result = -EPERM;
    u64 flags = lock_acquire_irqsave(&tasklist_lock);

    if (!task->exit_state && !task->tracer && task->sighand) {
        ptrace_link(task, current, seize, seize ? options : 0);

        if (!seize)
            send_sig_info(SIGSTOP, NULL, task, false);

        // A task that is stopped already does not see signals. It has to stop
        // again in the way that a tracer can wait for.
        lock_acquire(&task->sighand->siglock);

        if (task->state & __TASK_STOPPED) {
            task->trap_stop = true;
            __atomic_store_n(&task->sigpending, true, __ATOMIC_SEQ_CST);
            try_to_wake_up(task, __TASK_STOPPED);
        }

        lock_release(&task->sighand->siglock);
        result = 0;
    }

    lock_release_irqrestore(&tasklist_lock, flags);

    return result;
}

// Whether the current task traces this one, which has to be stopped for most
// requests
static int check_attach(struct task_struct* child, bool any_state) {
    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    bool mine = child->tracer == current && child->sighand;
    bool stopped = mine && (child->state & __TASK_TRACED) && !child->listening;

    lock_release_irqrestore(&tasklist_lock, flags);

    if (!mine || (!any_state && !stopped)) return -ESRCH;

    // Until it is switched away, its registers are not saved
    while (!any_state && __atomic_load_n(&child->on_cpu, __ATOMIC_ACQUIRE))
        cpu_pause();

    return 0;
}

static i64 resume(struct task_struct* child, u32 request, u64 sig) {
    if (sig > NSIG) return -EIO;

    u32 work = 0;

    if (request == PTRACE_SYSCALL)
        work = SYSCALL_WORK_TRACE;
    else if (request == PTRACE_SYSEMU || request == PTRACE_SYSEMU_SINGLESTEP)
        work = SYSCALL_WORK_EMU;

    if (request == PTRACE_SINGLESTEP || request == PTRACE_SYSEMU_SINGLESTEP) {
        work |= SYSCALL_WORK_STEP;
        arch_enable_step(child);
    } else {
        arch_disable_step(child);
    }

    u64 flags = lock_acquire_irqsave(&tasklist_lock);

    if (child->state & __TASK_TRACED) {
        __atomic_and_fetch(&child->syscall_work, ~SYSCALL_WORK_PTRACE, __ATOMIC_RELEASE);
        __atomic_or_fetch(&child->syscall_work, work, __ATOMIC_RELEASE);
        child->stop_report = sig;
        try_to_wake_up(child, __TASK_TRACED);
    }

    lock_release_irqrestore(&tasklist_lock, flags);

    return 0;
}

static i64 detach_request(struct task_struct* child, u64 sig) {
    if (sig > NSIG) return -EIO;

    arch_disable_step(child);

    LIST_HEAD(dead);
    u64 flags = lock_acquire_irqsave(&tasklist_lock);

    if (child->tracer == current) {
        child->stop_report = sig;

        if (detach(child, current))
            release_task_locked(child, &dead);
    }

    lock_release_irqrestore(&tasklist_lock, flags);
    put_dead_tasks(&dead);

    return 0;
}

static i64 interrupt(struct task_struct* child, bool listen) {
    if (!child->ptrace_seized) return -EIO;

    i64 result = -ESRCH;
    u64 flags = lock_acquire_irqsave(&tasklist_lock);

    if (child->sighand) {
        lock_acquire(&child->sighand->siglock);

        if (!listen) {
            child->trap_stop = true;
            wake_traced(child, child->listening);
            result = 0;
        } else if (child->last_siginfo && child->last_siginfo->si_code >> 8 == PTRACE_EVENT_STOP) {
            child->listening = true;

            // Something happened before it listened
            if (child->trap_notify)
                wake_traced(child, true);

            result = 0;
        } else {
            result = -EIO;
        }

        lock_release(&child->sighand->siglock);
    }

    lock_release_irqrestore(&tasklist_lock, flags);

    return result;
}

static i64 access_siginfo(struct task_struct* child, siginfo_t* info, bool set) {
    i64 result = -ESRCH;
    u64 flags = lock_acquire_irqsave(&tasklist_lock);

    if (child->sighand) {
        lock_acquire(&child->sighand->siglock);
        result = child->last_siginfo ? 0 : -EINVAL;

        if (!result && set)
            *child->last_siginfo = *info;
        else if (!result)
            *info = *child->last_siginfo;

        lock_release(&child->sighand->siglock);
    }

    lock_release_irqrestore(&tasklist_lock, flags);

    return result;
}

static i64 peek_siginfo(struct task_struct* child, const struct peek_siginfo_args* user, siginfo_t* out) {
    struct peek_siginfo_args args;
    i32 done = 0;

    if (copy_from_user(&args, user, sizeof(args))) return -EFAULT;
    if ((args.flags & ~PEEK_SHARED) || args.nr < 0) return -EINVAL;

    for (; done < args.nr; done++) {
        siginfo_t info;
        bool found = false;
        u64 flags = lock_acquire_irqsave(&tasklist_lock);

        if (child->sighand) {
            lock_acquire(&child->sighand->siglock);
            found = peek_signal(args.flags & PEEK_SHARED ? &child->signal->shared_pending : &child->pending,
                                args.off + done, &info);
            lock_release(&child->sighand->siglock);
        }

        lock_release_irqrestore(&tasklist_lock, flags);

        if (!found) break;
        if (copy_to_user(out + done, &info, sizeof(info))) return done ? done : -EFAULT;
        if (signal_pending(current)) break;
    }

    return done;
}

static i64 access_sigmask(struct task_struct* child, u64 size, sigset_t* user, bool set) {
    sigset_t mask;

    if (size != sizeof(mask)) return -EINVAL;

    if (!set) {
        mask = child->restore_sigmask ? child->saved_sigmask : child->blocked;

        return copy_to_user(user, &mask, sizeof(mask)) ? -EFAULT : 0;
    }

    if (copy_from_user(&mask, user, sizeof(mask))) return -EFAULT;

    u64 flags = lock_acquire_irqsave(&tasklist_lock);

    // It looks at pending signals again when it goes on
    if (child->sighand) {
        lock_acquire(&child->sighand->siglock);
        child->blocked = mask & ~(sigmask(SIGKILL) | sigmask(SIGSTOP));
        child->restore_sigmask = false;
        lock_release(&child->sighand->siglock);
    }

    lock_release_irqrestore(&tasklist_lock, flags);

    return 0;
}

static i64 get_syscall_info(struct task_struct* child, u64 size, void* user) {
    struct ptrace_syscall_info info;
    interrupt_frame_t* regs = task_pt_regs(child);
    siginfo_t stop;
    u64 args[6];
    usize actual = SYSCALL_INFO_HEADER;

    memset(&info, 0, sizeof(info));
    info.arch = arch_syscall_args(child, args);
    info.instruction_pointer = regs->rip;
    info.stack_pointer = regs->rsp;

    if (!access_siginfo(child, &stop, false) && stop.si_code == (SIGTRAP | 0x80)) {
        if (child->ptrace_message == PTRACE_EVENTMSG_SYSCALL_ENTRY) {
            info.op = PTRACE_SYSCALL_INFO_ENTRY;
            info.entry.nr = regs->error;
            arch_syscall_args(child, info.entry.args);
            actual += sizeof(info.entry);
        } else if (child->ptrace_message == PTRACE_EVENTMSG_SYSCALL_EXIT) {
            info.op = PTRACE_SYSCALL_INFO_EXIT;
            info.exit.rval = regs->rax;
            info.exit.is_error = (i64)regs->rax < 0 && (i64)regs->rax >= -4095;
            actual += sizeof(i64) + 1;
        }
    }

    return copy_to_user(user, &info, size < actual ? size : actual) ? -EFAULT : (i64)actual;
}

static i64 access_word(struct task_struct* child, u64 address, u64* value, bool write) {
    struct mm_struct* mm = get_task_mm(child);
    if (!mm) return -EIO;

    usize done = access_remote_vm(mm, address, value, sizeof(*value), write, true);

    mmput(mm);

    return done == sizeof(*value) ? 0 : -EIO;
}

static i64 request_stopped(struct task_struct* child, u32 request, u64 address, u64 data) {
    siginfo_t info;
    u64 value = data;
    i64 result;

    switch (request) {
    case PTRACE_PEEKTEXT:
    case PTRACE_PEEKDATA:
        result = access_word(child, address, &value, false);

        return result ? result : put_user(value, (u64*)data);
    case PTRACE_POKETEXT:
    case PTRACE_POKEDATA:
        return access_word(child, address, &value, true);
    case PTRACE_CONT:
    case PTRACE_SYSCALL:
    case PTRACE_SINGLESTEP:
    case PTRACE_SYSEMU:
    case PTRACE_SYSEMU_SINGLESTEP:
        return resume(child, request, data);
    case PTRACE_DETACH:
        return detach_request(child, data);
    case PTRACE_LISTEN:
        return interrupt(child, true);
    case PTRACE_OLDSETOPTIONS:
    case PTRACE_SETOPTIONS:
        if (data & ~(u64)PTRACE_O_MASK) return -EINVAL;
        child->ptrace_options = data;
        return 0;
    case PTRACE_GETEVENTMSG:
        return put_user(child->ptrace_message, (u64*)data);
    case PTRACE_GETSIGINFO:
        result = access_siginfo(child, &info, false);

        return result ? result : copy_to_user((void*)data, &info, sizeof(info)) ? -EFAULT : 0;
    case PTRACE_SETSIGINFO:
        return copy_from_user(&info, (void*)data, sizeof(info)) ? -EFAULT : access_siginfo(child, &info, true);
    case PTRACE_PEEKSIGINFO:
        return peek_siginfo(child, (void*)address, (void*)data);
    case PTRACE_GETSIGMASK:
    case PTRACE_SETSIGMASK:
        return access_sigmask(child, address, (void*)data, request == PTRACE_SETSIGMASK);
    case PTRACE_GET_SYSCALL_INFO:
        return get_syscall_info(child, address, (void*)data);
    default:
        return arch_ptrace(child, request, address, data);
    }
}

SYSCALL_DEFINE4(ptrace, u64, request, pid_t, pid, u64, address, u64, data) {
    if (request == PTRACE_TRACEME) return trace_me();

    struct task_struct* child = find_get_task_by_vpid(pid);
    if (!child) return -ESRCH;

    i64 result;

    if (request == PTRACE_ATTACH || request == PTRACE_SEIZE) {
        result = attach(child, request == PTRACE_SEIZE, address, data);
    } else {
        result = check_attach(child, request == PTRACE_KILL || request == PTRACE_INTERRUPT);

        if (result) {
            // Not traced, or running
        } else if (request == PTRACE_KILL) {
            send_sig(SIGKILL, child, false);
        } else if (request == PTRACE_INTERRUPT) {
            result = interrupt(child, false);
        } else {
            result = request_stopped(child, request, address, data);
        }
    }

    put_task_struct(child);

    return result;
}

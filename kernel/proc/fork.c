#include <nucleus/kernel.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/ipc.h>
#include <nucleus/proc/pidfd.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/proc/ptrace.h>
#include <nucleus/proc/sched.h>
#include <nucleus/tty/tty.h>
#include <nucleus/smp/smp.h>
#include <nucleus/uaccess.h>
#include "internal.h"

#define STACK_CACHE_SIZE 16
#define DEFAULT_STACK_LIMIT (8ULL << 20)

static struct sighand_struct init_sighand = { .count = 1 };

static struct signal_struct init_signal = {
    .count = 1,
    .nr_threads = 1,
    .live = 1,
    .leader = &init_task,
    .thread_head = LIST_HEAD_INIT(init_signal.thread_head),
    .children = LIST_HEAD_INIT(init_signal.children),
    .shared_pending = { LIST_HEAD_INIT(init_signal.shared_pending.queue), 0 },
    .wait_chldexit = { SPINLOCK_INIT, LIST_HEAD_INIT(init_signal.wait_chldexit.entries) },
    .wait_exit = { SPINLOCK_INIT, LIST_HEAD_INIT(init_signal.wait_exit.entries) },
    .timers = LIST_HEAD_INIT(init_signal.timers),
    .rlim = {
        [0 ... RLIM_NLIMITS - 1] = { RLIM_INFINITY, RLIM_INFINITY },
        [RLIMIT_STACK] = { DEFAULT_STACK_LIMIT, RLIM_INFINITY },
        [RLIMIT_CORE] = { 0, RLIM_INFINITY },
        [RLIMIT_NOFILE] = { VFS_MAX_FDS, VFS_MAX_FDS },
        [RLIMIT_MEMLOCK] = { 8ULL << 20, 8ULL << 20 },
        [12] = { 0, 0 }, // RLIMIT_MSGQUEUE, NICE and RTPRIO: nothing of it exists
        [13] = { 0, 0 },
        [14] = { 0, 0 },
    },
};

// Process 0: the boot CPU, which becomes its idle task. It is the parent of
// all kernel threads and of init.
struct task_struct init_task = {
    .state = TASK_RUNNING,
    .flags = PF_KTHREAD | PF_IDLE,
    .usage = 2,
    .comm = "swapper/0",
    .group_leader = &init_task,
    .real_parent = &init_task,
    .signal = &init_signal,
    .sighand = &init_sighand,
    .files = &init_files,
    .fs = &init_fs,
    .nsproxy = &init_nsproxy,
    .pid_ns = &init_pid_ns,
    .run_node = LIST_HEAD_INIT(init_task.run_node),
    .pid_node = LIST_HEAD_INIT(init_task.pid_node),
    .tasks = LIST_HEAD_INIT(init_task.tasks),
    .thread_node = LIST_HEAD_INIT(init_task.thread_node),
    .sibling = LIST_HEAD_INIT(init_task.sibling),
    .ptraced = LIST_HEAD_INIT(init_task.ptraced),
    .ptrace_node = LIST_HEAD_INIT(init_task.ptrace_node),
    .pending = { LIST_HEAD_INIT(init_task.pending.queue), 0 },
    .saved_sigmask = 0,
    .cred = {
        .cap_permitted = CAP_FULL,
        .cap_effective = CAP_FULL,
        .cap_bset = CAP_FULL,
        .user_ns = &init_user_ns,
    },
    .sas_ss_flags = 0,
};

static kmem_cache_t* task_cache = NULL;
static void* stack_cache[STACK_CACHE_SIZE];
static spinlock_t stack_lock = SPINLOCK_INIT;

void fork_init(void) {
    task_cache = kmem_cache_create("task_struct", sizeof(struct task_struct), 16, NULL);

    if (!task_cache)
        pr_crit("fork: cannot create task cache\n");
}

// Stacks come from vmalloc, so an overflow hits a guard page. Unmapping one
// interrupts all CPUs, so keep some for reuse.
static void* alloc_stack(void) {
    void* stack = NULL;
    u64 flags = lock_acquire_irqsave(&stack_lock);

    for (int i = 0; i < STACK_CACHE_SIZE && !stack; i++) {
        stack = stack_cache[i];
        stack_cache[i] = NULL;
    }

    lock_release_irqrestore(&stack_lock, flags);

    return stack ? stack : vmalloc(THREAD_SIZE);
}

static void free_stack(void* stack) {
    u64 flags = lock_acquire_irqsave(&stack_lock);

    for (int i = 0; i < STACK_CACHE_SIZE && stack; i++) {
        if (!stack_cache[i]) {
            stack_cache[i] = stack;
            stack = NULL;
        }
    }

    lock_release_irqrestore(&stack_lock, flags);
    vfree(stack);
}

void put_signal_struct(struct signal_struct* signal) {
    if (!signal || __atomic_sub_fetch(&signal->count, 1, __ATOMIC_ACQ_REL)) return;

    kfree(signal);
}

void put_sighand(struct sighand_struct* sighand) {
    if (!sighand || __atomic_sub_fetch(&sighand->count, 1, __ATOMIC_ACQ_REL)) return;

    kfree(sighand);
}

void put_task_struct(struct task_struct* task) {
    if (__atomic_sub_fetch(&task->usage, 1, __ATOMIC_ACQ_REL)) return;

    put_signal_struct(task->signal);
    put_user_ns(task->cred.user_ns);
    put_seccomp(task);
    free_stack(task->stack);
    kmem_cache_free(task_cache, task);
}

void set_task_comm(struct task_struct* task, cstr name) {
    char comm[TASK_COMM_LEN] = { 0 };

    strncpy(comm, name, TASK_COMM_LEN - 1);
    memcpy(task->comm, comm, TASK_COMM_LEN);
}

static struct task_struct* dup_task_struct(void) {
    struct task_struct* task = kmem_cache_alloc(task_cache);
    if (!task) return NULL;

    if (!(current->flags & PF_KTHREAD)) {
        // The registers of this CPU are newer than the saved ones
        fpu_save(current->thread.fpu);
    }

    *task = *current;
    task->stack = NULL;
    task->usage = 2; // one for the scheduler, one until it is reaped
    task->state = TASK_UNINTERRUPTIBLE;
    task->on_rq = false;
    task->on_cpu = false;
    lock_init(&task->pi_lock);
    INIT_LIST_HEAD(&task->run_node);
    INIT_LIST_HEAD(&task->pid_node);
    INIT_LIST_HEAD(&task->tasks);
    INIT_LIST_HEAD(&task->thread_node);
    INIT_LIST_HEAD(&task->sibling);
    INIT_LIST_HEAD(&task->ptraced);
    INIT_LIST_HEAD(&task->ptrace_node);
    init_sigpending(&task->pending);
    task->sigpending = false;
    task->real_blocked = 0;
    task->stop_pending = false;
    task->stop_signal = 0;
    task->tracer = NULL;
    task->syscall_work = 0;
    task->seccomp = (struct seccomp) { 0 };
    task->ptrace_options = 0;
    task->ptrace_seized = task->trap_stop = task->trap_notify = task->listening = false;
    task->stop_report = 0;
    task->last_siginfo = NULL;
    task->creator = current->pid;
    task->restore_sigmask = false;
    task->restart_block.fn = NULL;
    task->flags &= ~(PF_IDLE | PF_EXITING);
    task->exit_state = 0;
    task->exit_code = 0;
    task->did_exec = false;
    task->mm = NULL;
    task->fs = NULL;
    task->files = NULL;
    task->signal = NULL;
    task->sighand = NULL;
    task->set_child_tid = NULL;
    task->clear_child_tid = NULL;
    task->robust_list = NULL;
    task->sem_undo = NULL;
    task->vfork_done = NULL;
    task->pagefault_disabled = 0;
    task->sum_exec_runtime = 0;
    task->utime = task->stime = 0;
    task->min_flt = task->maj_flt = 0;
    task->nvcsw = task->nivcsw = 0;
    task->start_time = ktime_get_ns();

    return task;
}

// The idle task of a CPU runs on that CPU's own stack
struct task_struct* alloc_idle_task(u32 cpu) {
    struct task_struct* task = kmem_cache_zalloc(task_cache);
    if (!task) return NULL;

    *task = init_task;
    snprintf(task->comm, sizeof(task->comm), "swapper/%u", cpu);
    task->on_cpu = false;
    INIT_LIST_HEAD(&task->run_node);
    INIT_LIST_HEAD(&task->pid_node);
    INIT_LIST_HEAD(&task->tasks);
    INIT_LIST_HEAD(&task->thread_node);
    INIT_LIST_HEAD(&task->sibling);
    INIT_LIST_HEAD(&task->ptraced);
    INIT_LIST_HEAD(&task->ptrace_node);
    init_sigpending(&task->pending);

    return task;
}

static struct sighand_struct* copy_sighand(u64 flags) {
    struct sighand_struct* old = current->sighand;

    if (flags & CLONE_SIGHAND) {
        __atomic_add_fetch(&old->count, 1, __ATOMIC_RELAXED);
        return old;
    }

    struct sighand_struct* sighand = kmalloc(sizeof(*sighand));
    if (!sighand) return NULL;

    u64 irq = lock_acquire_irqsave(&old->siglock);

    memcpy(sighand->action, old->action, sizeof(sighand->action));
    lock_release_irqrestore(&old->siglock, irq);
    sighand->count = 1;
    lock_init(&sighand->siglock);

    return sighand;
}

static struct signal_struct* copy_signal(u64 flags) {
    struct signal_struct* old = current->signal;

    if (flags & CLONE_THREAD) {
        __atomic_add_fetch(&old->count, 1, __ATOMIC_RELAXED);
        return old;
    }

    struct signal_struct* signal = kzalloc(sizeof(*signal));
    if (!signal) return NULL;

    signal->count = 1;
    INIT_LIST_HEAD(&signal->thread_head);
    INIT_LIST_HEAD(&signal->children);
    init_sigpending(&signal->shared_pending);
    init_waitqueue_head(&signal->wait_chldexit);
    init_waitqueue_head(&signal->wait_exit);
    INIT_LIST_HEAD(&signal->timers);
    itimers_init(signal);
    signal->start_time = ktime_get_ns();
    memcpy(signal->rlim, old->rlim, sizeof(signal->rlim));
    signal->oom_score_adj = old->oom_score_adj;

    return signal;
}

u64 total_forks = 0;                // protected by tasklist_lock

static int check_clone_flags(u64 flags) {
    if (flags & CLONE_NEWCGROUP) return -EINVAL;
    if ((flags & CLONE_PIDFD) && (flags & (CLONE_THREAD | CLONE_DETACHED))) return -EINVAL;
    if ((flags & CLONE_NEWIPC) && (flags & CLONE_SYSVSEM)) return -EINVAL;
    if ((flags & (CLONE_NEWNS | CLONE_NEWUSER)) && (flags & CLONE_FS)) return -EINVAL;
    if ((flags & (CLONE_NEWUSER | CLONE_NEWPID)) && (flags & (CLONE_THREAD | CLONE_PARENT))) return -EINVAL;
    if ((flags & (CLONE_THREAD | CLONE_VM)) == (CLONE_THREAD | CLONE_VM) && current->nsproxy->pid_ns != current->pid_ns)
        return -EINVAL;
    if ((flags & CLONE_THREAD) && !(flags & CLONE_SIGHAND)) return -EINVAL;
    if ((flags & CLONE_SIGHAND) && !(flags & CLONE_VM)) return -EINVAL;
    if ((flags & CLONE_SIGHAND) && (flags & CLONE_CLEAR_SIGHAND)) return -EINVAL;

    // init must stay the parent of what it creates
    if ((flags & CLONE_PARENT) && (current->signal->flags & SIGNAL_UNKILLABLE)) return -EINVAL;

    return 0;
}

static u32 count_processes(uid_t uid) {
    struct task_struct* p;
    u32 count = 0;

    for_each_process(p) {
        if (p->cred.uid == uid)
            count += p->signal->nr_threads;
    }

    return count;
}

// Makes the new task visible to the others
static int link_task(struct task_struct* task, struct kernel_clone_args* args) {
    bool thread = args->flags & CLONE_THREAD;
    u64 irq = lock_acquire_irqsave(&tasklist_lock);
    int result = 0;

    lock_acquire(&current->sighand->siglock);

    // A signal to the whole process or group must not miss the child: take it
    // first, and start over
    if (signal_pending(current) && !(current->flags & PF_KTHREAD))
        result = -ERESTARTNOINTR;
    else if (!capable(CAP_SYS_RESOURCE) && !capable(CAP_SYS_ADMIN) && count_processes(current->cred.uid) >= rlimit(RLIMIT_NPROC))
        result = -EAGAIN;
    else
        result = task->pid = alloc_pid(task->nsproxy->pid_ns);

    if (result < 0) {
        lock_release(&current->sighand->siglock);
        lock_release_irqrestore(&tasklist_lock, irq);
        return result;
    }

    struct signal_struct* signal = task->signal;

    // Under the lock, so that no new thread misses a filter for all of them
    if (!args->fn)
        copy_seccomp(task);

    // Its number keeps the namespace
    task->pid_ns = task->nsproxy->pid_ns;

    if (thread) {
        task->tgid = current->tgid;
        task->group_leader = current->group_leader;
        task->real_parent = current->real_parent;
        task->exit_signal = -1;
    } else {
        task->tgid = task->pid;
        task->group_leader = task;
        task->exit_signal = args->exit_signal;
        signal->leader = task;

        struct task_struct* leader = current->group_leader;

        // Threads of the kernel do not belong to the process that starts them
        if (task->flags & PF_KTHREAD)
            leader = &init_task;

        task->real_parent = args->flags & CLONE_PARENT ? leader->real_parent : leader;

        if (args->flags & CLONE_PARENT)
            task->exit_signal = leader->exit_signal;

        signal->pgrp = leader->signal->pgrp;
        signal->session = leader->signal->session;

        if (leader->signal->tty)
            signal->tty = tty_get(leader->signal->tty);

        // The first one of a namespace looks after those whose parent is gone
        if (task->pid_ns->level && !task->pid_ns->reaper) {
            task->pid_ns->reaper = task;
            signal->flags |= SIGNAL_UNKILLABLE;
        }

        // Process 1 starts the first session and cannot be killed by accident
        if (task->pid == 1) {
            signal->flags |= SIGNAL_UNKILLABLE;
            signal->pgrp = signal->session = 0;
        }

        list_add_tail(&task->tasks, &task_list);
        list_add_tail(&task->sibling, &task->real_parent->signal->children);
    }

    list_add_tail(&task->thread_node, &signal->thread_head);
    signal->nr_threads++;
    __atomic_add_fetch(&signal->live, 1, __ATOMIC_RELAXED);
    attach_pid(task);
    total_forks++;

    if (args->traced && current->tracer)
        ptrace_init_child(task);

    get_task_struct(task); // for the caller

    lock_release(&current->sighand->siglock);
    lock_release_irqrestore(&tasklist_lock, irq);

    return 0;
}

// First thing a new process does, before it goes to user mode
static int child_return(void* data) {
    (void)data;

    if (current->set_child_tid)
        put_user(pid_vnr(current->pid), current->set_child_tid);

    return 0;
}

// Called when the function of a new task returned. Kernel threads end here,
// unless they have become a user program by exec.
void ret_from_kernel_thread(int code) {
    if (current->flags & PF_KTHREAD)
        do_exit((code & 0xFF) << 8);
}

static struct task_struct* copy_process(struct kernel_clone_args* args) {
    u64 flags = args->flags;
    int result = check_clone_flags(flags);
    if (result < 0) return (struct task_struct*)(i64)result;

    struct task_struct* task = dup_task_struct();
    if (!task) return (struct task_struct*)(i64)-ENOMEM;

    if (args->fn) {
        task->flags |= PF_KTHREAD;
        task->cred = init_task.cred;
        task->blocked = 0;
        task->nice = 0;
        set_task_comm(task, args->name);
    }

    // Whatever happens next, put_task_struct() drops this
    get_user_ns(task->cred.user_ns);

    if (flags & CLONE_NEWUSER) {
        struct user_namespace* ns = create_user_ns(&current->cred);

        if (IS_ERR(ns)) {
            result = PTR_ERR(ns);
            task->nsproxy = NULL;
            goto fail;
        }

        put_user_ns(task->cred.user_ns);
        cred_enter_user_ns(&task->cred, ns);
    }

    // Put back by put_nsproxy(), whatever happens next
    struct nsproxy* old_ns = args->fn ? &init_nsproxy : task->nsproxy;

    task->nsproxy = NULL;

    task->stack = alloc_stack();
    if (!task->stack) goto fail;

    task->cpus_mask = args->cpu >= 0 ? 1ULL << args->cpu :
                      args->fn || (current->flags & PF_IDLE) ? ~0ULL : current->cpus_mask;

    // Threads of the kernel often start while a program waits for something, but its files are not theirs
    const struct task_struct* from = args->fn ? &init_task : current;

    if (flags & CLONE_FILES) {
        __atomic_add_fetch(&from->files->count, 1, __ATOMIC_RELAXED);
        task->files = from->files;
    } else {
        task->files = dup_files(from->files);
    }

    if (flags & CLONE_FS) {
        __atomic_add_fetch(&from->fs->count, 1, __ATOMIC_RELAXED);
        task->fs = from->fs;
    } else {
        task->fs = dup_fs(from->fs);
    }

    task->sighand = copy_sighand(flags);
    task->signal = copy_signal(flags);

    if (!task->files || !task->fs || !task->sighand || !task->signal) goto fail;

#ifdef CONFIG_SYSVIPC
    if ((flags & CLONE_SYSVSEM) && !args->fn && !(task->sem_undo = share_sem_undo())) goto fail;
#endif

    task->nsproxy = old_ns;
    result = copy_namespaces(flags, task);
    if (result < 0) goto fail;

    result = -ENOMEM;

    if (flags & CLONE_CLEAR_SIGHAND)
        flush_signal_handlers(task, false);

    if (!args->fn && current->mm) {
        if (flags & CLONE_VM) {
            __atomic_add_fetch(&current->mm->count, 1, __ATOMIC_RELAXED);
            task->mm = current->mm;
        } else {
            task->mm = dup_mm(current->mm);
            if (!task->mm) goto fail;
        }
    }

    // A new thread cannot use the alternate signal stack of its creator
    if ((flags & (CLONE_VM | CLONE_VFORK)) == CLONE_VM) {
        task->sas_ss_sp = 0;
        task->sas_ss_size = 0;
        task->sas_ss_flags = 0;
    }

    interrupt_frame_t* regs = task_pt_regs(task);

    if (args->fn) {
        memset(regs, 0, sizeof(*regs));
        fpu_init_state(task->thread.fpu);
        task->thread.fsbase = task->thread.gsbase = 0;
    } else {
        *regs = *task_pt_regs(current);
        regs->rax = 0;
        arch_disable_step(task);

        if (args->stack)
            regs->rsp = args->stack;

        if (flags & CLONE_SETTLS) {
            // Loading an address that is not canonical would fault
            result = -EPERM;
            if (args->tls >= TASK_SIZE) goto fail;

            task->thread.fsbase = args->tls;
        }
    }

    arch_setup_task(task, args->fn ? args->fn : child_return, args->fn_arg);

    if (flags & CLONE_CHILD_SETTID)
        task->set_child_tid = args->child_tid;

    if (flags & CLONE_CHILD_CLEARTID)
        task->clear_child_tid = args->child_tid;

    result = link_task(task, args);
    if (!result) return task;

fail:
#ifdef CONFIG_SYSVIPC
    exit_sem(task);
#endif
    mmput(task->mm);
    put_files(task->files);
    put_fs(task->fs);
    put_sighand(task->sighand);
    put_nsproxy(task->nsproxy);
    task->usage = 1;
    put_task_struct(task);

    return (struct task_struct*)(i64)result;
}

// Called when a task gives up its address space. Wakes a parent in vfork().
void mm_release(struct task_struct* task) {
    if (task->clear_child_tid && task->mm) {
        // Nobody else can see the word if this was the last user
        if (__atomic_load_n(&task->mm->count, __ATOMIC_ACQUIRE) > 1) {
            put_user(0, task->clear_child_tid);
            do_futex((u32*)task->clear_child_tid, 1 /* FUTEX_WAKE */, 1, 0, NULL, 0, 0);
        }

        task->clear_child_tid = NULL;
    }

    u64 flags = lock_acquire_irqsave(&tasklist_lock);

    if (task->vfork_done) {
        struct task_struct* parent = *task->vfork_done;

        __atomic_store_n(task->vfork_done, NULL, __ATOMIC_RELEASE);
        task->vfork_done = NULL;
        try_to_wake_up(parent, TASK_NORMAL);
    }

    lock_release_irqrestore(&tasklist_lock, flags);
}

static void wait_for_vfork_done(struct task_struct* child, struct task_struct** waiting) {
    for (;;) {
        set_current_state(TASK_KILLABLE);

        if (!__atomic_load_n(waiting, __ATOMIC_ACQUIRE) || fatal_signal_pending(current)) break;

        schedule();
    }

    set_current_state(TASK_RUNNING);

    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    child->vfork_done = NULL;
    lock_release_irqrestore(&tasklist_lock, flags);
}

pid_t kernel_clone(struct kernel_clone_args* args) {
    struct task_struct* waiting = current;
    int event = 0;

    if (!(args->flags & CLONE_UNTRACED) && !args->fn) {
        event = args->flags & CLONE_VFORK ? PTRACE_EVENT_VFORK :
                args->exit_signal != SIGCHLD || (args->flags & CLONE_THREAD) ? PTRACE_EVENT_CLONE : PTRACE_EVENT_FORK;

        if (!ptrace_event_enabled(current, event))
            event = 0;

        args->traced = event || (args->flags & CLONE_PTRACE);
    }

    struct task_struct* task = copy_process(args);

    if ((i64)task < 0 && (i64)task > -4096) return (i64)task;

    pid_t pid = task->pid;

    if (args->flags & CLONE_PARENT_SETTID)
        put_user(pid_vnr(pid), args->parent_tid);

    // It has not run yet, so nobody has to know if this fails
    if (args->flags & CLONE_PIDFD) {
        i64 fd = pidfd_open(task, 0);

        if (fd < 0 || put_user((int)fd, args->pidfd)) {
            if (fd >= 0)
                vfs_close(fd);

            send_sig(SIGKILL, task, true);
        }
    }

    if (args->flags & CLONE_VFORK)
        task->vfork_done = &waiting;

    wake_up_new_task(task);

    if (event)
        ptrace_event_pid(event, pid);

    if (args->flags & CLONE_VFORK) {
        wait_for_vfork_done(task, &waiting);
        ptrace_event_pid(PTRACE_EVENT_VFORK_DONE, pid);
    }

    put_task_struct(task);

    return pid_vnr(pid);
}

pid_t kernel_thread(int (*fn)(void*), void* arg, cstr name, int cpu) {
    struct kernel_clone_args args = {
        .fn = fn,
        .fn_arg = arg,
        .name = name,
        .cpu = cpu,
        .flags = CLONE_FS | CLONE_FILES,
        .exit_signal = SIGCHLD,
    };

    return kernel_clone(&args);
}

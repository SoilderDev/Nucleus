#include <nucleus/bpf.h>
#include <nucleus/errno.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/ptrace.h>
#include <nucleus/proc/seccomp.h>
#include <nucleus/syscall.h>
#include <nucleus/uaccess.h>
#include <nucleus/unistd.h>

#define SECCOMP_SET_MODE_STRICT  0
#define SECCOMP_SET_MODE_FILTER  1
#define SECCOMP_GET_ACTION_AVAIL 2

#define SECCOMP_FILTER_FLAG_TSYNC       1
#define SECCOMP_FILTER_FLAG_LOG         2
#define SECCOMP_FILTER_FLAG_SPEC_ALLOW  4
#define SECCOMP_FILTER_FLAG_TSYNC_ESRCH 16

// From the most to the least severe, if they are seen as signed numbers
#define SECCOMP_RET_KILL_PROCESS 0x80000000U
#define SECCOMP_RET_KILL_THREAD  0x00000000U
#define SECCOMP_RET_TRAP         0x00030000U
#define SECCOMP_RET_ERRNO        0x00050000U
#define SECCOMP_RET_TRACE        0x7FF00000U
#define SECCOMP_RET_LOG          0x7FFC0000U
#define SECCOMP_RET_ALLOW        0x7FFF0000U
#define SECCOMP_RET_ACTION       0xFFFF0000U
#define SECCOMP_RET_DATA         0x0000FFFFU

#define SYS_SECCOMP 1               // si_code

#define MAX_INSNS_PER_PATH 32768

struct seccomp_filter {
    u32 refs;
    u32 count;                      // of all filters up to this one
    u32 total;                      // their instructions
    bool log;
    struct seccomp_filter* prev;
    u32 length;
    struct sock_filter insns[];
};

struct seccomp_data {
    i32 nr;
    u32 arch;
    u64 ip;
    u64 args[6];
};

// Their life

static void put_filter(struct seccomp_filter* filter) {
    while (filter && !__atomic_sub_fetch(&filter->refs, 1, __ATOMIC_ACQ_REL)) {
        struct seccomp_filter* prev = filter->prev;

        kfree(filter);
        filter = prev;
    }
}

void put_seccomp(struct task_struct* task) {
    put_filter(task->seccomp.filter);
}

void copy_seccomp(struct task_struct* task) {
    task->seccomp = current->seccomp;
    task->no_new_privs = current->no_new_privs;

    if (task->seccomp.filter)
        __atomic_add_fetch(&task->seccomp.filter->refs, 1, __ATOMIC_RELAXED);
    if (task->seccomp.mode)
        __atomic_or_fetch(&task->syscall_work, SYSCALL_WORK_SECCOMP, __ATOMIC_RELEASE);
}

u32 seccomp_filter_count(const struct task_struct* task) {
    return task->seccomp.filter ? task->seccomp.filter->count : 0;
}

// Running them

static bool load(const void* data, i32 offset, u32 size, u32* out) {
    if (size != 4 || offset < 0 || offset > (i32)sizeof(struct seccomp_data) - 4) return false;

    memcpy(out, (const u8*)data + offset, 4);

    return true;
}

// All filters run, and the most severe answer counts
static u32 run_filters(const struct seccomp_data* data, bool* log) {
    const struct seccomp_filter* f = __atomic_load_n(&current->seccomp.filter, __ATOMIC_ACQUIRE);
    u32 result = SECCOMP_RET_ALLOW;

    for (; f; f = f->prev) {
        u32 answer = bpf_run(f->insns, f->length, load, data, sizeof(*data));

        if ((i32)(answer & SECCOMP_RET_ACTION) < (i32)(result & SECCOMP_RET_ACTION)) {
            result = answer;
            *log = f->log;
        }
    }

    return result;
}

static void report(i32 nr, u32 action) {
    pr_notice("seccomp: %s[%d] system call %d, action 0x%x\n", current->comm, current->pid, nr, action);
}

static void trap(const struct seccomp_data* data, u32 reason) {
    siginfo_t info = { .si_signo = SIGSYS, .si_errno = reason, .si_code = SYS_SECCOMP };

    info.si_call_addr = (void*)data->ip;
    info.si_syscall = data->nr;
    info.si_arch = data->arch;
    force_sig_info(&info);
}

static i32 strict(i32 nr, u32 arch) {
    // exit, read, write and both sigreturn calls of the i386
    if (arch == AUDIT_ARCH_I386) {
        if (nr == 1 || nr == 3 || nr == 4 || nr == 119 || nr == 173) return nr;

        do_exit(SIGKILL);
    }

    if (nr == __NR_read || nr == __NR_write || nr == __NR_exit || nr == __NR_rt_sigreturn) return nr;

    do_exit(SIGKILL);
}

i32 seccomp_enter(interrupt_frame_t* regs) {
    bool asked = false;

    for (;;) {
        struct seccomp_data data = {
            .nr = regs->error, .ip = regs->rip,
        };

        data.arch = arch_syscall_args(current, data.args);

        bool log = false;

        if (current->seccomp.mode == SECCOMP_MODE_STRICT) return strict(data.nr, data.arch);

        u32 result = run_filters(&data, &log);
        u32 action = result & SECCOMP_RET_ACTION;
        u32 reason = result & SECCOMP_RET_DATA;

        if (action == SECCOMP_RET_ALLOW) return data.nr;
        if (log || action == SECCOMP_RET_LOG)
            report(data.nr, action);

        switch (action) {
        case SECCOMP_RET_LOG:
            return data.nr;
        case SECCOMP_RET_ERRNO:
            regs->rax = -(i64)(reason > 4095 ? 4095 : reason);
            return -1;
        case SECCOMP_RET_TRAP:
            // As if it had never been called
            regs->rax = regs->error;
            trap(&data, reason);
            return -1;
        case SECCOMP_RET_TRACE:
            // The tracer can change the call, which is then looked at again, but only once
            if (asked) return data.nr;

            regs->rax = -ENOSYS;

            if (!ptrace_event_enabled(current, PTRACE_EVENT_SECCOMP)) return -1;

            ptrace_event(PTRACE_EVENT_SECCOMP, reason);

            if (fatal_signal_pending(current) || (i32)regs->error < 0) return -1;

            asked = true;
            continue;
        case SECCOMP_RET_KILL_THREAD:
            if (current->signal->nr_threads > 1)
                do_exit(SIGSYS);
        }

        // Also for answers that nobody knows
        do_group_exit(SIGSYS);
    }
}

// Adding them

static bool allowed_code(u16 code) {
    switch (BPF_CLASS(code)) {
    case BPF_LD:
        return code == (BPF_LD | BPF_W | BPF_ABS) || code == (BPF_LD | BPF_W | BPF_LEN) || BPF_MODE(code) == BPF_IMM ||
               BPF_MODE(code) == BPF_MEM;
    case BPF_LDX:
        return BPF_MODE(code) != BPF_MSH;
    case BPF_ALU:
        return BPF_OP(code) != 0x90;
    case BPF_RET:
        return BPF_RVAL(code) != BPF_X;
    default:
        return true;
    }
}

static struct seccomp_filter* read_filter(const void* user) {
    struct sock_fprog prog;

    if (get_user_words(&prog, user, 2)) return ERR_PTR(-EFAULT);
    if (!prog.len || prog.len > BPF_MAXINSNS) return ERR_PTR(-EINVAL);
    if (!current->no_new_privs && !ns_capable(current->cred.user_ns, CAP_SYS_ADMIN)) return ERR_PTR(-EACCES);

    struct seccomp_filter* filter = kmalloc(sizeof(*filter) + prog.len * sizeof(struct sock_filter));
    if (!filter) return ERR_PTR(-ENOMEM);

    *filter = (struct seccomp_filter) { .refs = 1, .length = prog.len };

    int error = copy_from_user(filter->insns, prog.filter, prog.len * sizeof(struct sock_filter)) ? -EFAULT :
                bpf_check(filter->insns, prog.len) ? 0 : -EINVAL;

    for (u32 i = 0; !error && i < prog.len; i++) {
        const struct sock_filter* f = &filter->insns[i];

        if (!allowed_code(f->code) || (f->code == (BPF_LD | BPF_W | BPF_ABS) &&
                                       (f->k >= sizeof(struct seccomp_data) || (f->k & 3))))
            error = -EINVAL;
    }

    if (error) {
        kfree(filter);
        return ERR_PTR(error);
    }

    return filter;
}

static bool is_ancestor(const struct seccomp_filter* old, const struct seccomp_filter* of) {
    if (!old) return true;

    while (of && of != old)
        of = of->prev;

    return of;
}

// A thread that can have the same filters. Otherwise its number is the result.
static pid_t find_unsuitable(void) {
    struct task_struct* t;

    for_each_thread(current, t) {
        if (t == current || t->exit_state) continue;

        if (t->seccomp.mode == SECCOMP_MODE_STRICT || !is_ancestor(t->seccomp.filter, current->seccomp.filter))
            return pid_vnr(t->pid);
    }

    return 0;
}

static void give_to_threads(struct seccomp_filter* filter) {
    struct task_struct* t;

    for_each_thread(current, t) {
        if (t == current || t->exit_state) continue;

        // What a thread uses right now is one of those that lead from the new one
        struct seccomp_filter* old = t->seccomp.filter;

        __atomic_add_fetch(&filter->refs, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&t->seccomp.filter, filter, __ATOMIC_RELEASE);
        put_filter(old);
        t->no_new_privs |= current->no_new_privs;
        t->seccomp.mode = SECCOMP_MODE_FILTER;
        __atomic_or_fetch(&t->syscall_work, SYSCALL_WORK_SECCOMP, __ATOMIC_RELEASE);
    }
}

static i64 add_filter(u32 options, const void* user) {
    if (options & ~(SECCOMP_FILTER_FLAG_TSYNC | SECCOMP_FILTER_FLAG_LOG | SECCOMP_FILTER_FLAG_SPEC_ALLOW |
                    SECCOMP_FILTER_FLAG_TSYNC_ESRCH)) return -EINVAL;

    struct seccomp_filter* filter = read_filter(user);
    if (IS_ERR(filter)) return PTR_ERR(filter);

    i64 result = 0;
    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    struct seccomp_filter* prev = current->seccomp.filter;

    filter->log = options & SECCOMP_FILTER_FLAG_LOG;
    filter->prev = prev;
    filter->count = prev ? prev->count + 1 : 1;
    filter->total = filter->length + 4 + (prev ? prev->total : 0);

    if (current->seccomp.mode == SECCOMP_MODE_STRICT)
        result = -EINVAL;
    else if (filter->total > MAX_INSNS_PER_PATH)
        result = -ENOMEM;
    else if (options & SECCOMP_FILTER_FLAG_TSYNC)
        result = find_unsuitable();

    if (result > 0 && (options & SECCOMP_FILTER_FLAG_TSYNC_ESRCH))
        result = -ESRCH;

    if (!result) {
        // It takes over the reference to the one before
        __atomic_store_n(&current->seccomp.filter, filter, __ATOMIC_RELEASE);
        current->seccomp.mode = SECCOMP_MODE_FILTER;
        __atomic_or_fetch(&current->syscall_work, SYSCALL_WORK_SECCOMP, __ATOMIC_RELEASE);

        if (options & SECCOMP_FILTER_FLAG_TSYNC)
            give_to_threads(filter);
    }

    lock_release_irqrestore(&tasklist_lock, flags);

    if (result)
        kfree(filter);

    return result;
}

static i64 set_strict(void) {
    if (current->seccomp.mode && current->seccomp.mode != SECCOMP_MODE_STRICT) return -EINVAL;

    current->seccomp.mode = SECCOMP_MODE_STRICT;
    __atomic_or_fetch(&current->syscall_work, SYSCALL_WORK_SECCOMP, __ATOMIC_RELEASE);

    return 0;
}

static i64 action_available(const u32* user) {
    u32 action;

    if (copy_from_user(&action, user, sizeof(action))) return -EFAULT;

    switch (action) {
    case SECCOMP_RET_KILL_PROCESS: case SECCOMP_RET_KILL_THREAD: case SECCOMP_RET_TRAP: case SECCOMP_RET_ERRNO:
    case SECCOMP_RET_TRACE: case SECCOMP_RET_LOG: case SECCOMP_RET_ALLOW:
        return 0;
    default:
        return -EOPNOTSUPP;
    }
}

SYSCALL_DEFINE3(seccomp, u32, operation, u32, options, const void*, args) {
    switch (operation) {
    case SECCOMP_SET_MODE_STRICT:
        return options || args ? -EINVAL : set_strict();
    case SECCOMP_SET_MODE_FILTER:
        return add_filter(options, args);
    case SECCOMP_GET_ACTION_AVAIL:
        return options ? -EINVAL : action_available(args);
    default:
        return -EINVAL;
    }
}

i64 prctl_set_seccomp(u64 mode, const void* filter) {
    switch (mode) {
    case SECCOMP_MODE_STRICT:
        return set_strict();
    case SECCOMP_MODE_FILTER:
        return add_filter(0, filter);
    default:
        return -EINVAL;
    }
}

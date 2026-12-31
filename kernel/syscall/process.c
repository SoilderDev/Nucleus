#include <nucleus/proc/futex.h>
#include <nucleus/proc/pidfd.h>
#include <nucleus/proc/ptrace.h>
#include <nucleus/proc/wait.h>
#include <nucleus/smp/smp.h>
#include <nucleus/tty/tty.h>
#include "internal.h"

#define CLONE_ARGS_SIZE_VER0 64
#define PRIO_PROCESS 0
#define PRIO_PGRP    1
#define PRIO_USER    2
#define SCHED_OTHER 0
#define SCHED_FIFO  1
#define SCHED_RR    2
#define SCHED_BATCH 3
#define SCHED_IDLE  5
#define SCHED_RESET_ON_FORK 0x40000000
#define INT_MIN (-0x7FFFFFFF - 1)

// Creation

SYSCALL_DEFINE0(fork) {
    struct kernel_clone_args args = { .exit_signal = SIGCHLD, .cpu = -1 };

    return kernel_clone(&args);
}

SYSCALL_DEFINE0(vfork) {
    struct kernel_clone_args args = { .flags = CLONE_VFORK | CLONE_VM, .exit_signal = SIGCHLD, .cpu = -1 };

    return kernel_clone(&args);
}

SYSCALL_DEFINE5(clone, u64, flags, u64, stack, int*, parent_tid, int*, child_tid, u64, tls) {
    struct kernel_clone_args args = {
        .flags = (u32)flags & ~CSIGNAL,
        .exit_signal = flags & CSIGNAL,
        .stack = stack,
        .tls = tls,
        .parent_tid = parent_tid,
        .child_tid = child_tid,
        .pidfd = parent_tid,
        .cpu = -1,
    };

    // Both would be written to the same place
    if ((flags & CLONE_PIDFD) && (flags & CLONE_PARENT_SETTID)) return -EINVAL;

    return kernel_clone(&args);
}

struct clone_args {
    u64 flags;
    u64 pidfd;
    u64 child_tid;
    u64 parent_tid;
    u64 exit_signal;
    u64 stack;
    u64 stack_size;
    u64 tls;
    u64 set_tid;
    u64 set_tid_size;
    u64 cgroup;
};

SYSCALL_DEFINE2(clone3, const struct clone_args*, user, usize, size) {
    struct clone_args in = { 0 };

    if (size > 4096) return -E2BIG;
    if (size < CLONE_ARGS_SIZE_VER0) return -EINVAL;

    // A newer program may pass fields unknown here, as long as they are zero
    for (usize i = sizeof(in); i < size; i++) {
        u8 byte;

        if (get_user(byte, (const u8*)user + i)) return -EFAULT;
        if (byte) return -E2BIG;
    }

    if (copy_from_user(&in, user, size < sizeof(in) ? size : sizeof(in))) return -EFAULT;

    if ((in.flags & (CSIGNAL | CLONE_DETACHED)) || in.flags > (CLONE_CLEAR_SIGHAND << 1) - 1) return -EINVAL;
    if (in.exit_signal > NSIG || in.set_tid || in.set_tid_size) return -EINVAL;
    if ((in.flags & (CLONE_THREAD | CLONE_PARENT)) && in.exit_signal) return -EINVAL;
    if (!in.stack != !in.stack_size) return -EINVAL;
    if (in.stack && !access_ok((void*)in.stack, in.stack_size)) return -EINVAL;

    struct kernel_clone_args args = {
        .flags = in.flags,
        .exit_signal = in.exit_signal,
        .stack = in.stack ? in.stack + in.stack_size : 0,
        .tls = in.tls,
        .parent_tid = (int*)in.parent_tid,
        .child_tid = (int*)in.child_tid,
        .pidfd = (int*)in.pidfd,
        .cpu = -1,
    };

    return kernel_clone(&args);
}

SYSCALL_DEFINE1(set_tid_address, int*, address) {
    current->clear_child_tid = address;

    return pid_vnr(current->pid);
}

SYSCALL_DEFINE3(execve, const char*, path, char* const*, argv, char* const*, envp) {
    return WITH_PATH(name, path, *name ? do_execve(AT_FDCWD, name, argv, envp, false, true) : -ENOENT);
}

SYSCALL_DEFINE5(execveat, int, dirfd, const char*, path, char* const*, argv, char* const*, envp, int, flags) {
    if (flags & ~(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW)) return -EINVAL;

    return WITH_PATH(name, path, *name || (flags & AT_EMPTY_PATH)
        ? do_execve(dirfd, name, argv, envp, flags & AT_SYMLINK_NOFOLLOW, true) : -ENOENT);
}

// End

SYSCALL_DEFINE1(exit, int, code) {
    do_exit((code & 0xFF) << 8);
}

SYSCALL_DEFINE1(exit_group, int, code) {
    do_group_exit((code & 0xFF) << 8);
}

SYSCALL_DEFINE4(wait4, pid_t, pid, int*, status, int, options, struct rusage*, user_usage) {
    if (options & ~(WNOHANG | WUNTRACED | WCONTINUED | __WNOTHREAD | (int)__WCLONE | __WALL)) return -EINVAL;
    if (pid == INT_MIN) return -ESRCH;

    int type = pid == -1 ? P_ALL : pid > 0 ? P_PID : P_PGID;
    pid_t id = pid > 0 ? vpid_to_pid(pid) : pid ? vpid_to_pid(-pid) : current->signal->pgrp;
    struct wait_result result;
    struct rusage usage;
    i64 found = do_wait(type, id, options | WEXITED, &result, user_usage ? &usage : NULL);

    if (found <= 0) return found;
    if (status && put_user(result.status, status)) return -EFAULT;
    if (user_usage && put_user_words(user_usage, &usage, sizeof(usage) / sizeof(i64))) return -EFAULT;

    return found;
}

SYSCALL_DEFINE5(waitid, int, type, pid_t, id, siginfo_t*, user_info, int, options, struct rusage*, user_usage) {
    if (options & ~(WNOHANG | WNOWAIT | WEXITED | WSTOPPED | WCONTINUED | __WNOTHREAD | (int)__WCLONE | __WALL))
        return -EINVAL;
    if (!(options & (WEXITED | WSTOPPED | WCONTINUED))) return -EINVAL;

    if ((type == P_PID && id <= 0) || (type == P_PGID && id < 0) || type < P_ALL || type > P_PIDFD)
        return -EINVAL;

    bool nonblock = false;

    if (type == P_PIDFD) {
        id = pidfd_pid(id, &nonblock);

        if (id <= 0) return id ? id : -ECHILD;

        type = P_PID;
    } else {
        id = type == P_PGID && !id ? current->signal->pgrp : vpid_to_pid(id);
    }

    // Then nothing found is an error
    nonblock = nonblock && !(options & WNOHANG);

    if (nonblock)
        options |= WNOHANG;

    struct wait_result result;
    struct rusage usage;
    i64 found = do_wait(type, id, options, &result, user_usage ? &usage : NULL);

    if (found < 0) return found;
    if (!found && nonblock) return -EAGAIN;

    if (found && user_usage && put_user_words(user_usage, &usage, sizeof(usage) / sizeof(i64))) return -EFAULT;

    if (user_info) {
        siginfo_t info;

        memset(&info, 0, sizeof(info));

        if (found) {
            info.si_signo = SIGCHLD;
            info.si_code = result.code;
            info.si_pid = result.pid;
            info.si_uid = result.uid;
            info.si_status = result.code == CLD_KILLED ? result.status & 0x7F :
                             result.code == CLD_CONTINUED ? SIGCONT : (result.status >> 8) & 0xFF;
        }

        if (put_siginfo(user_info, &info)) return -EFAULT;
    }

    return 0;
}

// Descriptors for processes

SYSCALL_DEFINE2(pidfd_open, pid_t, pid, u32, flags) {
    if ((flags & ~O_NONBLOCK) || pid <= 0) return -EINVAL;

    struct task_struct* task = find_get_task_by_vpid(pid);
    if (!task) return -ESRCH;

    i64 result = thread_group_leader(task) ? pidfd_open(task, flags) : -ENOENT;

    put_task_struct(task);

    return result;
}

// The descriptor of another process
SYSCALL_DEFINE3(pidfd_getfd, int, pidfd, int, fd, u32, flags) {
    bool nonblock;

    if (flags) return -EINVAL;

    pid_t pid = pidfd_pid(pidfd, &nonblock);
    if (pid < 0) return pid;

    u64 irq = lock_acquire_irqsave(&tasklist_lock);
    struct task_struct* task = pid ? find_task_by_pid(pid) : NULL;

    if (task)
        get_task_struct(task);

    lock_release_irqrestore(&tasklist_lock, irq);

    if (!task) return -ESRCH;

    struct file* file = NULL;
    i64 result = -EPERM;

    if (ptrace_may_access(task, PTRACE_MODE_ATTACH | PTRACE_MODE_REALCREDS)) {
        struct files_struct* files = get_task_files(task);

        file = files ? files_get(files, fd) : NULL;
        result = file ? fd_install(file, 0, true) : -EBADF;

        if (result < 0)
            fput(file);
        if (files)
            put_files(files);
    }

    put_task_struct(task);

    return result;
}

// Relations

SYSCALL_DEFINE0(getpid) {
    return pid_vnr(current->tgid);
}

SYSCALL_DEFINE0(gettid) {
    return pid_vnr(current->pid);
}

SYSCALL_DEFINE0(getppid) {
    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    pid_t pid = current->group_leader->real_parent->tgid;

    lock_release_irqrestore(&tasklist_lock, flags);

    return pid_vnr(pid);
}

static i64 get_relation(pid_t pid, bool session) {
    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    struct task_struct* task = pid ? find_task_by_vpid(pid) : current;
    i64 result = !task ? -ESRCH : pid_vnr(session ? task->signal->session : task->signal->pgrp);

    lock_release_irqrestore(&tasklist_lock, flags);

    return result;
}

SYSCALL_DEFINE0(getpgrp) {
    return get_relation(0, false);
}

SYSCALL_DEFINE1(getpgid, pid_t, pid) {
    return get_relation(pid, false);
}

SYSCALL_DEFINE1(getsid, pid_t, pid) {
    return get_relation(pid, true);
}

static struct task_struct* find_group(pid_t pgrp, pid_t session) {
    struct task_struct* p;

    for_each_process(p) {
        if (p->signal->pgrp == pgrp && (!session || p->signal->session == session))
            return p;
    }

    return NULL;
}

// The numbers of a program, not of the kernel
static i64 set_group(pid_t nr, pid_t pgrp_nr) {
    struct task_struct* self = current->group_leader;
    struct task_struct* task = find_task_by_vpid(nr);
    pid_t pid = vpid_to_pid(nr), pgrp = vpid_to_pid(pgrp_nr);

    if (!task) return -ESRCH;
    if (!thread_group_leader(task)) return -EINVAL;

    if (task != self) {
        if (task->real_parent != self) return -ESRCH;
        if (task->signal->session != self->signal->session) return -EPERM;
        if (task->did_exec) return -EACCES;
    }

    // Leads a session, and so its first group
    if (task->signal->session == task->pid) return -EPERM;
    if (pgrp != pid && (!pgrp || !find_group(pgrp, self->signal->session))) return -EPERM;

    pid_t old = task->signal->pgrp;

    task->signal->pgrp = pgrp;
    release_pid(old);

    return 0;
}

SYSCALL_DEFINE2(setpgid, pid_t, pid, pid_t, pgrp) {
    if (!pid)
        pid = pid_vnr(current->tgid);

    if (!pgrp)
        pgrp = pid;

    if (pgrp < 0) return -EINVAL;

    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    i64 result = set_group(pid, pgrp);

    lock_release_irqrestore(&tasklist_lock, flags);

    return result;
}

SYSCALL_DEFINE0(setsid) {
    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    pid_t pid = current->tgid;
    i64 result = -EPERM;

    if (!find_group(pid, 0)) {
        pid_t old_session = current->signal->session, old_group = current->signal->pgrp;

        current->signal->session = pid;
        current->signal->pgrp = pid;
        tty_put(current->signal->tty);
        current->signal->tty = NULL;
        release_pid(old_session);
        release_pid(old_group);
        result = pid_vnr(pid);
    }

    lock_release_irqrestore(&tasklist_lock, flags);

    return result;
}

// Scheduling

SYSCALL_DEFINE0(sched_yield) {
    yield();

    return 0;
}

SYSCALL_DEFINE3(getcpu, u32*, cpu, u32*, node, void*, unused) {
    (void)unused;

    if (cpu && put_user(current->cpu, cpu)) return -EFAULT;
    if (node && put_user(0, node)) return -EFAULT;

    return 0;
}

static struct task_struct* get_task(pid_t pid) {
    return pid ? find_get_task_by_vpid(pid) : get_task_struct(current);
}

static bool may_change(struct task_struct* task) {
    return ns_capable(task->cred.user_ns, CAP_SYS_NICE) || current->cred.euid == task->cred.euid || current->cred.euid == task->cred.uid;
}

SYSCALL_DEFINE3(sched_setaffinity, pid_t, pid, u32, size, const void*, user) {
    u64 mask = 0;

    if (copy_from_user(&mask, user, size < sizeof(mask) ? size : sizeof(mask))) return -EFAULT;

    struct task_struct* task = get_task(pid);
    if (!task) return -ESRCH;

    i64 result = may_change(task) ? sched_setaffinity(task, mask) : -EPERM;

    put_task_struct(task);

    return result;
}

// Returns the size of the mask, unlike the library function
SYSCALL_DEFINE3(sched_getaffinity, pid_t, pid, u32, size, void*, user) {
    if (size < sizeof(u64) || size % sizeof(u64)) return -EINVAL;

    struct task_struct* task = get_task(pid);
    if (!task) return -ESRCH;

    u64 online = smp_cpu_count() < 64 ? (1ULL << smp_cpu_count()) - 1 : ~0ULL;
    u64 mask = task->cpus_mask & online;

    put_task_struct(task);

    return copy_to_user(user, &mask, sizeof(mask)) ? -EFAULT : (i64)sizeof(mask);
}

// There is only the normal policy. SCHED_BATCH and SCHED_IDLE are hints.
static i64 set_policy(pid_t pid, int policy, const int* param) {
    int priority;

    if (pid < 0 || !param) return -EINVAL;
    if (get_user(priority, param)) return -EFAULT;

    policy &= ~SCHED_RESET_ON_FORK;

    struct task_struct* task = get_task(pid);
    if (!task) return -ESRCH;

    put_task_struct(task);

    if (policy == SCHED_FIFO || policy == SCHED_RR) return priority < 1 || priority > 99 ? -EINVAL : -EPERM;
    if (policy != SCHED_OTHER && policy != SCHED_BATCH && policy != SCHED_IDLE) return -EINVAL;

    return priority ? -EINVAL : 0;
}

SYSCALL_DEFINE3(sched_setscheduler, pid_t, pid, int, policy, const int*, param) {
    return policy < 0 ? -EINVAL : set_policy(pid, policy, param);
}

SYSCALL_DEFINE2(sched_setparam, pid_t, pid, const int*, param) {
    return set_policy(pid, SCHED_OTHER, param);
}

static i64 check_task(pid_t pid) {
    if (pid < 0) return -EINVAL;

    struct task_struct* task = get_task(pid);
    if (!task) return -ESRCH;

    put_task_struct(task);

    return 0;
}

SYSCALL_DEFINE1(sched_getscheduler, pid_t, pid) {
    return check_task(pid) ?: SCHED_OTHER;
}

SYSCALL_DEFINE2(sched_getparam, pid_t, pid, int*, param) {
    if (!param) return -EINVAL;

    return check_task(pid) ?: put_user(0, param);
}

struct sched_attr {
    u32 size;
    u32 policy;
    u64 flags;
    i32 nice;
    u32 priority;
    u64 runtime, deadline, period;
};

SYSCALL_DEFINE4(sched_getattr, pid_t, pid, struct sched_attr*, user, u32, size, u32, flags) {
    if (!user || pid < 0 || size < sizeof(struct sched_attr) || size > 4096 || flags) return -EINVAL;

    struct task_struct* task = get_task(pid);
    if (!task) return -ESRCH;

    struct sched_attr attr = { .size = sizeof(attr), .policy = SCHED_OTHER, .nice = task->nice };

    put_task_struct(task);

    return copy_to_user(user, &attr, sizeof(attr)) ? -EFAULT : 0;
}

SYSCALL_DEFINE3(sched_setattr, pid_t, pid, const struct sched_attr*, user, u32, flags) {
    struct sched_attr attr = { 0 };
    u32 size;

    if (!user || pid < 0 || flags) return -EINVAL;
    if (get_user(size, &user->size)) return -EFAULT;
    if (size && size < sizeof(attr)) return -E2BIG;
    if (copy_from_user(&attr, user, sizeof(attr))) return -EFAULT;
    if (attr.policy == SCHED_FIFO || attr.policy == SCHED_RR) return attr.priority - 1 < 99 ? -EPERM : -EINVAL;
    if ((attr.policy != SCHED_OTHER && attr.policy != SCHED_BATCH && attr.policy != SCHED_IDLE) || attr.priority)
        return -EINVAL;

    struct task_struct* task = get_task(pid);
    if (!task) return -ESRCH;

    i64 result = 0;

    if (!may_change(task) || (attr.nice < task->nice && !capable(CAP_SYS_NICE)))
        result = -EPERM;
    else
        set_user_nice(task, attr.nice < -20 ? -20 : attr.nice > 19 ? 19 : attr.nice);

    put_task_struct(task);

    return result;
}

SYSCALL_DEFINE2(sched_rr_get_interval, pid_t, pid, struct timespec*, user) {
    return check_task(pid) ?: put_timespec_ns(user, SLICE_NS);
}

static i64 priority_limit(int policy, int realtime) {
    switch (policy) {
    case SCHED_FIFO:
    case SCHED_RR:
        return realtime;
    case SCHED_OTHER:
    case SCHED_BATCH:
    case SCHED_IDLE:
        return 0;
    default:
        return -EINVAL;
    }
}

SYSCALL_DEFINE1(sched_get_priority_max, int, policy) {
    return priority_limit(policy, 99);
}

SYSCALL_DEFINE1(sched_get_priority_min, int, policy) {
    return priority_limit(policy, 1);
}

static bool selected(struct task_struct* p, int which, int who) {
    return which == PRIO_PROCESS ? p->pid == vpid_to_pid(who) :
           which == PRIO_PGRP ? p->signal->pgrp == vpid_to_pid(who) : p->cred.uid == make_kuid(current->cred.user_ns, who);
}

static int default_who(int which) {
    return which == PRIO_PROCESS ? pid_vnr(current->pid) :
           which == PRIO_PGRP ? pid_vnr(current->signal->pgrp) : (int)from_kuid_munged(current->cred.user_ns, current->cred.uid);
}

static i64 set_nice(struct task_struct* task, int nice, i64 result) {
    if (!may_change(task)) return -EPERM;
    if (nice < task->nice && !capable(CAP_SYS_NICE)) return -EACCES;

    set_user_nice(task, nice);

    return result == -ESRCH ? 0 : result;
}

SYSCALL_DEFINE3(setpriority, int, which, int, who, int, nice) {
    if (which < PRIO_PROCESS || which > PRIO_USER) return -EINVAL;

    if (!who)
        who = default_who(which);

    nice = nice < NICE_MIN ? NICE_MIN : nice > NICE_MAX ? NICE_MAX : nice;

    struct task_struct* p;
    struct task_struct* t;
    i64 result = -ESRCH;
    u64 flags = lock_acquire_irqsave(&tasklist_lock);

    for_each_process(p) {
        for_each_thread(p, t) {
            if (selected(t, which, who))
                result = set_nice(t, nice, result);
        }
    }

    lock_release_irqrestore(&tasklist_lock, flags);

    return result;
}

// Returns 20 - nice, so that the result is never negative
SYSCALL_DEFINE2(getpriority, int, which, int, who) {
    if (which < PRIO_PROCESS || which > PRIO_USER) return -EINVAL;

    if (!who)
        who = default_who(which);

    struct task_struct* p;
    struct task_struct* t;
    i64 result = -ESRCH;
    u64 flags = lock_acquire_irqsave(&tasklist_lock);

    for_each_process(p) {
        for_each_thread(p, t) {
            if (selected(t, which, who) && 20 - t->nice > result)
                result = 20 - t->nice;
        }
    }

    lock_release_irqrestore(&tasklist_lock, flags);

    return result;
}

// Futexes

static i64 restart_futex(struct restart_block* block) {
    u64* args = block->args;
    i64 result = do_futex((u32*)args[0], args[1], args[2], args[3], NULL, 0, args[4]);

    if (result != -ERESTARTSYS) return result;

    block->fn = restart_futex;

    return -ERESTART_RESTARTBLOCK;
}

SYSCALL_DEFINE6(futex, u32*, uaddr, int, op, u32, val, const struct timespec*, timeout, u32*, uaddr2, u32, val3) {
    int cmd = op & FUTEX_CMD_MASK;
    bool wait = cmd == FUTEX_WAIT || cmd == FUTEX_WAIT_BITSET || cmd == FUTEX_LOCK_PI || cmd == FUTEX_LOCK_PI2;
    bool real = (op & FUTEX_CLOCK_REALTIME) || cmd == FUTEX_LOCK_PI;
    u64 ns;

    if ((op & FUTEX_CLOCK_REALTIME) && cmd != FUTEX_WAIT_BITSET && cmd != FUTEX_LOCK_PI2) return -ENOSYS;

    if (!wait || !timeout) return do_futex(uaddr, op, val, 0, uaddr2, (u64)timeout, val3);

    int error = get_timespec_ns(timeout, &ns);
    if (error) return error;

    u64 now = ktime_get_ns();

    // WAIT takes a duration, the others a point in time
    if (cmd == FUTEX_WAIT) {
        ns = ns < INT64_MAX - now ? now + ns : INT64_MAX;
    } else if (real) {
        i64 offset = ktime_get_real_ns() - now;
        ns = (i64)ns > offset ? ns - offset : 1;
    }

    struct restart_block* block = &current->restart_block;

    block->args[0] = (u64)uaddr;
    block->args[1] = op;
    block->args[2] = val;
    block->args[3] = ns ? ns : 1;
    block->args[4] = val3;

    return restart_futex(block);
}

SYSCALL_DEFINE2(set_robust_list, struct robust_list_head*, head, usize, size) {
    if (size != (in_ia32_syscall() ? sizeof(*head) / 2 : sizeof(*head))) return -EINVAL;

    current->robust_list = head;
    current->ia32_robust_list = in_ia32_syscall();

    return 0;
}

SYSCALL_DEFINE3(get_robust_list, pid_t, pid, struct robust_list_head**, head, usize*, size) {
    struct task_struct* task = get_task(pid);
    if (!task) return -ESRCH;

    struct robust_list_head* list = task->robust_list;
    bool allowed = may_change(task);

    put_task_struct(task);

    if (!allowed) return -EPERM;

    usize bytes = in_ia32_syscall() ? sizeof(*list) / 2 : sizeof(*list);

    return put_user_words(size, &bytes, 1) ?: put_user_words(head, &list, 1);
}

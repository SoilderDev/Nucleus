#ifndef _SCHED_H
#define _SCHED_H

#include <nucleus/kernel.h>
#include <nucleus/arch/process.h>
#include <nucleus/fs/vfs.h>
#include <nucleus/mem/mm.h>
#include <nucleus/proc/seccomp.h>
#include <nucleus/proc/cred.h>
#include <nucleus/proc/signal.h>
#include <nucleus/time/timer.h>
#include <nucleus/util/list.h>
#include <nucleus/util/spinlock.h>
#include <nucleus/util/wait.h>

#define TASK_COMM_LEN 16
#define THREAD_SIZE   32768
#define PID_MAX       32768

// task->state
#define TASK_RUNNING         0x000
#define TASK_INTERRUPTIBLE   0x001
#define TASK_UNINTERRUPTIBLE 0x002
#define __TASK_STOPPED       0x004
#define __TASK_TRACED        0x008
#define TASK_DEAD            0x080
#define TASK_WAKEKILL        0x100
#define TASK_KILLABLE        (TASK_WAKEKILL | TASK_UNINTERRUPTIBLE)
#define TASK_STOPPED         (TASK_WAKEKILL | __TASK_STOPPED)
#define TASK_TRACED          (TASK_WAKEKILL | __TASK_TRACED)
#define TASK_NORMAL          (TASK_INTERRUPTIBLE | TASK_UNINTERRUPTIBLE)

// task->exit_state
#define EXIT_DEAD   0x10
#define EXIT_ZOMBIE 0x20

// task->flags
#define PF_IDLE       0x00000002
#define PF_EXITING    0x00000004
#define PF_KTHREAD    0x00200000

#define CSIGNAL              0x000000FF
#define CLONE_VM             0x00000100
#define CLONE_FS             0x00000200
#define CLONE_FILES          0x00000400
#define CLONE_SIGHAND        0x00000800
#define CLONE_PIDFD          0x00001000
#define CLONE_PTRACE         0x00002000
#define CLONE_VFORK          0x00004000
#define CLONE_PARENT         0x00008000
#define CLONE_THREAD         0x00010000
#define CLONE_NEWNS          0x00020000
#define CLONE_SYSVSEM        0x00040000
#define CLONE_SETTLS         0x00080000
#define CLONE_PARENT_SETTID  0x00100000
#define CLONE_CHILD_CLEARTID 0x00200000
#define CLONE_DETACHED       0x00400000
#define CLONE_UNTRACED       0x00800000
#define CLONE_CHILD_SETTID   0x01000000
#define CLONE_NEWCGROUP      0x02000000
#define CLONE_NEWUTS         0x04000000
#define CLONE_NEWIPC         0x08000000
#define CLONE_NEWUSER        0x10000000
#define CLONE_NEWPID         0x20000000
#define CLONE_NEWNET         0x40000000
#define CLONE_IO             0x80000000
#define CLONE_NAMESPACES     (CLONE_NEWNS | CLONE_NEWCGROUP | CLONE_NEWUTS | CLONE_NEWIPC | \
                              CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNET)
#define CLONE_CLEAR_SIGHAND  0x100000000ULL

#define RLIMIT_CPU     0
#define RLIMIT_STACK   3
#define RLIMIT_CORE    4
#define RLIMIT_RSS     5
#define RLIMIT_NPROC   6
#define RLIMIT_NOFILE  7
#define RLIMIT_MEMLOCK 8
#define RLIM_NLIMITS   16
#define RLIM_INFINITY  (~0ULL)

#define NICE_MIN (-20)
#define NICE_MAX 19

struct rlimit {
    u64 rlim_cur;
    u64 rlim_max;
};

// signal_struct->flags
#define SIGNAL_GROUP_EXIT     0x1
#define SIGNAL_STOP_STOPPED   0x2
#define SIGNAL_STOP_CONTINUED 0x4
#define SIGNAL_UNKILLABLE     0x8

struct cpu_itimer {
    u64 value;      // CPU time left, in ns. 0: not armed.
    u64 interval;
};

// What the threads of one process share. tasklist_lock protects the relations,
// siglock the signal state.
struct signal_struct {
    u32 count;
    u32 nr_threads;
    u32 live;                       // threads that have not started exiting
    struct list_head thread_head;
    struct task_struct* leader;     // NULL once it has been waited for

    struct sigpending shared_pending;
    u32 flags;
    int group_exit_code;
    int group_stop_count;
    bool stop_dequeued;             // a stop signal is being handled; SIGCONT clears it
    int oom_score_adj;              // -1000 to 1000, see proc(5)
    int stop_code;                  // unreported stop, for wait()
    struct task_struct* group_exec_task;

    wait_queue_head_t wait_chldexit;
    wait_queue_head_t wait_exit;    // for pidfds: until this process has ended
    struct list_head children;

    bool child_subreaper;           // gets the orphans among those below it
    pid_t pgrp;
    pid_t session;
    struct tty_struct* tty;         // controlling terminal, with a reference

    struct rlimit rlim[RLIM_NLIMITS];

    struct timer_list real_timer;   // ITIMER_REAL
    u64 real_incr;
    struct cpu_itimer it[2];        // ITIMER_VIRTUAL, ITIMER_PROF
    spinlock_t timers_lock;         // after siglock
    struct list_head timers;        // see posix_timer.c
    u32 next_timer;

    u64 start_time;
    u64 utime, stime;               // of exited threads
    u64 cutime, cstime;             // of waited-for children
    u64 min_flt, maj_flt, cmin_flt, cmaj_flt;
    u64 nvcsw, nivcsw, cnvcsw, cnivcsw;
};

struct restart_block {
    i64 (*fn)(struct restart_block* block);
    u64 args[6];
};

struct robust_list_head;
struct sem_undo_list;
struct tty_struct;

// A thread. A process is a group of threads with the same tgid.
struct task_struct {
    struct thread_struct thread;

    volatile u32 state;
    u32 flags;
    u32 usage;
    void* stack;
    char comm[TASK_COMM_LEN];

    // Scheduler: protected by the lock of its runqueue and pi_lock
    spinlock_t pi_lock;
    struct list_head run_node;
    bool on_rq;
    bool on_cpu;
    u32 cpu;
    u64 cpus_mask;
    int nice;
    u64 vruntime;
    u64 exec_start;
    u64 slice_start;
    u64 sum_exec_runtime;

    pid_t pid;
    pid_t tgid;
    struct list_head pid_node;      // hash by pid
    struct list_head tasks;         // list of thread group leaders
    struct list_head thread_node;   // signal->thread_head
    struct list_head sibling;       // real_parent->signal->children
    struct task_struct* group_leader;
    struct task_struct* real_parent; // a thread group leader
    u32 personality;                // 0 or ADDR_NO_RANDOMIZE
    pid_t creator;                  // the thread that made this process

    // Tracing: see ptrace.h. The first four are protected by tasklist_lock, the
    // others by siglock.
    struct task_struct* tracer;     // or NULL
    struct list_head ptraced;       // tasks that this one traces
    struct list_head ptrace_node;
    u32 syscall_work;               // SYSCALL_WORK_*
    u32 ptrace_options;
    bool ptrace_seized;             // PTRACE_SEIZE and its kind of stops
    bool trap_stop;                 // has to stop for the tracer
    bool trap_notify;               // has to tell it about a change
    bool listening;                 // PTRACE_LISTEN
    bool forced_step;               // the trap flag was not set by the program
    int stop_report;                // for wait(); then the signal to go on with
    u64 ptrace_message;
    siginfo_t* last_siginfo;        // during a stop

    int exit_state;
    int exit_code;
    int exit_signal;

    struct mm_struct* mm;           // NULL for kernel threads
    struct fs_struct* fs;
    struct journal* journal;        // it changes metadata right now, see ext4
    u32 journal_depth;
    struct files_struct* files;
    struct pid_namespace* pid_ns;   // that it is in; stays the same
    struct nsproxy* nsproxy;        // NULL once it has exited
    struct cred cred;
    bool no_new_privs;
    u8 pdeath_signal;               // for itself, when its parent ends
    struct seccomp seccomp;
    bool did_exec;

    struct signal_struct* signal;
    struct sighand_struct* sighand;
    struct sigpending pending;
    sigset_t blocked;
    sigset_t real_blocked;          // the mask before sigtimedwait() changed it
    sigset_t saved_sigmask;
    bool restore_sigmask;
    volatile bool sigpending;       // look for signals before leaving the kernel
    int stop_signal;                // of the last group stop
    bool stop_pending;              // has to take part in a group stop
    u64 sas_ss_sp;
    usize sas_ss_size;
    u32 sas_ss_flags;
    struct restart_block restart_block;

    int* set_child_tid;
    int* clear_child_tid;
    struct sem_undo_list* sem_undo; // NULL, or shared after CLONE_SYSVSEM
    struct robust_list_head* robust_list;
    bool ia32_robust_list;          // its pointers have 4 bytes
    struct task_struct** vfork_done;

    u32 pagefault_disabled;

    u64 start_time;
    u64 utime, stime;
    u64 min_flt, maj_flt;
    u64 nvcsw, nivcsw;
};

// Offsets used here and by syscall_entry.asm; checked in smp.c
#define CPU_KERNEL_SP 8
#define CPU_USER_SP   16
#define CPU_CURRENT   24

static inline struct task_struct* get_current(void) {
    struct task_struct* task;
    __asm__("mov %%gs:%c1, %0" : "=r"(task) : "i"(CPU_CURRENT));
    return task;
}

#define current get_current()

extern struct task_struct init_task;
extern struct list_head task_list;

// Protects pids, parents, thread groups, process groups and exit states. Taken
// before any siglock.
extern spinlock_t tasklist_lock;

#define for_each_process(p) list_for_each_entry(p, &task_list, tasks)
#define for_each_thread(p, t) list_for_each_entry(t, &(p)->signal->thread_head, thread_node)

// The current system call came from 32-bit code: pointers and longs have 4 bytes
static inline bool in_ia32_syscall(void) {
#ifdef CONFIG_IA32_EMULATION
    return current->thread.ia32_syscall;
#else
    return false;
#endif
}

static inline interrupt_frame_t* task_pt_regs(struct task_struct* task) {
    return (interrupt_frame_t*)((u8*)task->stack + THREAD_SIZE) - 1;
}

static inline bool thread_group_leader(struct task_struct* task) {
    return task->group_leader == task;
}

static inline bool signal_pending(struct task_struct* task) {
    return task->sigpending;
}

static inline bool fatal_signal_pending(struct task_struct* task) {
    return task->sigpending && (task->pending.signal & sigmask(SIGKILL));
}

static inline u64 rlimit(int limit) {
    return __atomic_load_n(&current->signal->rlim[limit].rlim_cur, __ATOMIC_RELAXED);
}

// The full barrier orders the state against the condition checked after it
#define set_current_state(value) __atomic_store_n(&current->state, (value), __ATOMIC_SEQ_CST)

// What each CPU has done. Only the CPU itself writes.
struct cpu_stat {
    u64 user, nice, system, idle;   // in ticks
    u64 ticks;
    u64 switches;
    u64 interrupts;
};

extern struct cpu_stat cpu_stats[];

// Scheduler
struct cpu;

void sched_init(void);
bool sched_init_cpu(struct cpu* cpu);
void sched_start_cpu(void);
bool sched_running(void);
void schedule(void);
void schedule_tail(struct task_struct* prev);
u64 schedule_timeout(u64 ticks);
void cond_resched(void);
void yield(void);
#define SLICE_NS 4000000ULL         // a task runs at least so long if others wait
void scheduler_tick(bool user);
void sched_idle(void);
bool need_resched(void);

bool try_to_wake_up(struct task_struct* task, u32 states);
void wake_up_process(struct task_struct* task);
void wake_up_new_task(struct task_struct* task);
void kick_process(struct task_struct* task);

int sched_setaffinity(struct task_struct* task, u64 mask);
void set_user_nice(struct task_struct* task, int nice);
u64 task_cputime(struct task_struct* task);
void account_cputime(struct task_struct* task, u64* user, u64* system);

#define SCHEDULE_FOREVER (~0ULL)

// Number of tasks that run or wait for a CPU
u32 nr_running(void);

// Averages over 1, 5 and 15 minutes with 11 bits behind the point
#define LOAD_SHIFT 11
extern u64 load_averages[3];
extern u64 total_forks;

// Tasks
struct kernel_clone_args {
    u64 flags;
    int exit_signal;
    u64 stack;
    u64 tls;
    int* parent_tid;
    int* child_tid;
    int* pidfd;
    int (*fn)(void*);
    void* fn_arg;
    cstr name;
    int cpu;                        // -1: any
    bool traced;                    // by the tracer of the caller
};

void fork_init(void);
pid_t kernel_clone(struct kernel_clone_args* args);
pid_t kernel_thread(int (*fn)(void*), void* arg, cstr name, int cpu);
void mm_release(struct task_struct* task);

static inline struct task_struct* get_task_struct(struct task_struct* task) {
    __atomic_add_fetch(&task->usage, 1, __ATOMIC_RELAXED);
    return task;
}

void put_task_struct(struct task_struct* task);
void put_signal_struct(struct signal_struct* signal);
void put_sighand(struct sighand_struct* sighand);
void set_task_comm(struct task_struct* task, cstr name);

// Pids. The caller of the find functions holds tasklist_lock.
struct pid_namespace;
pid_t alloc_pid(struct pid_namespace* ns);
void release_pid(pid_t pid);         // it may not be used any more
void attach_pid(struct task_struct* task);
void detach_pid(struct task_struct* task);
struct task_struct* find_task_by_pid(pid_t pid);
struct task_struct* find_process(pid_t tgid);
struct task_struct* find_get_task(pid_t pid);

// PID namespaces. Everything in the kernel uses the numbers of the first one: turn them around
// where they come from a program or go to one.

#define MAX_PID_NS_LEVEL 15

struct pid_namespace {
    struct ns_common ns;
    struct pid_namespace* parent;
    struct user_namespace* user_ns;
    int level;
    struct task_struct* reaper;     // its first process, until that is dead
    struct task_struct* zapping;    // the same, while it waits for the others to end
    bool dead;                      // gets no new processes
    pid_t last;
    pid_t* map[PID_MAX / 1024];     // the numbers in the kernel
};

extern struct pid_namespace init_pid_ns;

struct pid_namespace* create_pid_ns(struct pid_namespace* parent, struct user_namespace* user_ns);
struct pid_namespace* get_pid_ns(struct pid_namespace* ns);
void put_pid_ns(struct pid_namespace* ns);

pid_t pid_nr_ns(pid_t pid, const struct pid_namespace* ns);     // 0 if it cannot be seen there
pid_t pid_from_nr(pid_t nr, struct pid_namespace* ns);          // 0 if there is none
pid_t pid_vnr(pid_t pid);           // for the current task
pid_t vpid_to_pid(pid_t nr);        // and back
struct task_struct* find_task_by_vpid(pid_t nr);
struct task_struct* find_get_task_by_vpid(pid_t nr);

// Whether nobody could continue a stopped process group. tasklist_lock is held.
bool is_orphaned_pgrp(pid_t pgrp, struct task_struct* ignored);

// What Ctrl-Alt-Del does: restarts, or tells init, see reboot(2)
void ctrl_alt_del(void);

// Exit
__attribute__((noreturn)) void do_exit(int code);
__attribute__((noreturn)) void do_group_exit(int code);
void zap_other_threads(struct task_struct* task);
void release_task(struct task_struct* task);

// Whether the current task may look at another one (MODE_READ) or control it.
// ptrace() uses the real ids of the caller, and files in /proc the effective.
#define PTRACE_MODE_READ      1
#define PTRACE_MODE_ATTACH    2
#define PTRACE_MODE_FSCREDS   8
#define PTRACE_MODE_REALCREDS 16
bool ptrace_may_access(struct task_struct* task, int mode);

struct rusage;
struct wait_result {
    pid_t pid;
    int status;
    int code;       // CLD_*
    uid_t uid;
};

i64 do_wait(int type, pid_t id, int options, struct wait_result* out, struct rusage* usage);

// Programs
int do_execve(int dirfd, cstr path, char* const* argv, char* const* envp, bool nofollow, bool from_user);
int run_init_process(cstr path);

// Futexes
i64 do_futex(u32* uaddr, int op, u32 val, u64 deadline, u32* uaddr2, u32 val2, u32 val3);
void exit_robust_list(struct task_struct* task);

#endif // _SCHED_H

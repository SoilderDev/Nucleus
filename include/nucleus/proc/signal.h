#ifndef _SIGNAL_H
#define _SIGNAL_H

#include <nucleus/kernel.h>
#include <nucleus/util/list.h>
#include <nucleus/util/spinlock.h>

#define SIGHUP     1
#define SIGINT     2
#define SIGQUIT    3
#define SIGILL     4
#define SIGTRAP    5
#define SIGABRT    6
#define SIGBUS     7
#define SIGFPE     8
#define SIGKILL    9
#define SIGUSR1   10
#define SIGSEGV   11
#define SIGUSR2   12
#define SIGPIPE   13
#define SIGALRM   14
#define SIGTERM   15
#define SIGSTKFLT 16
#define SIGCHLD   17
#define SIGCONT   18
#define SIGSTOP   19
#define SIGTSTP   20
#define SIGTTIN   21
#define SIGTTOU   22
#define SIGURG    23
#define SIGXCPU   24
#define SIGXFSZ   25
#define SIGVTALRM 26
#define SIGPROF   27
#define SIGWINCH  28
#define SIGIO     29
#define SIGPWR    30
#define SIGSYS    31
#define SIGRTMIN  32
#define NSIG      64

#define SIG_DFL ((u64)0)
#define SIG_IGN ((u64)1)

#define SIG_BLOCK   0
#define SIG_UNBLOCK 1
#define SIG_SETMASK 2

#define SA_NOCLDSTOP 0x00000001
#define SA_NOCLDWAIT 0x00000002
#define SA_SIGINFO   0x00000004
#define SA_IA32_ABI  0x02000000  // set by the kernel: installed by 32-bit code
#define SA_RESTORER  0x04000000
#define SA_ONSTACK   0x08000000
#define SA_RESTART   0x10000000
#define SA_NODEFER   0x40000000
#define SA_RESETHAND 0x80000000

#define SA_FLAGS (SA_NOCLDSTOP | SA_NOCLDWAIT | SA_SIGINFO | SA_RESTORER | SA_ONSTACK | \
                  SA_RESTART | SA_NODEFER | SA_RESETHAND)

#define SS_ONSTACK    1
#define SS_DISABLE    2
#define SS_AUTODISARM (1U << 31)
#define MINSIGSTKSZ   2048

// si_code values
#define SI_USER    0
#define SI_KERNEL  0x80
#define SI_QUEUE  (-1)
#define SI_TIMER  (-2)
#define SI_TKILL  (-6)

#define ILL_ILLOPN  2
#define FPE_INTDIV  1
#define FPE_FLTINV  7
#define SEGV_MAPERR 1
#define SEGV_ACCERR 2
#define BUS_ADRALN  1
#define BUS_ADRERR  2
#define TRAP_BRKPT  1
#define TRAP_TRACE  2

#define CLD_EXITED    1
#define CLD_KILLED    2
#define CLD_TRAPPED   4
#define CLD_STOPPED   5
#define CLD_CONTINUED 6

typedef u64 sigset_t;

#define sigmask(sig) (1ULL << ((sig) - 1))

typedef union {
    i32 sival_int;
    void* sival_ptr;
} sigval_t;

typedef struct {
    i32 si_signo;
    i32 si_errno;
    i32 si_code;
    i32 pad_;

    union {
        struct {
            union {
                pid_t si_pid;
                int si_tid;         // SI_TIMER
            };

            union {
                uid_t si_uid;
                int si_overrun;     // SI_TIMER
            };

            union {
                sigval_t si_value;

                struct {
                    i32 si_status;
                    i64 si_utime;
                    i64 si_stime;
                };
            };
        };

        void* si_addr;

        struct {
            void* si_call_addr;
            i32 si_syscall;
            u32 si_arch;
        };

        u8 fill_[112];
    };
} siginfo_t;

_Static_assert(sizeof(siginfo_t) == 128, "bad siginfo layout");

struct sigaction {
    u64 sa_handler;
    u64 sa_flags;
    u64 sa_restorer;
    sigset_t sa_mask;
};

typedef struct {
    void* ss_sp;
    i32 ss_flags;
    usize ss_size;
} stack_t;

struct sigpending {
    struct list_head queue;
    sigset_t signal;
};

// Signal handlers, shared by threads (CLONE_SIGHAND)
struct sighand_struct {
    u32 count;
    spinlock_t siglock;
    struct sigaction action[NSIG];
};

// A signal that is about to be delivered to a handler
struct ksignal {
    struct sigaction ka;
    siginfo_t info;
    int sig;
};

struct task_struct;

void init_sigpending(struct sigpending* pending);
void flush_sigqueue(struct sigpending* pending);
void flush_signal_handlers(struct task_struct* task, bool force_default);

// Generate a signal. The caller holds tasklist_lock, unless the task is current.
int send_sig_info(int sig, const siginfo_t* info, struct task_struct* task, bool group);

// As above. Returns whether it waits to be taken, and was not ignored.
bool queue_signal(int sig, const siginfo_t* info, struct task_struct* task, bool group);

// As above, for any context. info may be NULL for a signal from the kernel.
int send_sig(int sig, struct task_struct* task, bool group);

// A signal caused by the current task itself: blocking or ignoring it has no
// effect
void force_sig_info(const siginfo_t* info);
void force_sig_fault(int sig, int code, u64 address);
void force_sig(int sig);

// To a process group, from the kernel. In any context without tasklist_lock.
void signal_pgrp(pid_t pgrp, int sig);

// With tasklist_lock held
int kill_pgrp(pid_t pgrp, int sig, const siginfo_t* info);

// Copy it in the format of the program. Return 0 or -EFAULT.
int put_siginfo(siginfo_t* user, const siginfo_t* info);
int get_user_siginfo(siginfo_t* info, const siginfo_t* user);

int do_sigaction(int sig, const struct sigaction* action, struct sigaction* old);
int do_sigtimedwait(sigset_t set, siginfo_t* info, u64 ticks);

bool get_signal(struct ksignal* ksig);
void signal_delivered(struct ksignal* ksig);
void set_current_blocked(sigset_t set);
void recalc_sigpending(void);

// Installs a mask for the length of a system call such as sigsuspend(). It is
// put back after a handler ran, or by restore_saved_sigmask().
void set_user_sigmask(sigset_t set);
void restore_saved_sigmask(void);

sigset_t dequeue_signal(sigset_t mask, siginfo_t* info);
void wake_group_for_kill(struct task_struct* task);

bool do_notify_parent(struct task_struct* task, int sig);

#endif // _SIGNAL_H

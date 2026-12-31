#ifndef _PTRACE_H
#define _PTRACE_H

#include <nucleus/proc/sched.h>

// Control of one task by another, for debuggers. Numbers are those of Linux.

#define PTRACE_TRACEME    0
#define PTRACE_PEEKTEXT   1
#define PTRACE_PEEKDATA   2
#define PTRACE_PEEKUSR    3
#define PTRACE_POKETEXT   4
#define PTRACE_POKEDATA   5
#define PTRACE_POKEUSR    6
#define PTRACE_CONT       7
#define PTRACE_KILL       8
#define PTRACE_SINGLESTEP 9
#define PTRACE_GETREGS    12
#define PTRACE_SETREGS    13
#define PTRACE_GETFPREGS  14
#define PTRACE_SETFPREGS  15
#define PTRACE_ATTACH     16
#define PTRACE_DETACH     17
#define PTRACE_OLDSETOPTIONS 21
#define PTRACE_SYSCALL    24
#define PTRACE_ARCH_PRCTL 30
#define PTRACE_SYSEMU     31
#define PTRACE_SYSEMU_SINGLESTEP 32
#define PTRACE_SETOPTIONS  0x4200
#define PTRACE_GETEVENTMSG 0x4201
#define PTRACE_GETSIGINFO  0x4202
#define PTRACE_SETSIGINFO  0x4203
#define PTRACE_GETREGSET   0x4204
#define PTRACE_SETREGSET   0x4205
#define PTRACE_SEIZE       0x4206
#define PTRACE_INTERRUPT   0x4207
#define PTRACE_LISTEN      0x4208
#define PTRACE_PEEKSIGINFO 0x4209
#define PTRACE_GETSIGMASK  0x420A
#define PTRACE_SETSIGMASK  0x420B
#define PTRACE_GET_SYSCALL_INFO 0x420E

#define PTRACE_EVENT_FORK       1
#define PTRACE_EVENT_VFORK      2
#define PTRACE_EVENT_CLONE      3
#define PTRACE_EVENT_EXEC       4
#define PTRACE_EVENT_VFORK_DONE 5
#define PTRACE_EVENT_EXIT       6
#define PTRACE_EVENT_SECCOMP    7
#define PTRACE_EVENT_STOP       128

// The option for an event is 1 << event
#define PTRACE_O_TRACESYSGOOD 1
#define PTRACE_O_EXITKILL     0x100000
#define PTRACE_O_MASK         0x1000FF

#define PTRACE_EVENTMSG_SYSCALL_ENTRY 1
#define PTRACE_EVENTMSG_SYSCALL_EXIT  2

#define PTRACE_SYSCALL_INFO_NONE  0
#define PTRACE_SYSCALL_INFO_ENTRY 1
#define PTRACE_SYSCALL_INFO_EXIT  2

// For seccomp and PTRACE_GET_SYSCALL_INFO: which numbers the system calls have
#define AUDIT_ARCH_X86_64 0xC000003Eu
#define AUDIT_ARCH_I386   0x40000003u

// task->syscall_work
#define SYSCALL_WORK_TRACE  1       // stop at both ends of a system call
#define SYSCALL_WORK_EMU    2       // stop before it, and do not run it
#define SYSCALL_WORK_STEP   4       // report the step over it
#define SYSCALL_WORK_SECCOMP 8      // there are filters
#define SYSCALL_WORK_PTRACE 7       // those that a tracer sets

// Stops the current task until the tracer continues it. siglock is held, but
// released in between. Returns the signal that the tracer wants to deliver.
int ptrace_stop(int code, int why, u64 message, siginfo_t* info);

// The same for a stop that is not a signal
int ptrace_notify(int code, u64 message);
bool ptrace_event_enabled(struct task_struct* task, int event);
void ptrace_event(int event, u64 message);
void ptrace_event_pid(int event, pid_t pid);

// With tasklist_lock held
void ptrace_link(struct task_struct* child, struct task_struct* tracer, bool seized, u32 options);
void ptrace_unlink(struct task_struct* child);
void ptrace_init_child(struct task_struct* child);
void exit_ptrace(struct task_struct* tracer, struct list_head* dead);
bool ptrace_reparented(struct task_struct* child);

// Around a system call. Enter returns its number, or -1 to skip it.
i32 syscall_trace_enter(interrupt_frame_t* regs);
void syscall_trace_exit(interrupt_frame_t* regs);

// arch/x86_64/ptrace.c
#define USER_REGS_SIZE 216

int arch_ptrace(struct task_struct* child, u32 request, u64 address, u64 data);
void arch_get_regs(struct task_struct* task, u64 out[USER_REGS_SIZE / 8]);
int arch_set_regs(struct task_struct* task, const u64* values, usize count);
void arch_enable_step(struct task_struct* task);
void arch_disable_step(struct task_struct* task);
// Returns AUDIT_ARCH_*, which tells what the system call numbers mean
u32 arch_syscall_args(struct task_struct* task, u64 args[6]);

#endif // _PTRACE_H

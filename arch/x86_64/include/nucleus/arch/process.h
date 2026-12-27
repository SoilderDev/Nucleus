#ifndef _PROCESS_H
#define _PROCESS_H

#include <nucleus/kernel.h>
#include <nucleus/arch/isr.h>

// Vector number stored in the frame of a system call. The error field then
// holds the system call number, like orig_rax in Linux.
#define VECTOR_SYSCALL 256

#define FPU_STATE_SIZE 512

#define RFLAGS_CF   (1ULL << 0)
#define RFLAGS_FIXED (1ULL << 1)
#define RFLAGS_TF   (1ULL << 8)
#define RFLAGS_IF   (1ULL << 9)
#define RFLAGS_DF   (1ULL << 10)
#define RFLAGS_NT   (1ULL << 14)
#define RFLAGS_RF   (1ULL << 16)
#define RFLAGS_AC   (1ULL << 18)

// Flags a program may change through a signal frame
#define RFLAGS_USER 0x50DD5ULL

struct task_struct;

// CPU state that is kept while a task is not running. The rest is on its stack.
struct thread_struct {
    u64 sp;
    u64 fsbase;
    u64 gsbase;
    u8 fpu[FPU_STATE_SIZE] __attribute__((aligned(16)));
};

static inline bool user_mode(const interrupt_frame_t* frame) {
    return frame->cs & 3;
}

// Per-CPU control registers and MSRs for user mode and SYSCALL
void arch_init_cpu(void);

// Gives the current task another address space, or none
struct mm_struct;
void arch_use_mm(struct mm_struct* mm);

void arch_switch_to(struct task_struct* prev, struct task_struct* next);

// Builds the stack of a new task. It calls fn(arg), and then goes to user mode
// with the frame at task_pt_regs().
void arch_setup_task(struct task_struct* task, int (*fn)(void*), void* arg);

// Resets the registers of the current task to start a new program
void arch_start_thread(interrupt_frame_t* frame, u64 entry, u64 stack);

void fpu_init_state(u8* state);
void fpu_save(u8* state);
void fpu_restore(const u8* state);
bool fpu_state_valid(const u8* state);

void arch_set_fsbase(u64 base);
void arch_set_gsbase(u64 base);

struct ksignal;
bool arch_setup_signal_frame(struct ksignal* ksig, u64 saved_mask, interrupt_frame_t* frame);

void traps_init(void);

// Delivers pending signals, or restarts an interrupted system call
void do_signal(interrupt_frame_t* frame);

// Runs before every return to user mode: rescheduling and signals. Returns with
// interrupts disabled.
void exit_to_user_mode(interrupt_frame_t* frame);

#endif // _PROCESS_H

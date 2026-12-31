#include <nucleus/kernel.h>
#include <nucleus/string.h>
#include <nucleus/arch/gdt.h>
#include <nucleus/arch/io.h>
#include <nucleus/arch/process.h>
#include <nucleus/proc/ptrace.h>
#include <nucleus/proc/sched.h>
#include <nucleus/syscall.h>
#include <nucleus/uaccess.h>
#include <nucleus/unistd.h>
#include "ia32.h"

#define UC_SIGCONTEXT_SS  2
#define UC_STRICT_RESTORE_SS 4
#define RED_ZONE 128

// The layouts below are part of the Linux ABI: programs read and change them

struct sigcontext {
    u64 r8, r9, r10, r11, r12, r13, r14, r15;
    u64 rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp, rip, eflags;
    u16 cs, gs, fs, ss;
    u64 err, trapno, oldmask, cr2;
    void* fpstate;
    u64 reserved[8];
};

struct ucontext {
    u64 uc_flags;
    struct ucontext* uc_link;
    stack_t uc_stack;
    struct sigcontext uc_mcontext;
    sigset_t uc_sigmask;
};

struct rt_sigframe {
    u64 pretcode;
    struct ucontext uc;
    siginfo_t info;
};

_Static_assert(sizeof(struct sigcontext) == 256, "bad sigcontext layout");
_Static_assert(sizeof(struct rt_sigframe) == 440, "bad signal frame layout");

int put_siginfo(siginfo_t* user, const siginfo_t* info) {
#ifdef CONFIG_IA32_EMULATION
    if (in_ia32_syscall()) {
        siginfo32_t out;

        siginfo_to_ia32(&out, info);

        return copy_to_user(user, &out, sizeof(out)) ? -EFAULT : 0;
    }
#endif

    return copy_to_user(user, info, sizeof(*info)) ? -EFAULT : 0;
}

int get_user_siginfo(siginfo_t* info, const siginfo_t* user) {
#ifdef CONFIG_IA32_EMULATION
    if (in_ia32_syscall()) {
        siginfo32_t in;

        if (copy_from_user(&in, user, sizeof(in))) return -EFAULT;

        siginfo_from_ia32(info, &in);

        return 0;
    }
#endif

    return copy_from_user(info, user, sizeof(*info)) ? -EFAULT : 0;
}

static bool on_sig_stack(u64 sp) {
    return sp > current->sas_ss_sp && sp - current->sas_ss_sp <= current->sas_ss_size;
}

static int sas_flags(u64 sp) {
    if (!current->sas_ss_size) return SS_DISABLE;

    return on_sig_stack(sp) ? SS_ONSTACK : 0;
}

bool arch_setup_signal_frame(struct ksignal* ksig, u64 saved_mask, interrupt_frame_t* regs) {
#ifdef CONFIG_IA32_EMULATION
    if (ksig->ka.sa_flags & SA_IA32_ABI) return ia32_setup_signal_frame(ksig, saved_mask, regs);
#endif

    // x86_64 programs always supply the code that calls rt_sigreturn
    if (!(ksig->ka.sa_flags & SA_RESTORER)) return false;

    u64 sp = regs->rsp - RED_ZONE;
    bool nested = on_sig_stack(regs->rsp);

    if ((ksig->ka.sa_flags & SA_ONSTACK) && current->sas_ss_size && !nested) {
        sp = current->sas_ss_sp + current->sas_ss_size;
        nested = true;
    }

    u64 fpu = (sp - FPU_STATE_SIZE) & ~63ULL;
    u64 frame_address = ((fpu - sizeof(struct rt_sigframe)) & ~15ULL) - 8;

    // Do not run off the end of the alternate stack
    if (nested && !on_sig_stack(frame_address)) return false;

    struct rt_sigframe* user = (struct rt_sigframe*)frame_address;
    struct rt_sigframe frame;

    memset(&frame, 0, sizeof(frame));
    frame.pretcode = ksig->ka.sa_restorer;
    frame.info = ksig->info;
    frame.uc.uc_flags = UC_SIGCONTEXT_SS | UC_STRICT_RESTORE_SS;
    frame.uc.uc_stack.ss_sp = (void*)current->sas_ss_sp;
    frame.uc.uc_stack.ss_size = current->sas_ss_size;
    frame.uc.uc_stack.ss_flags = sas_flags(regs->rsp) | current->sas_ss_flags;
    frame.uc.uc_sigmask = saved_mask;

    struct sigcontext* sc = &frame.uc.uc_mcontext;

    sc->r8 = regs->r8;
    sc->r9 = regs->r9;
    sc->r10 = regs->r10;
    sc->r11 = regs->r11;
    sc->r12 = regs->r12;
    sc->r13 = regs->r13;
    sc->r14 = regs->r14;
    sc->r15 = regs->r15;
    sc->rdi = regs->rdi;
    sc->rsi = regs->rsi;
    sc->rbp = regs->rbp;
    sc->rbx = regs->rbx;
    sc->rdx = regs->rdx;
    sc->rax = regs->rax;
    sc->rcx = regs->rcx;
    sc->rsp = regs->rsp;
    sc->rip = regs->rip;
    sc->eflags = regs->rflags;
    sc->cs = regs->cs;
    sc->ss = regs->ss;
    sc->oldmask = saved_mask;
    sc->fpstate = (void*)fpu;

    if (regs->vector != VECTOR_SYSCALL) {
        sc->trapno = regs->vector;
        sc->err = regs->error;
    }

    if (ksig->sig == SIGSEGV || ksig->sig == SIGBUS)
        sc->cr2 = (u64)ksig->info.si_addr;

    u8 state[FPU_STATE_SIZE] __attribute__((aligned(16)));

    memset(state, 0, sizeof(state));
    fpu_save(state);

    if (copy_to_user((void*)fpu, state, sizeof(state)) ||
        copy_to_user(user, &frame, sizeof(frame)))
        return false;

    if (current->sas_ss_flags & SS_AUTODISARM) {
        current->sas_ss_sp = 0;
        current->sas_ss_size = 0;
        current->sas_ss_flags = 0;
    }

    regs->rdi = ksig->sig;
    regs->rsi = (u64)&user->info;
    regs->rdx = (u64)&user->uc;
    regs->rax = 0;
    regs->rsp = frame_address;
    regs->rip = ksig->ka.sa_handler;
    regs->cs = GDT_USER_CODE;
    regs->ss = GDT_USER_DATA;
    regs->rflags &= ~(RFLAGS_DF | RFLAGS_RF | RFLAGS_TF);

    io_disable_interrupts();
    fpu_init_state(current->thread.fpu);
    fpu_restore(current->thread.fpu);
    io_enable_interrupts();

    return true;
}

static bool restore_frame(interrupt_frame_t* regs) {
    struct rt_sigframe* user = (struct rt_sigframe*)(regs->rsp - 8);
    struct ucontext uc;

    if (copy_from_user(&uc, &user->uc, sizeof(uc))) return false;

    struct sigcontext* sc = &uc.uc_mcontext;
    u8 state[FPU_STATE_SIZE] __attribute__((aligned(16)));

    if (sc->fpstate) {
        if (copy_from_user(state, sc->fpstate, sizeof(state))) return false;
        if (!fpu_state_valid(state)) return false;
    } else {
        fpu_init_state(state);
    }

    set_current_blocked(uc.uc_sigmask);

    regs->r8 = sc->r8;
    regs->r9 = sc->r9;
    regs->r10 = sc->r10;
    regs->r11 = sc->r11;
    regs->r12 = sc->r12;
    regs->r13 = sc->r13;
    regs->r14 = sc->r14;
    regs->r15 = sc->r15;
    regs->rdi = sc->rdi;
    regs->rsi = sc->rsi;
    regs->rbp = sc->rbp;
    regs->rbx = sc->rbx;
    regs->rdx = sc->rdx;
    regs->rax = sc->rax;
    regs->rcx = sc->rcx;
    regs->rsp = sc->rsp;
    regs->rip = sc->rip;
    regs->rflags = (regs->rflags & ~RFLAGS_USER) | (sc->eflags & RFLAGS_USER);
#ifdef CONFIG_IA32_EMULATION
    // 32-bit code can have been interrupted, as Wine does
    regs->cs = sc->cs | 3;
    regs->ss = uc.uc_flags & UC_STRICT_RESTORE_SS ? sc->ss | 3 : GDT_USER_DATA;
#else
    regs->cs = GDT_USER_CODE;
    regs->ss = GDT_USER_DATA;
#endif

    // The return value of an interrupted system call must not be restarted
    regs->error = ~0ULL;

    io_disable_interrupts();
    fpu_restore(state);
    io_enable_interrupts();

    if (!on_sig_stack(regs->rsp)) {
        current->sas_ss_sp = (u64)uc.uc_stack.ss_sp;
        current->sas_ss_size = uc.uc_stack.ss_flags & SS_DISABLE ? 0 : uc.uc_stack.ss_size;
        current->sas_ss_flags = uc.uc_stack.ss_flags & SS_AUTODISARM;
    }

    return true;
}

SYSCALL_DEFINE0(rt_sigreturn) {
    interrupt_frame_t* regs = task_pt_regs(current);

    current->restart_block.fn = NULL;

    if (!restore_frame(regs)) {
        force_sig(SIGSEGV);
        return 0;
    }

    return regs->rax;
}

SYSCALL_DEFINE2(sigaltstack, const stack_t*, new_stack, stack_t*, old_stack) {
    u64 sp = task_pt_regs(current)->rsp;
    stack_t old = {
        .ss_sp = (void*)current->sas_ss_sp,
        .ss_flags = sas_flags(sp) | current->sas_ss_flags,
        .ss_size = current->sas_ss_size,
    };

    if (new_stack) {
        stack_t stack;

        if (get_user_words(&stack, new_stack, 3)) return -EFAULT;
        if (on_sig_stack(sp)) return -EPERM;

        u32 mode = stack.ss_flags & ~SS_AUTODISARM;

        if (mode != SS_DISABLE && mode != SS_ONSTACK && mode != 0) return -EINVAL;

        if (mode == SS_DISABLE) {
            stack.ss_sp = NULL;
            stack.ss_size = 0;
        } else if (stack.ss_size < MINSIGSTKSZ) {
            return -ENOMEM;
        }

        current->sas_ss_sp = (u64)stack.ss_sp;
        current->sas_ss_size = stack.ss_size;
        current->sas_ss_flags = stack.ss_flags & SS_AUTODISARM;
    }

    if (old_stack && put_user_words(old_stack, &old, 3)) return -EFAULT;

    return 0;
}

static bool syscall_restart(interrupt_frame_t* regs) {
    return regs->vector == VECTOR_SYSCALL && regs->error != ~0ULL;
}

static void handle_signal(struct ksignal* ksig, interrupt_frame_t* regs) {
    bool stepping = current->syscall_work & SYSCALL_WORK_STEP;

    // The handler returns to a state without the flag of the debugger
    if (stepping)
        arch_disable_step(current);

    if (syscall_restart(regs)) {
        switch (-(i64)regs->rax) {
        case ERESTART_RESTARTBLOCK:
        case ERESTARTNOHAND:
            regs->rax = -EINTR;
            break;
        case ERESTARTSYS:
            if (!(ksig->ka.sa_flags & SA_RESTART)) {
                regs->rax = -EINTR;
                break;
            }
            // fall through
        case ERESTARTNOINTR:
            regs->rax = regs->error;
            regs->rip -= 2; // back to the SYSCALL instruction
            break;
        }
    }

    sigset_t mask = current->restore_sigmask ? current->saved_sigmask : current->blocked;

    if (arch_setup_signal_frame(ksig, mask, regs)) {
        current->restore_sigmask = false;
        signal_delivered(ksig);

        // A step into the handler
        if (stepping)
            ptrace_notify(SIGTRAP, 0);
    } else {
        // No room for the frame. If this was SIGSEGV already, trying its handler
        // again would loop.
        if (ksig->sig == SIGSEGV)
            current->sighand->action[SIGSEGV - 1].sa_handler = SIG_DFL;

        force_sig(SIGSEGV);
    }

    // The frame now belongs to the handler, not to a system call
    regs->error = ~0ULL;
}

void do_signal(interrupt_frame_t* regs) {
    struct ksignal ksig;

    if (get_signal(&ksig)) {
        handle_signal(&ksig, regs);
        return;
    }

    if (syscall_restart(regs)) {
        switch (-(i64)regs->rax) {
        case ERESTARTSYS:
        case ERESTARTNOHAND:
        case ERESTARTNOINTR:
            regs->rax = regs->error;
            regs->rip -= 2;
            break;
        case ERESTART_RESTARTBLOCK:
            regs->rax = in_ia32_syscall() ? 0 : __NR_restart_syscall;
            regs->rip -= 2;
            break;
        }

        regs->error = ~0ULL;
    }

    restore_saved_sigmask();
}

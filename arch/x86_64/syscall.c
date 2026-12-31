#include <nucleus/kernel.h>
#include <nucleus/arch/gdt.h>
#include <nucleus/arch/io.h>
#include <nucleus/arch/process.h>
#include <nucleus/proc/ptrace.h>
#include <nucleus/proc/sched.h>
#include <nucleus/syscall.h>
#include <nucleus/uaccess.h>

#define ARCH_SET_GS 0x1001
#define ARCH_SET_FS 0x1002
#define ARCH_GET_FS 0x1003
#define ARCH_GET_GS 0x1004

// Called by syscall_entry. Returns whether SYSRET can be used to leave.
bool do_syscall_64(interrupt_frame_t* regs) {
    io_enable_interrupts();

    // Like Linux, only the low half of rax selects the system call
    i32 nr = regs->error;
#ifdef CONFIG_IA32_EMULATION
    current->thread.ia32_syscall = current->thread.time32 = false;
#endif
    bool traced = current->syscall_work;

    if (traced) {
        regs->rax = -ENOSYS;
        nr = syscall_trace_enter(regs);
    }

    // The tracer has decided the result if the call is skipped
    if (nr != -1 || !traced)
        regs->rax = syscall_dispatch(nr, regs->rdi, regs->rsi, regs->rdx,
                                     regs->r10, regs->r8, regs->r9);

    if (current->syscall_work)
        syscall_trace_exit(regs);

    exit_to_user_mode(regs);

    // SYSRET takes the address from rcx and the flags from r11. Signals and
    // exec can change the frame, and then need IRET.
    return regs->rcx == regs->rip && regs->r11 == regs->rflags &&
           regs->cs == GDT_USER_CODE && regs->ss == GDT_USER_DATA &&
           !(regs->rflags & (RFLAGS_RF | RFLAGS_TF));
}

SYSCALL_DEFINE2(arch_prctl, int, code, u64, address) {
    switch (code) {
    case ARCH_SET_FS:
        if (address >= TASK_SIZE) return -EPERM;
        arch_set_fsbase(address);
        return 0;
    case ARCH_SET_GS:
        if (address >= TASK_SIZE) return -EPERM;
        arch_set_gsbase(address);
        return 0;
    case ARCH_GET_FS:
#ifdef CONFIG_IA32_EMULATION
        arch_read_bases();
#endif
        return put_user(current->thread.fsbase, (u64*)address);
    case ARCH_GET_GS:
#ifdef CONFIG_IA32_EMULATION
        arch_read_bases();
#endif
        return put_user(current->thread.gsbase, (u64*)address);
    default:
        return -EINVAL;
    }
}

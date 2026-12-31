#include <nucleus/kernel.h>
#include <nucleus/stdio.h>
#include <nucleus/arch/cpu.h>
#include <nucleus/arch/io.h>
#include <nucleus/arch/isr.h>
#include <nucleus/arch/process.h>
#include <nucleus/mem/mm.h>
#include <nucleus/proc/sched.h>
#include <nucleus/uaccess.h>

#define PF_ERROR_PROT  1
#define PF_ERROR_WRITE 2
#define PF_ERROR_FETCH 16

#define VECTOR_PAGE_FAULT 14

struct exception_entry {
    u64 address;
    u64 fixup;
};

extern const struct exception_entry __start___ex_table[];
extern const struct exception_entry __stop___ex_table[];

static const struct exception_entry* search_exception(u64 rip) {
    for (const struct exception_entry* e = __start___ex_table; e < __stop___ex_table; e++) {
        if (e->address == rip)
            return e;
    }

    return NULL;
}

// If the kernel instruction that faulted may do so, continues at its fixup
static bool fixup_exception(interrupt_frame_t* frame) {
    const struct exception_entry* entry = search_exception(frame->rip);

    if (entry)
        frame->rip = entry->fixup;

    return entry;
}

static const struct {
    cstr name;
    int sig;
    int code;
} traps[32] = {
    [0]  = { "divide error", SIGFPE, FPE_INTDIV },
    [1]  = { "debug", SIGTRAP, TRAP_TRACE },
    [3]  = { "int3", SIGTRAP, SI_KERNEL },
    [4]  = { "overflow", SIGSEGV, SI_KERNEL },
    [5]  = { "bounds", SIGSEGV, SI_KERNEL },
    [6]  = { "invalid opcode", SIGILL, ILL_ILLOPN },
    [10] = { "invalid TSS", SIGSEGV, SI_KERNEL },
    [11] = { "segment not present", SIGBUS, SI_KERNEL },
    [12] = { "stack segment", SIGBUS, SI_KERNEL },
    [13] = { "general protection fault", SIGSEGV, SI_KERNEL },
    [16] = { "x87 error", SIGFPE, FPE_FLTINV },
    [17] = { "alignment check", SIGBUS, BUS_ADRALN },
    [19] = { "simd exception", SIGFPE, FPE_FLTINV },
};

static void trap_handler(interrupt_frame_t* frame, void* ctx) {
    (void)ctx;

    if (!user_mode(frame)) {
        if (!fixup_exception(frame))
            isr_fatal(frame);
        return;
    }

    io_enable_interrupts();

    int sig = traps[frame->vector].sig;

    if (sig != SIGTRAP) {
        pr_info("traps: %s[%d] trap %s ip:%llx sp:%llx error:%llx\n", current->comm, current->pid,
                traps[frame->vector].name, frame->rip, frame->rsp, frame->error);
    }

    if (traps[frame->vector].code == SI_KERNEL)
        force_sig(sig);
    else
        force_sig_fault(sig, traps[frame->vector].code, frame->rip);
}

static void page_fault(interrupt_frame_t* frame, void* ctx) {
    (void)ctx;

    u64 address = cpu_read_cr2();
    bool user = user_mode(frame);
    struct mm_struct* mm = current->mm;

    if (!user) {
        // Only instructions with a fixup may touch user memory
        if (!search_exception(frame->rip) || address >= TASK_SIZE)
            isr_fatal(frame);

        // Resolving the fault can sleep. Fail instead if the caller must not.
        if (!mm || current->pagefault_disabled || !(frame->rflags & RFLAGS_IF)) {
            fixup_exception(frame);
            return;
        }
    }

    io_enable_interrupts();

    int code = SEGV_MAPERR;
    int sig = SIGSEGV;

    if (address < TASK_SIZE && mm) {
        sig = handle_user_fault(mm, address, frame->error & PF_ERROR_WRITE,
                                frame->error & PF_ERROR_FETCH, &code);
    }

    if (sig) {
        if (!user) {
            io_disable_interrupts();
            fixup_exception(frame);
            return;
        }

        if (sig != SIGKILL) {
            pr_info("%s[%d]: segfault at %llx ip %llx sp %llx error %llx\n", current->comm,
                    current->pid, address, frame->rip, frame->rsp, frame->error);
        }

        force_sig_fault(sig, code, address);
    }

    io_disable_interrupts();
}

// The program is in a state that it cannot continue from
void bad_iret(interrupt_frame_t* frame) {
    io_enable_interrupts();
    pr_info("traps: %s[%d] cannot return to %llx:%llx sp:%llx:%llx\n", current->comm, current->pid, frame->cs,
            frame->rip, frame->ss, frame->rsp);
    force_sig(SIGSEGV);
    exit_to_user_mode(frame);
}

void traps_init(void) {
    for (int i = 0; i < 32; i++) {
        if (traps[i].name)
            isr_register(i, trap_handler, NULL);
    }

    isr_register(VECTOR_PAGE_FAULT, page_fault, NULL);
}

void exit_to_user_mode(interrupt_frame_t* frame) {
    for (;;) {
        io_disable_interrupts();

        if (need_resched()) {
            io_enable_interrupts();
            schedule();
        } else if (signal_pending(current) || current->restore_sigmask) {
            io_enable_interrupts();
            do_signal(frame);
        } else if (frame->rip >= TASK_SIZE) {
            // IRET would fault in the kernel, with the user's GS base loaded
            io_enable_interrupts();
            frame->rip = 0;
            force_sig(SIGSEGV);
        } else {
            return;
        }
    }
}

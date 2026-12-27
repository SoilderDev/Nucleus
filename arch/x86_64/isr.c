#include <nucleus/kernel.h>
#include <nucleus/stdio.h>
#include <nucleus/arch/arch.h>
#include <nucleus/arch/cpu.h>
#include <nucleus/arch/isr.h>
#include <nucleus/arch/process.h>
#include <nucleus/irq/irq.h>
#include <nucleus/irq/pic.h>
#include <nucleus/irq/apic.h>
#include <nucleus/smp/smp.h>
#include <nucleus/smp/panic.h>

static isr_handler_t handlers[256];
static void* contexts[256];

void isr_register(u8 vector, isr_handler_t handler, void* ctx) {
    contexts[vector] = ctx;
    __atomic_store_n(&handlers[vector], handler, __ATOMIC_RELEASE);
}

void isr_unregister(u8 vector) {
    __atomic_store_n(&handlers[vector], NULL, __ATOMIC_RELEASE);
}

__attribute__((noreturn)) void isr_fatal(interrupt_frame_t* f) {
    smp_stop_others();
    log_set_level(LOG_DEBUG);   // the details matter, whatever loglevel= says

    pr_alert("exception %llu error=0x%llx cpu=%llu\n", f->vector, f->error, (u64)smp_cpu_id());
    pr_alert("rip=0x%llx cs=0x%llx rflags=0x%llx\n", f->rip, f->cs, f->rflags);
    pr_alert("rsp=0x%llx ss=0x%llx cr2=0x%llx\n", f->rsp, f->ss, cpu_read_cr2());
    pr_alert("rax=0x%llx rbx=0x%llx rcx=0x%llx rdx=0x%llx\n", f->rax, f->rbx, f->rcx, f->rdx);
    pr_alert("rsi=0x%llx rdi=0x%llx rbp=0x%llx r8=0x%llx\n", f->rsi, f->rdi, f->rbp, f->r8);
    pr_alert("r9=0x%llx r10=0x%llx r11=0x%llx r12=0x%llx\n", f->r9, f->r10, f->r11, f->r12);
    pr_alert("r13=0x%llx r14=0x%llx r15=0x%llx\n", f->r13, f->r14, f->r15);

    pr_emerg("unhandled exception\n");
}

static void dispatch(interrupt_frame_t* frame) {
    u8 vector = frame->vector;

    bool legacy = vector >= VECTOR_PIC_BASE && vector < VECTOR_PIC_BASE + 16;

    if (legacy) {
        if (irq_uses_apic()) return;

        u8 irq = vector - VECTOR_PIC_BASE;

        if ((irq == 7 || irq == 15) && !pic_in_service(irq)) {
            if (irq == 15)
                pic_eoi(2);
            return;
        }
    }

    isr_handler_t handler = __atomic_load_n(&handlers[vector], __ATOMIC_ACQUIRE);

    if (vector < 32) {
        if (handler)
            handler(frame, contexts[vector]);
        else
            isr_fatal(frame);
        return;
    }

    if (handler)
        handler(frame, contexts[vector]);

    if (legacy)
        pic_eoi(vector - VECTOR_PIC_BASE);
    else if (vector != VECTOR_SPURIOUS && irq_uses_apic())
        lapic_eoi();
}

void isr_dispatch(interrupt_frame_t* frame) {
    // An NMI can arrive while GS still belongs to the user program, so nothing
    // on this path may use per-CPU data
    if (frame->vector == VECTOR_NMI) {
        smp_handle_nmi();
        return;
    }

    dispatch(frame);

    if (user_mode(frame))
        exit_to_user_mode(frame);
}

#ifndef _ISR_H
#define _ISR_H

#include <nucleus/kernel.h>

#define VECTOR_NMI       2
#define VECTOR_PIC_BASE  0x20
#define VECTOR_APIC_BASE 0x30
#define VECTOR_IA32_SYSCALL 0x80
#define VECTOR_TIMER     0xF0
#define VECTOR_IPI       0xF1
#define VECTOR_SPURIOUS  0xFF

typedef struct {
    u64 r15, r14, r13, r12, r11, r10, r9, r8;
    u64 rbp, rdi, rsi, rdx, rcx, rbx, rax;
    u64 vector, error;
    u64 rip, cs, rflags, rsp, ss;
} interrupt_frame_t;

typedef void (*isr_handler_t)(interrupt_frame_t* frame, void* ctx);

void isr_register(u8 vector, isr_handler_t handler, void* ctx);
void isr_unregister(u8 vector);
void isr_dispatch(interrupt_frame_t* frame);

// Prints the registers and panics
__attribute__((noreturn)) void isr_fatal(interrupt_frame_t* frame);

#endif // _ISR_H

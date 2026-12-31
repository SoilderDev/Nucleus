#ifndef _IRQ_H
#define _IRQ_H

#include <nucleus/kernel.h>
#include <nucleus/arch/isr.h>

// The vectors up to that of the timer, without the one for system calls
#define IRQ_MAX (VECTOR_TIMER - VECTOR_APIC_BASE - 1)

void irq_init(void);
void irq_init_cpu(void);
bool irq_uses_apic(void);

// The name is shown in /proc/interrupts
bool irq_register(u8 irq, isr_handler_t handler, void* ctx, cstr name);
// Must not be called from the handler being removed
void irq_unregister(u8 irq, isr_handler_t handler, void* ctx);
bool irq_set_affinity(u8 irq, usize cpu);
void irq_migrate(usize cpu);
void irq_mask(u8 irq);
void irq_unmask(u8 irq);

// Message signaled interrupts: instead of using a line, the device writes `data` to
// `address`. irq_alloc_msi() returns a number for irq_register(), or 0 if there are
// none. The function gives the message to the device, also when another CPU takes over;
// then only the address changes. Address 0 means that the device must be quiet.
typedef void (*msi_write_t)(void* ctx, u32 address, u32 data);

u32 irq_alloc_msi(msi_write_t write, void* ctx);
void irq_free_msi(u32 irq);

struct seq_file;
void interrupts_show(struct seq_file* m);

#endif // _IRQ_H

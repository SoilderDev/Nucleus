#include <nucleus/kernel.h>
#include <nucleus/arch/arch.h>
#include <nucleus/arch/gdt.h>
#include <nucleus/arch/idt.h>
#include <nucleus/arch/isr.h>

typedef struct {
    u16 offset_low;
    u16 selector;
    u8 ist;
    u8 type;
    u16 offset_mid;
    u32 offset_high;
    u32 reserved;
} __attribute__((packed)) idt_entry_t;

typedef struct {
    u16 limit;
    u64 base;
} __attribute__((packed)) idt_pointer_t;

_Static_assert(sizeof(idt_entry_t) == 16, "bad idt layout");

extern const u64 isr_stub_table[256];
extern void ia32_syscall_entry(void);

static idt_entry_t idt[256];

static void idt_set(int vector, u64 handler, u8 ist, u8 type) {
    idt[vector].offset_low = handler & 0xFFFF;
    idt[vector].selector = GDT_KERNEL_CODE;
    idt[vector].ist = ist;
    idt[vector].type = type;
    idt[vector].offset_mid = (handler >> 16) & 0xFFFF;
    idt[vector].offset_high = handler >> 32;
    idt[vector].reserved = 0;
}

void idt_init(void) {
    for (int i = 0; i < 256; i++) {
        u8 ist = 0;

        if (i == 8) ist = 1;
        if (i == 2) ist = 2;
        if (i == 18) ist = 3;

        // User programs may only raise breakpoints themselves
        idt_set(i, isr_stub_table[i], ist, i == 3 ? 0xEE : 0x8E);
    }

#ifdef CONFIG_IA32_EMULATION
    idt_set(VECTOR_IA32_SYSCALL, (u64)ia32_syscall_entry, 0, 0xEE);
#endif
}

void idt_load(void) {
    idt_pointer_t pointer = { sizeof(idt) - 1, (u64)idt };

    __asm__ volatile("lidt %0" :: "m"(pointer));
}

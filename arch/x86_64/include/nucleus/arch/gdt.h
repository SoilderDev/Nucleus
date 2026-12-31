#ifndef _GDT_H
#define _GDT_H

#include <nucleus/kernel.h>

// The same as in Linux: debuggers recognize 64-bit programs by the value of cs.
// SYSCALL and SYSRET need this order.
#define GDT_KERNEL_CODE 0x10
#define GDT_KERNEL_DATA 0x18
#define GDT_USER32_CODE 0x23
#define GDT_USER_DATA   0x2B
#define GDT_USER_CODE   0x33
#define GDT_TSS         0x40
#define GDT_TLS_FIRST   12          // set_thread_area(): three segments of each thread
#define GDT_TLS_COUNT   3
#define GDT_ENTRIES     16
#define IST_COUNT       3
#define IST_STACK_SIZE  16384

typedef struct {
    u32 reserved0;
    u64 rsp[3];
    u64 reserved1;
    u64 ist[7];
    u64 reserved2;
    u16 reserved3;
    u16 iomap_base;
} __attribute__((packed)) tss_t;

struct cpu;

void gdt_init_cpu(struct cpu* cpu);
void gdt_set_kernel_stack(u64 rsp);

#endif // _GDT_H

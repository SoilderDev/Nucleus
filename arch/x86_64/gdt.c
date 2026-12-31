#include <nucleus/kernel.h>
#include <nucleus/string.h>
#include <nucleus/arch/arch.h>
#include <nucleus/arch/cpu.h>
#include <nucleus/arch/gdt.h>
#include <nucleus/smp/smp.h>

typedef struct {
    u16 limit;
    u64 base;
} __attribute__((packed)) gdt_pointer_t;

extern void gdt_load(gdt_pointer_t* pointer);

_Static_assert(sizeof(tss_t) == 104, "bad tss layout");

void gdt_init_cpu(cpu_t* cpu) {
    memset(&cpu->tss, 0, sizeof(tss_t));

    for (int i = 0; i < IST_COUNT; i++)
        cpu->tss.ist[i] = (u64)cpu->ist_stacks[i] + IST_STACK_SIZE;

    cpu->tss.iomap_base = sizeof(tss_t);

    u64 base = (u64)&cpu->tss;
    u64 limit = sizeof(tss_t) - 1;

    memset(cpu->gdt, 0, sizeof(cpu->gdt));
    cpu->gdt[GDT_KERNEL_CODE / 8] = 0x00AF9A000000FFFFULL;
    cpu->gdt[GDT_KERNEL_DATA / 8] = 0x00CF92000000FFFFULL;
#ifdef CONFIG_IA32_EMULATION
    cpu->gdt[GDT_USER32_CODE / 8] = 0x00CFFA000000FFFFULL;
#endif
    cpu->gdt[GDT_USER_DATA / 8] = 0x00CFF2000000FFFFULL;
    cpu->gdt[GDT_USER_CODE / 8] = 0x00AFFA000000FFFFULL;
    cpu->gdt[GDT_TSS / 8] = (limit & 0xFFFF)
                          | ((base & 0xFFFFFF) << 16)
                          | (0x89ULL << 40)
                          | (((base >> 24) & 0xFF) << 56);
    cpu->gdt[GDT_TSS / 8 + 1] = base >> 32;

    gdt_pointer_t pointer = { sizeof(cpu->gdt) - 1, (u64)cpu->gdt };

    gdt_load(&pointer);

    cpu_wrmsr(MSR_GS_BASE, (u64)cpu);
    cpu_wrmsr(MSR_KERNEL_GS_BASE, 0);
}

void gdt_set_kernel_stack(u64 rsp) {
    smp_this_cpu()->tss.rsp[0] = rsp;
}

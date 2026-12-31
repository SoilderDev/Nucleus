#ifndef _CPU_H
#define _CPU_H

#include <nucleus/kernel.h>
#include <nucleus/arch/arch.h>

#ifdef X86_64

#define MSR_APIC_BASE      0x1B
#define MSR_SYSENTER_CS    0x174
#define MSR_EFER           0xC0000080
#define MSR_STAR           0xC0000081
#define MSR_LSTAR          0xC0000082
#define MSR_CSTAR          0xC0000083
#define MSR_FMASK          0xC0000084
#define MSR_FS_BASE        0xC0000100
#define MSR_GS_BASE        0xC0000101
#define MSR_KERNEL_GS_BASE 0xC0000102

static inline u64 cpu_rdmsr(u32 msr) {
    u32 lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((u64)hi << 32) | lo;
}

static inline void cpu_wrmsr(u32 msr, u64 value) {
    __asm__ volatile("wrmsr" :: "c"(msr), "a"((u32)value), "d"((u32)(value >> 32)) : "memory");
}

static inline void cpu_cpuid(u32 leaf, u32 subleaf, u32 out[4]) {
    __asm__ volatile("cpuid" : "=a"(out[0]), "=b"(out[1]), "=c"(out[2]), "=d"(out[3])
                             : "a"(leaf), "c"(subleaf));
}

static inline u64 cpu_rdtsc(void) {
    u32 lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((u64)hi << 32) | lo;
}

static inline u32 cpu_cpuid_edx(u32 leaf) {
    u32 a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(leaf), "c"(0));
    return d;
}

static inline void cpu_pause(void) {
    __asm__ volatile("pause" ::: "memory");
}

static inline void cpu_sti_hlt(void) {
    __asm__ volatile("sti\n\thlt" ::: "memory");
}

static inline void cpu_mfence(void) {
    __asm__ volatile("mfence" ::: "memory");
}

static inline bool cpu_interrupts_enabled(void) {
    u64 flags;
    __asm__ volatile("pushfq\n\tpopq %0" : "=r"(flags) :: "memory");
    return flags & (1 << 9);
}

static inline u64 cpu_read_cr2(void) {
    u64 value;
    __asm__ volatile("mov %%cr2, %0" : "=r"(value));
    return value;
}

static inline __attribute__((noreturn)) void cpu_halt_forever(void) {
    for (;;)
        __asm__ volatile("cli\n\thlt");
}

#endif

#endif // _CPU_H

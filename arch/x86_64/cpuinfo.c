#include <nucleus/kernel.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/arch/cpu.h>
#include <nucleus/arch/cpuinfo.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/smp/smp.h>
#include <nucleus/time/timer.h>

// Names that Linux uses for the bits of CPUID; NULL for bits without a name

static cstr const basic_edx[32] = {
    "fpu", "vme", "de", "pse", "tsc", "msr", "pae", "mce", "cx8", "apic", NULL, "sep", "mtrr", "pge", "mca", "cmov",
    "pat", "pse36", "pn", "clflush", NULL, "dts", "acpi", "mmx", "fxsr", "sse", "sse2", "ss", "ht", "tm", "ia64", "pbe",
};

static cstr const basic_ecx[32] = {
    "pni", "pclmulqdq", "dtes64", "monitor", "ds_cpl", "vmx", "smx", "est", "tm2", "ssse3", "cid", "sdbg", "fma",
    "cx16", "xtpr", "pdcm", NULL, "pcid", "dca", "sse4_1", "sse4_2", "x2apic", "movbe", "popcnt",
    "tsc_deadline_timer", "aes", "xsave", NULL, "avx", "f16c", "rdrand", "hypervisor",
};

static cstr const extended_edx[32] = {
    [11] = "syscall", [19] = "mp", [20] = "nx", [22] = "mmxext", [25] = "fxsr_opt", [26] = "pdpe1gb",
    [27] = "rdtscp", [29] = "lm", [30] = "3dnowext", [31] = "3dnow",
};

static cstr const extended_ecx[32] = {
    "lahf_lm", "cmp_legacy", "svm", "extapic", "cr8_legacy", "abm", "sse4a", "misalignsse", "3dnowprefetch", "osvw",
    "ibs", "xop", "skinit", "wdt", [15] = "lwp", [16] = "fma4", [21] = "tbm", [22] = "topoext",
};

static cstr const leaf7_ebx[32] = {
    "fsgsbase", "tsc_adjust", NULL, "bmi1", "hle", "avx2", NULL, "smep", "bmi2", "erms", "invpcid", "rtm",
    // AVX-512 stays off
    [18] = "rdseed", [19] = "adx", [20] = "smap", [23] = "clflushopt",
    [24] = "clwb", [29] = "sha_ni",
};

static void show_flags(struct seq_file* m, u32 bits, cstr const names[32]) {
    for (int i = 0; i < 32; i++) {
        if ((bits >> i & 1) && names[i])
            seq_printf(m, " %s", names[i]);
    }
}

void cpu_get_name(char* out, usize size) {
    u32 regs[13] = { 0 };

    for (u32 i = 0; i < 3; i++)
        cpu_cpuid(0x80000002 + i, 0, regs + i * 4);

    cstr name = (cstr)regs;

    while (*name == ' ')
        name++;

    snprintf(out, size, "%s", *name ? name : "unknown");
}

static void show_name(struct seq_file* m) {
    char name[CPU_NAME_SIZE];

    cpu_get_name(name, sizeof(name));
    seq_printf(m, "model name\t: %s\n", name);
}

// All CPUs are taken to be of the same kind as this one
void cpuinfo_show(struct seq_file* m) {
    u32 vendor[4], basic[4], leaf7[4] = { 0 }, extended[4], sizes[4];
    char vendor_name[13] = { 0 };

    cpu_cpuid(0, 0, vendor);
    cpu_cpuid(1, 0, basic);
    cpu_cpuid(0x80000001, 0, extended);
    cpu_cpuid(0x80000008, 0, sizes);

    if (vendor[0] >= 7)
        cpu_cpuid(7, 0, leaf7);

    memcpy(vendor_name, &vendor[1], 4);
    memcpy(vendor_name + 4, &vendor[3], 4);
    memcpy(vendor_name + 8, &vendor[2], 4);

    u32 family = basic[0] >> 8 & 0xF;
    u32 model = basic[0] >> 4 & 0xF;

    if (family == 0xF)
        family += basic[0] >> 20 & 0xFF;
    if (family >= 6)
        model |= (basic[0] >> 16 & 0xF) << 4;

    u64 khz = tsc_get_khz();
    usize count = smp_cpu_count();

    for (usize i = 0; i < count; i++) {
        if (!smp_get_cpu(i)->online) continue;

        seq_printf(m, "processor\t: %llu\nvendor_id\t: %s\ncpu family\t: %u\nmodel\t\t: %u\n", (u64)i, vendor_name,
                   family, model);
        show_name(m);
        seq_printf(m, "stepping\t: %u\ncpu MHz\t\t: %llu.%03llu\n", basic[0] & 0xF, khz / 1000, khz % 1000);
        seq_printf(m, "physical id\t: 0\nsiblings\t: %llu\ncore id\t\t: %llu\ncpu cores\t: %llu\n", (u64)count, (u64)i,
                   (u64)count);
        seq_printf(m, "apicid\t\t: %u\nfpu\t\t: yes\nfpu_exception\t: yes\ncpuid level\t: %u\nwp\t\t: yes\nflags\t\t:",
                   smp_get_cpu(i)->lapic_id, vendor[0]);
        show_flags(m, basic[3], basic_edx);
        show_flags(m, extended[3], extended_edx);
        show_flags(m, basic[2], basic_ecx);
        show_flags(m, extended[2], extended_ecx);
        show_flags(m, leaf7[1], leaf7_ebx);
        seq_printf(m, "\nbogomips\t: %llu.%02llu\nclflush size\t: %u\ncache_alignment\t: 64\n", khz / 500,
                   khz / 5 % 100, (basic[1] >> 8 & 0xFF) * 8);
        seq_printf(m, "address sizes\t: %u bits physical, %u bits virtual\n\n", sizes[0] & 0xFF, sizes[0] >> 8 & 0xFF);
    }
}

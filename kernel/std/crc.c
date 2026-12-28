#include <nucleus/init.h>
#include <nucleus/kernel.h>
#include <nucleus/arch/cpu.h>
#include <nucleus/util/crc.h>

#define CPUID_SSE42 (1U << 20)      // in ECX of leaf 1

static u32 table32[256];
static u16 table16[256];
static bool has_instruction;

u32 crc32c(u32 crc, const void* data, usize size) {
    const u8* p = data;

    if (has_instruction) {
        u64 wide = crc;

        for (; size >= 8; p += 8, size -= 8)
            __asm__("crc32q %1, %0" : "+r"(wide) : "m"(*(const u64*)p));

        for (crc = wide; size; size--, p++)
            __asm__("crc32b %1, %0" : "+r"(crc) : "m"(*p));

        return crc;
    }

    while (size--)
        crc = crc >> 8 ^ table32[(u8)(crc ^ *p++)];

    return crc;
}

u16 crc16(u16 crc, const void* data, usize size) {
    const u8* p = data;

    while (size--)
        crc = crc >> 8 ^ table16[(u8)(crc ^ *p++)];

    return crc;
}

static int crc_init(void) {
    u32 regs[4];

    for (u32 i = 0; i < 256; i++) {
        u32 a = i, b = i;

        for (int bit = 0; bit < 8; bit++) {
            a = a >> 1 ^ (a & 1 ? 0x82F63B78 : 0);
            b = b >> 1 ^ (b & 1 ? 0xA001 : 0);
        }

        table32[i] = a;
        table16[i] = b;
    }

    cpu_cpuid(1, 0, regs);
    has_instruction = regs[2] & CPUID_SSE42;

    return 0;
}

subsys_initcall(crc_init);

#include <nucleus/boot/limine_req.h>
#include <nucleus/kernel.h>
#include <nucleus/string.h>
#include <nucleus/arch/cpu.h>
#include <nucleus/arch/fpu.h>
#include <nucleus/uaccess.h>

#define CR4_OSFXSR     (1ULL << 9)
#define CR4_OSXMMEXCPT (1ULL << 10)
#define CR4_OSXSAVE    (1ULL << 18)

#define CPUID_XSAVE (1U << 26)      // leaf 1, ecx
#define CPUID_AVX   (1U << 28)

#define XFEATURE_FP  (1ULL << 0)
#define XFEATURE_SSE (1ULL << 1)
#define XFEATURE_AVX (1ULL << 2)
#define XFEATURES    (XFEATURE_FP | XFEATURE_SSE | XFEATURE_AVX)

#define FPU_DEFAULT_CONTROL 0x037F
#define MXCSR_DEFAULT       0x1F80
#define FPU_CONTROL_OFFSET  0
#define MXCSR_OFFSET        24
#define MXCSR_MASK_OFFSET   28

// What signal frames have in the part of FXSAVE that is free for software, if more follows
struct fpx_sw_bytes {
    u32 magic1;
    u32 extended_size;
    u64 xfeatures;
    u32 xstate_size;
    u32 padding[7];
};

#define SW_BYTES_OFFSET  464
#define FP_XSTATE_MAGIC1 0x46505853
#define FP_XSTATE_MAGIC2 0x46505845

// After the 512 bytes of FXSAVE
struct xstate_header {
    u64 xstate_bv;                  // parts that are not in their initial state
    u64 xcomp_bv;
    u64 reserved[6];
};

#define HEADER(state) ((struct xstate_header*)((state) + FXSAVE_SIZE))

_Static_assert(sizeof(struct fpx_sw_bytes) == FXSAVE_SIZE - SW_BYTES_OFFSET, "bad fpx_sw_bytes layout");
_Static_assert(FPU_STATE_SIZE == FXSAVE_SIZE + sizeof(struct xstate_header) + 256, "bad size of the FPU state");

static u32 mxcsr_mask = 0xFFBF;
static bool use_xsave;

// AVX-512 has another 2 KB of registers, which programs do without
static bool has_avx(void) {
    u32 regs[4];

    cpu_cpuid(1, 0, regs);
    if ((regs[2] & (CPUID_XSAVE | CPUID_AVX)) != (CPUID_XSAVE | CPUID_AVX)) return false;

    cpu_cpuid(0xD, 0, regs);

    return (regs[0] & XFEATURES) == XFEATURES && cmdline_get("noxsave", NULL, 0) < 0;
}

void fpu_init_cpu(void) {
    u8 state[FXSAVE_SIZE] __attribute__((aligned(16)));
    bool avx = has_avx();
    u64 cr4;

    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    cr4 |= CR4_OSFXSR | CR4_OSXMMEXCPT | (avx ? CR4_OSXSAVE : 0);
    __asm__ volatile("mov %0, %%cr4" :: "r"(cr4));

    if (avx)
        __asm__ volatile("xsetbv" :: "c"(0), "a"((u32)XFEATURES), "d"(0));

    memset(state, 0, sizeof(state));
    __asm__ volatile("fxsave64 (%0)" :: "r"(state) : "memory");

    u32 mask = *(u32*)(state + MXCSR_MASK_OFFSET);

    if (mask)
        mxcsr_mask = mask;

    use_xsave = avx;
}

void fpu_init_state(u8* state) {
    memset(state, 0, FPU_STATE_SIZE);
    *(u16*)(state + FPU_CONTROL_OFFSET) = FPU_DEFAULT_CONTROL;
    *(u32*)(state + MXCSR_OFFSET) = MXCSR_DEFAULT;
}

// Only writes the first word of the header, so the rest has to be zero already
void fpu_save(u8* state) {
    if (use_xsave)
        __asm__ volatile("xsave64 (%0)" :: "r"(state), "a"((u32)XFEATURES), "d"(0) : "memory");
    else
        __asm__ volatile("fxsave64 (%0)" :: "r"(state) : "memory");
}

void fpu_restore(const u8* state) {
    if (use_xsave)
        __asm__ volatile("xrstor64 (%0)" :: "r"(state), "a"((u32)XFEATURES), "d"(0) : "memory");
    else
        __asm__ volatile("fxrstor64 (%0)" :: "r"(state) : "memory");
}

usize fpu_state_size(void) {
    return use_xsave ? FPU_STATE_SIZE : FXSAVE_SIZE;
}

bool fpu_state_fix(u8* state, bool extended) {
    struct xstate_header* header = HEADER(state);
    u64 features = extended ? header->xstate_bv : XFEATURE_FP | XFEATURE_SSE;

    // Reserved bits of MXCSR and of the header would make XRSTOR fault
    if (*(u32*)(state + MXCSR_OFFSET) & ~mxcsr_mask) return false;
    if (extended && (features & ~XFEATURES || header->xcomp_bv)) return false;

    memset(header, 0, sizeof(*header));
    header->xstate_bv = features;

    return true;
}

void fpu_state_use_legacy(u8* state) {
    HEADER(state)->xstate_bv |= XFEATURE_FP | XFEATURE_SSE;
}

u64 fpu_features(void) {
    return use_xsave ? XFEATURES : XFEATURE_FP | XFEATURE_SSE;
}

usize fpu_frame_size(void) {
    return use_xsave ? FPU_STATE_SIZE + sizeof(u32) : FXSAVE_SIZE;
}

bool fpu_to_user(u64 address, u8* state, usize before) {
    u32 magic2 = FP_XSTATE_MAGIC2;

    if (!use_xsave) return !copy_to_user((void*)address, state, FXSAVE_SIZE);

    struct fpx_sw_bytes sw = {
        .magic1 = FP_XSTATE_MAGIC1,
        .extended_size = before + FPU_STATE_SIZE + sizeof(magic2),
        .xfeatures = XFEATURES,
        .xstate_size = FPU_STATE_SIZE,
    };

    memcpy(state + SW_BYTES_OFFSET, &sw, sizeof(sw));

    return !copy_to_user((void*)address, state, FPU_STATE_SIZE) &&
           !copy_to_user((void*)(address + FPU_STATE_SIZE), &magic2, sizeof(magic2));
}

bool fpu_from_user(u8* state, u64 address) {
    struct fpx_sw_bytes* sw = (struct fpx_sw_bytes*)(state + SW_BYTES_OFFSET);
    bool extended = false;
    u32 magic2;

    memset(state, 0, FPU_STATE_SIZE);
    if (copy_from_user(state, (void*)address, FXSAVE_SIZE)) return false;

    // Programs may have copied only the old part somewhere else
    if (use_xsave && sw->magic1 == FP_XSTATE_MAGIC1 && sw->xstate_size == FPU_STATE_SIZE) {
        if (copy_from_user(&magic2, (void*)(address + FPU_STATE_SIZE), sizeof(magic2))) return false;

        extended = magic2 == FP_XSTATE_MAGIC2;
    }

    if (extended && copy_from_user(state + FXSAVE_SIZE, (void*)(address + FXSAVE_SIZE), FPU_STATE_SIZE - FXSAVE_SIZE))
        return false;

    return fpu_state_fix(state, extended);
}

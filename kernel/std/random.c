#include <nucleus/kernel.h>
#include <nucleus/random.h>
#include <nucleus/string.h>
#include <nucleus/arch/cpu.h>
#include <nucleus/util/spinlock.h>

#define CPUID_RDRAND (1U << 30)
#define RESEED_INTERVAL 256

// ChaCha20 with a key that is replaced after every request, so that earlier
// output cannot be computed from the state

static u32 key[8];
static u64 requests = 0;
static spinlock_t random_lock = SPINLOCK_INIT;

static u32 rotl(u32 value, int bits) {
    return (value << bits) | (value >> (32 - bits));
}

static void quarter_round(u32* s, int a, int b, int c, int d) {
    s[a] += s[b]; s[d] = rotl(s[d] ^ s[a], 16);
    s[c] += s[d]; s[b] = rotl(s[b] ^ s[c], 12);
    s[a] += s[b]; s[d] = rotl(s[d] ^ s[a], 8);
    s[c] += s[d]; s[b] = rotl(s[b] ^ s[c], 7);
}

static void chacha20_block(const u32 k[8], u64 counter, u32 out[16]) {
    u32 state[16] = { 0x61707865, 0x3320646E, 0x79622D32, 0x6B206574 };

    memcpy(state + 4, k, 32);
    state[12] = counter;
    state[13] = counter >> 32;
    memcpy(out, state, sizeof(state));

    for (int i = 0; i < 10; i++) {
        quarter_round(out, 0, 4, 8, 12);
        quarter_round(out, 1, 5, 9, 13);
        quarter_round(out, 2, 6, 10, 14);
        quarter_round(out, 3, 7, 11, 15);
        quarter_round(out, 0, 5, 10, 15);
        quarter_round(out, 1, 6, 11, 12);
        quarter_round(out, 2, 7, 8, 13);
        quarter_round(out, 3, 4, 9, 14);
    }

    for (int i = 0; i < 16; i++)
        out[i] += state[i];
}

static bool rdrand(u64* value) {
    u32 regs[4];

    cpu_cpuid(1, 0, regs);

    if (!(regs[2] & CPUID_RDRAND)) return false;

    for (int i = 0; i < 10; i++) {
        bool ok;

        __asm__ volatile("rdrand %0" : "=r"(*value), "=@ccc"(ok));

        if (ok) return true;
    }

    return false;
}

static void mix(const void* data, usize size) {
    const u8* bytes = data;

    while (size) {
        usize chunk = size < sizeof(key) ? size : sizeof(key);
        u32 block[16];

        for (usize i = 0; i < chunk; i++)
            ((u8*)key)[i] ^= bytes[i];

        chacha20_block(key, ~0ULL, block);
        memcpy(key, block, sizeof(key));
        bytes += chunk;
        size -= chunk;
    }
}

// The time stamp counter varies with the timing of all earlier events. RDRAND
// adds true randomness where the CPU has it.
static void reseed(void) {
    u64 seed[4] = { 0 };

    for (int i = 0; i < 4; i++) {
        rdrand(&seed[i]);
        seed[i] ^= cpu_rdtsc() * 0x9E3779B97F4A7C15ULL;
    }

    mix(seed, sizeof(seed));
}

void add_entropy(const void* data, usize size) {
    u64 flags = lock_acquire_irqsave(&random_lock);
    mix(data, size);
    lock_release_irqrestore(&random_lock, flags);
}

void get_random_bytes(void* buf, usize size) {
    u8* out = buf;
    u32 k[8];
    u32 block[16];
    u64 flags = lock_acquire_irqsave(&random_lock);

    if (requests++ % RESEED_INTERVAL == 0)
        reseed();

    u64 tsc = cpu_rdtsc();
    mix(&tsc, sizeof(tsc));

    // One half of the block is the key for this request, the other one the new
    // state
    chacha20_block(key, 0, block);
    memcpy(k, block, sizeof(k));
    memcpy(key, block + 8, sizeof(key));
    lock_release_irqrestore(&random_lock, flags);

    for (u64 counter = 0; size; counter++) {
        usize chunk = size < sizeof(block) ? size : sizeof(block);

        chacha20_block(k, counter, block);
        memcpy(out, block, chunk);
        out += chunk;
        size -= chunk;
    }

    memset(k, 0, sizeof(k));
    memset(block, 0, sizeof(block));
}

u64 get_random_u64(void) {
    u64 value;

    get_random_bytes(&value, sizeof(value));

    return value;
}

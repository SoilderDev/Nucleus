#include <nucleus/kernel.h>
#include <nucleus/arch/arch.h>
#include <nucleus/arch/io.h>
#include <nucleus/time/pit.h>
#include <nucleus/util/spinlock.h>

#ifdef X86_64

#define PIT_CHANNEL0 0x40
#define PIT_COMMAND  0x43

static u16 divisor = 0;
static spinlock_t pit_lock = SPINLOCK_INIT;

void pit_init(u32 hz) {
    u64 flags = lock_acquire_irqsave(&pit_lock);

    divisor = PIT_FREQUENCY / hz;

    outb(PIT_COMMAND, 0x34);
    outb(PIT_CHANNEL0, divisor & 0xFF);
    outb(PIT_CHANNEL0, divisor >> 8);

    lock_release_irqrestore(&pit_lock, flags);
}

static u16 pit_count(void) {
    outb(PIT_COMMAND, 0x00);

    u16 low = inb(PIT_CHANNEL0);
    u16 high = inb(PIT_CHANNEL0);

    return low | (high << 8);
}

void pit_wait_us(u64 us) {
    if (!divisor) return;

    u64 target = us * PIT_FREQUENCY / 1000000;
    u64 elapsed = 0;
    u64 flags = lock_acquire_irqsave(&pit_lock);
    u16 last = pit_count();

    while (elapsed < target) {
        u16 now = pit_count();

        elapsed += now <= last ? last - now : last + divisor - now;
        last = now;
    }

    lock_release_irqrestore(&pit_lock, flags);
}

#endif

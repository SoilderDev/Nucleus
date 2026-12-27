#include <nucleus/kernel.h>
#include <nucleus/stdio.h>
#include <nucleus/arch/cpu.h>
#include <nucleus/boot/limine_req.h>
#include <nucleus/fs/eventfd.h>
#include <nucleus/time/pit.h>
#include <nucleus/time/timer.h>
#include "internal.h"

#define CALIBRATE_US 10000

// Time advances with the tick. Between ticks, the time stamp counter tells how
// far the current one is.
static u64 sequence = 0;    // odd while the two values below change
static u64 tick_count = 0;
static u64 tick_tsc = 0;
static u64 tsc_per_tick = 0;
static i64 real_offset = 0;

void timekeeping_init(void) {
    u64 start = cpu_rdtsc();

    pit_wait_us(CALIBRATE_US);
    tsc_per_tick = (cpu_rdtsc() - start) / (CALIBRATE_US / 1000);

    ktime_set_real_ns(limine_get_boot_date() * NSEC_PER_SEC + ktime_get_ns());
    pr_notice("time: tsc runs at %llu MHz\n", tsc_per_tick / 1000);
}

u64 tsc_get_khz(void) {
    return tsc_per_tick; // a tick is 1 ms
}

void timekeeping_tick(u64 ticks) {
    __atomic_add_fetch(&sequence, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&tick_count, ticks, __ATOMIC_RELAXED);
    __atomic_store_n(&tick_tsc, cpu_rdtsc(), __ATOMIC_RELAXED);
    __atomic_add_fetch(&sequence, 1, __ATOMIC_SEQ_CST);
}

u64 ktime_get_ns(void) {
    u64 before, ticks, tsc;

    do {
        before = __atomic_load_n(&sequence, __ATOMIC_SEQ_CST);
        ticks = __atomic_load_n(&tick_count, __ATOMIC_RELAXED);
        tsc = __atomic_load_n(&tick_tsc, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    } while ((before & 1) || before != __atomic_load_n(&sequence, __ATOMIC_SEQ_CST));

    u64 now = cpu_rdtsc();
    u64 passed = 0;

    // Never reach the next tick before it happens, so that time does not go back
    if (tsc_per_tick && now > tsc) {
        passed = (now - tsc) * NSEC_PER_TICK / tsc_per_tick;

        if (now - tsc >= tsc_per_tick || passed >= (u64)NSEC_PER_TICK)
            passed = NSEC_PER_TICK - 1;
    }

    return ticks * NSEC_PER_TICK + passed;
}

// Not with ktime_get_ns(), which stands still if this CPU keeps the next tick waiting
void udelay(u32 us) {
    u64 start = cpu_rdtsc();
    u64 cycles = us * (tsc_per_tick ? tsc_per_tick : 1000000) / 1000;

    while (cpu_rdtsc() - start < cycles)
        __asm__ volatile("pause");
}

i64 ktime_get_real_ns(void) {
    return ktime_get_ns() + __atomic_load_n(&real_offset, __ATOMIC_RELAXED);
}

void ktime_set_real_ns(i64 now) {
    __atomic_store_n(&real_offset, now - (i64)ktime_get_ns(), __ATOMIC_RELAXED);
    timerfd_clock_was_set();
}

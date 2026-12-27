#include <nucleus/kernel.h>
#include <nucleus/arch/arch.h>
#include <nucleus/arch/cpu.h>
#include <nucleus/irq/irq.h>
#include <nucleus/irq/apic.h>
#include <nucleus/time/pit.h>
#include <nucleus/time/timer.h>
#include <nucleus/proc/sched.h>
#include <nucleus/smp/smp.h>
#include "internal.h"

#ifdef X86_64

static u64 ticks = 0;
static timer_callback_t tick_callback = NULL;

static void timer_handler(interrupt_frame_t* frame, void* ctx) {
    (void)ctx;

    if (!smp_cpu_id()) {
        timekeeping_tick(__atomic_add_fetch(&ticks, 1, __ATOMIC_RELAXED));
        run_timers();
    }

    scheduler_tick(user_mode(frame));

    timer_callback_t callback = __atomic_load_n(&tick_callback, __ATOMIC_ACQUIRE);

    if (callback)
        callback(frame);
}

void timer_init(void) {
    pit_init(TIMER_HZ);

    if (irq_uses_apic())
        isr_register(VECTOR_TIMER, timer_handler, NULL);
    else
        irq_register(0, timer_handler, NULL, "timer");
}

void timer_init_cpu(void) {
    if (irq_uses_apic())
        lapic_timer_start(TIMER_HZ);
}

u64 timer_ticks(void) {
    return __atomic_load_n(&ticks, __ATOMIC_RELAXED);
}

void timer_sleep_ms(u64 ms) {
    if (!cpu_interrupts_enabled()) {
        pit_wait_us(ms * 1000);
        return;
    }

    u64 left = ms * TIMER_HZ / 1000 + 1;

    // The idle task has to wait by halting
    if (current->flags & PF_IDLE) {
        u64 end = timer_ticks() + left;

        while (timer_ticks() < end)
            cpu_sti_hlt();

        return;
    }

    while (left) {
        set_current_state(TASK_UNINTERRUPTIBLE);
        left = schedule_timeout(left);
    }
}

void timer_set_callback(timer_callback_t callback) {
    __atomic_store_n(&tick_callback, callback, __ATOMIC_RELEASE);
}

#endif

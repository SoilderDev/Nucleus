#ifndef _TIMER_H
#define _TIMER_H

#include <nucleus/kernel.h>
#include <nucleus/arch/isr.h>
#include <nucleus/util/list.h>

#define TIMER_HZ 1000

#define NSEC_PER_SEC  1000000000LL
#define NSEC_PER_USEC 1000LL
#define NSEC_PER_TICK (NSEC_PER_SEC / TIMER_HZ)

typedef void (*timer_callback_t)(interrupt_frame_t* frame);

void timer_init(void);
void timer_init_cpu(void);
u64 timer_ticks(void);
void timer_sleep_ms(u64 ms);
void udelay(u32 us);            // keeps the CPU busy; also with interrupts off
void timer_set_callback(timer_callback_t callback);

// One-shot kernel timers. The function runs in interrupt context.
struct timer_list {
    struct list_head node;
    u64 expires;
    void (*function)(struct timer_list* timer);
};

void timer_setup(struct timer_list* timer, void (*function)(struct timer_list*));
bool mod_timer(struct timer_list* timer, u64 expires);  // returns whether it was pending
bool timer_pending(struct timer_list* timer);

// Stops a timer. Returns whether it was pending. The _sync version also waits
// for a running function, so do not call it with a lock that function takes.
bool del_timer(struct timer_list* timer);
bool del_timer_sync(struct timer_list* timer);

// Nanoseconds since boot, and since 1970
u64 ktime_get_ns(void);
i64 ktime_get_real_ns(void);
void ktime_set_real_ns(i64 now);
void timekeeping_init(void);

// Speed of the time stamp counter
u64 tsc_get_khz(void);

static inline u64 ns_to_ticks(u64 ns) {
    return ns / NSEC_PER_TICK + (ns % NSEC_PER_TICK ? 1 : 0);
}

#endif // _TIMER_H

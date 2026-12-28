#include <nucleus/kernel.h>
#include <nucleus/arch/cpu.h>
#include <nucleus/time/timer.h>
#include <nucleus/util/spinlock.h>
#include "internal.h"

static LIST_HEAD(timers); // sorted by expiry
static spinlock_t timers_lock = SPINLOCK_INIT;
static struct timer_list* running = NULL;

void timer_setup(struct timer_list* timer, void (*function)(struct timer_list*)) {
    INIT_LIST_HEAD(&timer->node);
    timer->expires = 0;
    timer->function = function;
}

bool timer_pending(struct timer_list* timer) {
    return !list_empty(&timer->node);
}

// Starts a timer, or moves one that is already pending
bool mod_timer(struct timer_list* timer, u64 expires) {
    u64 flags = lock_acquire_irqsave(&timers_lock);
    struct timer_list* entry;
    bool pending = timer_pending(timer);

    list_del(&timer->node);
    timer->expires = expires;

    list_for_each_entry(entry, &timers, node) {
        if (entry->expires > expires)
            break;
    }

    list_add_tail(&timer->node, &entry->node);
    lock_release_irqrestore(&timers_lock, flags);

    return pending;
}

bool del_timer(struct timer_list* timer) {
    u64 flags = lock_acquire_irqsave(&timers_lock);
    bool pending = timer_pending(timer);

    list_del(&timer->node);
    lock_release_irqrestore(&timers_lock, flags);

    return pending;
}

bool del_timer_sync(struct timer_list* timer) {
    bool pending = false;

    // The function may start the timer again while we wait
    for (;;) {
        pending |= del_timer(timer);

        if (__atomic_load_n(&running, __ATOMIC_ACQUIRE) != timer) return pending;

        cpu_pause();
    }
}

void run_timers(void) {
    lock_acquire(&timers_lock);

    while (!list_empty(&timers)) {
        struct timer_list* timer = list_entry(timers.next, struct timer_list, node);

        if (timer->expires > timer_ticks()) break;

        list_del(&timer->node);
        __atomic_store_n(&running, timer, __ATOMIC_RELEASE);
        lock_release(&timers_lock);

        // The timer may be gone after this
        timer->function(timer);

        __atomic_store_n(&running, NULL, __ATOMIC_RELEASE);
        lock_acquire(&timers_lock);
    }

    lock_release(&timers_lock);
}

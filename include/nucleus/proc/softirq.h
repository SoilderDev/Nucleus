#ifndef _SOFTIRQ_H
#define _SOFTIRQ_H

#include <nucleus/time/timer.h>
#include <nucleus/util/list.h>
#include <nucleus/util/spinlock.h>

// Work that is too long for an interrupt handler, but should start soon. It runs with
// interrupts on, and must not sleep. Each CPU does what was raised on it: when it leaves
// the last local_bh_disable(), or else in its thread ksoftirqd.
enum {
    NET_TX_SOFTIRQ,
    NET_RX_SOFTIRQ,
    TASKLET_SOFTIRQ,
    NR_SOFTIRQS,
};

void softirq_prepare(void);
void open_softirq(u32 nr, void (*action)(void));
void raise_softirq(u32 nr);         // also in an interrupt

// Keeps softirqs away from this CPU, for as long as the task does not sleep. local_bh_enable()
// does what has come up meanwhile, so do not call it with a lock that a softirq takes.
void local_bh_disable(void);
void local_bh_enable(void);

// Locks that softirqs take as well
static inline void spin_lock_bh(spinlock_t* lock) {
    local_bh_disable();
    lock_acquire(lock);
}

static inline void spin_unlock_bh(spinlock_t* lock) {
    lock_release(lock);
    local_bh_enable();
}

// A function for a softirq. If it is scheduled again while it runs, it can run twice at the
// same time, on different CPUs. It may free the structure.
struct tasklet_struct {
    struct list_head node;
    bool scheduled;
    void (*func)(struct tasklet_struct* tasklet);
};

void tasklet_setup(struct tasklet_struct* tasklet, void (*func)(struct tasklet_struct*));
bool tasklet_schedule(struct tasklet_struct* tasklet);  // false if it is waiting already

// A timer whose function runs in a softirq, so that it can take the same locks as the rest
// of the network. The object that contains it needs a reference while it is active:
// mod_soft_timer() says whether it was not before, and del_soft_timer() whether it was. The
// function owns the reference when it is called.
struct soft_timer {
    struct timer_list timer;
    struct tasklet_struct tasklet;
    void (*func)(struct soft_timer* timer);
};

void soft_timer_setup(struct soft_timer* timer, void (*func)(struct soft_timer*));
bool mod_soft_timer(struct soft_timer* timer, u64 expires);
bool del_soft_timer(struct soft_timer* timer);

#endif // _SOFTIRQ_H

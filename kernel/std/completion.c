#include <nucleus/kernel.h>
#include <nucleus/time/timer.h>
#include <nucleus/util/completion.h>

void init_completion(struct completion* x) {
    lock_init(&x->lock);
    x->done = 0;
    init_waitqueue_head(&x->wait);
}

void complete(struct completion* x) {
    u64 flags = lock_acquire_irqsave(&x->lock);

    __atomic_add_fetch(&x->done, 1, __ATOMIC_RELEASE);
    wake_up_all(&x->wait);
    lock_release_irqrestore(&x->lock, flags);
}

// Taking the lock waits until complete() is finished with the structure
static bool take(struct completion* x) {
    u64 flags = lock_acquire_irqsave(&x->lock);
    bool done = x->done;

    if (done)
        x->done--;

    lock_release_irqrestore(&x->lock, flags);

    return done;
}

static bool wait_until(struct completion* x, u64 deadline) {
    while (!take(x)) {
        if (deadline && timer_ticks() >= deadline) return false;

        wait_entry_t entry;

        init_wait_entry(&entry);
        add_wait_queue(&x->wait, &entry);

        if (!__atomic_load_n(&x->done, __ATOMIC_ACQUIRE))
            wait_sleep(&entry.woken, deadline);

        remove_wait_queue(&x->wait, &entry);
    }

    return true;
}

void wait_for_completion(struct completion* x) {
    wait_until(x, 0);
}

bool wait_for_completion_timeout(struct completion* x, u32 ms) {
    return wait_until(x, timer_ticks() + ms + 1);
}

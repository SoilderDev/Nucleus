#include <nucleus/kernel.h>
#include <nucleus/arch/cpu.h>
#include <nucleus/proc/sched.h>
#include <nucleus/util/mutex.h>

struct mutex_waiter {
    struct task_struct* task;
    struct mutex_waiter* next;
};

static bool try_lock(mutex_t* m) {
    if (m->owner) return false;

    m->owner = current;

    return true;
}

void mutex_lock(mutex_t* m) {
    u64 flags = lock_acquire_irqsave(&m->lock);

    if (try_lock(m)) {
        lock_release_irqrestore(&m->lock, flags);
        return;
    }

    // The idle task cannot sleep. It only gets here during boot.
    if (current->flags & PF_IDLE) {
        do {
            lock_release_irqrestore(&m->lock, flags);
            cpu_pause();
            flags = lock_acquire_irqsave(&m->lock);
        } while (!try_lock(m));

        lock_release_irqrestore(&m->lock, flags);
        return;
    }

    struct mutex_waiter waiter = { current, NULL };

    if (m->last)
        m->last->next = &waiter;
    else
        m->first = &waiter;

    m->last = &waiter;

    // mutex_unlock() hands the lock over in the order of arrival
    while (m->owner != current) {
        set_current_state(TASK_UNINTERRUPTIBLE);
        lock_release_irqrestore(&m->lock, flags);
        schedule();
        flags = lock_acquire_irqsave(&m->lock);
    }

    set_current_state(TASK_RUNNING);
    lock_release_irqrestore(&m->lock, flags);
}

void mutex_unlock(mutex_t* m) {
    u64 flags = lock_acquire_irqsave(&m->lock);
    struct mutex_waiter* waiter = m->first;

    if (waiter) {
        m->first = waiter->next;

        if (!m->first)
            m->last = NULL;

        // The waiter needs m->lock to return, so its stack stays valid until
        // the lock is released
        m->owner = waiter->task;
        wake_up_process(waiter->task);
    } else {
        m->owner = NULL;
    }

    lock_release_irqrestore(&m->lock, flags);
}

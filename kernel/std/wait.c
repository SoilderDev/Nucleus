#include <nucleus/kernel.h>
#include <nucleus/arch/cpu.h>
#include <nucleus/proc/sched.h>
#include <nucleus/time/timer.h>
#include <nucleus/util/wait.h>
#include <nucleus/smp/smp.h>

static void default_wake(wait_entry_t* entry) {
    __atomic_store_n(&entry->woken, true, __ATOMIC_RELEASE);
}

void init_waitqueue_head(wait_queue_head_t* wq) {
    lock_init(&wq->lock);
    INIT_LIST_HEAD(&wq->entries);
}

void init_wait_entry(wait_entry_t* entry) {
    INIT_LIST_HEAD(&entry->node);
    entry->func = default_wake;
    entry->private_data = NULL;
    entry->woken = false;
    entry->key = 0;
    entry->task = current;
}

void add_wait_queue(wait_queue_head_t* wq, wait_entry_t* entry) {
    u64 flags = lock_acquire_irqsave(&wq->lock);
    list_add_tail(&entry->node, &wq->entries);
    lock_release_irqrestore(&wq->lock, flags);
}

void remove_wait_queue(wait_queue_head_t* wq, wait_entry_t* entry) {
    u64 flags = lock_acquire_irqsave(&wq->lock);
    list_del(&entry->node);
    lock_release_irqrestore(&wq->lock, flags);
}

static void wake(wait_queue_head_t* wq, bool all, u32 key) {
    u64 flags = lock_acquire_irqsave(&wq->lock);
    wait_entry_t* entry;

    list_for_each_entry(entry, &wq->entries, node) {
        bool already = __atomic_load_n(&entry->woken, __ATOMIC_ACQUIRE);

        entry->key = key;
        entry->func(entry);

        if (!entry->task)
            continue;

        // Waiters remove their entry before they leave, so with the lock held
        // the task cannot go away
        if (entry->task->flags & PF_IDLE)
            smp_kick(entry->task->cpu);
        else
            wake_up_process(entry->task);

        if (!all && !already)
            break;
    }

    lock_release_irqrestore(&wq->lock, flags);
}

void wake_up(wait_queue_head_t* wq) {
    wake(wq, false, 0);
}

void wake_up_all(wait_queue_head_t* wq) {
    wake(wq, true, 0);
}

void wake_up_poll(wait_queue_head_t* wq, u32 key) {
    wake(wq, true, key);
}

// The idle task is what runs when no other can, so it has to wait by halting
static void idle_wait(bool* woken) {
    if (!cpu_interrupts_enabled()) {
        cpu_pause();
        return;
    }

    __asm__ volatile("cli" ::: "memory");

    if (__atomic_load_n(woken, __ATOMIC_ACQUIRE))
        __asm__ volatile("sti" ::: "memory");
    else
        cpu_sti_hlt();
}

static int do_wait_sleep(bool* woken, u64 deadline, u32 state) {
    int result = 0;

    while (!__atomic_load_n(woken, __ATOMIC_ACQUIRE)) {
        u64 now = timer_ticks();

        if (deadline && now >= deadline)
            break;

        if (current->flags & PF_IDLE) {
            idle_wait(woken);
            continue;
        }

        set_current_state(state);

        if (__atomic_load_n(woken, __ATOMIC_SEQ_CST))
            break;

        if (state == TASK_INTERRUPTIBLE && signal_pending(current)) {
            result = -ERESTARTSYS;
            break;
        }

        schedule_timeout(deadline ? deadline - now : SCHEDULE_FOREVER);
    }

    set_current_state(TASK_RUNNING);

    return result;
}

void wait_sleep(bool* woken, u64 deadline) {
    do_wait_sleep(woken, deadline, TASK_UNINTERRUPTIBLE);
}

int wait_sleep_interruptible(bool* woken, u64 deadline) {
    return do_wait_sleep(woken, deadline, TASK_INTERRUPTIBLE);
}

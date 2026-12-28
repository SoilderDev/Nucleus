#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/proc/sched.h>
#include <nucleus/proc/softirq.h>
#include <nucleus/smp/smp.h>

// After so many rounds the rest is left to the thread, so that nobody waits forever for a
// system call that happens to be interrupted by a lot of packets
#define MAX_ROUNDS 10

struct softirq_cpu {
    u32 pending;                    // bit per softirq
    u32 disabled;                   // depth of local_bh_disable()
    bool running;
    wait_queue_head_t wait;
    spinlock_t lock;
    struct list_head tasklets;
};

static struct softirq_cpu cpus[SMP_MAX_CPUS];
static void (*actions[NR_SOFTIRQS])(void);

static struct softirq_cpu* this_softirq(void) {
    return &cpus[smp_cpu_id()];
}

static u64 irq_save(void) {
    u64 flags;

    __asm__ volatile("pushfq\n\tpopq %0\n\tcli" : "=r"(flags) :: "memory");

    return flags;
}

static void irq_restore(u64 flags) {
    __asm__ volatile("pushq %0\n\tpopfq" :: "r"(flags) : "memory", "cc");
}

void open_softirq(u32 nr, void (*action)(void)) {
    actions[nr] = action;
}

void raise_softirq(u32 nr) {
    u64 flags = irq_save();
    struct softirq_cpu* cpu = this_softirq();

    __atomic_or_fetch(&cpu->pending, 1U << nr, __ATOMIC_ACQ_REL);

    // Otherwise somebody looks at it soon
    bool wake = !cpu->disabled && !cpu->running;

    irq_restore(flags);

    if (wake)
        wake_up(&cpu->wait);
}

static void run_softirqs(struct softirq_cpu* cpu) {
    u32 pending;

    cpu->running = true;

    for (int round = 0; round < MAX_ROUNDS; round++) {
        pending = __atomic_exchange_n(&cpu->pending, 0, __ATOMIC_ACQ_REL);

        if (!pending) break;

        for (u32 nr = 0; nr < NR_SOFTIRQS; nr++) {
            if ((pending & (1U << nr)) && actions[nr])
                actions[nr]();
        }
    }

    __atomic_store_n(&cpu->running, false, __ATOMIC_SEQ_CST);

    // Also what an interrupt has raised just before the last line
    if (__atomic_load_n(&cpu->pending, __ATOMIC_SEQ_CST))
        wake_up(&cpu->wait);
}

void local_bh_disable(void) {
    // An interrupt leaves the number as it was, and the task stays on this CPU from here on
    u64 flags = irq_save();

    this_softirq()->disabled++;
    irq_restore(flags);
}

void local_bh_enable(void) {
    struct softirq_cpu* cpu = this_softirq();

    if (cpu->disabled == 1 && !cpu->running && __atomic_load_n(&cpu->pending, __ATOMIC_ACQUIRE))
        run_softirqs(cpu);

    __atomic_store_n(&cpu->disabled, cpu->disabled - 1, __ATOMIC_SEQ_CST);

    if (!cpu->disabled && !cpu->running && __atomic_load_n(&cpu->pending, __ATOMIC_SEQ_CST))
        wake_up(&cpu->wait);
}

static int ksoftirqd(void* arg) {
    struct softirq_cpu* cpu = arg;

    for (;;) {
        wait_event(cpu->wait, __atomic_load_n(&cpu->pending, __ATOMIC_ACQUIRE));
        run_softirqs(cpu);
        cond_resched();
    }

    return 0;
}

// Tasklets --------------------------------------------------------------------------

void tasklet_setup(struct tasklet_struct* tasklet, void (*func)(struct tasklet_struct*)) {
    INIT_LIST_HEAD(&tasklet->node);
    tasklet->scheduled = false;
    tasklet->func = func;
}

bool tasklet_schedule(struct tasklet_struct* tasklet) {
    if (__atomic_exchange_n(&tasklet->scheduled, true, __ATOMIC_ACQ_REL)) return false;

    u64 flags = irq_save();
    struct softirq_cpu* cpu = this_softirq();

    lock_acquire(&cpu->lock);
    list_add_tail(&tasklet->node, &cpu->tasklets);
    lock_release(&cpu->lock);
    raise_softirq(TASKLET_SOFTIRQ);
    irq_restore(flags);

    return true;
}

static void tasklet_action(void) {
    struct softirq_cpu* cpu = this_softirq();

    for (;;) {
        u64 flags = lock_acquire_irqsave(&cpu->lock);
        struct tasklet_struct* tasklet = NULL;

        if (!list_empty(&cpu->tasklets)) {
            tasklet = list_entry(cpu->tasklets.next, struct tasklet_struct, node);
            list_del(&tasklet->node);
        }

        lock_release_irqrestore(&cpu->lock, flags);

        if (!tasklet) return;

        __atomic_store_n(&tasklet->scheduled, false, __ATOMIC_RELEASE);
        tasklet->func(tasklet);
    }
}

// Timers ----------------------------------------------------------------------------

static void soft_timer_expired(struct timer_list* timer) {
    struct soft_timer* soft = container_of(timer, struct soft_timer, timer);

    // The function has still not run for the time before
    if (!tasklet_schedule(&soft->tasklet))
        mod_timer(timer, timer_ticks() + 1);
}

static void soft_timer_run(struct tasklet_struct* tasklet) {
    struct soft_timer* soft = container_of(tasklet, struct soft_timer, tasklet);

    soft->func(soft);
}

void soft_timer_setup(struct soft_timer* timer, void (*func)(struct soft_timer*)) {
    timer_setup(&timer->timer, soft_timer_expired);
    tasklet_setup(&timer->tasklet, soft_timer_run);
    timer->func = func;
}

bool mod_soft_timer(struct soft_timer* timer, u64 expires) {
    return !mod_timer(&timer->timer, expires);
}

bool del_soft_timer(struct soft_timer* timer) {
    return del_timer(&timer->timer);
}

static int softirq_init(void) {
    static char names[SMP_MAX_CPUS][16];

    for (usize i = 0; i < smp_cpu_count(); i++) {
        if (!smp_get_cpu(i)->online) continue;

        snprintf(names[i], sizeof(names[i]), "ksoftirqd/%lu", i);

        if (kernel_thread(ksoftirqd, &cpus[i], names[i], i) < 0) return -ENOMEM;
    }

    open_softirq(TASKLET_SOFTIRQ, tasklet_action);

    return 0;
}

subsys_initcall(softirq_init);

// Before anything can use them
void softirq_prepare(void) {
    for (usize i = 0; i < SMP_MAX_CPUS; i++) {
        init_waitqueue_head(&cpus[i].wait);
        INIT_LIST_HEAD(&cpus[i].tasklets);
    }
}

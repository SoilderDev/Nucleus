#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/proc/sched.h>
#include <nucleus/smp/smp.h>
#include <nucleus/util/completion.h>
#include <nucleus/util/rcu.h>

static spinlock_t lock = SPINLOCK_INIT;
static struct rcu_head* waiting;
static struct rcu_head** last = &waiting;
static DECLARE_WAIT_QUEUE_HEAD(more);

void call_rcu(struct rcu_head* head, void (*func)(struct rcu_head*)) {
    head->next = NULL;
    head->func = func;

    u64 flags = lock_acquire_irqsave(&lock);

    *last = head;
    last = &head->next;
    lock_release_irqrestore(&lock, flags);
    wake_up(&more);
}

struct rcu_waiter {
    struct rcu_head head;
    struct completion done;
};

static void wake_waiter(struct rcu_head* head) {
    complete(&container_of(head, struct rcu_waiter, head)->done);
}

void synchronize_rcu(void) {
    struct rcu_waiter waiter;

    init_completion(&waiter.done);
    call_rcu(&waiter.head, wake_waiter);
    wait_for_completion(&waiter.done);
}

// Visits every CPU. When it runs there, the task that ran before has given the CPU up,
// which it does not do while it reads.
static int rcu_thread(void* arg) {
    (void)arg;

    for (;;) {
        wait_event(more, __atomic_load_n(&waiting, __ATOMIC_ACQUIRE));

        u64 flags = lock_acquire_irqsave(&lock);
        struct rcu_head* list = waiting;

        waiting = NULL;
        last = &waiting;
        lock_release_irqrestore(&lock, flags);

        for (usize cpu = 0; cpu < smp_cpu_count(); cpu++) {
            if (smp_get_cpu(cpu)->online)
                sched_setaffinity(current, 1ULL << cpu);
        }

        while (list) {
            struct rcu_head* next = list->next;

            list->func(list);
            list = next;
        }
    }

    return 0;
}

static int rcu_init(void) {
    return kernel_thread(rcu_thread, NULL, "rcu", -1) < 0 ? -ENOMEM : 0;
}

subsys_initcall(rcu_init);

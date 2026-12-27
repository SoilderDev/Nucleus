#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/proc/sched.h>
#include <nucleus/util/wait.h>
#include <nucleus/util/workqueue.h>

static spinlock_t lock = SPINLOCK_INIT;
static LIST_HEAD(queue);
static struct work_struct* running;
static DECLARE_WAIT_QUEUE_HEAD(more);
static DECLARE_WAIT_QUEUE_HEAD(finished);

void init_work(struct work_struct* work, void (*func)(struct work_struct*)) {
    INIT_LIST_HEAD(&work->node);
    work->func = func;
    work->pending = false;
}

bool schedule_work(struct work_struct* work) {
    u64 flags = lock_acquire_irqsave(&lock);
    bool added = !work->pending;

    if (added) {
        work->pending = true;
        list_add_tail(&work->node, &queue);
    }

    lock_release_irqrestore(&lock, flags);

    if (added)
        wake_up_all(&more);

    return added;
}

void cancel_work_sync(struct work_struct* work) {
    u64 flags = lock_acquire_irqsave(&lock);

    if (work->pending) {
        list_del(&work->node);
        work->pending = false;
    }

    lock_release_irqrestore(&lock, flags);
    wait_event(finished, __atomic_load_n(&running, __ATOMIC_ACQUIRE) != work);
}

static bool has_work(void) {
    u64 flags = lock_acquire_irqsave(&lock);
    bool result = !list_empty(&queue);

    lock_release_irqrestore(&lock, flags);

    return result;
}

static int worker(void* arg) {
    (void)arg;

    for (;;) {
        wait_event(more, has_work());

        u64 flags = lock_acquire_irqsave(&lock);
        struct work_struct* work = NULL;

        if (!list_empty(&queue)) {
            work = list_entry(queue.next, struct work_struct, node);
            list_del(&work->node);
            work->pending = false;
            __atomic_store_n(&running, work, __ATOMIC_RELEASE);
        }

        lock_release_irqrestore(&lock, flags);

        if (!work) continue;

        // It may free itself, so it is not used afterwards
        work->func(work);
        __atomic_store_n(&running, NULL, __ATOMIC_RELEASE);
        wake_up_all(&finished);
    }

    return 0;
}

static int workqueue_init(void) {
    return kernel_thread(worker, NULL, "kworker", -1) < 0 ? -ENOMEM : 0;
}

subsys_initcall(workqueue_init);

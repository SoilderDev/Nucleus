#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>
#include <nucleus/util/completion.h>
#include <nucleus/util/wait.h>
#include <nucleus/util/workqueue.h>

struct workqueue_struct {
    spinlock_t lock;
    struct list_head queue;
    struct work_struct* running;
    bool stop;
    wait_queue_head_t more, finished;
    struct completion stopped;
};

static struct workqueue_struct system_wq = {
    .lock = SPINLOCK_INIT,
    .queue = LIST_HEAD_INIT(system_wq.queue),
    .more = { SPINLOCK_INIT, LIST_HEAD_INIT(system_wq.more.entries) },
    .finished = { SPINLOCK_INIT, LIST_HEAD_INIT(system_wq.finished.entries) },
};

void init_work(struct work_struct* work, void (*func)(struct work_struct*)) {
    INIT_LIST_HEAD(&work->node);
    work->func = func;
    work->wq = NULL;
    work->pending = false;
}

bool queue_work(struct workqueue_struct* wq, struct work_struct* work) {
    u64 flags = lock_acquire_irqsave(&wq->lock);
    bool added = !work->pending;

    if (added) {
        work->pending = true;
        work->wq = wq;
        list_add_tail(&work->node, &wq->queue);
    }

    lock_release_irqrestore(&wq->lock, flags);

    if (added)
        wake_up_all(&wq->more);

    return added;
}

bool schedule_work(struct work_struct* work) {
    return queue_work(&system_wq, work);
}

void cancel_work_sync(struct work_struct* work) {
    struct workqueue_struct* wq = __atomic_load_n(&work->wq, __ATOMIC_ACQUIRE);

    if (!wq) return;

    u64 flags = lock_acquire_irqsave(&wq->lock);

    if (work->pending) {
        list_del(&work->node);
        work->pending = false;
    }

    lock_release_irqrestore(&wq->lock, flags);
    wait_event(wq->finished, __atomic_load_n(&wq->running, __ATOMIC_ACQUIRE) != work);
}

static bool has_work(struct workqueue_struct* wq) {
    u64 flags = lock_acquire_irqsave(&wq->lock);
    bool result = !list_empty(&wq->queue);

    lock_release_irqrestore(&wq->lock, flags);

    return result;
}

static bool is_idle(struct workqueue_struct* wq) {
    u64 flags = lock_acquire_irqsave(&wq->lock);
    bool result = list_empty(&wq->queue) && !wq->running;

    lock_release_irqrestore(&wq->lock, flags);

    return result;
}

void flush_workqueue(struct workqueue_struct* wq) {
    wait_event(wq->finished, is_idle(wq));
}

static int worker(void* arg) {
    struct workqueue_struct* wq = arg;

    for (;;) {
        wait_event(wq->more, has_work(wq) || __atomic_load_n(&wq->stop, __ATOMIC_ACQUIRE));

        u64 flags = lock_acquire_irqsave(&wq->lock);
        struct work_struct* work = NULL;

        if (!list_empty(&wq->queue)) {
            work = list_entry(wq->queue.next, struct work_struct, node);
            list_del(&work->node);
            work->pending = false;
            __atomic_store_n(&wq->running, work, __ATOMIC_RELEASE);
        }

        lock_release_irqrestore(&wq->lock, flags);

        if (!work) {
            if (wq->stop) break;
            continue;
        }

        // It may free itself, so it is not used afterwards
        work->func(work);

        flags = lock_acquire_irqsave(&wq->lock);
        __atomic_store_n(&wq->running, NULL, __ATOMIC_RELEASE);
        lock_release_irqrestore(&wq->lock, flags);
        wake_up_all(&wq->finished);
    }

    complete(&wq->stopped);

    return 0;
}

struct workqueue_struct* alloc_ordered_workqueue(cstr name) {
    struct workqueue_struct* wq = kzalloc(sizeof(*wq));

    if (!wq) return NULL;

    lock_init(&wq->lock);
    INIT_LIST_HEAD(&wq->queue);
    init_waitqueue_head(&wq->more);
    init_waitqueue_head(&wq->finished);
    init_completion(&wq->stopped);

    if (kernel_thread(worker, wq, name, -1) < 0) {
        kfree(wq);
        return NULL;
    }

    return wq;
}

void destroy_workqueue(struct workqueue_struct* wq) {
    if (!wq) return;

    __atomic_store_n(&wq->stop, true, __ATOMIC_RELEASE);
    wake_up_all(&wq->more);
    wait_for_completion(&wq->stopped);
    kfree(wq);
}

static int workqueue_init(void) {
    return kernel_thread(worker, &system_wq, "kworker", -1) < 0 ? -ENOMEM : 0;
}

subsys_initcall(workqueue_init);

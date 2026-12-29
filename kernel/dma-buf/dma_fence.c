#include <nucleus/errno.h>
#include <nucleus/dev/dma_fence.h>
#include <nucleus/mem/slab.h>
#include <nucleus/time/timer.h>

static u64 next_context = 2;        // 1 is that of the stub

u64 dma_fence_context_alloc(u32 count) {
    return __atomic_fetch_add(&next_context, count, __ATOMIC_RELAXED);
}

void dma_fence_init(struct dma_fence* fence, const struct dma_fence_ops* ops, u64 context, u64 seqno) {
    *fence = (struct dma_fence) { .ops = ops, .context = context, .seqno = seqno, .count = 1 };
    lock_init(&fence->lock);
    INIT_LIST_HEAD(&fence->callbacks);
    init_waitqueue_head(&fence->wait);
}

struct dma_fence* dma_fence_get(struct dma_fence* fence) {
    if (fence)
        __atomic_add_fetch(&fence->count, 1, __ATOMIC_RELAXED);

    return fence;
}

void dma_fence_put(struct dma_fence* fence) {
    if (!fence || __atomic_sub_fetch(&fence->count, 1, __ATOMIC_ACQ_REL)) return;

    if (fence->ops->release)
        fence->ops->release(fence);
    else
        kfree(fence);
}

void dma_fence_signal_timestamp(struct dma_fence* fence, i64 timestamp) {
    u64 flags = lock_acquire_irqsave(&fence->lock);

    if (fence->signaled) {
        lock_release_irqrestore(&fence->lock, flags);
        return;
    }

    fence->timestamp = timestamp ? timestamp : (i64)ktime_get_ns();
    __atomic_store_n(&fence->signaled, true, __ATOMIC_RELEASE);

    while (!list_empty(&fence->callbacks)) {
        struct dma_fence_cb* cb = list_entry(fence->callbacks.next, struct dma_fence_cb, node);

        list_del(&cb->node);
        cb->func(fence, cb);
    }

    lock_release_irqrestore(&fence->lock, flags);
    wake_up_all(&fence->wait);
}

void dma_fence_signal(struct dma_fence* fence) {
    dma_fence_signal_timestamp(fence, 0);
}

int dma_fence_add_callback(struct dma_fence* fence, struct dma_fence_cb* cb, dma_fence_func_t func) {
    u64 flags = lock_acquire_irqsave(&fence->lock);
    int result = fence->signaled ? -ENOENT : 0;

    cb->func = func;
    INIT_LIST_HEAD(&cb->node);

    if (!result)
        list_add_tail(&cb->node, &fence->callbacks);

    lock_release_irqrestore(&fence->lock, flags);

    return result;
}

bool dma_fence_remove_callback(struct dma_fence* fence, struct dma_fence_cb* cb) {
    u64 flags = lock_acquire_irqsave(&fence->lock);
    bool removed = !list_empty(&cb->node);

    list_del(&cb->node);
    lock_release_irqrestore(&fence->lock, flags);

    return removed;
}

int dma_fence_wait(struct dma_fence* fence, bool interruptible, u64 deadline) {
    if (interruptible)
        return wait_event_interruptible_deadline(fence->wait, dma_fence_is_signaled(fence), deadline);

    if (deadline)
        return wait_event_deadline(fence->wait, dma_fence_is_signaled(fence), deadline) ? 0 : -ETIME;

    wait_event(fence->wait, dma_fence_is_signaled(fence));

    return 0;
}

// Fences without a device -----------------------------------------------------------

static cstr stub_name(struct dma_fence* fence) {
    (void)fence;

    return "stub";
}

static void stub_release(struct dma_fence* fence) {
    (void)fence;
}

static const struct dma_fence_ops stub_ops = {
    .get_driver_name = stub_name, .get_timeline_name = stub_name, .release = stub_release,
};

struct dma_fence* dma_fence_get_stub(void) {
    static struct dma_fence stub = {
        .ops = &stub_ops, .context = 1, .count = 1, .signaled = true, .callbacks = LIST_HEAD_INIT(stub.callbacks),
        .wait = { SPINLOCK_INIT, LIST_HEAD_INIT(stub.wait.entries) },
    };

    return dma_fence_get(&stub);
}

struct fence_array {
    struct dma_fence base;
    u32 count;
    u32 pending;
    struct array_entry {
        struct dma_fence_cb cb;
        struct dma_fence* fence;
        struct fence_array* array;
    } entries[];
};

static cstr array_name(struct dma_fence* fence) {
    (void)fence;

    return "dma_fence_array";
}

static void array_release(struct dma_fence* fence) {
    struct fence_array* array = container_of(fence, struct fence_array, base);

    for (u32 i = 0; i < array->count; i++)
        dma_fence_put(array->entries[i].fence);

    kfree(array);
}

static const struct dma_fence_ops array_ops = {
    .get_driver_name = array_name, .get_timeline_name = array_name, .release = array_release,
};

static void array_part_done(struct fence_array* array, struct dma_fence* fence) {
    if (fence && fence->error)
        __atomic_store_n(&array->base.error, fence->error, __ATOMIC_RELAXED);

    if (__atomic_sub_fetch(&array->pending, 1, __ATOMIC_ACQ_REL)) return;

    dma_fence_signal_timestamp(&array->base, fence ? fence->timestamp : 0);
    dma_fence_put(&array->base);
}

// With the lock of `fence`. Who signals it has a reference, so that of the array is not the last.
static void array_callback(struct dma_fence* fence, struct dma_fence_cb* cb) {
    array_part_done(container_of(cb, struct array_entry, cb)->array, fence);
}

struct dma_fence* dma_fence_unwrap(struct dma_fence* fence, u32 index) {
    if (fence->ops != &array_ops) return index ? NULL : fence;

    struct fence_array* array = container_of(fence, struct fence_array, base);

    return index < array->count ? array->entries[index].fence : NULL;
}

struct dma_fence* dma_fence_merge(struct dma_fence** fences, u32 count) {
    struct dma_fence* fence;
    struct dma_fence* last = NULL;      // of the signaled ones
    u32 total = 0;

    for (u32 i = 0; i < count; i++) {
        for (u32 j = 0; dma_fence_unwrap(fences[i], j); j++)
            total++;
    }

    struct fence_array* array = kzalloc(sizeof(*array) + total * sizeof(array->entries[0]));

    if (!array) return NULL;

    for (u32 i = 0; i < count; i++) {
        for (u32 j = 0; (fence = dma_fence_unwrap(fences[i], j)); j++) {
            if (dma_fence_is_signaled(fence)) {
                if (!last || fence->error || (!last->error && fence->timestamp > last->timestamp))
                    last = fence;
                continue;
            }

            u32 same = 0;

            while (same < array->count && array->entries[same].fence->context != fence->context)
                same++;

            // The later one of a context is enough
            if (same == array->count)
                array->entries[array->count++].fence = dma_fence_get(fence);
            else if (fence->seqno > array->entries[same].fence->seqno) {
                dma_fence_put(array->entries[same].fence);
                array->entries[same].fence = dma_fence_get(fence);
            }
        }
    }

    if (array->count < 2) {
        fence = array->count ? array->entries[0].fence : last ? dma_fence_get(last) : dma_fence_get_stub();
        kfree(array);
        return fence;
    }

    dma_fence_init(&array->base, &array_ops, dma_fence_context_alloc(1), 1);
    array->base.count++;            // until all are signaled, because they point to it
    array->pending = array->count + 1;

    for (u32 i = 0; i < array->count; i++) {
        struct array_entry* entry = &array->entries[i];

        entry->array = array;

        if (dma_fence_add_callback(entry->fence, &entry->cb, array_callback))
            array_part_done(array, entry->fence);
    }

    array_part_done(array, NULL);

    return &array->base;
}

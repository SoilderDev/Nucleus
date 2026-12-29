#include <nucleus/errno.h>
#include <nucleus/string.h>
#include <nucleus/dev/dma_fence.h>
#include <nucleus/mem/slab.h>

void dma_resv_init(struct dma_resv* resv) {
    *resv = (struct dma_resv) { .lock = SPINLOCK_INIT };
}

void dma_resv_fini(struct dma_resv* resv) {
    for (u32 i = 0; i < resv->count; i++)
        dma_fence_put(resv->entries[i].fence);

    kfree(resv->entries);
}

// Puts it in place of an old one, or behind the last one. Returns whether there was room, and
// a fence that is not needed any more.
static bool put_fence(struct dma_resv* resv, struct dma_fence* fence, enum dma_resv_usage usage,
                      struct dma_fence** old) {
    for (u32 i = 0; i < resv->count; i++) {
        struct dma_resv_entry* entry = &resv->entries[i];
        bool replaces = entry->fence->context == fence->context && entry->usage >= usage &&
                        fence->seqno >= entry->fence->seqno;

        if (replaces || dma_fence_is_signaled(entry->fence)) {
            *old = entry->fence;
            *entry = (struct dma_resv_entry) { fence, usage };
            return true;
        }
    }

    if (resv->count == resv->size) return false;

    resv->entries[resv->count++] = (struct dma_resv_entry) { fence, usage };

    return true;
}

void dma_resv_add_fence(struct dma_resv* resv, struct dma_fence* fence, enum dma_resv_usage usage) {
    struct dma_fence* old = NULL;
    struct dma_resv_entry* larger = NULL;
    u32 size = 0;

    dma_fence_get(fence);

    for (;;) {
        u64 flags = lock_acquire_irqsave(&resv->lock);

        if (larger && size > resv->size) {
            struct dma_resv_entry* entries = resv->entries;

            if (resv->count)
                memcpy(larger, entries, resv->count * sizeof(*larger));
            resv->entries = larger;
            resv->size = size;
            larger = entries;
        }

        bool done = put_fence(resv, fence, usage, &old);

        size = resv->size ? resv->size * 2 : 4;
        lock_release_irqrestore(&resv->lock, flags);
        kfree(larger);

        if (done) break;

        larger = kmalloc(size * sizeof(*larger));

        if (!larger) {
            dma_fence_wait(fence, false, 0);
            old = fence;
            break;
        }
    }

    dma_fence_put(old);
}

int dma_resv_get_singleton(struct dma_resv* resv, enum dma_resv_usage usage, struct dma_fence** out) {
    struct dma_fence** fences = NULL;
    u32 size = 0, count = 0;

    *out = NULL;

    for (;;) {
        u64 flags = lock_acquire_irqsave(&resv->lock);
        u32 needed = 0;

        for (u32 i = 0; i < resv->count; i++) {
            if (resv->entries[i].usage > usage || dma_fence_is_signaled(resv->entries[i].fence)) continue;
            if (needed < size)
                fences[needed] = dma_fence_get(resv->entries[i].fence);
            needed++;
        }

        lock_release_irqrestore(&resv->lock, flags);
        count = needed < size ? needed : size;

        if (needed <= size) break;

        for (u32 i = 0; i < count; i++)
            dma_fence_put(fences[i]);

        kfree(fences);
        size = needed + 2;
        fences = kmalloc(size * sizeof(*fences));

        if (!fences) return -ENOMEM;
    }

    if (count)
        *out = dma_fence_merge(fences, count);

    for (u32 i = 0; i < count; i++)
        dma_fence_put(fences[i]);

    kfree(fences);

    return count && !*out ? -ENOMEM : 0;
}

// The first one that is not signaled, with a reference
static struct dma_fence* find_pending(struct dma_resv* resv, enum dma_resv_usage usage) {
    struct dma_fence* fence = NULL;
    u64 flags = lock_acquire_irqsave(&resv->lock);

    for (u32 i = 0; i < resv->count && !fence; i++) {
        if (resv->entries[i].usage <= usage && !dma_fence_is_signaled(resv->entries[i].fence))
            fence = dma_fence_get(resv->entries[i].fence);
    }

    lock_release_irqrestore(&resv->lock, flags);

    return fence;
}

bool dma_resv_test_signaled(struct dma_resv* resv, enum dma_resv_usage usage) {
    struct dma_fence* fence = find_pending(resv, usage);

    dma_fence_put(fence);

    return !fence;
}

int dma_resv_wait(struct dma_resv* resv, enum dma_resv_usage usage, bool interruptible, u64 deadline) {
    struct dma_fence* fence;
    int error = 0;

    while (!error && (fence = find_pending(resv, usage))) {
        error = dma_fence_wait(fence, interruptible, deadline);
        dma_fence_put(fence);
    }

    return error;
}

#ifndef _DMA_FENCE_H
#define _DMA_FENCE_H

#include <nucleus/util/list.h>
#include <nucleus/util/mutex.h>
#include <nucleus/util/wait.h>

// A fence is something that a device will finish, such as drawing a picture. It is signaled
// once, usually in an interrupt, and stays so. Whoever makes one promises that it is signaled
// in a reasonable time, whatever programs do, because others wait for it.
//
// Fences of the same context are signaled in the order of their numbers.

struct dma_fence;
struct dma_fence_cb;

struct dma_fence_ops {
    cstr (*get_driver_name)(struct dma_fence* fence);
    cstr (*get_timeline_name)(struct dma_fence* fence);
    void (*release)(struct dma_fence* fence);   // the last reference is gone; NULL: kfree()
};

struct dma_fence {
    const struct dma_fence_ops* ops;
    spinlock_t lock;                // protects the callbacks and what comes with signaling
    struct list_head callbacks;
    wait_queue_head_t wait;
    u64 context, seqno;
    i64 timestamp;                  // when it was signaled, in ns since boot
    u32 count;
    bool signaled;
    int error;                      // set before it is signaled, if the work has failed
};

// Called with the lock of the fence and interrupts off
typedef void (*dma_fence_func_t)(struct dma_fence* fence, struct dma_fence_cb* cb);

struct dma_fence_cb {
    struct list_head node;
    dma_fence_func_t func;
};

u64 dma_fence_context_alloc(u32 count);         // the first of so many
void dma_fence_init(struct dma_fence* fence, const struct dma_fence_ops* ops, u64 context, u64 seqno);
struct dma_fence* dma_fence_get(struct dma_fence* fence);   // NULL is possible, also below
void dma_fence_put(struct dma_fence* fence);

// The caller has a reference. The time is 0 for now.
void dma_fence_signal(struct dma_fence* fence);
void dma_fence_signal_timestamp(struct dma_fence* fence, i64 timestamp);

static inline bool dma_fence_is_signaled(struct dma_fence* fence) {
    return __atomic_load_n(&fence->signaled, __ATOMIC_ACQUIRE);
}

// -ENOENT if it was signaled already. Then the function is not called.
int dma_fence_add_callback(struct dma_fence* fence, struct dma_fence_cb* cb, dma_fence_func_t func);
// False if it has run or is just running. It is done with `cb` afterwards in any case.
bool dma_fence_remove_callback(struct dma_fence* fence, struct dma_fence_cb* cb);

// Until a tick, or forever with 0. Returns 0, -ETIME or -ERESTARTSYS.
int dma_fence_wait(struct dma_fence* fence, bool interruptible, u64 deadline);

struct dma_fence* dma_fence_get_stub(void);     // one that was signaled already

// One that is signaled when all the others are. NULL if there is no memory. What was
// signaled already is left out, so the result can also be one of them.
struct dma_fence* dma_fence_merge(struct dma_fence** fences, u32 count);

// Those that a merged fence consists of: number `index`, or NULL. Others consist of themselves.
struct dma_fence* dma_fence_unwrap(struct dma_fence* fence, u32 index);

// Which fences a buffer has, and for what. Who uses it waits for all with this number or
// a lower one, and then adds an own fence.
enum dma_resv_usage {
    DMA_RESV_USAGE_KERNEL,          // moves the memory, so everybody has to wait
    DMA_RESV_USAGE_WRITE,
    DMA_RESV_USAGE_READ,
    DMA_RESV_USAGE_BOOKKEEP,        // nobody waits, except to free the memory
};

struct dma_resv_entry {
    struct dma_fence* fence;
    enum dma_resv_usage usage;
};

struct dma_resv {
    spinlock_t lock;
    struct dma_resv_entry* entries;
    u32 count, size;
};

static inline enum dma_resv_usage dma_resv_usage_rw(bool write) {
    // Who writes waits for readers as well
    return write ? DMA_RESV_USAGE_READ : DMA_RESV_USAGE_WRITE;
}

void dma_resv_init(struct dma_resv* resv);
void dma_resv_fini(struct dma_resv* resv);
// Without memory, it waits for the fence instead
void dma_resv_add_fence(struct dma_resv* resv, struct dma_fence* fence, enum dma_resv_usage usage);
// All of them in one, with a reference. NULL in `out` if there are none.
int dma_resv_get_singleton(struct dma_resv* resv, enum dma_resv_usage usage, struct dma_fence** out);
bool dma_resv_test_signaled(struct dma_resv* resv, enum dma_resv_usage usage);
int dma_resv_wait(struct dma_resv* resv, enum dma_resv_usage usage, bool interruptible, u64 deadline);

// A fence as a file, for programs. It takes its own reference.
int sync_file_create(struct dma_fence* fence);          // a descriptor
struct dma_fence* sync_file_get_fence(int fd);          // with a reference, or NULL

#endif // _DMA_FENCE_H

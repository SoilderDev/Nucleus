#include "render.h"

#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/string.h>

// Channels: rings with the addresses of commands, which an engine of the card fetches. Behind the
// commands of each job, the kernel adds a few of its own that write a number to memory, so that
// it can see what is finished.

#define DEVICE    0xDE1D0000
#define VASPACE   0x90F10000
#define CHANNEL   0xF1F00000

// One allocation has three parts: the ring, the commands of the kernel, and the number
#define ENTRIES       4096U
#define CODE_SLOTS    512U
#define CODE_WORDS    16U
#define CODE_OFFSET   (ENTRIES * 8)
#define NUMBER_OFFSET (CODE_OFFSET + CODE_SLOTS * CODE_WORDS * 4)
#define RING_SIZE     (NUMBER_OFFSET + 0x1000)

#define DOORBELL 0xBB0090

// In the registers of the channel, which are on its second page
#define REGS     0x1000
#define REGS_PUT 0x8C

#define ENTRY_USER        (1ULL << 41)
#define ENTRY_LENGTH      42
#define ENTRY_NO_PREFETCH (1ULL << 63)

// Methods of the part that reads the ring
#define SEMAPHORE       0x5C        // its address, the value, and what to do
#define RELEASE         (1U | 1U << 20)     // write it when everything before is finished
#define MEMORY_BARRIER  0x28
#define BARRIER         (5U << 27)
#define INTERRUPT       0x20

#define METHOD(method, count) (0x20000000U | (count) << 16 | (method) >> 2)

#define HANG_TICKS (10 * TIMER_HZ)

#define COPIES_PRIVILEGED (1U << 5)
#define NUMBER_FIXED      (1U << 21)
#define NO_NOTIFIERS      (1U << 2 | 1U << 4)

#define FIRST_CHANNEL 2             // the firmware wants the first, and the second is used once

static const u32 ring_classes[] = { [NV_TURING] = 0xC46F, [NV_AMPERE] = 0xC56F, [NV_ADA] = 0xC56F };

// Numbers of channels -------------------------------------------------------------------------------

void nv_chids_init(struct nv_render* render) {
    render->chids[0] = (1U << FIRST_CHANNEL) - 1;
}

int nv_chid_take(struct nv_render* render) {
    int id = -ENOSPC;

    mutex_lock(&render->chids_lock);

    for (u32 i = 0; id < 0 && i < sizeof(render->chids) / sizeof(render->chids[0]); i++) {
        if (render->chids[i] == ~0ULL) continue;

        id = __builtin_ctzll(~render->chids[i]);
        render->chids[i] |= 1ULL << id;
        id += i * 64;
    }

    mutex_unlock(&render->chids_lock);

    return id;
}

static void put_chid(struct nv_render* render, u32 id) {
    mutex_lock(&render->chids_lock);
    render->chids[id / 64] &= ~(1ULL << id % 64);
    mutex_unlock(&render->chids_lock);
}

// Fences ----------------------------------------------------------------------------------------------

static cstr driver_name(struct dma_fence* fence) {
    (void)fence;

    return "nouveau";
}

static cstr timeline_name(struct dma_fence* fence) {
    (void)fence;

    return "channel";
}

static const struct dma_fence_ops fence_ops = {
    .get_driver_name = driver_name, .get_timeline_name = timeline_name,
};

static u32 finished_number(const struct nv_chan* chan) {
    return *(volatile u32*)((u8*)chan->ring.data + NUMBER_OFFSET);
}

// With chan->lock
static void signal_first(struct nv_chan* chan, int error) {
    struct nv_fence* fence = list_entry(chan->pending.next, struct nv_fence, node);

    list_del(&fence->node);
    chan->used -= fence->entries;
    chan->num_pending--;
    fence->base.error = error;
    dma_fence_signal(&fence->base);
    dma_fence_put(&fence->base);
}

static bool poll(struct nv_chan* chan) {
    bool any = false;

    lock_acquire(&chan->lock);

    u32 number = finished_number(chan);

    while (!list_empty(&chan->pending)) {
        const struct nv_fence* fence = list_entry(chan->pending.next, struct nv_fence, node);

        if ((i32)(number - fence->sequence) < 0) break;

        signal_first(chan, 0);
        any = true;
    }

    if (any)
        chan->progress = timer_ticks();

    bool more = !list_empty(&chan->pending);

    lock_release(&chan->lock);

    if (any)
        wake_up_all(&chan->room);

    return more;
}

bool nv_chan_poll(struct nv_render* render) {
    struct nv_chan* chan;
    bool more = false;
    u64 flags = lock_acquire_irqsave(&render->lock);

    list_for_each_entry(chan, &render->channels, node)
        more |= poll(chan);

    lock_release_irqrestore(&render->lock, flags);

    return more;
}

// Nothing will come from this channel any more
static void fail_all(struct nv_chan* chan, int error) {
    u64 flags = lock_acquire_irqsave(&chan->lock);

    chan->dead = true;

    while (!list_empty(&chan->pending))
        signal_first(chan, error);

    lock_release_irqrestore(&chan->lock, flags);
    wake_up_all(&chan->room);
}

// Jobs --------------------------------------------------------------------------------------------------

void nv_job_free(struct nv_job* job) {
    if (!job) return;

    for (u32 i = 0; i < job->num_waits; i++)
        dma_fence_put(job->waits[i]);

    if (job->fence)
        dma_fence_put(&job->fence->base);

    kvfree(job->pushes);
    kvfree(job->waits);
    kfree(job);
}

static void set_entry(struct nv_chan* chan, u64 addr, u32 size, u64 flags) {
    ((volatile u64*)chan->ring.data)[chan->put] = addr | flags | (u64)(size / 4) << ENTRY_LENGTH;
    chan->put = (chan->put + 1) % ENTRIES;
}

static void write_fence(struct nv_chan* chan, u32 sequence) {
    u32 offset = CODE_OFFSET + sequence % CODE_SLOTS * CODE_WORDS * 4;
    u64 number = chan->ring_addr + NUMBER_OFFSET;
    const u32 words[] = {
        METHOD(SEMAPHORE, 5), number, number >> 32, sequence, 0, RELEASE,
        METHOD(MEMORY_BARRIER, 4), 0, 0, 0, BARRIER,
        METHOD(INTERRUPT, 1), 0,
    };

    memcpy((u8*)chan->ring.data + offset, words, sizeof(words));
    set_entry(chan, chan->ring_addr + offset, sizeof(words), 0);
}

static bool has_room(const struct nv_chan* chan, u32 entries) {
    return chan->dead || (chan->used + entries < ENTRIES && chan->num_pending < CODE_SLOTS - 1);
}

// Gives a job to the card, with chan->submit
static void emit(struct nv_chan* chan, struct nv_job* job) {
    struct nv_fence* fence = job->fence;
    struct nv_render* render = chan->nv->render;

    fence->entries = job->num_pushes + 1;
    // This ends, because work that hangs is ended
    wait_event(chan->room, has_room(chan, fence->entries));

    u64 flags = lock_acquire_irqsave(&chan->lock);

    if (chan->dead) {
        lock_release_irqrestore(&chan->lock, flags);
        fence->base.error = -ENODEV;
        dma_fence_signal(&fence->base);
        return;
    }

    if (list_empty(&chan->pending))
        chan->progress = timer_ticks();

    dma_fence_get(&fence->base);
    list_add_tail(&fence->node, &chan->pending);
    chan->used += fence->entries;
    chan->num_pending++;
    lock_release_irqrestore(&chan->lock, flags);

    for (u32 i = 0; i < job->num_pushes; i++)
        set_entry(chan, job->pushes[i].addr, job->pushes[i].size,
                  ENTRY_USER | (job->pushes[i].no_prefetch ? ENTRY_NO_PREFETCH : 0));

    write_fence(chan, fence->sequence);

    volatile u32* regs = (volatile u32*)(chan->inst.map + REGS);

    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    regs[REGS_PUT / 4] = chan->put;
    // Reading makes sure that it is there before the card is told
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    (void)regs[0];
    nv_wr32(chan->nv, DOORBELL, chan->runlist << 16 | chan->id);

    if (!timer_pending(&render->timer))
        mod_timer(&render->timer, timer_ticks() + 1);
}

static void run_jobs(struct work_struct* work) {
    struct nv_chan* chan = container_of(work, struct nv_chan, work);

    for (;;) {
        mutex_lock(&chan->submit);

        // It stays in the list, so that others get behind it
        struct nv_job* job = list_empty(&chan->jobs) ? NULL : list_entry(chan->jobs.next, struct nv_job, node);

        mutex_unlock(&chan->submit);

        if (!job) return;

        for (u32 i = 0; i < job->num_waits; i++)
            dma_fence_wait(job->waits[i], false, 0);

        mutex_lock(&chan->submit);
        emit(chan, job);
        list_del(&job->node);
        mutex_unlock(&chan->submit);
        nv_job_free(job);
    }
}

static bool is_ready(const struct nv_job* job) {
    for (u32 i = 0; i < job->num_waits; i++) {
        if (!dma_fence_is_signaled(job->waits[i])) return false;
    }

    return true;
}

int nv_chan_submit(struct nv_chan* chan, struct nv_job* job, struct dma_fence** out) {
    struct nv_fence* fence = kzalloc(sizeof(*fence));

    if (!fence) {
        nv_job_free(job);
        return -ENOMEM;
    }

    mutex_lock(&chan->submit);

    if (__atomic_load_n(&chan->dead, __ATOMIC_ACQUIRE)) {
        mutex_unlock(&chan->submit);
        kfree(fence);
        nv_job_free(job);
        return -ENODEV;
    }

    fence->sequence = ++chan->sequence;
    dma_fence_init(&fence->base, &fence_ops, chan->fence_context, fence->sequence);
    job->fence = fence;

    if (out)
        *out = dma_fence_get(&fence->base);

    if (list_empty(&chan->jobs) && is_ready(job)) {
        emit(chan, job);
        mutex_unlock(&chan->submit);
        nv_job_free(job);
        return 0;
    }

    list_add_tail(&job->node, &chan->jobs);
    mutex_unlock(&chan->submit);
    queue_work(chan->wq, &chan->work);

    return 0;
}

// Channels ------------------------------------------------------------------------------------------------

int nv_chan_alloc(struct nv_chan* chan, u32 handle, bool privileged) {
    struct nv* nv = chan->nv;
    int error = nv_inst_alloc(nv, 2, &chan->inst);

    if (!error)
        error = nv_mem_alloc(&chan->faults, nv->render->fault_size);
    if (error) return error;

    NV_CHANNEL_ALLOC_PARAMS params = {
        .gpFifoOffset = chan->ring_addr, .gpFifoEntries = chan->ring_addr ? ENTRIES : PAGE_SIZE / 8,
        .flags = (privileged ? COPIES_PRIVILEGED : 0) | (chan->id % 8) << 8 | (chan->id / 8) << 12 | NUMBER_FIXED,
        .hVASpace = VASPACE, .engineType = chan->engine->type,
        .instanceMem = { .base = chan->inst.addr, .size = 0x1000, .addressSpace = ADDR_FBMEM, .cacheAttrib = 1 },
        .userdMem = { .base = chan->inst.addr + REGS, .size = 0x200, .addressSpace = ADDR_FBMEM, .cacheAttrib = 1 },
        .ramfcMem = { .base = chan->inst.addr, .size = 0x200, .addressSpace = ADDR_FBMEM, .cacheAttrib = 1 },
        .mthdbufMem = { .base = chan->faults.addr, .size = nv->render->fault_size, .addressSpace = ADDR_SYSMEM },
        .internalFlags = (privileged ? 1 : 0) | NO_NOTIFIERS,
    };

    chan->handle = handle;
    error = nv_rm_alloc(nv, chan->space->client, DEVICE, handle, ring_classes[nv->chip->family], &params,
                        sizeof(params));
    chan->allocated = !error;

    return error;
}

static int start(struct nv_chan* chan) {
    NVA06F_CTRL_BIND_PARAMS bind = { .engineType = chan->engine->type };
    NVA06F_CTRL_GPFIFO_SCHEDULE_PARAMS schedule = { .bEnable = 1 };
    int error = nv_rm_control(chan->nv, chan->space->client, chan->handle, NVA06F_CTRL_CMD_BIND, &bind, sizeof(bind));

    return error ? error : nv_rm_control(chan->nv, chan->space->client, chan->handle, NVA06F_CTRL_CMD_GPFIFO_SCHEDULE,
                                         &schedule, sizeof(schedule));
}

static int setup(struct nv_chan* chan) {
    int id = nv_chid_take(chan->nv->render), error;

    if (id < 0) return id;

    chan->id = id;
    chan->wq = alloc_ordered_workqueue("nvkms-channel");

    if (!chan->wq || nv_mem_alloc(&chan->ring, RING_SIZE)) return -ENOMEM;

    struct nv_vram piece = { chan->ring.addr, chan->ring.size };
    struct nv_mapping map = { .backing = { .pieces = &piece, .count = 1, .host = true } };

    if ((error = nv_space_map_kernel(chan->space, &map, RING_SIZE, PAGE_SIZE))) return error;

    chan->ring_addr = map.start;
    error = nv_chan_alloc(chan, CHANNEL + id, false);

    if (!error)
        error = start(chan);
    if (!error && chan->engine->kind == NV_GRAPHICS)
        error = nv_context_create(chan, &chan->context, false);
    if (!error && chan->engine->kind == NV_VIDEO)
        error = nv_video_context_create(chan);

    return error;
}

struct nv_chan* nv_chan_create(struct nv_space* space, const struct nv_engine* engine) {
    struct nv_chan* chan = kzalloc(sizeof(*chan));
    struct nv_render* render = space->nv->render;

    if (!chan) return ERR_PTR(-ENOMEM);

    chan->nv = space->nv;
    chan->space = nv_space_get(space);
    chan->engine = engine;
    chan->runlist = engine->runlist;
    chan->fence_context = dma_fence_context_alloc(1);
    mutex_init(&chan->submit);
    lock_init(&chan->lock);
    INIT_LIST_HEAD(&chan->jobs);
    INIT_LIST_HEAD(&chan->pending);
    init_waitqueue_head(&chan->room);
    init_work(&chan->work, run_jobs);

    // It has to be known before the card can be stopped
    mutex_lock(&render->destroy_lock);

    int error = render->stopped ? -ENODEV : setup(chan);
    u64 flags = lock_acquire_irqsave(&render->lock);

    list_add_tail(&chan->node, &render->channels);
    lock_release_irqrestore(&render->lock, flags);
    mutex_unlock(&render->destroy_lock);

    if (!error) return chan;

    nv_chan_destroy(chan);

    return ERR_PTR(error);
}

// Afterwards, the card does not work on it any more
static void free_channel(struct nv_chan* chan) {
    if (chan->allocated)
        nv_rm_free(chan->nv, chan->space->client, chan->handle);

    chan->allocated = false;
}

static bool is_idle(struct nv_chan* chan) {
    return __atomic_load_n(&chan->dead, __ATOMIC_ACQUIRE) || !__atomic_load_n(&chan->num_pending, __ATOMIC_ACQUIRE);
}

void nv_chan_destroy(struct nv_chan* chan) {
    struct nv* nv = chan->nv;
    struct nv_render* render = nv->render;

    if (chan->wq)
        destroy_workqueue(chan->wq);

    // What is running gets a moment, and is cancelled otherwise
    wait_event_deadline(chan->room, is_idle(chan), timer_ticks() + 2 * TIMER_HZ);

    mutex_lock(&render->destroy_lock);
    free_channel(chan);
    fail_all(chan, -ECANCELED);

    u64 flags = lock_acquire_irqsave(&render->lock);

    list_del(&chan->node);
    lock_release_irqrestore(&render->lock, flags);
    mutex_unlock(&render->destroy_lock);
    nv_context_destroy(chan, &chan->context);
    nv_video_context_destroy(chan);

    if (chan->ring_addr)
        nv_space_unmap(chan->space, chan->ring_addr, chan->ring_addr + nv_align(RING_SIZE, PAGE_SIZE));

    nv_mem_free(&chan->ring);
    nv_mem_free(&chan->faults);
    nv_inst_free(nv, &chan->inst);

    if (chan->id)
        put_chid(render, chan->id);

    nv_space_put(chan->space);
    kfree(chan);
}

int nv_chan_add_object(struct nv_chan* chan, u32 class) {
    struct nv* nv = chan->nv;
    u32 engine = chan->engine->kind == NV_GRAPHICS ? nv->render->graphics_copy : chan->engine->type;
    NVC0B5_ALLOCATION_PARAMETERS copy = { .version = 1, .engineType = engine };
    NV_BSP_ALLOCATION_PARAMETERS video = { .size = sizeof(video), .engineInstance = chan->engine->number };
    void* params = NULL;
    usize size = 0;

    if (class == nv_class_copy(nv)) {
        if (!engine) return -ENODEV;

        params = &copy;
        size = sizeof(copy);
    } else if (class == nv_class_video(nv)) {
        params = &video;
        size = sizeof(video);
    }

    // The number of the channel makes the handle unique
    return nv_rm_alloc(nv, chan->space->client, chan->handle, class << 16 | chan->id, class, params, size);
}

// Channels that fail ------------------------------------------------------------------------------------------

void nv_chan_failed(struct nv* nv, u32 id) {
    struct nv_render* render = nv->render;
    struct nv_chan* chan;

    if (!render) return;

    u64 flags = lock_acquire_irqsave(&render->lock);

    list_for_each_entry(chan, &render->channels, node) {
        if (chan->id == id)
            fail_all(chan, -EIO);
    }

    lock_release_irqrestore(&render->lock, flags);
}

static bool hangs(struct nv_chan* chan) {
    return !chan->dead && !list_empty(&chan->pending) && timer_ticks() - chan->progress >= HANG_TICKS;
}

void nv_chan_check(struct nv* nv) {
    struct nv_render* render = nv->render;
    struct nv_chan *chan, *found = NULL;

    if (!render) return;

    // With this, it stays there
    mutex_lock(&render->destroy_lock);

    u64 flags = lock_acquire_irqsave(&render->lock);

    list_for_each_entry(chan, &render->channels, node) {
        if (!hangs(chan)) continue;

        found = chan;
        break;
    }

    lock_release_irqrestore(&render->lock, flags);

    if (found) {
        nv_err(nv, "channel %u hangs at %u of %u, and is ended\n", found->id, finished_number(found),
               found->sequence);
        free_channel(found);
        fail_all(found, -ETIMEDOUT);
    }

    mutex_unlock(&render->destroy_lock);
}

void nv_chan_stop(struct nv* nv) {
    struct nv_chan* chan;

    mutex_lock(&nv->render->destroy_lock);
    nv->render->stopped = true;

    // Others only change the list with the lock that is held here
    list_for_each_entry(chan, &nv->render->channels, node) {
        free_channel(chan);
        fail_all(chan, -ENODEV);
    }

    mutex_unlock(&nv->render->destroy_lock);
}

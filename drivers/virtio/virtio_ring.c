#include <nucleus/errno.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/dev/virtio.h>
#include <nucleus/mem/dma.h>
#include <nucleus/mem/slab.h>

// Queues in memory that both sides can see ("split virtqueues"). There is a table of
// descriptors, each for one piece of memory. They are linked to chains, and a chain is a
// buffer. The driver writes the first descriptor of a buffer into the ring of available
// ones, and the device returns it in the ring of used ones, in any order.

#define VRING_DESC_F_NEXT  1
#define VRING_DESC_F_WRITE 2        // for the device to write
#define VRING_AVAIL_F_NO_INTERRUPT 1
#define VRING_USED_F_NO_NOTIFY     1

struct vring_desc {
    u64 addr;
    u32 len;
    u16 flags, next;
};

struct vring_avail {
    u16 flags, idx;
    u16 ring[];
};

struct vring_used {
    u16 flags, idx;
    struct {
        u32 id, len;
    } ring[];
};

struct vring {
    struct virtqueue vq;
    u32 size;                       // a power of two
    usize bytes;
    volatile struct vring_desc* desc;
    volatile struct vring_avail* avail;
    volatile struct vring_used* used;
    u64 dma;
    u16 free_head;
    u16 avail_idx, last_used, kicked;
    void** data;                    // by the first descriptor
    void (*notify)(struct virtqueue* vq);
};

static struct vring* to_vring(const struct virtqueue* vq) {
    return container_of(vq, struct vring, vq);
}

static usize avail_offset(u32 size) {
    return size * sizeof(struct vring_desc);
}

static usize used_offset(u32 size) {
    return (avail_offset(size) + sizeof(struct vring_avail) + (size + 1) * sizeof(u16) + 3) & ~3UL;
}

struct virtqueue* vring_create_virtqueue(struct virtio_device* vdev, u32 index, u32 size,
                                         void (*notify)(struct virtqueue* vq), const struct virtqueue_info* info) {
    struct vring* r = kzalloc(sizeof(*r));

    if (!r) return NULL;

    r->bytes = used_offset(size) + sizeof(struct vring_used) + size * 8 + sizeof(u16);
    r->data = kzalloc(size * sizeof(*r->data));

    u8* memory = dma_alloc_coherent(r->bytes, DMA_BIT_MASK(64), &r->dma);

    if (!r->data || !memory) {
        dma_free_coherent(memory, r->bytes);
        kfree(r->data);
        kfree(r);
        return NULL;
    }

    r->vq = (struct virtqueue) {
        .vdev = vdev, .callback = info->callback, .name = info->name, .index = index, .num_free = size,
    };
    r->size = size;
    r->notify = notify;
    r->desc = (struct vring_desc*)memory;
    r->avail = (struct vring_avail*)(memory + avail_offset(size));
    r->used = (struct vring_used*)(memory + used_offset(size));

    for (u32 i = 0; i < size; i++)
        r->desc[i].next = i + 1;

    if (!info->callback)
        r->avail->flags = VRING_AVAIL_F_NO_INTERRUPT;

    return &r->vq;
}

void vring_del_virtqueue(struct virtqueue* vq) {
    struct vring* r = to_vring(vq);

    dma_free_coherent((void*)r->desc, r->bytes);
    kfree(r->data);
    kfree(r);
}

void vring_addresses(const struct virtqueue* vq, u64* desc, u64* driver, u64* device) {
    const struct vring* r = to_vring(vq);

    *desc = r->dma;
    *driver = r->dma + avail_offset(r->size);
    *device = r->dma + used_offset(r->size);
}

u32 virtqueue_get_vring_size(const struct virtqueue* vq) {
    return to_vring(vq)->size;
}

int virtqueue_add(struct virtqueue* vq, const struct virtio_buf* bufs, u32 out, u32 in, void* data) {
    struct vring* r = to_vring(vq);
    u32 count = out + in;
    u16 head = r->free_head, at = head;
    u64 dma[4];

    if (vq->vdev->broken) return -EIO;
    if (count > 4 || !count) return -EINVAL;
    if (vq->num_free < count) return -ENOSPC;

    for (u32 i = 0; i < count; i++) {
        if (!dma_map(bufs[i].memory, bufs[i].length, DMA_BIT_MASK(64), &dma[i])) return -EFAULT;
    }

    for (u32 i = 0; i < count; i++) {
        volatile struct vring_desc* desc = &r->desc[at];

        // The links to the next free ones are already there
        desc->addr = dma[i];
        desc->len = bufs[i].length;
        desc->flags = (i + 1 < count ? VRING_DESC_F_NEXT : 0) | (i >= out ? VRING_DESC_F_WRITE : 0);
        at = desc->next;
    }

    r->free_head = at;
    r->data[head] = data;
    vq->num_free -= count;
    r->avail->ring[r->avail_idx & (r->size - 1)] = head;
    r->avail_idx++;

    // The device must see the rest before this
    __atomic_store_n(&r->avail->idx, r->avail_idx, __ATOMIC_RELEASE);

    return 0;
}

void virtqueue_kick(struct virtqueue* vq) {
    struct vring* r = to_vring(vq);

    if (r->kicked == r->avail_idx || vq->vdev->broken) return;

    r->kicked = r->avail_idx;

    // It looks at the index after it has cleared the flag, so this has to be the other way round
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    if (!(r->used->flags & VRING_USED_F_NO_NOTIFY))
        r->notify(vq);
}

static bool more_used(const struct vring* r) {
    return __atomic_load_n(&r->used->idx, __ATOMIC_ACQUIRE) != r->last_used;
}

static void* free_chain(struct vring* r, u16 head) {
    void* data = r->data[head];
    u16 at = head;

    r->data[head] = NULL;
    r->vq.num_free++;

    while (r->desc[at].flags & VRING_DESC_F_NEXT) {
        at = r->desc[at].next;
        r->vq.num_free++;
    }

    r->desc[at].next = r->free_head;
    r->free_head = head;

    return data;
}

void* virtqueue_get_buf(struct virtqueue* vq, u32* length) {
    struct vring* r = to_vring(vq);

    if (vq->vdev->broken || !more_used(r)) return NULL;

    u32 slot = r->last_used & (r->size - 1);
    u32 id = r->used->ring[slot].id;

    *length = r->used->ring[slot].len;

    if (id >= r->size || !r->data[id]) {
        pr_err("%s: %s: the device returned %u, which it does not have\n", vq->vdev->dev.name, vq->name, id);
        vq->vdev->broken = true;
        return NULL;
    }

    r->last_used++;

    return free_chain(r, id);
}

void virtqueue_disable_cb(struct virtqueue* vq) {
    to_vring(vq)->avail->flags = VRING_AVAIL_F_NO_INTERRUPT;
}

bool virtqueue_enable_cb(struct virtqueue* vq) {
    struct vring* r = to_vring(vq);

    r->avail->flags = 0;
    // What was used just before has not caused an interrupt
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    return !more_used(r);
}

void* virtqueue_detach_unused_buf(struct virtqueue* vq) {
    struct vring* r = to_vring(vq);

    for (u32 i = 0; i < r->size; i++) {
        if (r->data[i]) return free_chain(r, i);
    }

    return NULL;
}

void vring_interrupt(struct virtqueue* vq) {
    struct vring* r = to_vring(vq);

    if (vq->callback && !vq->vdev->broken && more_used(r))
        vq->callback(vq);
}

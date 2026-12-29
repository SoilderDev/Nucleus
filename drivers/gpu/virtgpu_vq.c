#include "virtgpu.h"
#include <nucleus/time/timer.h>

// Sending commands to the host, and fences

#define ANSWER_TICKS ns_to_ticks(5000000000ULL)
#define MAX_MESSAGES 20     // about errors, as programs can cause them

struct vgpu_command* vgpu_command_alloc(u32 type, u32 size) {
    struct vgpu_command* command = kzalloc(sizeof(*command) + size + sizeof(struct gpu_ctrl_hdr));

    if (!command) return NULL;

    command->count = 1;
    command->size = size;
    command->response = (void*)(command->command + size);
    command->response_size = sizeof(struct gpu_ctrl_hdr);
    ((struct gpu_ctrl_hdr*)command->command)->type = type;

    return command;
}

void vgpu_command_put(struct vgpu_command* command) {
    if (!command || __atomic_sub_fetch(&command->count, 1, __ATOMIC_ACQ_REL)) return;

    if ((void*)command->response != command->command + command->size)
        kfree(command->response);

    kfree(command->data);
    kfree(command);
}

// Fences -------------------------------------------------------------------------------------

static cstr fence_driver_name(struct dma_fence* fence) {
    (void)fence;

    return "virtio_gpu";
}

static cstr fence_timeline_name(struct dma_fence* fence) {
    (void)fence;

    return "controlq";
}

static const struct dma_fence_ops fence_ops = {
    .get_driver_name = fence_driver_name, .get_timeline_name = fence_timeline_name,
};

struct vgpu_fence* vgpu_fence_alloc(struct vgpu* gpu) {
    struct vgpu_fence* fence = kzalloc(sizeof(*fence));

    if (!fence) return NULL;

    // The number comes when it is sent
    dma_fence_init(&fence->base, &fence_ops, gpu->fence_context, 0);
    INIT_LIST_HEAD(&fence->node);

    return fence;
}

// All up to this one: the host finishes them in order
static void signal_fences(struct vgpu* gpu, u64 last, int error) {
    for (;;) {
        u64 flags = lock_acquire_irqsave(&gpu->fence_lock);
        struct vgpu_fence* fence = NULL;

        if (!list_empty(&gpu->fences))
            fence = list_entry(gpu->fences.next, struct vgpu_fence, node);
        if (fence && fence->base.seqno > last)
            fence = NULL;
        if (fence)
            list_del(&fence->node);

        lock_release_irqrestore(&gpu->fence_lock, flags);

        if (!fence) return;

        fence->base.error = error;
        dma_fence_signal(&fence->base);
        dma_fence_put(&fence->base);
    }
}

// Queues ----------------------------------------------------------------------------------------

// The host is done with it, or it was not sent at all
static void complete(struct vgpu* gpu, struct vgpu_command* command, bool answered) {
    static u32 errors;
    const struct gpu_ctrl_hdr* request = (void*)command->command;
    u32 type = __atomic_load_n(&command->response->type, __ATOMIC_ACQUIRE);

    if (!answered)
        command->response->type = RESP_ERR_UNSPEC;
    else if (type >= RESP_ERR_UNSPEC && __atomic_add_fetch(&errors, 1, __ATOMIC_RELAXED) <= MAX_MESSAGES)
        pr_warn("virtio_gpu: error 0x%x for command 0x%x\n", type, request->type);

    if (request->flags & FLAG_FENCE)
        signal_fences(gpu, request->fence_id, answered ? 0 : -EIO);
    if (command->callback)
        command->callback(gpu, command);

    __atomic_store_n(&command->done, true, __ATOMIC_RELEASE);
    wake_up_all(&gpu->answer);
    vgpu_command_put(command);
}

static void queue_done(struct virtqueue* vq) {
    struct vgpu* gpu = vq->vdev->priv;
    struct vgpu_queue* queue = vq->index ? &gpu->cursor : &gpu->control;

    for (;;) {
        u32 length;
        u64 flags = lock_acquire_irqsave(&queue->lock);
        struct vgpu_command* command = virtqueue_get_buf(vq, &length);

        lock_release_irqrestore(&queue->lock, flags);

        if (!command) break;

        complete(gpu, command, true);
    }

    wake_up_all(&queue->space);
}

static u32 fill_pieces(struct vgpu_command* command, struct virtio_buf* pieces) {
    u32 out = 0;

    pieces[out++] = (struct virtio_buf) { command->command, command->size };

    if (command->data)
        pieces[out++] = (struct virtio_buf) { command->data, command->data_size };

    pieces[out] = (struct virtio_buf) { command->response, command->response_size };

    return out;
}

static void send(struct vgpu* gpu, struct vgpu_queue* queue, struct vgpu_command* command, struct vgpu_fence* fence) {
    struct gpu_ctrl_hdr* request = (void*)command->command;
    struct virtio_buf pieces[3];
    // There are no answers about cursors
    u32 out = fill_pieces(command, pieces), in = queue == &gpu->cursor ? 0 : 1;
    int error;

    for (;;) {
        u64 flags = lock_acquire_irqsave(&queue->lock);

        error = vgpu_is_gone(gpu) ? -EIO : queue->vq->num_free < out + in ? -ENOSPC : 0;

        if (!error && fence) {
            // In the order of the queue
            lock_acquire(&gpu->fence_lock);
            fence->base.seqno = request->fence_id = ++gpu->last_fence;
            request->flags |= FLAG_FENCE;
            dma_fence_get(&fence->base);
            list_add_tail(&fence->node, &gpu->fences);
            lock_release(&gpu->fence_lock);
        }

        if (!error)
            error = virtqueue_add(queue->vq, pieces, out, in, command);
        if (!error)
            virtqueue_kick(queue->vq);

        lock_release_irqrestore(&queue->lock, flags);

        if (error != -ENOSPC) break;

        wait_event(queue->space, vgpu_is_gone(gpu) ||
                                 __atomic_load_n(&queue->vq->num_free, __ATOMIC_RELAXED) >= out + in);
    }

    if (!error) return;

    complete(gpu, command, false);

    if (fence && !dma_fence_is_signaled(&fence->base)) {
        fence->base.error = -EIO;
        dma_fence_signal(&fence->base);
    }
}

void vgpu_send(struct vgpu* gpu, struct vgpu_command* command, struct vgpu_fence* fence) {
    send(gpu, &gpu->control, command, fence);
}

void vgpu_send_cursor(struct vgpu* gpu, struct vgpu_command* command) {
    send(gpu, &gpu->cursor, command, NULL);
}

int vgpu_call(struct vgpu* gpu, struct vgpu_command* command, void* response, u32 size) {
    if (response) {
        command->response = kzalloc(size);
        command->response_size = size;

        if (!command->response) {
            command->response = (void*)(command->command + command->size);
            return -ENOMEM;
        }
    }

    __atomic_add_fetch(&command->count, 1, __ATOMIC_RELAXED);
    vgpu_send(gpu, command, NULL);

    if (!wait_event_deadline(gpu->answer, __atomic_load_n(&command->done, __ATOMIC_ACQUIRE),
                             timer_ticks() + ANSWER_TICKS)) {
        pr_err("virtio_gpu: no answer to command 0x%x\n", ((struct gpu_ctrl_hdr*)command->command)->type);
        return -ETIMEDOUT;
    }

    if (command->response->type < RESP_OK_NODATA || command->response->type >= RESP_ERR_UNSPEC) return -EIO;

    if (response)
        memcpy(response, command->response, size);

    return 0;
}

int vgpu_find_queues(struct vgpu* gpu) {
    static const struct virtqueue_info info[2] = { { "control", queue_done }, { "cursor", queue_done } };
    struct virtqueue* vqs[2];

    lock_init(&gpu->control.lock);
    lock_init(&gpu->cursor.lock);
    init_waitqueue_head(&gpu->control.space);
    init_waitqueue_head(&gpu->cursor.space);

    int error = gpu->vdev->config->find_vqs(gpu->vdev, 2, vqs, info);

    if (error) return error;

    gpu->control.vq = vqs[0];
    gpu->cursor.vq = vqs[1];

    return 0;
}

static void drain(struct vgpu* gpu, struct vgpu_queue* queue) {
    for (;;) {
        u64 flags = lock_acquire_irqsave(&queue->lock);
        struct vgpu_command* command = virtqueue_detach_unused_buf(queue->vq);

        lock_release_irqrestore(&queue->lock, flags);

        if (!command) break;

        complete(gpu, command, false);
    }

    wake_up_all(&queue->space);
}

void vgpu_stop_queues(struct vgpu* gpu) {
    // With the locks, so that nobody is just adding one
    u64 flags = lock_acquire_irqsave(&gpu->control.lock);

    lock_acquire(&gpu->cursor.lock);
    __atomic_store_n(&gpu->gone, true, __ATOMIC_RELEASE);
    lock_release(&gpu->cursor.lock);
    lock_release_irqrestore(&gpu->control.lock, flags);

    gpu->vdev->config->reset(gpu->vdev);
    drain(gpu, &gpu->control);
    drain(gpu, &gpu->cursor);
    signal_fences(gpu, ~0ULL, -EIO);
    gpu->vdev->config->del_vqs(gpu->vdev);
}

// The kernel has panicked: there are no interrupts, and nobody to wait for. The commands
// are used again every time, and never freed.
void vgpu_panic_send(struct vgpu* gpu, struct vgpu_command** commands, u32 count) {
    struct virtqueue* vq = gpu->control.vq;
    u64 end = ktime_get_ns() + 1000000000;
    u32 length, sent = 0;

    for (u32 i = 0; i < count; i++)
        commands[i]->done = false;

    while (!vgpu_is_gone(gpu) && ktime_get_ns() < end) {
        struct vgpu_command* command = virtqueue_get_buf(vq, &length);

        if (command) {
            command->done = true;
            continue;
        }

        if (sent == count) {
            if (commands[count - 1]->done) break;
            continue;
        }

        struct virtio_buf pieces[3];
        u32 out = fill_pieces(commands[sent], pieces);

        if (vq->num_free < out + 1 || virtqueue_add(vq, pieces, out, 1, commands[sent])) continue;

        virtqueue_kick(vq);
        sent++;
    }
}

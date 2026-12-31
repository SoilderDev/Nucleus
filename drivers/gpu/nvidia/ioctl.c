#include "render.h"

#include <nucleus/drm/nouveau_uapi.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/string.h>
#include <nucleus/uaccess.h>

// What programs ask for, as with the nouveau driver of Linux: an address space, channels with
// objects, changes of the page table, and commands

#define MAX_PUSHES 1024U            // fewer than half of the ring has
#define MAX_SYNCS  4096U
#define MAX_BINDS  4096U
#define MAX_PUSH   (1U << 23)

#define NVIDIA       0x10DE
#define CLASS_2D     0x902D
#define CLASS_MEMORY 0xA140         // copies from the commands

#define TIME_LOW  0xBB0080
#define TIME_HIGH 0xBB0084

#define COPY(value) memcpy(data, &(value), sizeof(value))

static struct nv* dev_to_nv(struct drm_device* dev) {
    return to_nv(to_shadow_card(dev));
}

static u64 card_time(struct nv* nv) {
    u32 high = nv_rd32(nv, TIME_HIGH), low, again;

    // The low half can start again in between
    while (low = nv_rd32(nv, TIME_LOW), (again = nv_rd32(nv, TIME_HIGH)) != high)
        high = again;

    return (u64)high << 32 | low;
}

static int getparam_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_nouveau_getparam* args = data;
    struct nv* nv = dev_to_nv(dev);

    (void)file;

    switch (args->param) {
    case NOUVEAU_GETPARAM_PCI_VENDOR:       args->value = NVIDIA; break;
    case NOUVEAU_GETPARAM_PCI_DEVICE:       args->value = nv->pdev->device; break;
    case NOUVEAU_GETPARAM_BUS_TYPE:         args->value = 2; break;     // PCI Express
    case NOUVEAU_GETPARAM_FB_SIZE:          args->value = nv->vram_top - nv->vram_low; break;
    case NOUVEAU_GETPARAM_AGP_SIZE:         args->value = 1ULL << 40; break;
    case NOUVEAU_GETPARAM_CHIPSET_ID:       args->value = nv->chip->id; break;
    case NOUVEAU_GETPARAM_GRAPH_UNITS:      args->value = nv->render->units; break;
    case NOUVEAU_GETPARAM_PTIMER_TIME:      args->value = card_time(nv); break;
    case NOUVEAU_GETPARAM_HAS_BO_USAGE:     args->value = 1; break;
    case NOUVEAU_GETPARAM_HAS_PAGEFLIP:     args->value = 1; break;
    case NOUVEAU_GETPARAM_EXEC_PUSH_MAX:    args->value = MAX_PUSHES; break;
    case NOUVEAU_GETPARAM_VRAM_BAR_SIZE:    args->value = nv->window_size; break;
    case NOUVEAU_GETPARAM_VRAM_USED:        args->value = nv->vram_used; break;
    case NOUVEAU_GETPARAM_HAS_VMA_TILEMODE: args->value = 1; break;
    default:                                return -EINVAL;
    }

    return 0;
}

// Channels --------------------------------------------------------------------------------------

static int channel_alloc_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_nouveau_channel_alloc* args = data;
    struct nv_client* client = file->driver_priv;
    const struct nv_render* render = dev_to_nv(dev)->render;
    const struct nv_engine* engine = NULL;

    switch (args->tt_ctxdma_handle) {
    case NOUVEAU_FIFO_ENGINE_GR:    engine = &render->graphics; break;
    case NOUVEAU_FIFO_ENGINE_CE:    engine = &render->copy; break;
    case NOUVEAU_FIFO_ENGINE_NVDEC: engine = &render->video; break;
    }

    if (args->fb_ctxdma_handle != ~0U || !engine) return -EINVAL;
    if (!engine->type) return -ENODEV;

    mutex_lock(&client->lock);

    struct nv_chan* chan = client->space ? nv_chan_create(client->space, engine) : ERR_PTR(-ENOSYS);
    int id = IS_ERR(chan) ? PTR_ERR(chan) : idr_alloc(&client->channels, chan);

    if (id < 0 && !IS_ERR(chan))
        nv_chan_destroy(chan);

    mutex_unlock(&client->lock);

    if (id < 0) return id;

    args->channel = id;
    args->pushbuf_domains = NOUVEAU_GEM_DOMAIN_VRAM | NOUVEAU_GEM_DOMAIN_GART;
    args->notifier_handle = 0;
    args->nr_subchan = 0;

    return 0;
}

static int channel_free_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    const struct drm_nouveau_channel_free* args = data;
    struct nv_client* client = file->driver_priv;

    (void)dev;
    mutex_lock(&client->lock);

    struct nv_chan* chan = idr_remove(&client->channels, args->channel);

    if (chan)
        nv_chan_destroy(chan);

    mutex_unlock(&client->lock);

    return chan ? 0 : -ENOENT;
}

// The tunnel to objects -----------------------------------------------------------------------------

static int device_method(struct nv* nv, u8* data) {
    struct nvif_ioctl_mthd_v0 method;

    memcpy(&method, data, sizeof(method));
    data += sizeof(method);

    if (method.method == NV_DEVICE_V0_TIME) {
        struct nv_device_time_v0 time = { .time = card_time(nv) };

        COPY(time);

        return 0;
    }

    if (method.method != NV_DEVICE_V0_INFO) return -EINVAL;

    struct nv_device_info_v0 info = {
        .platform = NV_DEVICE_INFO_V0_PCIE, .chipset = nv->chip->id, .revision = nv_rd32(nv, 0) & 0xFF,
        .family = NV_DEVICE_INFO_V0_MAXWELL + 3 + nv->chip->family, .ram_size = nv->fb.size,
        .ram_user = nv->vram_top - nv->vram_low,
    };

    snprintf(info.chip, sizeof(info.chip), "%s", nv->chip->name);
    snprintf(info.name, sizeof(info.name), "NVIDIA %s", nv->chip->name);
    COPY(info);

    return 0;
}

static int list_classes(const struct nv_chan* chan, u8* data) {
    const struct nv* nv = chan->nv;
    struct nvif_ioctl_sclass_v0 head;
    // The copy engine can also be used alone, the others are parts of the graphics engine
    const u32 classes[] = { nv_class_copy(nv), nv_class_3d(nv), nv_class_compute(nv), CLASS_2D, CLASS_MEMORY };
    const u32 video = nv_class_video(nv);
    const u32* list = chan->engine->kind == NV_VIDEO ? &video : classes;
    u32 count = chan->engine->kind == NV_GRAPHICS ? sizeof(classes) / sizeof(classes[0]) : 1;

    memcpy(&head, data, sizeof(head));
    data += sizeof(head);

    for (u32 i = 0; i < count && i < head.count; i++, data += sizeof(struct nvif_ioctl_sclass_oclass_v0)) {
        struct nvif_ioctl_sclass_oclass_v0 class = { .oclass = list[i], .minver = -1, .maxver = -1 };

        COPY(class);
    }

    return count;
}

static bool has_class(const struct nv_chan* chan, u32 class) {
    const struct nv* nv = chan->nv;

    if (chan->engine->kind == NV_VIDEO) return class == nv_class_video(nv);
    if (class == nv_class_copy(nv)) return true;

    return chan->engine->kind == NV_GRAPHICS && (class == nv_class_3d(nv) || class == nv_class_compute(nv) || class == CLASS_2D ||
                              class == CLASS_MEMORY);
}

static int channel_nvif(struct nv_chan* chan, u32 type, u8* data) {
    struct nvif_ioctl_new_v0 new;
    int count;

    switch (type) {
    case NVIF_IOCTL_V0_SCLASS:
        count = list_classes(chan, data);
        data[1] = count;
        return 0;
    case NVIF_IOCTL_V0_NEW:
        memcpy(&new, data, sizeof(new));
        return has_class(chan, new.oclass) ? nv_chan_add_object(chan, new.oclass) : -EINVAL;
    case NVIF_IOCTL_V0_NOP:
    case NVIF_IOCTL_V0_DEL:
        // Objects go together with their channel
        return 0;
    default:
        return -EINVAL;
    }
}

static int nvif_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_nouveau_nvif* args = data;
    struct nv_client* client = file->driver_priv;
    struct nvif_ioctl_new_v0 new;

    if (args->ioctl.version) return -EINVAL;

    if (args->ioctl.route == NVIF_IOCTL_V0_ROUTE_CHANNEL) {
        mutex_lock(&client->lock);

        struct nv_chan* chan = idr_find(&client->channels, args->ioctl.token);
        int error = chan ? channel_nvif(chan, args->ioctl.type, args->data) : -ENOENT;

        mutex_unlock(&client->lock);

        return error;
    }

    switch (args->ioctl.type) {
    case NVIF_IOCTL_V0_NEW:
        // There is one object for the card, and it is always there
        memcpy(&new, args->data, sizeof(new));
        return new.oclass == NV_DEVICE ? 0 : -EINVAL;
    case NVIF_IOCTL_V0_MTHD:
        return device_method(dev_to_nv(dev), args->data);
    case NVIF_IOCTL_V0_NOP:
    case NVIF_IOCTL_V0_DEL:
        return 0;
    default:
        return -EINVAL;
    }
}

// Waiting and signaling ---------------------------------------------------------------------------------

struct outputs {
    struct drm_syncobj** objects;
    u64* points;                    // 0 for plain ones
    u32 count;
};

static void* copy_array(u64 user, u32 count, usize size, u32 most, int* error) {
    if (!count || *error) return NULL;

    if (count > most) {
        *error = -EINVAL;
        return NULL;
    }

    void* copy = kvmalloc(count * size);

    if (!copy) {
        *error = -ENOMEM;
        return NULL;
    }

    if (copy_from_user(copy, (void*)user, count * size)) {
        kvfree(copy);
        *error = -EFAULT;
        return NULL;
    }

    return copy;
}

static int point_of(const struct drm_nouveau_sync* sync, u64* point) {
    if (sync->flags > DRM_NOUVEAU_SYNC_TIMELINE_SYNCOBJ) return -EINVAL;

    *point = sync->flags == DRM_NOUVEAU_SYNC_TIMELINE_SYNCOBJ ? sync->timeline_value : 0;

    return 0;
}

static int find_waits(struct drm_file* file, u64 user, u32 count, struct dma_fence*** fences, u32* num_fences) {
    int error = 0;
    struct drm_nouveau_sync* syncs = copy_array(user, count, sizeof(*syncs), MAX_SYNCS, &error);

    if (!syncs) return error;

    *fences = kvmalloc(count * sizeof(**fences));

    if (!*fences)
        error = -ENOMEM;

    for (u32 i = 0; !error && i < count; i++) {
        u64 point;

        if (!(error = point_of(&syncs[i], &point)))
            error = drm_syncobj_find_fence(file, syncs[i].handle, point, &(*fences)[i]);
        if (!error)
            ++*num_fences;
    }

    kvfree(syncs);

    return error;
}

static void put_outputs(struct outputs* outputs) {
    for (u32 i = 0; i < outputs->count; i++)
        drm_syncobj_put(outputs->objects[i]);

    kvfree(outputs->objects);
    kvfree(outputs->points);
}

static int find_outputs(struct drm_file* file, u64 user, u32 count, struct outputs* outputs) {
    int error = 0;
    struct drm_nouveau_sync* syncs = copy_array(user, count, sizeof(*syncs), MAX_SYNCS, &error);

    if (!syncs) return error;

    outputs->objects = kvmalloc(count * sizeof(*outputs->objects));
    outputs->points = kvmalloc(count * sizeof(*outputs->points));

    if (!outputs->objects || !outputs->points)
        error = -ENOMEM;

    for (u32 i = 0; !error && i < count; i++) {
        if ((error = point_of(&syncs[i], &outputs->points[i]))) break;

        outputs->objects[i] = drm_syncobj_find(file, syncs[i].handle);

        if (outputs->objects[i])
            outputs->count++;
        else
            error = -ENOENT;
    }

    kvfree(syncs);

    return error;
}

static void set_outputs(struct outputs* outputs, struct dma_fence* fence) {
    for (u32 i = 0; i < outputs->count; i++) {
        if (outputs->points[i])
            drm_syncobj_add_point(outputs->objects[i], fence, outputs->points[i]);
        else
            drm_syncobj_replace_fence(outputs->objects[i], fence);
    }
}

// Commands ---------------------------------------------------------------------------------------------------

static int read_pushes(const struct drm_nouveau_exec* args, struct nv_job* job) {
    int error = 0;
    struct drm_nouveau_exec_push* pushes = copy_array(args->push_ptr, args->push_count, sizeof(*pushes), MAX_PUSHES,
                                                      &error);

    if (!pushes) return error;

    job->pushes = kvmalloc(args->push_count * sizeof(*job->pushes));
    job->num_pushes = args->push_count;

    if (!job->pushes)
        error = -ENOMEM;

    for (u32 i = 0; !error && i < args->push_count; i++) {
        const struct drm_nouveau_exec_push* push = &pushes[i];

        if (push->va % 4 || push->va_len % 4 || push->va_len >= MAX_PUSH || push->va >= NV_SPACE_END ||
            push->flags & ~DRM_NOUVEAU_EXEC_PUSH_NO_PREFETCH)
            error = -EINVAL;

        job->pushes[i] = (struct nv_push) {
            push->va, push->va_len, push->flags & DRM_NOUVEAU_EXEC_PUSH_NO_PREFETCH,
        };
    }

    kvfree(pushes);

    return error;
}

// Others that use the same buffers do not know our fences, and wait for what is in the buffer
static void add_implicit_fence(struct nv_space* space, struct dma_fence* fence) {
    mutex_lock(&space->lock);

    for (u32 i = 0; i < space->num_maps; i++) {
        struct drm_gem_object* obj = space->maps[i].obj;
        const struct nv_buffer* buffer = obj ? nv_to_buffer(obj) : NULL;

        if (obj && (!buffer || !(buffer->domain & NOUVEAU_GEM_DOMAIN_NO_SHARE)))
            dma_resv_add_fence(obj->resv, fence, DMA_RESV_USAGE_WRITE);
    }

    mutex_unlock(&space->lock);
}

static int exec(struct nv_chan* chan, const struct drm_nouveau_exec* args, struct drm_file* file) {
    // This only asks whether the channel is still good
    if (!args->push_count && !args->wait_count && !args->sig_count)
        return __atomic_load_n(&chan->dead, __ATOMIC_ACQUIRE) ? -ENODEV : 0;

    struct nv_job* job = kzalloc(sizeof(*job));
    struct outputs outputs = { 0 };
    struct dma_fence* fence;

    if (!job) return -ENOMEM;

    int error = read_pushes(args, job);

    if (!error)
        error = find_waits(file, args->wait_ptr, args->wait_count, &job->waits, &job->num_waits);
    if (!error)
        error = find_outputs(file, args->sig_ptr, args->sig_count, &outputs);

    if (error) {
        nv_job_free(job);
    } else {
        error = nv_chan_submit(chan, job, &fence);

        if (!error) {
            add_implicit_fence(chan->space, fence);
            set_outputs(&outputs, fence);
            dma_fence_put(fence);
        }
    }

    put_outputs(&outputs);

    return error;
}

static int exec_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    const struct drm_nouveau_exec* args = data;
    struct nv_client* client = file->driver_priv;

    (void)dev;
    mutex_lock(&client->lock);

    struct nv_chan* chan = idr_find(&client->channels, args->channel);
    int error = chan ? exec(chan, args, file) : -ENOENT;

    mutex_unlock(&client->lock);

    return error;
}

// The older way to send commands, which only says whether a channel has failed
static int pushbuf_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_nouveau_gem_pushbuf* args = data;
    struct nv_client* client = file->driver_priv;
    struct nv* nv = dev_to_nv(dev);

    mutex_lock(&client->lock);

    const struct nv_chan* chan = idr_find(&client->channels, args->channel);
    int error = !chan ? -ENOENT : args->nr_push ? -ENOSYS : 0;

    if (!error && __atomic_load_n(&chan->dead, __ATOMIC_ACQUIRE))
        error = -ENODEV;

    mutex_unlock(&client->lock);
    args->vram_available = nv->vram_top - nv->vram_low - nv->vram_used;
    args->gart_available = 1ULL << 40;

    return error;
}

// The page table ----------------------------------------------------------------------------------------------

struct bind_op {
    u32 op, flags;
    u64 start, end, offset;
    struct drm_gem_object* obj;     // or NULL
};

struct bind_job {
    struct work_struct work;
    struct nv_space* space;
    struct bind_op* ops;
    u32 num_ops, num_waits;
    struct dma_fence** waits;
    struct dma_fence* fence;
};

static cstr bind_driver_name(struct dma_fence* fence) {
    (void)fence;

    return "nouveau";
}

static cstr bind_timeline_name(struct dma_fence* fence) {
    (void)fence;

    return "bind";
}

static const struct dma_fence_ops bind_fence_ops = {
    .get_driver_name = bind_driver_name, .get_timeline_name = bind_timeline_name,
};

static void free_bind(struct bind_job* job) {
    for (u32 i = 0; i < job->num_ops; i++)
        drm_gem_object_put(job->ops[i].obj);

    for (u32 i = 0; i < job->num_waits; i++)
        dma_fence_put(job->waits[i]);

    kvfree(job->ops);
    kvfree(job->waits);
    dma_fence_put(job->fence);
    nv_space_put(job->space);
    kfree(job);
}

static int check_op(const struct drm_nouveau_vm_bind_op* op) {
    u64 end = op->addr + op->range;

    if (op->op > DRM_NOUVEAU_VM_BIND_OP_UNMAP || op->flags & ~(DRM_NOUVEAU_VM_BIND_SPARSE | 0xFF)) return -EINVAL;
    if (!op->range || (op->addr | op->range | op->bo_offset) % PAGE_SIZE) return -EINVAL;
    if (end < op->addr || end > NV_KERNEL_START) return -EINVAL;
    // Those above exist, but only for memory that is compressed
    if ((op->flags & 0xFF) > 0x0F || (op->flags & 0xFF) == 0x07 || (op->flags & 0xFF) == 0x0F) return -EINVAL;

    return 0;
}

static int read_ops(struct drm_file* file, const struct drm_nouveau_vm_bind* args, struct bind_job* job) {
    int error = 0;
    struct drm_nouveau_vm_bind_op* ops = copy_array(args->op_ptr, args->op_count, sizeof(*ops), MAX_BINDS, &error);

    if (!ops) return error;

    job->ops = kvzalloc(args->op_count * sizeof(*job->ops));

    if (!job->ops)
        error = -ENOMEM;

    for (u32 i = 0; !error && i < args->op_count; i++) {
        const struct drm_nouveau_vm_bind_op* op = &ops[i];
        struct bind_op* out = &job->ops[i];

        if ((error = check_op(op))) break;

        *out = (struct bind_op) {
            .op = op->op, .flags = op->flags, .start = op->addr, .end = op->addr + op->range, .offset = op->bo_offset,
        };
        job->num_ops++;

        if (op->op != DRM_NOUVEAU_VM_BIND_OP_MAP || op->flags & DRM_NOUVEAU_VM_BIND_SPARSE || !op->handle) continue;

        out->obj = drm_gem_object_lookup(file, op->handle);

        if (!out->obj)
            error = -ENOENT;
        else if (op->bo_offset > out->obj->size || op->range > out->obj->size - op->bo_offset)
            error = -EINVAL;
    }

    kvfree(ops);

    return error;
}

static int run_op(struct nv_space* space, const struct bind_op* op) {
    if (op->flags & DRM_NOUVEAU_VM_BIND_SPARSE)
        return nv_space_set_sparse(space, op->start, op->end, op->op == DRM_NOUVEAU_VM_BIND_OP_MAP);

    if (!op->obj) return nv_space_unmap(space, op->start, op->end);

    struct nv_mapping map = {
        .start = op->start, .end = op->end, .backing = nv_gem_backing(op->obj), .offset = op->offset, .obj = op->obj,
        .kind = op->flags & 0xFF,
    };

    return nv_space_map(space, &map);
}

static int run_ops(struct bind_job* job) {
    int error = 0;

    for (u32 i = 0; !error && i < job->num_ops; i++)
        error = run_op(job->space, &job->ops[i]);

    return error;
}

static void run_bind(struct work_struct* work) {
    struct bind_job* job = container_of(work, struct bind_job, work);

    for (u32 i = 0; i < job->num_waits; i++)
        dma_fence_wait(job->waits[i], false, 0);

    int error = run_ops(job);

    if (error)
        nv_err(job->space->nv, "memory cannot be mapped for the card: %d\n", error);

    job->fence->error = error;
    dma_fence_signal(job->fence);
    free_bind(job);
}

static int start_bind(struct nv_client* client, struct bind_job* job, struct outputs* outputs) {
    mutex_lock(&client->lock);

    if (!client->bind_wq) {
        client->bind_wq = alloc_ordered_workqueue("nvkms-bind");
        client->bind_context = dma_fence_context_alloc(1);
    }

    job->fence = client->bind_wq ? kzalloc(sizeof(*job->fence)) : NULL;

    if (job->fence) {
        dma_fence_init(job->fence, &bind_fence_ops, client->bind_context, ++client->bind_sequence);
        set_outputs(outputs, job->fence);
        init_work(&job->work, run_bind);
        queue_work(client->bind_wq, &job->work);
    }

    mutex_unlock(&client->lock);

    return job->fence ? 0 : -ENOMEM;
}

static int bind_now(struct bind_job* job, struct outputs* outputs) {
    int error = 0;

    for (u32 i = 0; !error && i < job->num_waits; i++)
        error = dma_fence_wait(job->waits[i], true, 0);

    if (!error)
        error = run_ops(job);

    if (!error && outputs->count) {
        struct dma_fence* fence = dma_fence_get_stub();

        set_outputs(outputs, fence);
        dma_fence_put(fence);
    }

    return error;
}

static int vm_bind_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    const struct drm_nouveau_vm_bind* args = data;
    struct nv_client* client = file->driver_priv;
    struct bind_job* job = kzalloc(sizeof(*job));
    struct outputs outputs = { 0 };

    (void)dev;

    if (!job) return -ENOMEM;

    mutex_lock(&client->lock);
    job->space = client->space ? nv_space_get(client->space) : NULL;
    mutex_unlock(&client->lock);

    int error = !job->space ? -ENOSYS : args->flags & ~DRM_NOUVEAU_VM_BIND_RUN_ASYNC ? -EINVAL : 0;

    if (!error)
        error = read_ops(file, args, job);
    if (!error)
        error = find_waits(file, args->wait_ptr, args->wait_count, &job->waits, &job->num_waits);
    if (!error)
        error = find_outputs(file, args->sig_ptr, args->sig_count, &outputs);

    if (!error && args->flags & DRM_NOUVEAU_VM_BIND_RUN_ASYNC) {
        error = start_bind(client, job, &outputs);

        // It frees itself
        if (!error)
            job = NULL;
    } else if (!error) {
        error = bind_now(job, &outputs);
    }

    put_outputs(&outputs);

    if (job)
        free_bind(job);

    return error;
}

static int vm_init_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    const struct drm_nouveau_vm_init* args = data;
    struct nv_client* client = file->driver_priv;
    int error = 0;

    // This is the part that Mesa gives to the kernel
    if (args->kernel_managed_addr > NV_KERNEL_START || args->kernel_managed_size > NV_SPACE_END ||
        args->kernel_managed_addr + args->kernel_managed_size < NV_SPACE_END)
        return -EINVAL;

    mutex_lock(&client->lock);

    if (client->space) {
        error = -EBUSY;
    } else {
        struct nv_space* space = nv_space_create(dev_to_nv(dev), false);

        if (IS_ERR(space))
            error = PTR_ERR(space);
        else
            client->space = space;
    }

    mutex_unlock(&client->lock);

    return error;
}

// Programs -------------------------------------------------------------------------------------------------------

int nv_render_open(struct drm_device* dev, struct drm_file* file) {
    struct nv_client* client = kzalloc(sizeof(*client));

    (void)dev;

    if (!client) return -ENOMEM;

    mutex_init(&client->lock);
    idr_init(&client->channels);
    file->driver_priv = client;

    return 0;
}

void nv_render_close(struct drm_device* dev, struct drm_file* file) {
    struct nv_client* client = file->driver_priv;
    struct nv_chan* chan;

    (void)dev;

    if (!client) return;

    for (u32 id = 1; (chan = idr_get_next(&client->channels, &id)); id++)
        nv_chan_destroy(chan);

    if (client->bind_wq)
        destroy_workqueue(client->bind_wq);

    idr_destroy(&client->channels);
    nv_space_put(client->space);
    kfree(client);
}

const struct drm_ioctl_desc nv_render_ioctls[NV_RENDER_IOCTLS] = {
    DRM_IOCTL_DEF_DRV(NOUVEAU_GETPARAM, getparam_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF_DRV(NOUVEAU_CHANNEL_ALLOC, channel_alloc_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF_DRV(NOUVEAU_CHANNEL_FREE, channel_free_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF_DRV(NOUVEAU_NVIF, nvif_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF_DRV(NOUVEAU_VM_INIT, vm_init_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF_DRV(NOUVEAU_VM_BIND, vm_bind_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF_DRV(NOUVEAU_EXEC, exec_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF_DRV(NOUVEAU_GEM_NEW, nv_gem_new_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF_DRV(NOUVEAU_GEM_PUSHBUF, pushbuf_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF_DRV(NOUVEAU_GEM_CPU_PREP, nv_gem_cpu_prep_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF_DRV(NOUVEAU_GEM_CPU_FINI, nv_gem_cpu_fini_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF_DRV(NOUVEAU_GEM_INFO, nv_gem_info_ioctl, DRM_RENDER_ALLOW),
};

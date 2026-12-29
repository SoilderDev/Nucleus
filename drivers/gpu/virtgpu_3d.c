#include "virtgpu.h"
#include <nucleus/proc/sched.h>
#include <nucleus/time/timer.h>

// 3D with the graphics card of the host. Mesa turns OpenGL into commands for virglrenderer,
// and we only pass them on. Each program has a context on the host, with its own resources.

#define MAX_BUFFER_SIZE (1U << 20)      // of commands
#define MAX_LIST        4096
#define WAIT_TICKS      ns_to_ticks(15000000000ULL)

static struct vgpu_command* context_command(const struct vgpu_file* file, u32 type, u32 size) {
    struct vgpu_command* command = vgpu_command_alloc(type, size);

    if (command)
        ((struct gpu_ctrl_hdr*)command->command)->ctx_id = file->context;

    return command;
}

// Contexts ------------------------------------------------------------------------------------

int vgpu_file_open(struct drm_device* dev, struct drm_file* file) {
    struct vgpu_file* priv = kzalloc(sizeof(*priv));

    (void)dev;

    if (!priv) return -ENOMEM;

    mutex_init(&priv->lock);
    file->driver_priv = priv;

    return 0;
}

// Only when it is needed, as many programs never draw anything
static int get_context(struct vgpu* gpu, struct vgpu_file* file) {
    int error = 0;

    mutex_lock(&file->lock);

    if (file->context) goto out;

    mutex_lock(&gpu->contexts_lock);
    int id = idr_alloc(&gpu->contexts, file);
    mutex_unlock(&gpu->contexts_lock);

    if (id < 0) {
        error = id;
        goto out;
    }

    struct vgpu_command* command = vgpu_command_alloc(CMD_CTX_CREATE, sizeof(struct gpu_ctx_create));

    if (command) {
        struct gpu_ctx_create* create = (void*)command->command;

        create->hdr.ctx_id = file->context = id;
        create->name_length = snprintf(create->name, sizeof(create->name), "%s", current->comm);
        vgpu_send(gpu, command, NULL);
    } else {
        mutex_lock(&gpu->contexts_lock);
        idr_remove(&gpu->contexts, id);
        mutex_unlock(&gpu->contexts_lock);
        error = -ENOMEM;
    }

out:
    mutex_unlock(&file->lock);

    return error;
}

void vgpu_file_close(struct drm_device* dev, struct drm_file* file) {
    struct vgpu* gpu = to_vgpu(dev);
    struct vgpu_file* priv = file->driver_priv;

    if (priv->context) {
        struct vgpu_command* command = context_command(priv, CMD_CTX_DESTROY, sizeof(struct gpu_ctrl_hdr));

        // Without memory, the number stays in use
        if (command) {
            vgpu_send(gpu, command, NULL);
            mutex_lock(&gpu->contexts_lock);
            idr_remove(&gpu->contexts, priv->context);
            mutex_unlock(&gpu->contexts_lock);
        }
    }

    kfree(priv);
}

static int attach_resource(struct vgpu* gpu, struct vgpu_file* file, struct drm_gem_object* obj, u32 type) {
    struct vgpu_command* command = context_command(file, type, sizeof(struct gpu_resource));

    if (!command) return -ENOMEM;

    ((struct gpu_resource*)command->command)->resource_id = to_vgpu_object(obj)->resource;
    vgpu_send(gpu, command, NULL);

    return 0;
}

int vgpu_object_open(struct drm_gem_object* obj, struct drm_file* file) {
    struct vgpu* gpu = to_vgpu(obj->dev);

    if (!gpu->has_virgl) return 0;

    int error = get_context(gpu, file->driver_priv);

    return error ? error : attach_resource(gpu, file->driver_priv, obj, CMD_CTX_ATTACH_RESOURCE);
}

void vgpu_object_close(struct drm_gem_object* obj, struct drm_file* file) {
    struct vgpu* gpu = to_vgpu(obj->dev);

    if (gpu->has_virgl)
        attach_resource(gpu, file->driver_priv, obj, CMD_CTX_DETACH_RESOURCE);
}

// Resources ---------------------------------------------------------------------------------------

static int map_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_virtgpu_map* args = data;
    struct drm_gem_object* obj = drm_gem_object_lookup(file, args->handle);

    (void)dev;

    if (!obj) return -ENOENT;

    int error = drm_gem_create_mmap_offset(obj, &args->offset);

    drm_gem_object_put(obj);

    return error;
}

static int getparam_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    const struct drm_virtgpu_getparam* args = data;
    const struct vgpu* gpu = to_vgpu(dev);
    int value = 0;

    (void)file;

    switch (args->param) {
    case VIRTGPU_PARAM_3D_FEATURES: value = gpu->has_virgl; break;
    case VIRTGPU_PARAM_CAPSET_QUERY_FIX: value = 1; break;
    case VIRTGPU_PARAM_RESOURCE_BLOB:
    case VIRTGPU_PARAM_HOST_VISIBLE:
    case VIRTGPU_PARAM_CROSS_DEVICE:
    case VIRTGPU_PARAM_CONTEXT_INIT:
    case VIRTGPU_PARAM_EXPLICIT_DEBUG_NAME: break;
    case VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs:
        for (u32 i = 0; i < gpu->num_capsets; i++)
            value |= gpu->capsets[i].id < 32 ? 1 << gpu->capsets[i].id : 0;
        break;
    default: return -EINVAL;
    }

    return copy_to_user((void*)args->value, &value, sizeof(value)) ? -EFAULT : 0;
}

static struct vgpu_command* create_3d(struct vgpu* gpu, const struct drm_virtgpu_resource_create* args) {
    struct vgpu_command* command = vgpu_command_alloc(CMD_RESOURCE_CREATE_3D, sizeof(struct gpu_resource_create_3d));

    if (!command) return NULL;

    struct gpu_resource_create_3d* create = (void*)command->command;

    create->resource_id = __atomic_add_fetch(&gpu->last_resource, 1, __ATOMIC_RELAXED);
    create->target = args->target;
    create->format = args->format;
    create->bind = args->bind;
    create->width = args->width;
    create->height = args->height;
    create->depth = args->depth;
    create->array_size = args->array_size;
    create->last_level = args->last_level;
    create->nr_samples = args->nr_samples;
    create->flags = args->flags;

    return command;
}

static int resource_create_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_virtgpu_resource_create* args = data;
    struct vgpu* gpu = to_vgpu(dev);
    struct vgpu_object* obj;

    // Without 3D, there are only plain pictures
    if (!gpu->has_virgl && (args->depth > 1 || args->nr_samples > 1 || args->last_level > 1 || args->target != 2 ||
                            args->array_size > 1)) return -EINVAL;

    int error = gpu->has_virgl ? get_context(gpu, file->driver_priv) : 0;

    if (!error)
        error = vgpu_object_create(gpu, args->size ? args->size : PAGE_SIZE, &obj);
    if (error) return error;

    struct vgpu_command* create = gpu->has_virgl ? create_3d(gpu, args)
                                                 : vgpu_create_2d(gpu, args->format, args->width, args->height);
    struct vgpu_fence* fence = vgpu_fence_alloc(gpu);

    if (create && fence) {
        // Programs can wait until it is there
        dma_resv_add_fence(obj->base.resv, &fence->base, DMA_RESV_USAGE_WRITE);
        error = vgpu_object_attach(gpu, obj, create, fence);

        if (error)
            dma_fence_signal(&fence->base);
    } else {
        vgpu_command_put(create);
        error = -ENOMEM;
    }

    if (fence)
        dma_fence_put(&fence->base);
    if (!error)
        error = drm_gem_handle_create(file, &obj->base, &args->bo_handle);

    args->res_handle = obj->resource;
    drm_gem_object_put(&obj->base);

    return error;
}

static int resource_info_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_virtgpu_resource_info* args = data;
    struct drm_gem_object* obj = drm_gem_object_lookup(file, args->bo_handle);

    (void)dev;

    if (!obj) return -ENOENT;

    args->size = obj->size;
    args->res_handle = to_vgpu_object(obj)->resource;
    drm_gem_object_put(obj);

    return 0;
}

static int wait_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    const struct drm_virtgpu_3d_wait* args = data;
    struct drm_gem_object* obj = drm_gem_object_lookup(file, args->handle);
    int error = 0;

    (void)dev;

    if (!obj) return -ENOENT;

    if (args->flags & VIRTGPU_WAIT_NOWAIT)
        error = dma_resv_test_signaled(obj->resv, DMA_RESV_USAGE_READ) ? 0 : -EBUSY;
    else
        error = dma_resv_wait(obj->resv, DMA_RESV_USAGE_READ, true, timer_ticks() + WAIT_TICKS);

    drm_gem_object_put(obj);

    return error == -ETIME ? -EBUSY : error;
}

// Between our pages and the resource
static int transfer(struct drm_device* dev, struct drm_file* file, const struct drm_virtgpu_3d_transfer* args,
                    u32 type) {
    struct vgpu* gpu = to_vgpu(dev);
    struct drm_gem_object* obj = drm_gem_object_lookup(file, args->bo_handle);

    if (!obj) return -ENOENT;

    struct vgpu_fence* fence = vgpu_fence_alloc(gpu);
    struct vgpu_command* command = NULL;

    if (gpu->has_virgl) {
        command = context_command(file->driver_priv, type, sizeof(struct gpu_transfer_3d));

        if (command) {
            struct gpu_transfer_3d* request = (void*)command->command;

            request->box = args->box;
            request->offset = args->offset;
            request->resource_id = to_vgpu_object(obj)->resource;
            request->level = args->level;
            request->stride = args->stride;
            request->layer_stride = args->layer_stride;
        }
    } else {
        struct gpu_rect rect = { args->box.x, args->box.y, args->box.w, args->box.h };

        command = vgpu_transfer_2d(to_vgpu_object(obj), &rect, args->offset);
    }

    int error = fence && command ? 0 : -ENOMEM;

    if (!error) {
        dma_resv_add_fence(obj->resv, &fence->base, DMA_RESV_USAGE_WRITE);
        vgpu_send(gpu, command, fence);
    } else {
        vgpu_command_put(command);
    }

    if (fence)
        dma_fence_put(&fence->base);

    drm_gem_object_put(obj);

    return error;
}

static int transfer_from_host_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct vgpu* gpu = to_vgpu(dev);

    if (!gpu->has_virgl) return -ENOSYS;

    int error = get_context(gpu, file->driver_priv);

    return error ? error : transfer(dev, file, data, CMD_TRANSFER_FROM_HOST_3D);
}

static int transfer_to_host_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct vgpu* gpu = to_vgpu(dev);
    const struct drm_virtgpu_3d_transfer* args = data;

    if (!gpu->has_virgl && (args->stride || args->layer_stride || args->level)) return -EINVAL;

    int error = gpu->has_virgl ? get_context(gpu, file->driver_priv) : 0;

    return error ? error : transfer(dev, file, args, CMD_TRANSFER_TO_HOST_3D);
}

// Commands ------------------------------------------------------------------------------------------

struct submission {
    struct vgpu* gpu;
    struct drm_file* file;
    const struct drm_virtgpu_execbuffer* args;
    struct drm_gem_object** objects;
    u32 num_objects;
    struct drm_virtgpu_execbuffer_syncobj* out;
    struct drm_syncobj** out_syncobjs;
    struct vgpu_fence* fence;
    struct vgpu_command* command;
};

static int wait_and_put(struct dma_fence* fence) {
    int error = dma_fence_wait(fence, true, 0);

    dma_fence_put(fence);

    return error;
}

static int read_syncobj(const struct drm_virtgpu_execbuffer* args, u64 list, u32 index,
                        struct drm_virtgpu_execbuffer_syncobj* out) {
    u32 size = args->syncobj_stride < sizeof(*out) ? args->syncobj_stride : sizeof(*out);

    memset(out, 0, sizeof(*out));

    if (copy_from_user(out, (u8*)list + (u64)index * args->syncobj_stride, size)) return -EFAULT;

    return out->flags & ~(u32)VIRTGPU_EXECBUF_SYNCOBJ_RESET ? -EINVAL : 0;
}

// Everything that has to be finished before
static int wait_for_inputs(struct submission* s) {
    const struct drm_virtgpu_execbuffer* args = s->args;

    if (args->flags & VIRTGPU_EXECBUF_FENCE_FD_IN) {
        struct dma_fence* fence = sync_file_get_fence(args->fence_fd);
        int error = fence ? wait_and_put(fence) : -EINVAL;

        if (error) return error;
    }

    for (u32 i = 0; i < args->num_in_syncobjs; i++) {
        struct drm_virtgpu_execbuffer_syncobj one;
        struct dma_fence* fence;
        int error = read_syncobj(args, args->in_syncobjs, i, &one);

        if (!error)
            error = drm_syncobj_find_fence(s->file, one.handle, one.point, &fence);
        if (!error)
            error = wait_and_put(fence);
        if (error) return error;

        if (one.flags & VIRTGPU_EXECBUF_SYNCOBJ_RESET) {
            struct drm_syncobj* syncobj = drm_syncobj_find(s->file, one.handle);

            if (syncobj)
                drm_syncobj_replace_fence(syncobj, NULL);

            drm_syncobj_put(syncobj);
        }
    }

    return 0;
}

static int find_objects(struct submission* s) {
    const u32* handles = (void*)s->args->bo_handles;

    if (!s->args->num_bo_handles) return 0;

    s->objects = kcalloc(s->args->num_bo_handles, sizeof(*s->objects));

    if (!s->objects) return -ENOMEM;

    for (; s->num_objects < s->args->num_bo_handles; s->num_objects++) {
        u32 handle;

        if (get_user(handle, handles + s->num_objects)) return -EFAULT;

        s->objects[s->num_objects] = drm_gem_object_lookup(s->file, handle);

        if (!s->objects[s->num_objects]) return -ENOENT;
    }

    return 0;
}

static int find_outputs(struct submission* s) {
    u32 count = s->args->num_out_syncobjs;

    if (!count) return 0;

    s->out = kcalloc(count, sizeof(*s->out));
    s->out_syncobjs = kcalloc(count, sizeof(*s->out_syncobjs));

    if (!s->out || !s->out_syncobjs) return -ENOMEM;

    for (u32 i = 0; i < count; i++) {
        int error = read_syncobj(s->args, s->args->out_syncobjs, i, &s->out[i]);

        if (error) return error;

        s->out_syncobjs[i] = drm_syncobj_find(s->file, s->out[i].handle);

        if (!s->out_syncobjs[i]) return -ENOENT;
    }

    return 0;
}

static int read_commands(struct submission* s) {
    s->fence = vgpu_fence_alloc(s->gpu);
    s->command = context_command(s->file->driver_priv, CMD_SUBMIT_3D, sizeof(struct gpu_submit_3d));

    if (!s->fence || !s->command) return -ENOMEM;
    if (!s->args->size) return 0;

    s->command->data = kmalloc(s->args->size);
    s->command->data_size = s->args->size;
    ((struct gpu_submit_3d*)s->command->command)->size = s->args->size;

    if (!s->command->data) return -ENOMEM;

    return copy_from_user(s->command->data, (void*)s->args->command, s->args->size) ? -EFAULT : 0;
}

static void submit(struct submission* s) {
    // Others that use these buffers have to wait from now on
    for (u32 i = 0; i < s->num_objects; i++)
        dma_resv_add_fence(s->objects[i]->resv, &s->fence->base, DMA_RESV_USAGE_WRITE);

    for (u32 i = 0; i < s->args->num_out_syncobjs; i++) {
        if (s->out[i].point)
            drm_syncobj_add_point(s->out_syncobjs[i], &s->fence->base, s->out[i].point);
        else
            drm_syncobj_replace_fence(s->out_syncobjs[i], &s->fence->base);
    }

    vgpu_send(s->gpu, s->command, s->fence);
    s->command = NULL;
}

static void clean_up(struct submission* s) {
    for (u32 i = 0; i < s->num_objects; i++)
        drm_gem_object_put(s->objects[i]);

    for (u32 i = 0; s->out_syncobjs && i < s->args->num_out_syncobjs; i++)
        drm_syncobj_put(s->out_syncobjs[i]);

    kfree(s->objects);
    kfree(s->out);
    kfree(s->out_syncobjs);
    vgpu_command_put(s->command);

    if (s->fence)
        dma_fence_put(&s->fence->base);
}

static int execbuffer_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_virtgpu_execbuffer* args = data;
    struct vgpu* gpu = to_vgpu(dev);
    struct submission s = { .gpu = gpu, .file = file, .args = args };

    if (!gpu->has_virgl) return -ENOSYS;
    // There is only the one timeline for all
    if (args->flags & ~(u32)(VIRTGPU_EXECBUF_FENCE_FD_IN | VIRTGPU_EXECBUF_FENCE_FD_OUT)) return -EINVAL;
    if (args->size > MAX_BUFFER_SIZE || args->num_bo_handles > MAX_LIST || args->num_in_syncobjs > MAX_LIST ||
        args->num_out_syncobjs > MAX_LIST) return -EINVAL;

    int error = get_context(gpu, file->driver_priv);

    if (!error)
        error = find_objects(&s);
    if (!error)
        error = find_outputs(&s);
    if (!error)
        error = read_commands(&s);
    if (!error)
        error = wait_for_inputs(&s);

    if (!error && (args->flags & VIRTGPU_EXECBUF_FENCE_FD_OUT)) {
        int fd = sync_file_create(&s.fence->base);

        if (fd < 0)
            error = fd;
        else
            args->fence_fd = fd;
    }

    if (!error)
        submit(&s);

    clean_up(&s);

    return error;
}

// Capabilities ---------------------------------------------------------------------------------------

static int read_capset(struct vgpu* gpu, struct vgpu_capset* set, u32 version) {
    struct vgpu_command* command = vgpu_command_alloc(CMD_GET_CAPSET, sizeof(struct gpu_get_capset));
    u32 size = sizeof(struct gpu_ctrl_hdr) + set->max_size;
    u8* response = kzalloc(size);
    int error = command && response ? 0 : -ENOMEM;

    if (!error) {
        struct gpu_get_capset* request = (void*)command->command;

        request->id = set->id;
        request->version = version;
        error = vgpu_call(gpu, command, response, size);
    }

    vgpu_command_put(command);

    if (error) {
        kfree(response);
        return error;
    }

    if (set->data)
        kfree((u8*)set->data - sizeof(struct gpu_ctrl_hdr));

    set->data = response + sizeof(struct gpu_ctrl_hdr);
    set->data_version = version;

    return 0;
}

static int get_caps_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    const struct drm_virtgpu_get_caps* args = data;
    struct vgpu* gpu = to_vgpu(dev);
    struct vgpu_capset* set = NULL;
    int error = 0;

    (void)file;

    if (!gpu->num_capsets) return -ENOSYS;

    for (u32 i = 0; i < gpu->num_capsets; i++) {
        if (gpu->capsets[i].id == args->cap_set_id && gpu->capsets[i].max_version >= args->cap_set_ver)
            set = &gpu->capsets[i];
    }

    if (!set) return -EINVAL;

    mutex_lock(&gpu->capsets_lock);

    if (!set->data || set->data_version != args->cap_set_ver)
        error = read_capset(gpu, set, args->cap_set_ver);
    if (!error && copy_to_user((void*)args->addr, set->data, args->size < set->max_size ? args->size : set->max_size))
        error = -EFAULT;

    mutex_unlock(&gpu->capsets_lock);

    return error;
}

// It is not offered, because it only makes sense for other kinds of 3D than virgl
static int context_init_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    (void)dev;
    (void)data;
    (void)file;

    return -EINVAL;
}

const struct drm_ioctl_desc vgpu_ioctls[] = {
    DRM_IOCTL_DEF_DRV(VIRTGPU_MAP, map_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF_DRV(VIRTGPU_EXECBUFFER, execbuffer_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF_DRV(VIRTGPU_GETPARAM, getparam_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF_DRV(VIRTGPU_RESOURCE_CREATE, resource_create_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF_DRV(VIRTGPU_RESOURCE_INFO, resource_info_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF_DRV(VIRTGPU_TRANSFER_FROM_HOST, transfer_from_host_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF_DRV(VIRTGPU_TRANSFER_TO_HOST, transfer_to_host_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF_DRV(VIRTGPU_WAIT, wait_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF_DRV(VIRTGPU_GET_CAPS, get_caps_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF_DRV(VIRTGPU_CONTEXT_INIT, context_init_ioctl, DRM_RENDER_ALLOW),
};
const u32 vgpu_ioctl_count = sizeof(vgpu_ioctls) / sizeof(vgpu_ioctls[0]);

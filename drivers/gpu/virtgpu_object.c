#include "virtgpu.h"

// Buffers: pages of ours, and a resource on the host with the same content

static void free_object(struct vgpu_object* obj) {
    struct drm_device* dev = obj->base.dev;

    drm_gem_object_fini(&obj->base);
    kfree(obj);
    drm_dev_put(dev);
}

static void free_later(struct work_struct* work) {
    free_object(container_of(work, struct vgpu_object, free_work));
}

static void resource_gone(struct vgpu* gpu, struct vgpu_command* command) {
    (void)gpu;
    schedule_work(&((struct vgpu_object*)command->arg)->free_work);
}

// The host can read and write the pages until it has answered that the resource is gone
static void vgpu_object_free(struct drm_gem_object* base) {
    struct vgpu_object* obj = to_vgpu_object(base);

    if (!obj->resource) {
        free_object(obj);
        return;
    }

    struct vgpu_command* command;

    // There is no other way to get the pages back
    while (!(command = vgpu_command_alloc(CMD_RESOURCE_UNREF, sizeof(struct gpu_resource))))
        schedule();

    ((struct gpu_resource*)command->command)->resource_id = obj->resource;
    command->arg = obj;
    command->callback = resource_gone;
    init_work(&obj->free_work, free_later);
    vgpu_send(to_vgpu(base->dev), command, NULL);
}

static const struct drm_gem_object_funcs object_funcs = {
    .free = vgpu_object_free, .open = vgpu_object_open, .close = vgpu_object_close,
};

int vgpu_object_create(struct vgpu* gpu, usize size, struct vgpu_object** out) {
    struct vgpu_object* obj = kzalloc(sizeof(*obj));

    if (!obj) return -ENOMEM;

    int error = drm_gem_object_init(&gpu->drm, &obj->base, &object_funcs, size);

    if (error) {
        kfree(obj);
        return error;
    }

    // The card has to stay until the host has answered
    drm_dev_get(&gpu->drm);
    *out = obj;

    return 0;
}

// The list of our pages, with those next to each other in one entry
static struct vgpu_command* attach_command(const struct vgpu_object* obj, u32 resource) {
    usize pages = drm_gem_page_count(&obj->base), count = 0;

    for (usize i = 0; i < pages; i++)
        count += !i || obj->base.pages[i] != obj->base.pages[i - 1] + PAGE_SIZE;

    struct vgpu_command* command = vgpu_command_alloc(CMD_RESOURCE_ATTACH_BACKING, sizeof(struct gpu_attach_backing));
    struct gpu_mem_entry* entries = kzalloc(count * sizeof(*entries));

    if (!command || !entries) {
        kfree(entries);
        vgpu_command_put(command);
        return NULL;
    }

    struct gpu_mem_entry* entry = entries;

    for (usize i = 0; i < pages; i++) {
        if (i && obj->base.pages[i] == obj->base.pages[i - 1] + PAGE_SIZE && entry->length < 1U << 30) {
            entry->length += PAGE_SIZE;
            continue;
        }

        if (i)
            entry++;

        *entry = (struct gpu_mem_entry) { .address = obj->base.pages[i], .length = PAGE_SIZE };
    }

    struct gpu_attach_backing* attach = (void*)command->command;

    attach->resource_id = resource;
    attach->count = entry - entries + 1;
    command->data = entries;
    command->data_size = attach->count * sizeof(*entries);

    return command;
}

int vgpu_object_attach(struct vgpu* gpu, struct vgpu_object* obj, struct vgpu_command* create,
                       struct vgpu_fence* fence) {
    // This is the second member of both commands that create one
    u32 resource = ((struct gpu_resource*)create->command)->resource_id;
    struct vgpu_command* attach = attach_command(obj, resource);

    if (!attach) {
        vgpu_command_put(create);
        return -ENOMEM;
    }

    obj->resource = resource;
    vgpu_send(gpu, create, NULL);
    vgpu_send(gpu, attach, fence);

    return 0;
}

struct vgpu_command* vgpu_create_2d(struct vgpu* gpu, u32 format, u32 width, u32 height) {
    struct vgpu_command* command = vgpu_command_alloc(CMD_RESOURCE_CREATE_2D, sizeof(struct gpu_resource_create_2d));

    if (!command) return NULL;

    struct gpu_resource_create_2d* create = (void*)command->command;

    create->resource_id = __atomic_add_fetch(&gpu->last_resource, 1, __ATOMIC_RELAXED);
    create->format = format;
    create->width = width;
    create->height = height;

    return command;
}

struct vgpu_command* vgpu_transfer_2d(const struct vgpu_object* obj, const struct gpu_rect* rect, u64 offset) {
    struct vgpu_command* command = vgpu_command_alloc(CMD_TRANSFER_TO_HOST_2D, sizeof(struct gpu_transfer_2d));

    if (!command) return NULL;

    struct gpu_transfer_2d* transfer = (void*)command->command;

    transfer->rect = *rect;
    transfer->offset = offset;
    transfer->resource_id = obj->resource;

    return command;
}

int vgpu_dumb_create(struct drm_file* file, struct drm_device* dev, struct drm_mode_create_dumb* args) {
    struct vgpu* gpu = to_vgpu(dev);
    struct vgpu_object* obj;

    if (args->bpp != 32) return -EINVAL;

    args->pitch = args->width * 4;
    args->size = ((u64)args->pitch * args->height + PAGE_SIZE - 1) & PAGE_MASK;

    int error = vgpu_object_create(gpu, args->size, &obj);

    if (error) return error;

    struct vgpu_command* create = vgpu_create_2d(gpu, FORMAT_B8G8R8X8, args->width, args->height);

    obj->dumb = true;
    error = create ? vgpu_object_attach(gpu, obj, create, NULL) : -ENOMEM;

    if (!error)
        error = drm_gem_handle_create(file, &obj->base, &args->handle);

    drm_gem_object_put(&obj->base);

    return error;
}

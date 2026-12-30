#include "internal.h"
#include <nucleus/mem/mm.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/mem/vmalloc.h>

// Buffers in memory, handles for them, and sharing them (PRIME)

// Programs map a buffer through the file of the card, at an offset that names it: its number
// times this size.
#define MAP_AREA DRM_GEM_MAX_SIZE

static const struct dma_buf_ops gem_dmabuf_ops;

// Objects ------------------------------------------------------------------------------------

static void init_common(struct drm_device* dev, struct drm_gem_object* obj, const struct drm_gem_object_funcs* funcs,
                        usize size) {
    obj->count = 1;
    obj->dev = dev;
    obj->funcs = funcs;
    obj->size = size;
    dma_resv_init(&obj->own_resv);
    obj->resv = &obj->own_resv;
}

int drm_gem_object_init(struct drm_device* dev, struct drm_gem_object* obj, const struct drm_gem_object_funcs* funcs,
                        usize size) {
    if (!size || size > DRM_GEM_MAX_SIZE) return -EINVAL;

    init_common(dev, obj, funcs, (size + PAGE_SIZE - 1) & PAGE_MASK);

    usize count = drm_gem_page_count(obj);

    // Do not even try if it cannot work: others need memory too
    if (obj->size > pmm_get_free_memory()) return -ENOMEM;

    obj->pages = kvzalloc(count * sizeof(*obj->pages));

    if (!obj->pages) return -ENOMEM;

    for (usize i = 0; i < count; i++) {
        obj->pages[i] = (u64)pmm_alloc();

        if (!obj->pages[i]) {
            drm_gem_object_fini(obj);
            return -ENOMEM;
        }
    }

    return 0;
}

int drm_gem_object_init_device(struct drm_device* dev, struct drm_gem_object* obj,
                               const struct drm_gem_object_funcs* funcs, usize size) {
    if (!size || size > DRM_GEM_MAX_SIZE) return -EINVAL;

    init_common(dev, obj, funcs, (size + PAGE_SIZE - 1) & PAGE_MASK);

    return 0;
}

int drm_gem_object_init_import(struct drm_device* dev, struct drm_gem_object* obj,
                               const struct drm_gem_object_funcs* funcs, struct dma_buf* buf) {
    if (buf->size > DRM_GEM_MAX_SIZE) return -EINVAL;
    // Memory of another card
    if (!buf->ops->pages(buf)) return -EOPNOTSUPP;

    init_common(dev, obj, funcs, buf->size);
    obj->pages = (u64*)buf->ops->pages(buf);
    obj->resv = buf->resv;
    obj->import = buf;
    get_dma_buf(buf);

    return 0;
}

void drm_gem_object_fini(struct drm_gem_object* obj) {
    if (obj->map_id) {
        mutex_lock(&obj->dev->object_lock);
        idr_remove(&obj->dev->map_idr, obj->map_id);
        mutex_unlock(&obj->dev->object_lock);
    }

    vunmap(obj->vaddr);

    if (obj->import) {
        dma_buf_put(obj->import);
    } else if (obj->pages) {
        // Mappings have references of their own
        for (usize i = 0; i < drm_gem_page_count(obj) && obj->pages[i]; i++)
            pmm_free((void*)obj->pages[i]);

        kvfree(obj->pages);
    }

    dma_resv_fini(&obj->own_resv);
    obj->pages = NULL;
}

struct drm_gem_object* drm_gem_object_get(struct drm_gem_object* obj) {
    __atomic_add_fetch(&obj->count, 1, __ATOMIC_RELAXED);

    return obj;
}

void drm_gem_object_put(struct drm_gem_object* obj) {
    if (obj && !__atomic_sub_fetch(&obj->count, 1, __ATOMIC_ACQ_REL))
        obj->funcs->free(obj);
}

static void* map_device_memory(struct drm_gem_object* obj) {
    usize count = drm_gem_page_count(obj), i = 0;
    u64* pages = kvmalloc(count * sizeof(*pages));

    if (!pages) return NULL;

    while (i < count && (pages[i] = obj->funcs->page(obj, i)))
        i++;

    void* vaddr = i == count ? vmap(pages, count) : NULL;

    kvfree(pages);

    return vaddr;
}

void* drm_gem_vmap(struct drm_gem_object* obj) {
    void* vaddr = __atomic_load_n(&obj->vaddr, __ATOMIC_ACQUIRE);

    if (vaddr) return vaddr;

    vaddr = obj->pages ? vmap(obj->pages, drm_gem_page_count(obj)) : map_device_memory(obj);

    void* expected = NULL;

    if (vaddr && !__atomic_compare_exchange_n(&obj->vaddr, &expected, vaddr, false, __ATOMIC_ACQ_REL,
                                              __ATOMIC_ACQUIRE)) {
        vunmap(vaddr);
        vaddr = expected;
    }

    return vaddr;
}

// Handles --------------------------------------------------------------------------------------

void drm_gem_open_file(struct drm_file* file) {
    mutex_init(&file->handles_lock);
    idr_init(&file->handles);
}

// Its handle is gone. The name goes away with the last one.
static void handle_gone(struct drm_file* file, struct drm_gem_object* obj) {
    if (obj->funcs->close)
        obj->funcs->close(obj, file);

    mutex_lock(&obj->dev->object_lock);

    if (!--obj->handle_count && obj->name) {
        idr_remove(&obj->dev->name_idr, obj->name);
        obj->name = 0;
    }

    mutex_unlock(&obj->dev->object_lock);
    drm_gem_object_put(obj);
}

void drm_gem_close_file(struct drm_file* file) {
    struct drm_gem_object* obj;

    for (u32 id = 1; (obj = idr_get_next(&file->handles, &id)); id++)
        handle_gone(file, obj);

    idr_destroy(&file->handles);
}

int drm_gem_handle_create(struct drm_file* file, struct drm_gem_object* obj, u32* handle) {
    mutex_lock(&obj->dev->object_lock);
    obj->handle_count++;
    mutex_unlock(&obj->dev->object_lock);
    drm_gem_object_get(obj);

    int error = obj->funcs->open ? obj->funcs->open(obj, file) : 0;

    if (error) {
        mutex_lock(&obj->dev->object_lock);
        obj->handle_count--;
        mutex_unlock(&obj->dev->object_lock);
        drm_gem_object_put(obj);
        return error;
    }

    // From here on, a program can guess the number and close it
    mutex_lock(&file->handles_lock);
    int id = idr_alloc(&file->handles, obj);
    mutex_unlock(&file->handles_lock);

    if (id < 0) {
        handle_gone(file, obj);
        return id;
    }

    *handle = id;

    return 0;
}

int drm_gem_handle_delete(struct drm_file* file, u32 handle) {
    mutex_lock(&file->handles_lock);
    struct drm_gem_object* obj = idr_remove(&file->handles, handle);
    mutex_unlock(&file->handles_lock);

    if (!obj) return -EINVAL;

    handle_gone(file, obj);

    return 0;
}

struct drm_gem_object* drm_gem_object_lookup(struct drm_file* file, u32 handle) {
    mutex_lock(&file->handles_lock);

    struct drm_gem_object* obj = idr_find(&file->handles, handle);

    if (obj)
        drm_gem_object_get(obj);

    mutex_unlock(&file->handles_lock);

    return obj;
}

// A handle that the file has already for an object, or for one that was imported from `buf`
static u32 find_handle(struct drm_file* file, const struct drm_gem_object* obj, const struct dma_buf* buf) {
    struct drm_gem_object* one;
    u32 found = 0;

    mutex_lock(&file->handles_lock);

    for (u32 id = 1; !found && (one = idr_get_next(&file->handles, &id)); id++) {
        if (one == obj || (buf && one->import == buf))
            found = id;
    }

    mutex_unlock(&file->handles_lock);

    return found;
}

int drm_gem_close_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    (void)dev;

    return drm_gem_handle_delete(file, ((struct drm_gem_close*)data)->handle);
}

int drm_gem_flink_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_gem_flink* args = data;
    struct drm_gem_object* obj = drm_gem_object_lookup(file, args->handle);
    int error = 0;

    if (!obj) return -ENOENT;

    mutex_lock(&dev->object_lock);

    // The handle can have been closed in the meantime
    if (!obj->handle_count)
        error = -ENOENT;
    else if (!obj->name) {
        error = idr_alloc(&dev->name_idr, obj);

        if (error > 0) {
            obj->name = error;
            error = 0;
        }
    }

    args->name = obj->name;
    mutex_unlock(&dev->object_lock);
    drm_gem_object_put(obj);

    return error;
}

int drm_gem_open_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_gem_open* args = data;

    mutex_lock(&dev->object_lock);

    struct drm_gem_object* obj = idr_find(&dev->name_idr, args->name);

    if (obj)
        drm_gem_object_get(obj);

    mutex_unlock(&dev->object_lock);

    if (!obj) return -ENOENT;

    int error = drm_gem_handle_create(file, obj, &args->handle);

    args->size = obj->size;
    drm_gem_object_put(obj);

    return error;
}

// Mapping ------------------------------------------------------------------------------------------

int drm_gem_create_mmap_offset(struct drm_gem_object* obj, u64* offset) {
    int error = 0;

    mutex_lock(&obj->dev->object_lock);

    if (!obj->map_id) {
        error = idr_alloc(&obj->dev->map_idr, obj);

        if (error > 0) {
            obj->map_id = error;
            error = 0;
        }
    }

    *offset = obj->map_id * MAP_AREA;
    mutex_unlock(&obj->dev->object_lock);

    return error;
}

static void mapping_release(struct inode* inode, struct file* file) {
    (void)inode;
    drm_gem_object_put(file->private_data);
}

static int mapping_get_page(struct file* file, u64 index, u64* phys) {
    struct drm_gem_object* obj = file->private_data;

    if (index >= drm_gem_page_count(obj)) return -EIO;

    *phys = obj->pages[index];
    pmm_get_page((void*)*phys);

    return 0;
}

static int mapping_device_page(struct file* file, off_t offset, u64* phys) {
    struct drm_gem_object* obj = file->private_data;

    if ((u64)offset >= obj->size) return -EIO;

    *phys = obj->funcs->page(obj, offset / PAGE_SIZE);

    return *phys ? 0 : -EIO;
}

static const struct file_operations mapping_fops = { .release = mapping_release, .get_page = mapping_get_page };
static const struct file_operations device_fops = { .release = mapping_release, .mmap = mapping_device_page };

int drm_gem_mmap_file(struct file* filp, off_t* offset, u64 length, u64 flags, struct file** out) {
    struct drm_file* file = filp->private_data;
    struct drm_device* dev = file->dev;
    char name[48];

    if (__atomic_load_n(&dev->unplugged, __ATOMIC_ACQUIRE)) return -ENODEV;

    mutex_lock(&dev->object_lock);

    struct drm_gem_object* obj = idr_find(&dev->map_idr, *offset / MAP_AREA);

    // The last reference can just be gone, and then it waits for the lock to remove the number
    u32 count = obj ? __atomic_load_n(&obj->count, __ATOMIC_RELAXED) : 0;

    while (count && !__atomic_compare_exchange_n(&obj->count, &count, count + 1, false, __ATOMIC_ACQUIRE,
                                                 __ATOMIC_RELAXED)) { }

    mutex_unlock(&dev->object_lock);

    if (!count) return -EINVAL;

    // Only for those who have it, not for everybody who guesses the number
    int error = !find_handle(file, obj, NULL) ? -EACCES : 0;

    if (!error && (*offset % MAP_AREA || length > obj->size || !(flags & VM_SHARED)))
        error = -EINVAL;

    if (!error) {
        snprintf(name, sizeof(name), "/dev/dri/%s%d", file->minor == DRM_MINOR_RENDER ? "renderD" : "card",
                 dev->index + (file->minor == DRM_MINOR_RENDER ? 128 : 0));
        *out = anon_inode_getfile(name, obj->pages ? &mapping_fops : &device_fops, obj, O_RDWR);

        if (!*out)
            error = -ENOMEM;
    }

    if (error)
        drm_gem_object_put(obj);

    *offset = 0;

    return error;
}

// Simple buffers --------------------------------------------------------------------------------------

int drm_mode_create_dumb_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_mode_create_dumb* args = data;

    if (!dev->driver->dumb_create) return -ENOSYS;
    if (!args->width || !args->height || !args->bpp) return -EINVAL;

    // So that the driver can multiply without looking
    if (args->bpp > 0xFFFFFFF8) return -EINVAL;

    u32 cpp = (args->bpp + 7) / 8;

    if (cpp > 0xFFFFFFFF / args->width || cpp * args->width > 0xFFFFFFFF / args->height) return -EINVAL;
    if ((u64)(cpp * args->width) * args->height > 0xFFFFFFFF - PAGE_SIZE) return -EINVAL;

    args->handle = args->pitch = 0;
    args->size = 0;

    return dev->driver->dumb_create(file, dev, args);
}

int drm_mode_map_dumb_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_mode_map_dumb* args = data;

    if (!dev->driver->dumb_create) return -ENOSYS;

    struct drm_gem_object* obj = drm_gem_object_lookup(file, args->handle);

    if (!obj) return -ENOENT;

    // Somebody else decides how it is used
    int error = obj->import ? -EINVAL : drm_gem_create_mmap_offset(obj, &args->offset);

    drm_gem_object_put(obj);

    return error;
}

int drm_mode_destroy_dumb_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    if (!dev->driver->dumb_create) return -ENOSYS;

    return drm_gem_handle_delete(file, ((struct drm_mode_destroy_dumb*)data)->handle);
}

// Sharing ------------------------------------------------------------------------------------------------

static const u64* gem_dmabuf_pages(struct dma_buf* buf) {
    return ((struct drm_gem_object*)buf->priv)->pages;
}

static void gem_dmabuf_release(struct dma_buf* buf) {
    struct drm_gem_object* obj = buf->priv;
    struct drm_device* dev = obj->dev;

    mutex_lock(&dev->object_lock);

    if (obj->dma_buf == buf)
        obj->dma_buf = NULL;

    mutex_unlock(&dev->object_lock);
    drm_gem_object_put(obj);
    drm_dev_put(dev);
}

static const struct dma_buf_ops gem_dmabuf_ops = { .pages = gem_dmabuf_pages, .release = gem_dmabuf_release };

// The one that exists for an object, with a reference
static struct dma_buf* get_existing(struct drm_gem_object* obj) {
    struct dma_buf* buf = obj->dma_buf;
    u32 count = buf ? __atomic_load_n(&buf->file->count, __ATOMIC_RELAXED) : 0;

    // Without references, it is just on its way to gem_dmabuf_release()
    while (count && !__atomic_compare_exchange_n(&buf->file->count, &count, count + 1, false, __ATOMIC_ACQUIRE,
                                                 __ATOMIC_RELAXED)) { }

    return count ? buf : NULL;
}

static struct dma_buf* export_object(struct drm_gem_object* obj, u32 flags) {
    struct drm_device* dev = obj->dev;

    if (obj->import) {
        get_dma_buf(obj->import);
        return obj->import;
    }

    mutex_lock(&dev->object_lock);

    struct dma_buf* buf = get_existing(obj);

    if (!buf) {
        buf = dma_buf_export(&gem_dmabuf_ops, dev->driver->name, obj->size, obj->resv, obj, flags);

        if (buf) {
            obj->dma_buf = buf;
            drm_gem_object_get(obj);
            drm_dev_get(dev);
        }
    }

    mutex_unlock(&dev->object_lock);

    return buf;
}

int drm_prime_handle_to_fd_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_prime_handle* args = data;

    (void)dev;

    if (args->flags & ~(u32)(DRM_CLOEXEC | DRM_RDWR)) return -EINVAL;

    struct drm_gem_object* obj = drm_gem_object_lookup(file, args->handle);

    if (!obj) return -ENOENT;

    struct dma_buf* buf = export_object(obj, args->flags);

    drm_gem_object_put(obj);

    if (!buf) return -ENOMEM;

    int fd = dma_buf_fd(buf, args->flags);

    if (fd < 0) {
        dma_buf_put(buf);
        return fd;
    }

    args->fd = fd;

    return 0;
}

int drm_prime_fd_to_handle_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_prime_handle* args = data;
    struct dma_buf* buf = dma_buf_get(args->fd);

    if (IS_ERR(buf)) return PTR_ERR(buf);

    // One of our own needs no second object, and nothing a second handle in the same file
    struct drm_gem_object* obj = NULL;
    int error = 0;

    if (buf->ops == &gem_dmabuf_ops && ((struct drm_gem_object*)buf->priv)->dev == dev)
        obj = drm_gem_object_get(buf->priv);

    args->handle = find_handle(file, obj, buf);

    if (!args->handle && !obj) {
        obj = dev->driver->gem_prime_import ? dev->driver->gem_prime_import(dev, buf) : ERR_PTR(-EOPNOTSUPP);

        if (IS_ERR(obj)) {
            error = PTR_ERR(obj);
            obj = NULL;
        }
    }

    if (!error && !args->handle)
        error = drm_gem_handle_create(file, obj, &args->handle);

    drm_gem_object_put(obj);
    dma_buf_put(buf);

    return error;
}

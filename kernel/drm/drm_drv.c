#include "internal.h"
#include <nucleus/fs/seq_file.h>
#include <nucleus/init.h>
#include <nucleus/net/netlink.h>
#include <nucleus/proc/sched.h>
#include <nucleus/time/timer.h>

// Cards, their files, and who may use them

#define MAX_DEVICES  64
#define RENDER_MINOR 128            // the first one
#define EVENT_SPACE  4096           // bytes for events that nobody has read, for each file

static mutex_t devices_lock = MUTEX_INIT;
static struct drm_device* devices[MAX_DEVICES];

static usize drm_uevent(struct device* dev, char* buf, usize size) {
    return uevent_add(buf, 0, size, "DEVTYPE=%s", dev->devt ? "drm_minor" : "drm_connector");
}

struct device_class drm_class = { .name = "drm", .mode = 0660, .uevent = drm_uevent };

// Devices ---------------------------------------------------------------------------------

int drm_dev_init(struct drm_device* dev, const struct drm_driver* driver, struct device* parent) {
    dev->driver = driver;
    dev->parent = parent ? get_device(parent) : NULL;
    dev->count = 1;
    dev->index = -1;
    snprintf(dev->unique, sizeof(dev->unique), "%s", parent ? parent->name : driver->name);
    init_waitqueue_head(&dev->users_wait);
    mutex_init(&dev->file_mutex);
    mutex_init(&dev->master_mutex);
    mutex_init(&dev->object_lock);
    lock_init(&dev->event_lock);
    INIT_LIST_HEAD(&dev->files);
    idr_init(&dev->map_idr);
    idr_init(&dev->name_idr);

    return 0;
}

void drm_dev_get(struct drm_device* dev) {
    __atomic_add_fetch(&dev->count, 1, __ATOMIC_RELAXED);
}

void drm_dev_put(struct drm_device* dev) {
    if (!dev || __atomic_sub_fetch(&dev->count, 1, __ATOMIC_ACQ_REL)) return;

    struct device* parent = dev->parent;

    idr_destroy(&dev->map_idr);
    idr_destroy(&dev->name_idr);
    dev->driver->release(dev);
    put_device(parent);
}

bool drm_dev_enter(struct drm_device* dev) {
    __atomic_add_fetch(&dev->users, 1, __ATOMIC_SEQ_CST);

    if (!__atomic_load_n(&dev->unplugged, __ATOMIC_SEQ_CST)) return true;

    drm_dev_exit(dev);

    return false;
}

void drm_dev_exit(struct drm_device* dev) {
    if (!__atomic_sub_fetch(&dev->users, 1, __ATOMIC_SEQ_CST) && __atomic_load_n(&dev->unplugged, __ATOMIC_SEQ_CST))
        wake_up_all(&dev->users_wait);
}

static void minor_release(struct device* minor) {
    kfree((void*)minor->devnode);
    kfree(minor);
}

static struct device* create_minor(struct drm_device* dev, enum drm_minor_type type) {
    int number = dev->index + (type == DRM_MINOR_RENDER ? RENDER_MINOR : 0);
    struct device* minor = kzalloc(sizeof(*minor));
    char* path = kmalloc(32);

    if (!minor || !path) goto failed;

    snprintf(minor->name, sizeof(minor->name), type == DRM_MINOR_RENDER ? "renderD%d" : "card%d", number);
    snprintf(path, 32, "dri/%s", minor->name);
    minor->devnode = path;
    minor->cls = &drm_class;
    minor->parent = dev->parent;
    minor->devt = MKDEV(DRM_MAJOR, number);
    minor->mode = type == DRM_MINOR_RENDER ? 0666 : 0660;
    minor->driver_data = dev;
    minor->release = minor_release;
    device_initialize(minor);

    if (!device_add(minor)) return minor;

    put_device(minor);

    return NULL;

failed:
    kfree(path);
    kfree(minor);

    return NULL;
}

static ssize_t version_show(struct kobject* kobj, const struct kobj_attribute* attr, char* buf) {
    (void)kobj;
    (void)attr;

    return sysfs_emit(buf, "drm 1.1.0 20060810\n");
}

static const struct kobj_attribute version_attr = __ATTR_RO(version);

int drm_dev_register(struct drm_device* dev) {
    mutex_lock(&devices_lock);

    for (int i = 0; dev->index < 0 && i < MAX_DEVICES; i++) {
        if (!devices[i])
            dev->index = i;
    }

    if (dev->index >= 0)
        devices[dev->index] = dev;

    mutex_unlock(&devices_lock);

    if (dev->index < 0) return -ENOSPC;

    int error = -ENOMEM;

    dev->registered = true;
    dev->minors[DRM_MINOR_PRIMARY] = create_minor(dev, DRM_MINOR_PRIMARY);

    if (!dev->minors[DRM_MINOR_PRIMARY]) goto failed;

    if (drm_core_check_feature(dev, DRIVER_RENDER)) {
        dev->minors[DRM_MINOR_RENDER] = create_minor(dev, DRM_MINOR_RENDER);

        if (!dev->minors[DRM_MINOR_RENDER]) goto failed;
    }

    static bool has_version;

    if (!__atomic_exchange_n(&has_version, true, __ATOMIC_ACQ_REL))
        sysfs_create_file(drm_class.dir, &version_attr.attr);

    if (drm_core_check_feature(dev, DRIVER_MODESET)) {
        error = drm_connector_register_all(dev);

        if (error) goto failed;
    }

    pr_info("drm: card%d: %s %d.%d.%d for %s\n", dev->index, dev->driver->name, dev->driver->major,
            dev->driver->minor, dev->driver->patchlevel, dev->unique);

    return 0;

failed:
    drm_dev_unplug(dev);

    return error;
}

void drm_dev_unplug(struct drm_device* dev) {
    if (!dev->registered) return;

    dev->registered = false;
    drm_fbdev_remove(dev);

    if (drm_core_check_feature(dev, DRIVER_MODESET))
        drm_connector_unregister_all(dev);

    mutex_lock(&devices_lock);
    devices[dev->index] = NULL;
    mutex_unlock(&devices_lock);

    for (int i = 0; i < DRM_MINOR_COUNT; i++) {
        if (dev->minors[i])
            device_unregister(dev->minors[i]);

        dev->minors[i] = NULL;
    }

    __atomic_store_n(&dev->unplugged, true, __ATOMIC_SEQ_CST);
    wait_event(dev->users_wait, !__atomic_load_n(&dev->users, __ATOMIC_SEQ_CST));
    drm_vblank_device_gone(dev);
}

void drm_sysfs_hotplug_event(struct drm_device* dev) {
#ifdef CONFIG_NETLINK
    static const char lines[] = "HOTPLUG=1";
    struct device* minor = dev->minors[DRM_MINOR_PRIMARY];

    if (minor)
        kobject_uevent_env(minor, "change", lines, sizeof(lines));
#else
    (void)dev;
#endif
}

// The master ------------------------------------------------------------------------------

struct drm_master* drm_master_get(struct drm_master* master) {
    if (master)
        __atomic_add_fetch(&master->count, 1, __ATOMIC_RELAXED);

    return master;
}

void drm_master_put(struct drm_master* master) {
    if (!master || __atomic_sub_fetch(&master->count, 1, __ATOMIC_ACQ_REL)) return;

    idr_destroy(&master->magics);
    kfree(master);
}

static bool is_current_master_locked(const struct drm_file* file) {
    return file->is_master && file->master == file->dev->master;
}

bool drm_is_current_master(struct drm_file* file) {
    mutex_lock(&file->dev->master_mutex);
    bool result = is_current_master_locked(file);
    mutex_unlock(&file->dev->master_mutex);

    return result;
}

bool drm_master_is_set(struct drm_device* dev) {
    return __atomic_load_n(&dev->master, __ATOMIC_ACQUIRE);
}

static void set_master(struct drm_device* dev, struct drm_file* file) {
    file->was_master = true;
    __atomic_store_n(&dev->master, drm_master_get(file->master), __ATOMIC_RELEASE);
}

// The file becomes a master of its own
static int new_set_master(struct drm_device* dev, struct drm_file* file) {
    struct drm_master* master = kzalloc(sizeof(*master));

    if (!master) return -ENOMEM;

    master->count = 1;
    master->dev = dev;
    drm_master_put(file->master);
    file->master = master;
    file->is_master = true;
    file->authenticated = true;
    set_master(dev, file);

    return 0;
}

static void drop_master(struct drm_device* dev) {
    struct drm_master* master = dev->master;

    __atomic_store_n(&dev->master, NULL, __ATOMIC_RELEASE);
    drm_master_put(master);
}

static int check_master_permission(struct drm_file* file) {
    // Who was the master before can become it again, but only the same process: it may have
    // given the file away
    if (file->was_master && file->pid == current->tgid) return 0;

    return capable(CAP_SYS_ADMIN) ? 0 : -EACCES;
}

int drm_setmaster_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    (void)data;
    mutex_lock(&dev->master_mutex);

    int error = check_master_permission(file);

    if (!error && !is_current_master_locked(file)) {
        if (dev->master)
            error = -EBUSY;
        else if (!file->is_master)
            error = new_set_master(dev, file);
        else
            set_master(dev, file);
    }

    mutex_unlock(&dev->master_mutex);

    return error;
}

int drm_dropmaster_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    (void)data;
    mutex_lock(&dev->master_mutex);

    int error = check_master_permission(file);

    if (!error && !is_current_master_locked(file))
        error = -EINVAL;
    if (!error)
        drop_master(dev);

    mutex_unlock(&dev->master_mutex);

    return error;
}

// A program asks the master for its trust: it gets a number here, sends it to the master by
// other means, and the master gives it back.
int drm_getmagic(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_auth* auth = data;
    int error = 0;

    mutex_lock(&dev->master_mutex);

    if (!file->magic) {
        error = file->master ? idr_alloc(&file->master->magics, file) : -EINVAL;

        if (error > 0) {
            file->magic = error;
            error = 0;
        }
    }

    auth->magic = file->magic;
    mutex_unlock(&dev->master_mutex);

    return error;
}

int drm_authmagic(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_auth* auth = data;

    mutex_lock(&dev->master_mutex);

    struct drm_file* other = idr_find(&file->master->magics, auth->magic);

    if (other) {
        other->authenticated = true;
        other->magic = 0;
        idr_remove(&file->master->magics, auth->magic);
    }

    mutex_unlock(&dev->master_mutex);

    return other ? 0 : -EINVAL;
}

static int master_open(struct drm_device* dev, struct drm_file* file) {
    int error = 0;

    mutex_lock(&dev->master_mutex);

    if (dev->master)
        file->master = drm_master_get(dev->master);
    else
        error = new_set_master(dev, file);

    mutex_unlock(&dev->master_mutex);

    return error;
}

static void master_release(struct drm_device* dev, struct drm_file* file) {
    mutex_lock(&dev->master_mutex);

    bool current_one = is_current_master_locked(file);

    if (file->magic)
        idr_remove(&file->master->magics, file->magic);
    if (current_one)
        drop_master(dev);

    drm_master_put(file->master);
    mutex_unlock(&dev->master_mutex);

    // The console gets the screen back
    if (current_one)
        drm_fbdev_restore(dev);
}

// Events ----------------------------------------------------------------------------------

int drm_event_reserve_init(struct drm_file* file, struct drm_pending_event* event, struct drm_event* data) {
    struct drm_device* dev = file->dev;
    u64 flags = lock_acquire_irqsave(&dev->event_lock);
    int error = file->event_space < data->length ? -ENOMEM : 0;

    if (!error) {
        file->event_space -= data->length;
        event->event = data;
        event->file = file;
        INIT_LIST_HEAD(&event->link);
        list_add(&event->pending_link, &file->pending_events);
    }

    lock_release_irqrestore(&dev->event_lock, flags);

    return error;
}

static void free_event(struct drm_pending_event* event) {
    dma_fence_put(event->fence);
    drm_crtc_commit_put(event->commit);
    kfree(event);
}

void drm_event_cancel_free(struct drm_device* dev, struct drm_pending_event* event) {
    u64 flags = lock_acquire_irqsave(&dev->event_lock);

    if (event->file) {
        event->file->event_space += event->event->length;
        list_del(&event->pending_link);
    }

    lock_release_irqrestore(&dev->event_lock, flags);

    // Others may have the fence already
    if (event->fence) {
        event->fence->error = -ECANCELED;
        dma_fence_signal(event->fence);
    }

    free_event(event);
}

void drm_send_event_locked(struct drm_device* dev, struct drm_pending_event* event, i64 timestamp) {
    if (event->commit)
        drm_crtc_commit_flip_done(dev, event->commit);
    if (event->fence)
        dma_fence_signal_timestamp(event->fence, timestamp);

    drm_crtc_commit_put(event->commit);
    dma_fence_put(event->fence);
    event->commit = NULL;
    event->fence = NULL;

    if (!event->file) {
        kfree(event);
        return;
    }

    list_del(&event->pending_link);
    list_add_tail(&event->link, &event->file->events);
    wake_up_poll(&event->file->event_wait, POLLIN | POLLRDNORM);
}

static void release_events(struct drm_file* file) {
    struct drm_device* dev = file->dev;
    u64 flags = lock_acquire_irqsave(&dev->event_lock);

    // Those that were not sent yet are freed by the one who sends them
    while (!list_empty(&file->pending_events)) {
        struct drm_pending_event* event = list_entry(file->pending_events.next, struct drm_pending_event, pending_link);

        list_del(&event->pending_link);
        event->file = NULL;
    }

    while (!list_empty(&file->events)) {
        struct drm_pending_event* event = list_entry(file->events.next, struct drm_pending_event, link);

        list_del(&event->link);
        kfree(event);
    }

    lock_release_irqrestore(&dev->event_lock, flags);
}

static bool has_events(struct drm_file* file) {
    u64 flags = lock_acquire_irqsave(&file->dev->event_lock);
    bool result = !list_empty(&file->events);

    lock_release_irqrestore(&file->dev->event_lock, flags);

    return result;
}

static ssize_t drm_read(struct file* filp, void* buf, usize count, off_t* pos) {
    struct drm_file* file = filp->private_data;
    struct drm_device* dev = file->dev;
    ssize_t done = 0;

    (void)pos;
    mutex_lock(&file->event_read_lock);

    for (;;) {
        u64 flags = lock_acquire_irqsave(&dev->event_lock);
        struct drm_pending_event* event = NULL;

        if (!list_empty(&file->events)) {
            event = list_entry(file->events.next, struct drm_pending_event, link);

            // Only whole ones
            if (event->event->length > count - done) {
                lock_release_irqrestore(&dev->event_lock, flags);
                break;
            }

            list_del(&event->link);
            file->event_space += event->event->length;
        }

        lock_release_irqrestore(&dev->event_lock, flags);

        if (event) {
            memcpy((u8*)buf + done, event->event, event->event->length);
            done += event->event->length;
            kfree(event);
            continue;
        }

        if (done) break;

        if (filp->flags & O_NONBLOCK) {
            done = -EAGAIN;
            break;
        }

        mutex_unlock(&file->event_read_lock);
        done = wait_event_interruptible(file->event_wait, has_events(file));

        if (done) return done;

        mutex_lock(&file->event_read_lock);
    }

    mutex_unlock(&file->event_read_lock);

    return done;
}

static short drm_poll(struct file* filp, poll_table_t* table) {
    struct drm_file* file = filp->private_data;

    poll_wait(filp, &file->event_wait, table);

    return has_events(file) ? POLLIN | POLLRDNORM : 0;
}

// Files -------------------------------------------------------------------------------------

void drm_file_free(struct drm_file* file) {
    struct drm_device* dev = file->dev;

    release_events(file);

    if (drm_core_check_feature(dev, DRIVER_MODESET))
        drm_fb_close_file(file);

    drm_syncobj_close_file(file);
    drm_gem_close_file(file);

    if (file->minor == DRM_MINOR_PRIMARY)
        master_release(dev, file);
    if (dev->driver->postclose)
        dev->driver->postclose(dev, file);

    // A driver could have sent some until here
    release_events(file);
    kfree(file);
    drm_dev_put(dev);
}

struct drm_file* drm_file_alloc(struct drm_device* dev, enum drm_minor_type type) {
    static u64 last_id;
    struct drm_file* file = kzalloc(sizeof(*file));

    if (!file) return ERR_PTR(-ENOMEM);

    file->dev = dev;
    file->minor = type;
    file->pid = current->tgid;
    file->uid = current->cred.euid;
    file->client_id = __atomic_add_fetch(&last_id, 1, __ATOMIC_RELAXED);
    file->authenticated = capable(CAP_SYS_ADMIN);
    file->event_space = EVENT_SPACE;
    INIT_LIST_HEAD(&file->node);
    INIT_LIST_HEAD(&file->fbs);
    INIT_LIST_HEAD(&file->blobs);
    INIT_LIST_HEAD(&file->pending_events);
    INIT_LIST_HEAD(&file->events);
    init_waitqueue_head(&file->event_wait);
    mutex_init(&file->event_read_lock);
    drm_gem_open_file(file);
    drm_syncobj_open_file(file);

    int error = dev->driver->open ? dev->driver->open(dev, file) : 0;

    if (error) {
        kfree(file);
        return ERR_PTR(error);
    }

    drm_dev_get(dev);

    return file;
}

static int drm_open(struct inode* inode, struct file* filp) {
    u32 number = MINOR(inode->rdev);
    enum drm_minor_type type = number >= RENDER_MINOR ? DRM_MINOR_RENDER : DRM_MINOR_PRIMARY;
    u32 index = type == DRM_MINOR_RENDER ? number - RENDER_MINOR : number;
    struct drm_device* dev = NULL;

    mutex_lock(&devices_lock);

    if (index < MAX_DEVICES)
        dev = devices[index];
    if (dev && type == DRM_MINOR_RENDER && !drm_core_check_feature(dev, DRIVER_RENDER))
        dev = NULL;
    if (dev)
        drm_dev_get(dev);

    mutex_unlock(&devices_lock);

    if (!dev) return -ENODEV;

    struct drm_file* file = drm_file_alloc(dev, type);

    drm_dev_put(dev);

    if (IS_ERR(file)) return PTR_ERR(file);

    int error = 0;

    if (type == DRM_MINOR_PRIMARY)
        error = master_open(dev, file);

    if (error) {
        drm_file_free(file);
        return error;
    }

    mutex_lock(&dev->file_mutex);
    list_add_tail(&file->node, &dev->files);
    dev->open_count++;
    mutex_unlock(&dev->file_mutex);
    filp->private_data = file;

    return 0;
}

static void drm_release(struct inode* inode, struct file* filp) {
    struct drm_file* file = filp->private_data;
    struct drm_device* dev = file->dev;

    (void)inode;
    mutex_lock(&dev->file_mutex);
    list_del(&file->node);
    dev->open_count--;
    mutex_unlock(&dev->file_mutex);
    drm_file_free(file);
}

static void drm_show_fdinfo(struct seq_file* m, struct file* filp) {
    struct drm_file* file = filp->private_data;

    seq_printf(m, "drm-driver:\t%s\ndrm-client-id:\t%llu\n", file->dev->driver->name, file->client_id);

    if (file->client_name[0])
        seq_printf(m, "drm-client-name:\t%s\n", file->client_name);
}

static const struct file_operations drm_fops = {
    .open = drm_open, .release = drm_release, .read = drm_read, .poll = drm_poll, .ioctl = drm_ioctl,
    .mmap_file = drm_gem_mmap_file, .show_fdinfo = drm_show_fdinfo,
};

static int drm_init(void) {
    int error = register_chrdev(DRM_MAJOR, "drm", &drm_fops, NULL);

    return error < 0 ? error : 0;
}

subsys_initcall(drm_init);

#include "internal.h"

// Hosts and devices, and how they appear in /sys:
// CONTROLLER/host0/target0:0:0/0:0:0:0/block/sda

static int next_host = 0;

// Files ---------------------------------------------------------------------------------

#define SCSI_ATTR(name, format, value)                                                          \
    static ssize_t name##_show(struct device* dev, const struct device_attribute* attr, char* buf) { \
        struct scsi_device* sdev = to_scsi_device(dev);                                         \
        (void)attr;                                                                             \
        (void)sdev;                                                                             \
        return sysfs_emit(buf, format "\n", value);                                             \
    }                                                                                           \
    DEVICE_ATTR_RO(name)

SCSI_ATTR(vendor, "%-8s", sdev->vendor);
SCSI_ATTR(model, "%-16s", sdev->model);
SCSI_ATTR(rev, "%-4s", sdev->rev);
SCSI_ATTR(type, "%d", sdev->type);
SCSI_ATTR(scsi_level, "%d", sdev->level);
SCSI_ATTR(state, "%s", "running");
SCSI_ATTR(queue_depth, "%d", sdev->queue_depth);

static ssize_t delete_store(struct device* dev, const struct device_attribute* attr, const char* buf, usize count) {
    struct scsi_device* sdev = to_scsi_device(dev);
    struct scsi_host* host = sdev->host;

    (void)buf;

    // Removing the file waits until nobody uses it, which would be us
    get_device(dev);

    struct sysfs_node* node = sysfs_break_active_protection(&dev->kobj, &attr->attr);

    if (host->ops->remove)
        host->ops->remove(sdev);
    else
        scsi_remove_device(sdev);

    sysfs_unbreak_active_protection(node);
    put_device(dev);

    return count;
}

DEVICE_ATTR_WO(delete);

static const struct attribute* const scsi_attrs[] = {
    &dev_attr_vendor.attr, &dev_attr_model.attr, &dev_attr_rev.attr, &dev_attr_type.attr, &dev_attr_scsi_level.attr,
    &dev_attr_state.attr, &dev_attr_queue_depth.attr, &dev_attr_delete.attr, NULL
};
ATTRIBUTE_GROUPS(scsi);

// Programs tell from this name that an ATA disk is not a real SCSI disk
static ssize_t proc_name_show(struct device* dev, const struct device_attribute* attr, char* buf) {
    struct scsi_host* host = dev_get_drvdata(dev);

    (void)attr;

    return sysfs_emit(buf, "%s\n", host->ops->name);
}

// "- - -" is usual, for any channel, target and LUN
static ssize_t scan_store(struct device* dev, const struct device_attribute* attr, const char* buf, usize count) {
    struct scsi_host* host = dev_get_drvdata(dev);

    (void)attr;
    (void)buf;

    if (host->ops->scan)
        host->ops->scan(host);
    else if (host->ops->transfer)
        scsi_scan(host);

    return count;
}

DEVICE_ATTR_RO(proc_name);
DEVICE_ATTR_WO(scan);

static const struct attribute* const host_attrs[] = { &dev_attr_proc_name.attr, &dev_attr_scan.attr, NULL };
ATTRIBUTE_GROUPS(host);

static struct device_class host_class = { .name = "scsi_host", .dev_groups = host_groups };

// The bus -------------------------------------------------------------------------------

static bool is_scsi_device(struct device* dev) {
    return dev->groups == scsi_groups;
}

static bool scsi_match(struct device* dev, struct device_driver* drv) {
    struct scsi_driver* driver = container_of(drv, struct scsi_driver, driver);

    if (!is_scsi_device(dev) || to_scsi_device(dev)->emulated) return false;

    return driver->match(to_scsi_device(dev)->type);
}

static usize scsi_uevent(struct device* dev, char* buf, usize size) {
    bool real = is_scsi_device(dev);
    usize pos = uevent_add(buf, 0, size, "DEVTYPE=%s", real ? "scsi_device" :
                           !strncmp(dev->name, "host", 4) ? "scsi_host" : "scsi_target");

    return real ? uevent_add(buf, pos, size, "MODALIAS=scsi:t-0x%02x", to_scsi_device(dev)->type) : pos;
}

static void scsi_shutdown(struct device* dev) {
    if (!is_scsi_device(dev)) return;

    struct scsi_device* sdev = to_scsi_device(dev);

    if (sdev->emulated && sdev->host->ops->shutdown)
        sdev->host->ops->shutdown(sdev);
    else if (dev->driver && dev->driver->shutdown)
        dev->driver->shutdown(dev);
}

static struct bus_type scsi_bus = {
    .name = "scsi", .match = scsi_match, .uevent = scsi_uevent, .shutdown = scsi_shutdown,
};

int scsi_register_driver(struct scsi_driver* driver) {
    driver->driver.bus = &scsi_bus;

    return driver_register(&driver->driver);
}

// Devices -------------------------------------------------------------------------------

static void release_device(struct device* dev) {
    kfree(to_scsi_device(dev));
}

static void release_target(struct device* dev) {
    kfree(dev);
}

struct scsi_device* scsi_alloc_device(struct scsi_host* host, u32 id, u32 lun) {
    struct scsi_device* sdev = kzalloc(sizeof(*sdev));
    if (!sdev) return NULL;

    sdev->host = host;
    sdev->id = id;
    sdev->lun = lun;
    sdev->queue_depth = 1;
    INIT_LIST_HEAD(&sdev->node);
    snprintf(sdev->dev.name, sizeof(sdev->dev.name), "%d:0:%u:%u", host->number, id, lun);
    sdev->dev.bus = &scsi_bus;
    sdev->dev.groups = scsi_groups;
    sdev->dev.release = release_device;

    return sdev;
}

// The device "target" that all LUNs of one ID are below, with a reference
static struct device* get_target(struct scsi_host* host, u32 id) {
    struct scsi_device* other;

    list_for_each_entry(other, &host->devices, node) {
        if (other->id == id) return get_device(other->dev.parent);
    }

    struct device* target = kzalloc(sizeof(*target));
    if (!target) return NULL;

    snprintf(target->name, sizeof(target->name), "target%d:0:%u", host->number, id);
    target->parent = &host->dev;
    target->bus = &scsi_bus;
    target->release = release_target;

    if (!device_register(target)) return get_device(target);

    // Without the reference that adding would have taken
    target->parent = NULL;
    put_device(target);

    return NULL;
}

static void remove_target_if_unused(struct scsi_host* host, struct device* target, u32 id) {
    struct scsi_device* other;

    list_for_each_entry(other, &host->devices, node) {
        if (other->id == id) return;
    }

    device_unregister(target);
}

int scsi_publish_device(struct scsi_device* sdev) {
    struct scsi_host* host = sdev->host;
    struct device* target = get_target(host, sdev->id);

    if (!target) {
        kfree(sdev);
        return -ENOMEM;
    }

    list_add_tail(&sdev->node, &host->devices);
    sdev->dev.parent = target;

    int result = device_register(&sdev->dev);

    if (result) {
        list_del(&sdev->node);
        sdev->dev.parent = NULL;
        remove_target_if_unused(host, target, sdev->id);
        put_device(&sdev->dev);
    }

    put_device(target);

    return result;
}

struct scsi_device* scsi_add_emulated(struct scsi_host* host, u32 id, cstr vendor, cstr model, cstr rev,
                                      int queue_depth) {
    struct scsi_device* sdev = scsi_alloc_device(host, id, 0);
    if (!sdev) return NULL;

    snprintf(sdev->vendor, sizeof(sdev->vendor), "%s", vendor);
    snprintf(sdev->model, sizeof(sdev->model), "%s", model);
    snprintf(sdev->rev, sizeof(sdev->rev), "%s", rev);
    sdev->level = 6;
    sdev->emulated = true;
    sdev->queue_depth = queue_depth;
    mutex_lock(&host->devices_lock);

    int result = scsi_publish_device(sdev);

    mutex_unlock(&host->devices_lock);

    return result ? NULL : sdev;
}

void scsi_remove_device(struct scsi_device* sdev) {
    struct scsi_host* host = sdev->host;

    mutex_lock(&host->devices_lock);

    // Somebody else can have been faster
    if (!list_empty(&sdev->node)) {
        struct device* target = get_device(sdev->dev.parent);
        u32 id = sdev->id;

        list_del(&sdev->node);
        INIT_LIST_HEAD(&sdev->node);
        device_unregister(&sdev->dev);
        remove_target_if_unused(host, target, id);
        put_device(target);
    }

    mutex_unlock(&host->devices_lock);
}

// Hosts ---------------------------------------------------------------------------------

static void release_host(struct device* dev) {
    kfree(to_scsi_host(dev));
}

struct scsi_host* scsi_alloc_host(const struct scsi_host_ops* ops, void* priv) {
    struct scsi_host* host = kzalloc(sizeof(*host));
    if (!host) return NULL;

    host->ops = ops;
    host->priv = priv;
    host->number = __atomic_fetch_add(&next_host, 1, __ATOMIC_RELAXED);
    host->max_sectors = 240;
    mutex_init(&host->lock);
    mutex_init(&host->devices_lock);
    lock_init(&host->queue_lock);
    INIT_LIST_HEAD(&host->devices);
    INIT_LIST_HEAD(&host->queue);
    init_waitqueue_head(&host->wait);
    init_completion(&host->stopped);
    init_completion(&host->scanned);
    snprintf(host->dev.name, sizeof(host->dev.name), "host%d", host->number);
    device_initialize(&host->dev);
    host->dev.bus = &scsi_bus;
    host->dev.release = release_host;
    host->set.ops = &scsi_mq_ops;
    host->set.queue_depth = 1;
    host->set.driver_data = host;
    // transfer() watches the time itself
    host->set.timeout = 3600 * TIMER_HZ;
    blk_mq_init_tag_set(&host->set);

    return host;
}

int scsi_add_host(struct scsi_host* host, struct device* parent) {
    host->dev.parent = parent;

    int result = device_add(&host->dev);

    if (result) {
        host->dev.parent = NULL;
        return result;
    }

    // One for the tree, and one for the caller
    get_device(&host->dev);
    host->class_dev = device_create(&host_class, &host->dev, 0, host, "host%d", host->number);

    if (host->ops->transfer) {
        char name[TASK_COMM_LEN];

        snprintf(name, sizeof(name), "scsi_%d", host->number);
        host->threaded = kernel_thread(scsi_queue_thread, host, name, -1) >= 0;
        result = host->threaded ? 0 : -ENOMEM;
    }

    if (result)
        scsi_remove_host(host);

    return result;
}

void scsi_remove_host(struct scsi_host* host) {
    // After the command that is running, there are no more
    __atomic_store_n(&host->gone, true, __ATOMIC_SEQ_CST);
    mutex_lock(&host->lock);
    mutex_unlock(&host->lock);

    if (host->scanning)
        wait_for_completion(&host->scanned);

    for (;;) {
        mutex_lock(&host->devices_lock);

        struct scsi_device* sdev = list_empty(&host->devices) ? NULL :
                                   list_entry(host->devices.next, struct scsi_device, node);

        if (sdev)
            get_device(&sdev->dev);

        mutex_unlock(&host->devices_lock);

        if (!sdev) break;

        scsi_remove_device(sdev);
        put_device(&sdev->dev);
    }

    if (host->threaded) {
        __atomic_store_n(&host->stopping, true, __ATOMIC_SEQ_CST);
        wake_up_all(&host->wait);
        wait_for_completion(&host->stopped);
    }

    if (host->class_dev)
        device_unregister(host->class_dev);

    device_unregister(&host->dev);
}

static int scsi_init(void) {
    return bus_register(&scsi_bus);
}

subsys_initcall(scsi_init);

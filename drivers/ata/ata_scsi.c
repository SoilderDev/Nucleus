#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/mem/slab.h>
#include "ata.h"

// Linux shows ATA disks as SCSI disks, and programs such as lsblk look for them that
// way: CONTROLLER/ata1/host0/target0:0:0/0:0:0:0/block/sda

struct scsi_device {
    struct device dev;
    char vendor[9], model[17], rev[5];
    int queue_depth;
};

static struct scsi_device* to_scsi(struct device* dev) {
    return container_of(dev, struct scsi_device, dev);
}

#define SCSI_ATTR(name, format, value)                                                          \
    static ssize_t name##_show(struct device* dev, const struct device_attribute* attr, char* buf) { \
        struct scsi_device* sdev = to_scsi(dev);                                                \
        (void)attr;                                                                             \
        (void)sdev;                                                                             \
        return sysfs_emit(buf, format "\n", value);                                             \
    }                                                                                           \
    DEVICE_ATTR_RO(name)

SCSI_ATTR(vendor, "%-8s", sdev->vendor);
SCSI_ATTR(model, "%-16s", sdev->model);
SCSI_ATTR(rev, "%-4s", sdev->rev);
SCSI_ATTR(type, "%d", 0);           // a disk
SCSI_ATTR(scsi_level, "%d", 6);
SCSI_ATTR(state, "%s", "running");
SCSI_ATTR(queue_depth, "%d", sdev->queue_depth);

static const struct attribute* const scsi_attrs[] = {
    &dev_attr_vendor.attr, &dev_attr_model.attr, &dev_attr_rev.attr, &dev_attr_type.attr,
    &dev_attr_scsi_level.attr, &dev_attr_state.attr, &dev_attr_queue_depth.attr, NULL
};
ATTRIBUTE_GROUPS(scsi);

static bool scsi_match(struct device* dev, struct device_driver* drv) {
    (void)dev;
    (void)drv;

    return false;                   // the driver of the controller does it all
}

static usize scsi_uevent(struct device* dev, char* buf, usize size) {
    bool is_disk = dev->groups == scsi_groups;
    usize pos = uevent_add(buf, 0, size, "DEVTYPE=%s", is_disk ? "scsi_device" :
                           !strncmp(dev->name, "host", 4) ? "scsi_host" : "scsi_target");

    return is_disk ? uevent_add(buf, pos, size, "MODALIAS=scsi:t-0x00") : pos;
}

static struct bus_type scsi_bus = { .name = "scsi", .match = scsi_match, .uevent = scsi_uevent };

static void release(struct device* dev) {
    kfree(to_scsi(dev));
}

static struct scsi_device* add(struct device* parent, bool on_bus, cstr fmt, int host, int target) {
    struct scsi_device* sdev = kzalloc(sizeof(*sdev));
    if (!sdev) return NULL;

    snprintf(sdev->dev.name, sizeof(sdev->dev.name), fmt, host, target);
    sdev->dev.parent = parent;
    sdev->dev.bus = on_bus ? &scsi_bus : NULL;
    sdev->dev.release = release;

    return sdev;
}

static struct device* publish(struct scsi_device* sdev) {
    if (!sdev) return NULL;
    if (!device_register(&sdev->dev)) return &sdev->dev;

    put_device(&sdev->dev);

    return NULL;
}

// Programs tell from this name that the disk is not a real SCSI disk
static ssize_t proc_name_show(struct device* dev, const struct device_attribute* attr, char* buf) {
    (void)attr;

    return sysfs_emit(buf, "%s\n", (cstr)dev_get_drvdata(dev));
}

DEVICE_ATTR_RO(proc_name);

static const struct attribute* const host_attrs[] = { &dev_attr_proc_name.attr, NULL };
ATTRIBUTE_GROUPS(host);

static struct device_class host_class = { .name = "scsi_host", .dev_groups = host_groups };

struct device* ata_add_host(struct device* controller, int port, cstr driver) {
    struct device* ata = publish(add(controller, false, "ata%d", port, 0));
    struct device* host = ata ? publish(add(ata, true, "host%d", port - 1, 0)) : NULL;

    if (host)
        device_create(&host_class, host, 0, (void*)driver, "host%d", port - 1);

    return host;
}

struct device* ata_add_scsi_device(struct device* host, const struct ata_disk* disk, int queue_depth, cstr model,
                                   cstr revision) {
    int port = disk->port, number = disk->number;
    struct device* target = host ? publish(add(host, true, "target%d:0:%d", port - 1, number)) : NULL;
    struct scsi_device* sdev = target ? add(target, true, "%d:0:%d:0", port - 1, number) : NULL;

    if (!sdev) return NULL;

    // The end of the revision says more, if it does not fit
    usize length = strlen(revision);

    snprintf(sdev->vendor, sizeof(sdev->vendor), "ATA");
    snprintf(sdev->model, sizeof(sdev->model), "%s", model);
    sdev->queue_depth = queue_depth;
    snprintf(sdev->rev, sizeof(sdev->rev), "%s", length > 4 ? revision + length - 4 : revision);
    sdev->dev.groups = scsi_groups;

    return publish(sdev);
}

static int scsi_init(void) {
    return bus_register(&scsi_bus);
}

subsys_initcall(scsi_init);

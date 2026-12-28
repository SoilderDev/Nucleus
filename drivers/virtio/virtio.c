#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/dev/virtio.h>
#include <nucleus/fs/sysfs.h>

// The bus of virtio devices: brings them and their drivers together

#define VIRTIO_ATTR(name, format, ...)                                                               \
    static ssize_t name##_show(struct device* dev, const struct device_attribute* attr, char* buf) { \
        struct virtio_device* vdev = dev_to_virtio(dev);                                             \
        (void)attr;                                                                                  \
        return sysfs_emit(buf, format "\n", __VA_ARGS__);                                            \
    }                                                                                                \
    DEVICE_ATTR_RO(name)

VIRTIO_ATTR(device, "0x%04x", vdev->device);
VIRTIO_ATTR(vendor, "0x%04x", vdev->vendor);
VIRTIO_ATTR(status, "0x%08x", vdev->config->get_status(vdev));
VIRTIO_ATTR(modalias, "virtio:d%08Xv%08X", vdev->device, vdev->vendor);

// One digit for each, the first one for number 0
static ssize_t features_show(struct device* dev, const struct device_attribute* attr, char* buf) {
    struct virtio_device* vdev = dev_to_virtio(dev);

    (void)attr;

    for (u32 i = 0; i < 64; i++)
        buf[i] = '0' + virtio_has_feature(vdev, i);

    buf[64] = '\n';

    return 65;
}

DEVICE_ATTR_RO(features);

static const struct attribute* const virtio_attrs[] = {
    &dev_attr_device.attr, &dev_attr_vendor.attr, &dev_attr_status.attr, &dev_attr_modalias.attr,
    &dev_attr_features.attr, NULL
};
static const struct attribute_group virtio_group = { .attrs = virtio_attrs };
static const struct attribute_group* const virtio_groups[] = { &virtio_group, NULL };

static struct virtio_driver* to_virtio_driver(struct device_driver* drv) {
    return container_of(drv, struct virtio_driver, driver);
}

static bool virtio_match(struct device* dev, struct device_driver* drv) {
    struct virtio_device* vdev = dev_to_virtio(dev);

    for (const struct virtio_device_id* id = to_virtio_driver(drv)->id_table; id->device; id++) {
        if (id->device == vdev->device && (id->vendor == VIRTIO_ID_ANY || id->vendor == vdev->vendor)) return true;
    }

    return false;
}

static usize virtio_uevent(struct device* dev, char* buf, usize size) {
    struct virtio_device* vdev = dev_to_virtio(dev);

    return uevent_add(buf, 0, size, "MODALIAS=virtio:d%08Xv%08X", vdev->device, vdev->vendor);
}

// So that it does not write into the memory of the next system
static void virtio_shutdown(struct device* dev) {
    struct virtio_device* vdev = dev_to_virtio(dev);

    if (!dev->driver) return;

    __atomic_store_n(&vdev->broken, true, __ATOMIC_RELEASE);
    vdev->config->reset(vdev);
    pr_info("%s: shut down\n", dev->name);
}

static struct bus_type virtio_bus = {
    .name = "virtio", .match = virtio_match, .dev_groups = virtio_groups, .uevent = virtio_uevent,
    .shutdown = virtio_shutdown,
};

static void add_status(struct virtio_device* vdev, u8 status) {
    vdev->config->set_status(vdev, vdev->config->get_status(vdev) | status);
}

// In the order of chapter 3.1.1
static int virtio_probe(struct device* dev) {
    struct virtio_device* vdev = dev_to_virtio(dev);
    struct virtio_driver* drv = to_virtio_driver(dev->driver);
    u64 known = 1ULL << VIRTIO_F_VERSION_1 | 1ULL << VIRTIO_F_ACCESS_PLATFORM;
    int error = -ENODEV;

    vdev->config->reset(vdev);
    add_status(vdev, VIRTIO_CONFIG_S_ACKNOWLEDGE);
    add_status(vdev, VIRTIO_CONFIG_S_DRIVER);

    for (u32 i = 0; i < drv->feature_count; i++)
        known |= 1ULL << drv->feature_table[i];

    vdev->features = vdev->config->get_features(vdev) & known;

    if (!virtio_has_feature(vdev, VIRTIO_F_VERSION_1)) goto failed;

    vdev->config->set_features(vdev, vdev->features);
    add_status(vdev, VIRTIO_CONFIG_S_FEATURES_OK);

    if (!(vdev->config->get_status(vdev) & VIRTIO_CONFIG_S_FEATURES_OK)) {
        pr_err("%s: does not accept the features 0x%llx\n", dev->name, vdev->features);
        goto failed;
    }

    error = drv->probe(vdev);

    if (error) goto failed;

    if (!(vdev->config->get_status(vdev) & VIRTIO_CONFIG_S_DRIVER_OK))
        virtio_device_ready(vdev);

    return 0;

failed:
    add_status(vdev, VIRTIO_CONFIG_S_FAILED);

    return error;
}

static void virtio_remove(struct device* dev) {
    struct virtio_device* vdev = dev_to_virtio(dev);
    struct virtio_driver* drv = to_virtio_driver(dev->driver);

    if (drv->remove)
        drv->remove(vdev);

    vdev->config->reset(vdev);
}

int register_virtio_driver(struct virtio_driver* driver) {
    driver->driver.bus = &virtio_bus;
    driver->driver.probe = virtio_probe;
    driver->driver.remove = virtio_remove;

    return driver_register(&driver->driver);
}

int register_virtio_device(struct virtio_device* vdev) {
    static int last = 0;

    vdev->index = __atomic_fetch_add(&last, 1, __ATOMIC_RELAXED);
    vdev->dev.bus = &virtio_bus;
    snprintf(vdev->dev.name, sizeof(vdev->dev.name), "virtio%d", vdev->index);
    vdev->config->reset(vdev);

    return device_register(&vdev->dev);
}

void unregister_virtio_device(struct virtio_device* vdev) {
    device_unregister(&vdev->dev);
}

void virtio_config_changed(struct virtio_device* vdev) {
    struct device_driver* drv = vdev->dev.driver;

    if (drv && !vdev->broken && to_virtio_driver(drv)->config_changed)
        to_virtio_driver(drv)->config_changed(vdev);
}

static int virtio_init(void) {
    return bus_register(&virtio_bus);
}

subsys_initcall(virtio_init);

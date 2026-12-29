#ifndef _VIRTIO_H
#define _VIRTIO_H

#include <nucleus/dev/device.h>

// Devices that exist only in virtual machines, made to be simple and fast [Virtual I/O
// Device 1.2]. The driver of a transport (such as PCI) finds them and knows how to reach
// them. The driver of the device itself only sees what is here: features, a space with its
// configuration, and queues for buffers.

#define VIRTIO_ID_NET     1
#define VIRTIO_ID_BLOCK   2
#define VIRTIO_ID_GPU     16
#define VIRTIO_ID_SOUND   25
#define VIRTIO_ID_ANY     0xFFFFFFFF

// Status of a device
#define VIRTIO_CONFIG_S_ACKNOWLEDGE 1
#define VIRTIO_CONFIG_S_DRIVER      2
#define VIRTIO_CONFIG_S_DRIVER_OK   4
#define VIRTIO_CONFIG_S_FEATURES_OK 8
#define VIRTIO_CONFIG_S_NEEDS_RESET 0x40
#define VIRTIO_CONFIG_S_FAILED      0x80

// Features of the transport. Those below 24 and above 49 belong to the kind of device.
#define VIRTIO_F_VERSION_1       32
#define VIRTIO_F_ACCESS_PLATFORM 33

struct virtio_device;

// A queue of buffers. The driver has to make sure that only one CPU uses it at a time.
struct virtqueue {
    struct virtio_device* vdev;
    void (*callback)(struct virtqueue* vq);     // in an interrupt: some were used
    cstr name;
    u32 index;
    u32 num_free;                   // how many more pieces fit
    void* transport;                // for the transport
};

// A piece of memory, from kmalloc()
struct virtio_buf {
    void* memory;
    u32 length;
};

struct virtqueue_info {
    cstr name;
    void (*callback)(struct virtqueue* vq);     // NULL: no interrupts
};

struct virtio_config_ops {
    void (*get)(struct virtio_device* vdev, u32 offset, void* buf, u32 length);
    void (*set)(struct virtio_device* vdev, u32 offset, const void* buf, u32 length);
    u8 (*get_status)(struct virtio_device* vdev);
    void (*set_status)(struct virtio_device* vdev, u8 status);
    void (*reset)(struct virtio_device* vdev);  // it uses no memory afterwards
    u64 (*get_features)(struct virtio_device* vdev);
    void (*set_features)(struct virtio_device* vdev, u64 features);
    int (*find_vqs)(struct virtio_device* vdev, u32 count, struct virtqueue** vqs, const struct virtqueue_info* info);
    void (*del_vqs)(struct virtio_device* vdev);
};

struct virtio_device {
    struct device dev;
    u32 device, vendor;             // VIRTIO_ID_*
    int index;
    u64 features;                   // that both sides know
    const struct virtio_config_ops* config;
    void* priv;
    bool broken;                    // it does strange things, and is left alone
};

struct virtio_device_id {
    u32 device, vendor;
};

struct virtio_driver {
    struct device_driver driver;    // the name is enough
    const struct virtio_device_id* id_table;    // up to an entry with zeros
    const u32* feature_table;       // those the driver knows
    u32 feature_count;
    int (*probe)(struct virtio_device* vdev);
    void (*remove)(struct virtio_device* vdev);
    void (*config_changed)(struct virtio_device* vdev);     // in an interrupt
};

int register_virtio_device(struct virtio_device* vdev);     // for transports
void unregister_virtio_device(struct virtio_device* vdev);
void virtio_config_changed(struct virtio_device* vdev);
int register_virtio_driver(struct virtio_driver* driver);

static inline struct virtio_device* dev_to_virtio(struct device* dev) {
    return container_of(dev, struct virtio_device, dev);
}

static inline bool virtio_has_feature(const struct virtio_device* vdev, u32 bit) {
    return vdev->features >> bit & 1;
}

// Reads one member of the configuration
#define virtio_cread(vdev, type, member, out)                                                                      \
    (vdev)->config->get(vdev, __builtin_offsetof(type, member), out, sizeof(((type*)0)->member))

#define virtio_cwrite(vdev, type, member, in)                                                                      \
    (vdev)->config->set(vdev, __builtin_offsetof(type, member), in, sizeof(((type*)0)->member))

// The driver is ready: from now on the device may use the queues
static inline void virtio_device_ready(struct virtio_device* vdev) {
    vdev->config->set_status(vdev, vdev->config->get_status(vdev) | VIRTIO_CONFIG_S_DRIVER_OK);
}

// Queues. Adds `out` pieces for the device to read, and then `in` pieces for it to write.
// `data` comes back from virtqueue_get_buf(). -ENOSPC if there is no room.
int virtqueue_add(struct virtqueue* vq, const struct virtio_buf* bufs, u32 out, u32 in, void* data);
void virtqueue_kick(struct virtqueue* vq);          // tells the device about new ones
void* virtqueue_get_buf(struct virtqueue* vq, u32* length);     // a used one, or NULL
void virtqueue_disable_cb(struct virtqueue* vq);    // only a hint
bool virtqueue_enable_cb(struct virtqueue* vq);     // false: there are used ones already
void* virtqueue_detach_unused_buf(struct virtqueue* vq);        // after a reset
u32 virtqueue_get_vring_size(const struct virtqueue* vq);

// For transports
struct virtqueue* vring_create_virtqueue(struct virtio_device* vdev, u32 index, u32 size,
                                         void (*notify)(struct virtqueue* vq), const struct virtqueue_info* info);
void vring_del_virtqueue(struct virtqueue* vq);
void vring_addresses(const struct virtqueue* vq, u64* desc, u64* driver, u64* device);
void vring_interrupt(struct virtqueue* vq);

#endif // _VIRTIO_H

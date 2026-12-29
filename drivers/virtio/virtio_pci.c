#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/dev/pci.h>
#include <nucleus/dev/virtio.h>
#include <nucleus/irq/irq.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/time/timer.h>

// Virtio devices on the PCI bus, with the interface of version 1. Capabilities say where
// its parts are in the memory of the device. The older one with I/O ports is not supported,
// but devices that have both are.

#define VIRTIO_VENDOR 0x1AF4
#define PCI_CAP_ID_VENDOR 0x09

#define CAP_COMMON 1
#define CAP_NOTIFY 2
#define CAP_ISR    3
#define CAP_DEVICE 4

// The common part
struct virtio_pci_common_cfg {
    u32 device_feature_select, device_feature;
    u32 guest_feature_select, guest_feature;
    u16 msix_config, num_queues;
    u8 device_status, config_generation;
    u16 queue_select, queue_size, queue_msix_vector, queue_enable, queue_notify_off;
    u32 queue_desc_lo, queue_desc_hi, queue_avail_lo, queue_avail_hi, queue_used_lo, queue_used_hi;
};

#define NO_VECTOR 0xFFFF
#define ISR_QUEUE  1
#define ISR_CONFIG 2

#define MAX_QUEUES 8
#define MAX_ENTRIES 256
#define RESET_TIMEOUT 5000          // ms

struct virtio_pci {
    struct virtio_device vdev;
    struct pci_dev* pdev;
    volatile struct virtio_pci_common_cfg* common;
    volatile u8* notify;
    volatile u8* isr;
    volatile u8* device;
    u32 notify_size, device_size, notify_step;
    void* maps[PCI_BARS];
    u32 vectors;                    // 0: a line, which others may use, too
    struct virtqueue* vqs[MAX_QUEUES];
    u32 count;
};

static struct virtio_pci* to_vp(struct virtio_device* vdev) {
    return container_of(vdev, struct virtio_pci, vdev);
}

// Configuration ------------------------------------------------------------------------

static void read_bytes(struct virtio_pci* vp, u32 offset, u8* out, u32 length) {
    // Numbers have to be read at once
    if (length == 2 && !(offset % 2)) {
        *(u16*)out = *(volatile u16*)(vp->device + offset);
    } else if (length == 4 && !(offset % 4)) {
        *(u32*)out = *(volatile u32*)(vp->device + offset);
    } else {
        for (u32 i = 0; i < length; i++)
            out[i] = vp->device[offset + i];
    }
}

static void vp_get(struct virtio_device* vdev, u32 offset, void* buf, u32 length) {
    struct virtio_pci* vp = to_vp(vdev);
    u8 generation;

    memset(buf, 0, length);

    if (offset + length > vp->device_size) return;

    // Until it does not change in between
    do {
        generation = vp->common->config_generation;
        read_bytes(vp, offset, buf, length);
    } while (generation != vp->common->config_generation);
}

static void vp_set(struct virtio_device* vdev, u32 offset, const void* buf, u32 length) {
    struct virtio_pci* vp = to_vp(vdev);

    if (offset + length > vp->device_size) return;

    // Numbers have to be written at once
    if (length == 4)
        *(volatile u32*)(vp->device + offset) = *(const u32*)buf;
    else if (length == 2)
        *(volatile u16*)(vp->device + offset) = *(const u16*)buf;
    else if (length == 1)
        *(volatile u8*)(vp->device + offset) = *(const u8*)buf;
}

static u8 vp_get_status(struct virtio_device* vdev) {
    return to_vp(vdev)->common->device_status;
}

static void vp_set_status(struct virtio_device* vdev, u8 status) {
    to_vp(vdev)->common->device_status = status;
}

static void vp_reset(struct virtio_device* vdev) {
    struct virtio_pci* vp = to_vp(vdev);
    u64 end = timer_ticks() + RESET_TIMEOUT;

    vp->common->device_status = 0;

    while (vp->common->device_status && timer_ticks() < end)
        timer_sleep_ms(1);

    if (vp->common->device_status)
        pr_err("%s: cannot be reset\n", vdev->dev.name);
}

static u64 vp_get_features(struct virtio_device* vdev) {
    volatile struct virtio_pci_common_cfg* common = to_vp(vdev)->common;

    common->device_feature_select = 0;

    u64 features = common->device_feature;

    common->device_feature_select = 1;

    return features | (u64)common->device_feature << 32;
}

static void vp_set_features(struct virtio_device* vdev, u64 features) {
    volatile struct virtio_pci_common_cfg* common = to_vp(vdev)->common;

    common->guest_feature_select = 0;
    common->guest_feature = features;
    common->guest_feature_select = 1;
    common->guest_feature = features >> 32;
}

// Interrupts -----------------------------------------------------------------------------

static void vp_queue_interrupt(interrupt_frame_t* frame, void* ctx) {
    (void)frame;
    vring_interrupt(ctx);
}

static void vp_config_interrupt(interrupt_frame_t* frame, void* ctx) {
    (void)frame;
    virtio_config_changed(&((struct virtio_pci*)ctx)->vdev);
}

// One interrupt for everything
static void vp_shared_interrupt(interrupt_frame_t* frame, void* ctx) {
    struct virtio_pci* vp = ctx;
    // With a line, reading this ends the interrupt
    u8 why = vp->vectors ? ISR_QUEUE | ISR_CONFIG : *vp->isr;

    (void)frame;

    if (why & ISR_CONFIG)
        virtio_config_changed(&vp->vdev);

    for (u32 i = 0; (why & ISR_QUEUE) && i < vp->count; i++) {
        if (vp->vqs[i])
            vring_interrupt(vp->vqs[i]);
    }
}

// Queues ----------------------------------------------------------------------------------

static void vp_notify(struct virtqueue* vq) {
    *(volatile u16*)vq->transport = vq->index;
}

static bool one_each(const struct virtio_pci* vp, u32 count) {
    return vp->vectors > count;
}

static void vp_del_vqs(struct virtio_device* vdev) {
    struct virtio_pci* vp = to_vp(vdev);
    bool separate = one_each(vp, vp->count);

    // The device has been reset, so there are no new interrupts
    if (separate)
        irq_unregister(pci_irq_vector(vp->pdev, 0), vp_config_interrupt, vp);
    else
        irq_unregister(pci_irq_vector(vp->pdev, 0), vp_shared_interrupt, vp);

    for (u32 i = 0; i < vp->count; i++) {
        if (!vp->vqs[i]) continue;
        if (separate && vp->vqs[i]->callback)
            irq_unregister(pci_irq_vector(vp->pdev, i + 1), vp_queue_interrupt, vp->vqs[i]);

        vring_del_virtqueue(vp->vqs[i]);
        vp->vqs[i] = NULL;
    }

    vp->count = 0;
}

static int setup_vq(struct virtio_pci* vp, u32 index, const struct virtqueue_info* info) {
    volatile struct virtio_pci_common_cfg* common = vp->common;
    u64 desc, driver, device;

    common->queue_select = index;

    u32 size = common->queue_size;

    if (!size || (size & (size - 1)) || common->queue_enable) return -ENOENT;

    if (size > MAX_ENTRIES)
        size = MAX_ENTRIES;

    u64 at = (u64)common->queue_notify_off * vp->notify_step;

    if (at + 2 > vp->notify_size) return -EINVAL;

    struct virtqueue* vq = vring_create_virtqueue(&vp->vdev, index, size, vp_notify, info);

    if (!vq) return -ENOMEM;

    vq->transport = (void*)(vp->notify + at);
    vp->vqs[index] = vq;
    vring_addresses(vq, &desc, &driver, &device);
    common->queue_size = size;
    common->queue_desc_lo = desc;
    common->queue_desc_hi = desc >> 32;
    common->queue_avail_lo = driver;
    common->queue_avail_hi = driver >> 32;
    common->queue_used_lo = device;
    common->queue_used_hi = device >> 32;

    if (vp->vectors) {
        bool separate = one_each(vp, vp->count);
        u16 vector = !info->callback ? NO_VECTOR : separate ? index + 1 : 0;

        if (separate && info->callback &&
            !irq_register(pci_irq_vector(vp->pdev, vector), vp_queue_interrupt, vq, vp->vdev.dev.name)) return -EIO;

        common->queue_msix_vector = vector;

        if (common->queue_msix_vector != vector) return -EBUSY;
    }

    common->queue_enable = 1;

    return 0;
}

static int vp_find_vqs(struct virtio_device* vdev, u32 count, struct virtqueue** vqs, const struct virtqueue_info* info) {
    struct virtio_pci* vp = to_vp(vdev);

    if (count > MAX_QUEUES || count > vp->common->num_queues) return -ENOENT;

    vp->count = count;

    bool separate = one_each(vp, count);
    int error = irq_register(pci_irq_vector(vp->pdev, 0), separate ? vp_config_interrupt : vp_shared_interrupt, vp,
                             vdev->dev.name) ? 0 : -EIO;

    if (error) {
        vp->count = 0;
        return error;
    }

    if (vp->vectors) {
        vp->common->msix_config = 0;

        if (vp->common->msix_config)
            error = -EBUSY;
    }

    for (u32 i = 0; i < count && !error; i++) {
        error = setup_vq(vp, i, &info[i]);
        vqs[i] = vp->vqs[i];
    }

    if (error) {
        vp_reset(vdev);
        vp_del_vqs(vdev);
    }

    return error;
}

static const struct virtio_config_ops vp_config_ops = {
    .get = vp_get, .set = vp_set, .get_status = vp_get_status, .set_status = vp_set_status, .reset = vp_reset,
    .get_features = vp_get_features, .set_features = vp_set_features, .find_vqs = vp_find_vqs, .del_vqs = vp_del_vqs,
};

// Finding devices ----------------------------------------------------------------------------

static u32 read_config(struct pci_dev* pdev, u32 at) {
    return pci_read32(pdev->address, at & 0xFC) >> at % 4 * 8;
}

static volatile u8* map_part(struct virtio_pci* vp, u8 bar, u32 offset, u32 length) {
    if (bar >= PCI_BARS) return NULL;

    struct pci_area* area = &vp->pdev->areas[bar];
    u64 size = area->end - area->start + 1;

    if (!(area->flags & IORESOURCE_MEM) || !area->start || (u64)offset + length > size) return NULL;

    if (!vp->maps[bar])
        vp->maps[bar] = ioremap(area->start, size);

    return vp->maps[bar] ? (u8*)vp->maps[bar] + offset : NULL;
}

static bool find_parts(struct virtio_pci* vp) {
    struct pci_dev* pdev = vp->pdev;
    u8 at = pci_find_capability(pdev, PCI_CAP_ID_VENDOR);

    for (int limit = 48; at && limit; limit--) {
        if ((read_config(pdev, at) & 0xFF) == PCI_CAP_ID_VENDOR) {
            u8 type = read_config(pdev, at + 3), bar = read_config(pdev, at + 4);
            u32 offset = read_config(pdev, at + 8), length = read_config(pdev, at + 12);

            // The first one of each kind that can be used
            if (type == CAP_COMMON && !vp->common && length >= sizeof(*vp->common)) {
                vp->common = (volatile struct virtio_pci_common_cfg*)map_part(vp, bar, offset, length);
            } else if (type == CAP_NOTIFY && !vp->notify) {
                vp->notify = map_part(vp, bar, offset, length);
                vp->notify_size = length;
                vp->notify_step = read_config(pdev, at + 16);
            } else if (type == CAP_ISR && !vp->isr) {
                vp->isr = map_part(vp, bar, offset, length);
            } else if (type == CAP_DEVICE && !vp->device) {
                vp->device = map_part(vp, bar, offset, length);
                vp->device_size = vp->device ? length : 0;
            }
        }

        at = read_config(pdev, at + 1);
    }

    return vp->common && vp->notify && vp->isr;
}

static void vp_free(struct virtio_pci* vp) {
    for (int i = 0; i < PCI_BARS; i++) {
        if (vp->maps[i])
            iounmap(vp->maps[i]);
    }

    kfree(vp);
}

static void vp_release(struct device* dev) {
    vp_free(to_vp(dev_to_virtio(dev)));
}

static int vp_probe(struct pci_dev* pdev) {
    // Those from 0x1000 on are from before version 1, and have the kind elsewhere
    if (pdev->device < 0x1000 || pdev->device > 0x107F) return -ENODEV;

    struct virtio_pci* vp = kzalloc(sizeof(*vp));

    if (!vp) return -ENOMEM;

    vp->pdev = pdev;
    pci_enable_device(pdev);

    if (!find_parts(vp)) {
        pr_warn("virtio_pci %s: only has the old interface, which is not supported\n", pdev->dev.name);
        vp_free(vp);
        return -ENODEV;
    }

    vp->vdev.device = pdev->device < 0x1040 ? pdev->subsystem_device : pdev->device - 0x1040u;
    vp->vdev.vendor = pdev->subsystem_vendor;
    vp->vdev.config = &vp_config_ops;
    vp->vdev.dev.parent = &pdev->dev;
    vp->vdev.dev.release = vp_release;
    vp_reset(&vp->vdev);
    pci_set_master(pdev);

    int vectors = pci_alloc_irq_vectors(pdev, 1, PCI_MAX_VECTORS, PCI_IRQ_MSIX);

    if (vectors > 0) {
        vp->vectors = vectors;
    } else if (pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_INTX) < 1) {
        pr_err("virtio_pci %s: cannot set up an interrupt\n", pdev->dev.name);
        vp_free(vp);
        return -EIO;
    }

    dev_set_drvdata(&pdev->dev, vp);

    int error = register_virtio_device(&vp->vdev);

    if (error)
        put_device(&vp->vdev.dev);

    return error;
}

static const struct pci_device_id vp_ids[] = { { VIRTIO_VENDOR, PCI_ANY_ID, 0, 0 }, { 0 } };

static struct pci_driver vp_driver = { .name = "virtio-pci", .id_table = vp_ids, .probe = vp_probe };

static int vp_init(void) {
    return pci_register_driver(&vp_driver);
}

device_initcall(vp_init);

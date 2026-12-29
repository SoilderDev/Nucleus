#include "virtgpu.h"
#include <nucleus/dev/pci.h>
#include <nucleus/init.h>
#include <nucleus/video/fb.h>

// Finding the card, and letting it go

static void vgpu_release(struct drm_device* dev) {
    struct vgpu* gpu = to_vgpu(dev);

    drm_mode_config_cleanup(dev);

    for (u32 i = 0; i < gpu->num_outputs; i++)
        kfree(gpu->outputs[i].edid);

    for (u32 i = 0; i < gpu->num_capsets; i++) {
        if (gpu->capsets[i].data)
            kfree((u8*)gpu->capsets[i].data - sizeof(struct gpu_ctrl_hdr));
    }

    for (int i = 0; i < 3; i++)
        vgpu_command_put(gpu->panic_commands[i]);

    idr_destroy(&gpu->contexts);
    kfree(gpu);
}

static struct drm_driver vgpu_driver = {
    .name = "virtio_gpu", .desc = "virtio GPU", .major = 0, .minor = 1, .patchlevel = 0,
    .features = DRIVER_GEM | DRIVER_MODESET | DRIVER_RENDER | DRIVER_SYNCOBJ | DRIVER_SYNCOBJ_TIMELINE |
                DRIVER_CURSOR_HOTSPOT,
    .ioctls = vgpu_ioctls,
    .open = vgpu_file_open, .postclose = vgpu_file_close,
    .dumb_create = vgpu_dumb_create, .panic_flush = vgpu_panic_flush, .release = vgpu_release,
};

// The host has told us that something has changed, such as the size of its window
static void config_work(struct work_struct* work) {
    struct vgpu* gpu = container_of(work, struct vgpu, config_work);
    u32 events;

    virtio_cread(gpu->vdev, struct virtio_gpu_config, events_read, &events);

    if (!(events & VIRTIO_GPU_EVENT_DISPLAY)) return;

    events = VIRTIO_GPU_EVENT_DISPLAY;
    virtio_cwrite(gpu->vdev, struct virtio_gpu_config, events_clear, &events);

    if (!vgpu_read_displays(gpu))
        drm_helper_hpd_irq_event(&gpu->drm);
}

static void vgpu_config_changed(struct virtio_device* vdev) {
    struct vgpu* gpu = vdev->priv;

    if (gpu)
        schedule_work(&gpu->config_work);
}

static int read_capset_infos(struct vgpu* gpu, u32 count) {
    if (count > MAX_CAPSETS)
        count = MAX_CAPSETS;

    for (u32 i = 0; i < count; i++) {
        struct vgpu_command* command = vgpu_command_alloc(CMD_GET_CAPSET_INFO, sizeof(struct gpu_get_capset_info));
        struct gpu_resp_capset_info info;

        if (!command) return -ENOMEM;

        ((struct gpu_get_capset_info*)command->command)->index = i;

        int error = vgpu_call(gpu, command, &info, sizeof(info));

        vgpu_command_put(command);

        if (error) return error;
        if (!info.id || info.max_size > 1U << 20) continue;

        gpu->capsets[gpu->num_capsets++] = (struct vgpu_capset) {
            .id = info.id, .max_version = info.max_version, .max_size = info.max_size,
        };
    }

    return 0;
}

// With virtio-vga, the firmware has set up a mode on the same card
static void remove_firmware_screen(struct virtio_device* vdev) {
    struct pci_dev* pdev = to_pci_dev(vdev->dev.parent);

    for (int i = 0; i < PCI_BARS; i++) {
        const struct pci_area* area = &pdev->areas[i];

        if ((area->flags & IORESOURCE_MEM) && area->start)
            fb_remove_conflicting(area->start, area->end - area->start + 1);
    }
}

static int alloc_panic_commands(struct vgpu* gpu) {
    gpu->panic_commands[0] = vgpu_command_alloc(CMD_TRANSFER_TO_HOST_2D, sizeof(struct gpu_transfer_2d));
    gpu->panic_commands[1] = vgpu_command_alloc(CMD_SET_SCANOUT, sizeof(struct gpu_set_scanout));
    gpu->panic_commands[2] = vgpu_command_alloc(CMD_RESOURCE_FLUSH, sizeof(struct gpu_resource_flush));

    return gpu->panic_commands[0] && gpu->panic_commands[1] && gpu->panic_commands[2] ? 0 : -ENOMEM;
}

static int vgpu_probe(struct virtio_device* vdev) {
    struct vgpu* gpu = kzalloc(sizeof(*gpu));
    struct virtio_gpu_config config;

    if (!gpu) return -ENOMEM;

    vgpu_driver.num_ioctls = vgpu_ioctl_count;

    // As on Linux, it belongs to the PCI device, which programs look for
    int error = drm_dev_init(&gpu->drm, &vgpu_driver, vdev->dev.parent);

    if (error) {
        kfree(gpu);
        return error;
    }

    virtio_cread(vdev, struct virtio_gpu_config, num_scanouts, &config.num_scanouts);
    virtio_cread(vdev, struct virtio_gpu_config, num_capsets, &config.num_capsets);

    snprintf(gpu->drm.unique, sizeof(gpu->drm.unique), "pci:%s", vdev->dev.parent->name);
    gpu->vdev = vdev;
    gpu->has_virgl = virtio_has_feature(vdev, VIRTIO_GPU_F_VIRGL);
    gpu->has_edid = virtio_has_feature(vdev, VIRTIO_GPU_F_EDID);
    gpu->num_outputs = config.num_scanouts < MAX_SCANOUTS ? config.num_scanouts : MAX_SCANOUTS;
    gpu->fence_context = dma_fence_context_alloc(1);
    init_waitqueue_head(&gpu->answer);
    lock_init(&gpu->fence_lock);
    INIT_LIST_HEAD(&gpu->fences);
    mutex_init(&gpu->contexts_lock);
    mutex_init(&gpu->capsets_lock);
    idr_init(&gpu->contexts);
    init_work(&gpu->config_work, config_work);

    error = alloc_panic_commands(gpu);

    if (!error)
        error = vgpu_modeset_init(gpu);
    if (!error)
        error = vgpu_find_queues(gpu);

    if (error) {
        drm_dev_put(&gpu->drm);
        return error;
    }

    vdev->priv = gpu;
    remove_firmware_screen(vdev);
    virtio_device_ready(vdev);

    if (gpu->has_virgl)
        error = read_capset_infos(gpu, config.num_capsets);
    if (!error)
        error = vgpu_read_displays(gpu);
    if (!error)
        error = drm_dev_register(&gpu->drm);

    if (error) {
        vgpu_stop_queues(gpu);
        cancel_work_sync(&gpu->config_work);
        vdev->priv = NULL;
        drm_dev_put(&gpu->drm);
        return error;
    }

    drm_fbdev_setup(&gpu->drm);

    return 0;
}

static void vgpu_remove(struct virtio_device* vdev) {
    struct vgpu* gpu = vdev->priv;

    // Programs can keep their files, but these do not lead here any more
    drm_dev_unplug(&gpu->drm);
    vgpu_stop_queues(gpu);
    cancel_work_sync(&gpu->config_work);
    vdev->priv = NULL;
    drm_atomic_helper_shutdown(&gpu->drm);
    drm_dev_put(&gpu->drm);
}

static const struct virtio_device_id vgpu_ids[] = { { VIRTIO_ID_GPU, VIRTIO_ID_ANY }, { 0, 0 } };
static const u32 vgpu_features[] = { VIRTIO_GPU_F_VIRGL, VIRTIO_GPU_F_EDID };

static struct virtio_driver vgpu_virtio_driver = {
    .driver = { .name = "virtio_gpu" },
    .id_table = vgpu_ids,
    .feature_table = vgpu_features, .feature_count = sizeof(vgpu_features) / sizeof(vgpu_features[0]),
    .probe = vgpu_probe,
    .remove = vgpu_remove,
    .config_changed = vgpu_config_changed,
};

static int vgpu_init(void) {
    return register_virtio_driver(&vgpu_virtio_driver);
}

device_initcall(vgpu_init);

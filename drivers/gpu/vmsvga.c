#include "shadow.h"

#include <nucleus/arch/io.h>
#include <nucleus/dev/pci.h>
#include <nucleus/init.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/stdio.h>
#include <nucleus/time/timer.h>

// The graphics card of VMware (SVGA II). VirtualBox and QEMU have it, too. Two ports lead to its
// registers, and commands go into a ring buffer. Only 2D is supported.

#define SVGA_ID(version) (0x90000000 | (version))

enum svga_register {
    SVGA_REG_ID, SVGA_REG_ENABLE, SVGA_REG_WIDTH, SVGA_REG_HEIGHT, SVGA_REG_MAX_WIDTH, SVGA_REG_MAX_HEIGHT,
    SVGA_REG_BPP = 7, SVGA_REG_BYTES_PER_LINE = 12, SVGA_REG_FB_OFFSET = 14, SVGA_REG_VRAM_SIZE, SVGA_REG_FB_SIZE,
    SVGA_REG_MEM_SIZE = 19, SVGA_REG_CONFIG_DONE, SVGA_REG_SYNC, SVGA_REG_BUSY, SVGA_REG_GUEST_ID,
};

// The first words of the ring, with offsets of bytes in it
enum { FIFO_MIN, FIFO_MAX, FIFO_NEXT, FIFO_STOP };

#define FIFO_START      0x1000
#define SVGA_CMD_UPDATE 1
#define GUEST_OTHER     0x5009
#define FIFO_MS         200

struct vmsvga {
    struct shadow_card shadow;
    u16 port;
    u8* memory;
    volatile u32* fifo;
    u32 memory_size, fifo_size;
    spinlock_t lock;                // the ring
};

#define to_vmsvga(card) container_of(card, struct vmsvga, shadow)

static u32 svga_read(struct vmsvga* svga, u32 reg) {
    outl(svga->port, reg);

    return inl(svga->port + 1);
}

static void svga_write(struct vmsvga* svga, u32 reg, u32 value) {
    outl(svga->port, reg);
    outl(svga->port + 1, value);
}

static bool svga_mode_valid(struct shadow_output* output, const struct drm_mode_modeinfo* mode) {
    return (u64)mode->hdisplay * mode->vdisplay * 4 <= to_vmsvga(output->card)->memory_size;
}

static int svga_set_mode(struct shadow_output* output, const struct drm_mode_modeinfo* mode) {
    struct vmsvga* svga = to_vmsvga(output->card);

    svga_write(svga, SVGA_REG_WIDTH, mode->hdisplay);
    svga_write(svga, SVGA_REG_HEIGHT, mode->vdisplay);
    svga_write(svga, SVGA_REG_BPP, 32);
    svga_write(svga, SVGA_REG_ENABLE, 1);

    u32 offset = svga_read(svga, SVGA_REG_FB_OFFSET), pitch = svga_read(svga, SVGA_REG_BYTES_PER_LINE);

    if (pitch < mode->hdisplay * 4U || offset + (u64)pitch * mode->vdisplay > svga->memory_size) return -EINVAL;

    output->screen = svga->memory + offset;
    output->pitch = pitch;
    svga->fifo[FIFO_MIN] = svga->fifo[FIFO_NEXT] = svga->fifo[FIFO_STOP] = FIFO_START;
    svga->fifo[FIFO_MAX] = svga->fifo_size;
    svga_write(svga, SVGA_REG_CONFIG_DONE, 1);

    return 0;
}

static void svga_disable(struct shadow_output* output) {
    struct vmsvga* svga = to_vmsvga(output->card);

    svga_write(svga, SVGA_REG_CONFIG_DONE, 0);
    svga_write(svga, SVGA_REG_ENABLE, 0);
}

static void svga_flush(struct shadow_output* output, const struct drm_rect* rect) {
    struct vmsvga* svga = to_vmsvga(output->card);
    u32 command[5] = { SVGA_CMD_UPDATE, rect->x1, rect->y1, drm_rect_width(rect), drm_rect_height(rect) };
    u32 next = svga->fifo[FIFO_NEXT], space = 0;
    // Not after a panic: whoever had it does not run any more
    u64 flags = lock_acquire_irqsave(&svga->lock);

    for (u32 i = 0; i < FIFO_MS * 100; i++) {
        u32 stop = svga->fifo[FIFO_STOP];

        next = svga->fifo[FIFO_NEXT];
        space = stop > next ? stop - next : svga->fifo_size - next + stop - FIFO_START;

        if (space > sizeof(command)) break;

        svga_write(svga, SVGA_REG_SYNC, 1);
        udelay(10);
    }

    for (u32 i = 0; i < 5 && space > sizeof(command); i++) {
        svga->fifo[next / 4] = command[i];
        next = next + 4 == svga->fifo_size ? FIFO_START : next + 4;
    }

    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    svga->fifo[FIFO_NEXT] = next;
    svga_write(svga, SVGA_REG_SYNC, 1);
    lock_release_irqrestore(&svga->lock, flags);
}

static void svga_release(struct shadow_card* card) {
    struct vmsvga* svga = to_vmsvga(card);

    if (svga->memory)
        iounmap(svga->memory);
    if (svga->fifo)
        iounmap((void*)svga->fifo);

    kfree(svga);
}

static const struct shadow_ops svga_ops = {
    .mode_valid = svga_mode_valid, .set_mode = svga_set_mode, .disable = svga_disable, .flush = svga_flush,
    .release = svga_release,
};

// Not the name of the driver in Linux, because Mesa would expect its 3D functions then
static const struct drm_driver svga_driver = {
    .name = "vmsvga", .desc = "VMware SVGA II", .major = 1, .minor = 0, SHADOW_DRIVER,
};

static int start(struct vmsvga* svga, struct pci_dev* pdev) {
    const struct pci_area* areas = pdev->areas;

    if (!(areas[0].flags & IORESOURCE_IO) || !(areas[1].flags & IORESOURCE_MEM) || !(areas[2].flags & IORESOURCE_MEM))
        return -ENODEV;

    svga->port = areas[0].start;
    svga_write(svga, SVGA_REG_ID, SVGA_ID(2));

    if (svga_read(svga, SVGA_REG_ID) != SVGA_ID(2)) return -ENODEV;

    svga->memory_size = svga_read(svga, SVGA_REG_VRAM_SIZE);
    svga->fifo_size = svga_read(svga, SVGA_REG_MEM_SIZE) & ~3U;

    if (svga->memory_size > areas[1].end - areas[1].start + 1 || svga->fifo_size > areas[2].end - areas[2].start + 1 ||
        svga->fifo_size < FIFO_START * 2)
        return -ENODEV;

    svga->memory = ioremap_wc(areas[1].start, svga->memory_size);
    svga->fifo = ioremap(areas[2].start, svga->fifo_size);

    return svga->memory && svga->fifo ? 0 : -ENOMEM;
}

static int svga_probe(struct pci_dev* pdev) {
    struct vmsvga* svga = kzalloc(sizeof(*svga));

    if (!svga) return -ENOMEM;

    pci_enable_device(pdev);
    lock_init(&svga->lock);

    int error = start(svga, pdev);
    u32 width = 0, height = 0;

    if (!error) {
        if (svga_read(svga, SVGA_REG_ENABLE)) {
            width = svga_read(svga, SVGA_REG_WIDTH);
            height = svga_read(svga, SVGA_REG_HEIGHT);
        }

        svga_write(svga, SVGA_REG_GUEST_ID, GUEST_OTHER);
        error = shadow_card_init(&svga->shadow, &svga_driver, &svga_ops, &pdev->dev,
                                 svga_read(svga, SVGA_REG_MAX_WIDTH), svga_read(svga, SVGA_REG_MAX_HEIGHT));
    }

    if (error) {
        svga_release(&svga->shadow);
        return error;
    }

    fb_remove_conflicting(pdev->areas[1].start, svga->memory_size);
    snprintf(svga->shadow.drm.unique, sizeof(svga->shadow.drm.unique), "pci:%s", pdev->dev.name);

    struct shadow_output* output = shadow_add_output(&svga->shadow, DRM_MODE_CONNECTOR_VIRTUAL,
                                                     DRM_MODE_ENCODER_VIRTUAL);

    if (output) {
        output->width = width;
        output->height = height;
        error = shadow_card_register(&svga->shadow);
    } else {
        error = -ENOMEM;
    }

    if (error) {
        drm_dev_put(&svga->shadow.drm);
        return error;
    }

    dev_set_drvdata(&pdev->dev, svga);

    return 0;
}

static void svga_remove(struct pci_dev* pdev) {
    shadow_card_remove(&((struct vmsvga*)dev_get_drvdata(&pdev->dev))->shadow);
}

static const struct pci_device_id svga_ids[] = { { 0x15AD, 0x0405, 0, 0 }, { 0, 0, 0, 0 } };

static struct pci_driver svga_pci_driver = {
    .name = "vmsvga", .id_table = svga_ids, .probe = svga_probe, .remove = svga_remove,
};

static int svga_init(void) {
    return pci_register_driver(&svga_pci_driver);
}

device_initcall(svga_init);

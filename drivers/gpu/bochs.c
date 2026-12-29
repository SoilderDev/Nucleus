#include "shadow.h"

#include <nucleus/arch/io.h>
#include <nucleus/dev/pci.h>
#include <nucleus/init.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>

// The graphics cards of Bochs, QEMU ("std" and "bochs-display") and VirtualBox. They have a few
// registers known as the Bochs VBE extensions (DISPI).

#define DISPI_PORT_INDEX 0x1CE
#define DISPI_PORT_DATA  0x1CF
#define MMIO_SIZE        0x1000
#define MMIO_EDID        0x000
#define MMIO_VGA         0x400      // ports from 0x3C0
#define MMIO_DISPI       0x500      // or here, 16 bits for each register
#define EDID_SIZE        0x400

#define VGA_ATTRIBUTE    0x3C0
#define VGA_STATUS       0x3DA
#define VGA_SCREEN_ON    0x20

enum dispi_register {
    DISPI_ID, DISPI_XRES, DISPI_YRES, DISPI_BPP, DISPI_ENABLE, DISPI_BANK,
    DISPI_VIRT_WIDTH, DISPI_VIRT_HEIGHT, DISPI_X_OFFSET, DISPI_Y_OFFSET, DISPI_MEMORY_64K,
};

#define DISPI_ID_MASK  0xFFF0
#define DISPI_ID_VALUE 0xB0C0

#define DISPI_ENABLED  0x01
#define DISPI_GETCAPS  0x02
#define DISPI_LFB      0x40
#define DISPI_NO_CLEAR 0x80

struct bochs {
    struct shadow_card shadow;
    volatile u8* mmio;              // NULL: use the ports
    u8* memory;
    u64 memory_size;
};

#define to_bochs(card) container_of(card, struct bochs, shadow)

static u16 dispi_read(struct bochs* bochs, enum dispi_register reg) {
    if (bochs->mmio) return *(volatile u16*)(bochs->mmio + MMIO_DISPI + reg * 2);

    outw(DISPI_PORT_INDEX, reg);

    return inw(DISPI_PORT_DATA);
}

static void dispi_write(struct bochs* bochs, enum dispi_register reg, u16 value) {
    if (bochs->mmio) {
        *(volatile u16*)(bochs->mmio + MMIO_DISPI + reg * 2) = value;
        return;
    }

    outw(DISPI_PORT_INDEX, reg);
    outw(DISPI_PORT_DATA, value);
}

static void blank(struct bochs* bochs, bool on) {
    u8 value = on ? VGA_SCREEN_ON : 0;

    // Reading the status makes the next write select a register
    if (bochs->mmio) {
        (void)bochs->mmio[MMIO_VGA + VGA_STATUS - VGA_ATTRIBUTE];
        bochs->mmio[MMIO_VGA] = value;
    } else {
        inb(VGA_STATUS);
        outb(VGA_ATTRIBUTE, value);
    }
}

static bool bochs_mode_valid(struct shadow_output* output, const struct drm_mode_modeinfo* mode) {
    // The width has to be a multiple of 8
    return mode->hdisplay % 8 == 0 && (u64)mode->hdisplay * mode->vdisplay * 4 <= to_bochs(output->card)->memory_size;
}

static int bochs_set_mode(struct shadow_output* output, const struct drm_mode_modeinfo* mode) {
    struct bochs* bochs = to_bochs(output->card);

    dispi_write(bochs, DISPI_ENABLE, 0);
    dispi_write(bochs, DISPI_XRES, mode->hdisplay);
    dispi_write(bochs, DISPI_YRES, mode->vdisplay);
    dispi_write(bochs, DISPI_BPP, 32);
    dispi_write(bochs, DISPI_BANK, 0);
    dispi_write(bochs, DISPI_ENABLE, DISPI_ENABLED | DISPI_LFB | DISPI_NO_CLEAR);
    dispi_write(bochs, DISPI_VIRT_WIDTH, mode->hdisplay);
    dispi_write(bochs, DISPI_VIRT_HEIGHT, mode->vdisplay);
    dispi_write(bochs, DISPI_X_OFFSET, 0);
    dispi_write(bochs, DISPI_Y_OFFSET, 0);
    blank(bochs, true);
    output->screen = bochs->memory;
    output->pitch = mode->hdisplay * 4;

    return dispi_read(bochs, DISPI_XRES) == mode->hdisplay && dispi_read(bochs, DISPI_YRES) == mode->vdisplay ? 0 :
           -EINVAL;
}

static void bochs_disable(struct shadow_output* output) {
    blank(to_bochs(output->card), false);
}

static void bochs_release(struct shadow_card* card) {
    struct bochs* bochs = to_bochs(card);

    if (bochs->mmio)
        iounmap((void*)bochs->mmio);
    if (bochs->memory)
        iounmap(bochs->memory);

    kfree(bochs);
}

static const struct shadow_ops bochs_ops = {
    .mode_valid = bochs_mode_valid, .set_mode = bochs_set_mode, .disable = bochs_disable, .release = bochs_release,
};

static const struct drm_driver bochs_driver = {
    .name = "bochs-drm", .desc = "bochs dispi vga interface (qemu stdvga)", .major = 1, .minor = 0, SHADOW_DRIVER,
};

static void read_edid(struct bochs* bochs, struct shadow_output* output) {
    if (!bochs->mmio || *(volatile u32*)(bochs->mmio + MMIO_EDID) != 0xFFFFFF00) return;

    output->edid = kmalloc(EDID_SIZE);

    for (u32 i = 0; output->edid && i < EDID_SIZE; i++)
        output->edid[i] = bochs->mmio[MMIO_EDID + i];

    if (!output->edid) return;

    u32 blocks = output->edid[126] + 1U;

    output->edid_size = blocks * 128 <= EDID_SIZE ? blocks * 128 : 128;
}

static int bochs_probe(struct pci_dev* pdev) {
    u64 memory = pdev->areas[0].start, registers = pdev->areas[2].flags & IORESOURCE_MEM ? pdev->areas[2].start : 0;
    struct bochs* bochs = memory ? kzalloc(sizeof(*bochs)) : NULL;

    if (!bochs) return memory ? -ENOMEM : -ENODEV;

    pci_enable_device(pdev);
    bochs->mmio = registers ? ioremap(registers, MMIO_SIZE) : NULL;

    if ((dispi_read(bochs, DISPI_ID) & DISPI_ID_MASK) != DISPI_ID_VALUE) {
        bochs_release(&bochs->shadow);
        return -ENODEV;
    }

    u32 width = 0, height = 0;
    u16 enabled = dispi_read(bochs, DISPI_ENABLE);

    // The size that the firmware has chosen is a good one
    if (enabled & DISPI_ENABLED) {
        width = dispi_read(bochs, DISPI_XRES);
        height = dispi_read(bochs, DISPI_YRES);
    }

    fb_remove_conflicting(memory, pdev->areas[0].end - memory + 1);
    dispi_write(bochs, DISPI_ENABLE, enabled | DISPI_GETCAPS);

    u32 max_width = dispi_read(bochs, DISPI_XRES), max_height = dispi_read(bochs, DISPI_YRES);

    dispi_write(bochs, DISPI_ENABLE, enabled);
    bochs->memory_size = (u64)dispi_read(bochs, DISPI_MEMORY_64K) << 16;

    if (!bochs->memory_size || bochs->memory_size > pdev->areas[0].end - memory + 1)
        bochs->memory_size = pdev->areas[0].end - memory + 1;

    bochs->memory = ioremap_wc(memory, bochs->memory_size);

    int error = bochs->memory ? shadow_card_init(&bochs->shadow, &bochs_driver, &bochs_ops, &pdev->dev,
                                                 max_width >= 640 ? max_width : 2560,
                                                 max_height >= 480 ? max_height : 1600) : -ENOMEM;

    if (error) {
        bochs_release(&bochs->shadow);
        return error;
    }

    snprintf(bochs->shadow.drm.unique, sizeof(bochs->shadow.drm.unique), "pci:%s", pdev->dev.name);

    struct shadow_output* output = shadow_add_output(&bochs->shadow, DRM_MODE_CONNECTOR_VIRTUAL,
                                                     DRM_MODE_ENCODER_VIRTUAL);

    if (output) {
        output->width = width;
        output->height = height;
        read_edid(bochs, output);
        error = shadow_card_register(&bochs->shadow);
    } else {
        error = -ENOMEM;
    }

    if (error) {
        drm_dev_put(&bochs->shadow.drm);
        return error;
    }

    dev_set_drvdata(&pdev->dev, bochs);

    return 0;
}

static void bochs_remove(struct pci_dev* pdev) {
    shadow_card_remove(&((struct bochs*)dev_get_drvdata(&pdev->dev))->shadow);
}

static const struct pci_device_id bochs_ids[] = { { 0x1234, 0x1111, 0, 0 }, { 0x80EE, 0xBEEF, 0, 0 }, { 0, 0, 0, 0 } };

static struct pci_driver bochs_pci_driver = {
    .name = "bochs-drm", .id_table = bochs_ids, .probe = bochs_probe, .remove = bochs_remove,
};

static int bochs_init(void) {
    return pci_register_driver(&bochs_pci_driver);
}

device_initcall(bochs_init);

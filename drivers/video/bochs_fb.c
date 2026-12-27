#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/arch/io.h>
#include <nucleus/dev/pci.h>
#include <nucleus/boot/limine_req.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/video/fb.h>

// The display adapter of Bochs, and of QEMU as "std" and "bochs-display". It is
// set up with a few registers known as the Bochs VBE extensions (DISPI).

#define BOCHS_VENDOR 0x1234
#define BOCHS_DEVICE 0x1111

#define DISPI_PORT_INDEX 0x1CE
#define DISPI_PORT_DATA  0x1CF
#define MMIO_SIZE        0x1000
#define MMIO_VGA         0x400      // ports from 0x3C0
#define MMIO_DISPI       0x500      // or here, 16 bits for each register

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
#define DISPI_LFB      0x40
#define DISPI_NO_CLEAR 0x80

#define MAX_WIDTH  2560
#define MAX_HEIGHT 1600

struct bochs {
    struct fb_info info;
    volatile u8* mmio;              // NULL: use the ports
};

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

static int bochs_check_var(struct fb_info* info, struct fb_var_screeninfo* var) {
    // The width has to be a multiple of 8
    var->xres = (var->xres + 7) & ~7U;

    if (var->xres < 64 || var->yres < 64 || var->xres > MAX_WIDTH || var->yres > MAX_HEIGHT) return -EINVAL;
    if (fb_set_rgb_layout(var) < 0) return -EINVAL;

    if (var->xres_virtual < var->xres)
        var->xres_virtual = var->xres;
    if (var->yres_virtual < var->yres)
        var->yres_virtual = var->yres;

    var->xres_virtual = (var->xres_virtual + 7) & ~7U;

    if ((u64)var->xres_virtual * var->yres_virtual * (var->bits_per_pixel / 8) > info->fix.smem_len) return -ENOMEM;

    if (var->xoffset > var->xres_virtual - var->xres || var->yoffset > var->yres_virtual - var->yres)
        var->xoffset = var->yoffset = 0;

    return 0;
}

static int bochs_pan_display(struct fb_info* info, u32 xoffset, u32 yoffset) {
    dispi_write(info->par, DISPI_X_OFFSET, xoffset);
    dispi_write(info->par, DISPI_Y_OFFSET, yoffset);

    return 0;
}

static int bochs_blank(struct fb_info* info, int mode) {
    struct bochs* bochs = info->par;
    u8 value = mode == FB_BLANK_UNBLANK ? VGA_SCREEN_ON : 0;

    // Reading the status makes the next write select a register
    if (bochs->mmio) {
        (void)bochs->mmio[MMIO_VGA + VGA_STATUS - VGA_ATTRIBUTE];
        bochs->mmio[MMIO_VGA] = value;
    } else {
        inb(VGA_STATUS);
        outb(VGA_ATTRIBUTE, value);
    }

    return 0;
}

static int bochs_set_par(struct fb_info* info) {
    struct bochs* bochs = info->par;
    struct fb_var_screeninfo* var = &info->var;

    dispi_write(bochs, DISPI_ENABLE, 0);
    dispi_write(bochs, DISPI_XRES, var->xres);
    dispi_write(bochs, DISPI_YRES, var->yres);
    dispi_write(bochs, DISPI_BPP, var->bits_per_pixel);
    dispi_write(bochs, DISPI_BANK, 0);
    dispi_write(bochs, DISPI_ENABLE, DISPI_ENABLED | DISPI_LFB | DISPI_NO_CLEAR);
    dispi_write(bochs, DISPI_VIRT_WIDTH, var->xres_virtual);
    dispi_write(bochs, DISPI_VIRT_HEIGHT, var->yres_virtual);
    bochs_pan_display(info, var->xoffset, var->yoffset);
    bochs_blank(info, FB_BLANK_UNBLANK);

    info->fix.line_length = var->xres_virtual * (var->bits_per_pixel / 8);

    return dispi_read(bochs, DISPI_XRES) == var->xres && dispi_read(bochs, DISPI_YRES) == var->yres ? 0 : -EINVAL;
}

static void bochs_destroy(struct fb_info* info) {
    struct bochs* bochs = info->par;

    iounmap((void*)bochs->mmio);
    iounmap(info->screen);
    kfree(bochs);
}

static const struct fb_ops bochs_ops = {
    .check_var = bochs_check_var,
    .set_par = bochs_set_par,
    .pan_display = bochs_pan_display,
    .blank = bochs_blank,
    .destroy = bochs_destroy,
};

// Reads video=WIDTHxHEIGHT from the command line
static void requested_mode(struct fb_var_screeninfo* var) {
    char text[32];
    u32 numbers[2] = { 0, 0 };
    int at = 0;

    if (cmdline_get("video", text, sizeof(text)) <= 0) return;

    for (const char* c = text; *c && at < 2; c++) {
        if (*c >= '0' && *c <= '9' && numbers[at] < 100000)
            numbers[at] = numbers[at] * 10 + (*c - '0');
        else
            at++;
    }

    if (numbers[0] && numbers[1]) {
        var->xres = numbers[0];
        var->yres = numbers[1];
    }
}

static int bochs_probe(struct pci_dev* pdev) {
    struct pci_address at = pdev->address;
    u64 memory = pci_memory_bar(at, 0);
    u64 registers = pci_memory_bar(at, 2);

    if (!memory) return -ENODEV;

    struct bochs* bochs = kzalloc(sizeof(*bochs));
    if (!bochs) return -ENOMEM;

    struct fb_info* info = &bochs->info;

    pci_write32(at, PCI_COMMAND, pci_read32(at, PCI_COMMAND) | PCI_COMMAND_MEMORY);
    bochs->mmio = registers ? ioremap(registers, MMIO_SIZE) : NULL;
    info->par = bochs;
    info->parent = &pdev->dev;

    if ((dispi_read(bochs, DISPI_ID) & DISPI_ID_MASK) != DISPI_ID_VALUE) {
        bochs_destroy(info);
        return -ENODEV;
    }

    u64 size = (u64)dispi_read(bochs, DISPI_MEMORY_64K) << 16;

    fb_remove_conflicting(memory, size);

    info->ops = &bochs_ops;
    strncpy(info->fix.id, "Bochs VGA", sizeof(info->fix.id) - 1);
    info->fix.smem_start = memory;
    info->fix.smem_len = size;
    info->fix.visual = FB_VISUAL_TRUECOLOR;
    info->fix.xpanstep = info->fix.ypanstep = 1;
    info->screen = ioremap_wc(memory, size);

    // Keep the resolution of the bootloader unless told otherwise
    info->var.height = info->var.width = -1;
    info->var.bits_per_pixel = 32;
    info->var.xres = 1024;
    info->var.yres = 768;

    if (dispi_read(bochs, DISPI_ENABLE) & DISPI_ENABLED) {
        info->var.xres = dispi_read(bochs, DISPI_XRES);
        info->var.yres = dispi_read(bochs, DISPI_YRES);
    }

    requested_mode(&info->var);

    if (bochs_check_var(info, &info->var) < 0) {
        info->var.xres = info->var.xres_virtual = 1024;
        info->var.yres = info->var.yres_virtual = 768;
        fb_set_rgb_layout(&info->var);
    }

    int result = info->screen ? bochs_set_par(info) : -ENOMEM;

    if (!result)
        result = register_framebuffer(info);

    if (result < 0)
        bochs_destroy(info);

    return result;
}

static const struct pci_device_id bochs_ids[] = { { BOCHS_VENDOR, BOCHS_DEVICE, 0, 0 }, { 0 } };
static struct pci_driver bochs_driver = { .name = "bochs_fb", .id_table = bochs_ids, .probe = bochs_probe };

static int bochs_init(void) {
    return pci_register_driver(&bochs_driver);
}

device_initcall(bochs_init);

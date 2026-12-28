#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/arch/vmm.h>
#include <nucleus/dev/device.h>
#include <nucleus/boot/limine_req.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/video/fb.h>

// The screens that the bootloader has set up. Their mode is fixed.

static void release_device(struct device* dev) {
    kfree(dev);
}

// Programs such as Xorg look here for the bus of a screen. The graphics card that
// it belongs to is not known, so it is a device of its own, as in Linux.
static int add_device(struct fb_info* info, u64 number) {
    struct device* dev = kzalloc(sizeof(*dev));
    if (!dev) return -ENOMEM;

    snprintf(dev->name, sizeof(dev->name), "simple-framebuffer.%lu", number);
    dev->bus = &platform_bus;
    dev->release = release_device;

    int result = device_register(dev);

    if (result < 0)
        put_device(dev);
    else
        info->parent = dev;

    return result;
}

static void limine_fb_destroy(struct fb_info* info) {
    device_unregister(info->parent);
    iounmap(info->screen);
    kfree(info);
}

static const struct fb_ops limine_fb_ops = {
    .destroy = limine_fb_destroy,
};

static int add_screen(struct limine_framebuffer* fb, u64 number) {
    if (fb->memory_model != LIMINE_FRAMEBUFFER_RGB) return -EINVAL;

    struct fb_info* info = kzalloc(sizeof(*info));
    if (!info) return -ENOMEM;

    u64 phys = (u64)fb->address >= hhdm_offset ? (u64)fb->address - hhdm_offset : (u64)fb->address;

    info->ops = &limine_fb_ops;
    info->firmware = true;
    strncpy(info->fix.id, "Limine FB", sizeof(info->fix.id) - 1);
    info->fix.smem_start = phys;
    info->fix.smem_len = fb->pitch * fb->height;
    info->fix.visual = FB_VISUAL_TRUECOLOR;
    info->fix.line_length = fb->pitch;
    info->var.xres = info->var.xres_virtual = fb->width;
    info->var.yres = info->var.yres_virtual = fb->height;
    info->var.bits_per_pixel = fb->bpp;
    info->var.red = (struct fb_bitfield) { fb->red_mask_shift, fb->red_mask_size, 0 };
    info->var.green = (struct fb_bitfield) { fb->green_mask_shift, fb->green_mask_size, 0 };
    info->var.blue = (struct fb_bitfield) { fb->blue_mask_shift, fb->blue_mask_size, 0 };
    info->var.height = info->var.width = -1;
    info->screen = ioremap_wc(phys, info->fix.smem_len);

    int result = info->screen ? add_device(info, number) : -ENOMEM;

    if (!result)
        result = register_framebuffer(info);

    if (result < 0)
        limine_fb_destroy(info);

    return result;
}

static int limine_fb_init(void) {
    struct limine_framebuffer_response* response = limine_get_fb();

    if (!response || !response->framebuffer_count) return -ENODEV;

    for (u64 i = 0; i < response->framebuffer_count; i++)
        add_screen(response->framebuffers[i], i);

    return 0;
}

// Before drivers for the real device, which take over from it
fs_initcall(limine_fb_init);

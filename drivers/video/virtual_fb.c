#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/string.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/video/fb.h>

// A screen that only exists in memory, to test programs and the framebuffer code

#define VFB_SIZE (4U << 20)

static int vfb_check_var(struct fb_info* info, struct fb_var_screeninfo* var) {
    if (!var->xres || !var->yres || var->xres > 4096 || var->yres > 4096) return -EINVAL;

    if (var->xres_virtual < var->xres)
        var->xres_virtual = var->xres;
    if (var->yres_virtual < var->yres)
        var->yres_virtual = var->yres;

    if (fb_set_rgb_layout(var) < 0) return -EINVAL;
    if ((u64)var->xres_virtual * var->yres_virtual * (var->bits_per_pixel / 8) > info->fix.smem_len) return -ENOMEM;

    if (var->xoffset > var->xres_virtual - var->xres || var->yoffset > var->yres_virtual - var->yres)
        var->xoffset = var->yoffset = 0;

    return 0;
}

static int vfb_set_par(struct fb_info* info) {
    info->fix.line_length = info->var.xres_virtual * (info->var.bits_per_pixel / 8);
    return 0;
}

static int vfb_pan_display(struct fb_info* info, u32 xoffset, u32 yoffset) {
    (void)info;
    (void)xoffset;
    (void)yoffset;

    return 0;
}

static int vfb_blank(struct fb_info* info, int mode) {
    (void)info;
    (void)mode;

    return 0;
}

static void vfb_destroy(struct fb_info* info) {
    vfree(info->screen);
    kfree(info);
}

static const struct fb_ops vfb_ops = {
    .check_var = vfb_check_var,
    .set_par = vfb_set_par,
    .pan_display = vfb_pan_display,
    .blank = vfb_blank,
    .destroy = vfb_destroy,
};

static int vfb_init(void) {
    struct fb_info* info = kzalloc(sizeof(*info));
    if (!info) return -ENOMEM;

    info->ops = &vfb_ops;
    strncpy(info->fix.id, "Virtual FB", sizeof(info->fix.id) - 1);
    info->fix.smem_len = VFB_SIZE;
    info->fix.visual = FB_VISUAL_TRUECOLOR;
    info->fix.xpanstep = info->fix.ypanstep = 1;
    info->var.xres = info->var.xres_virtual = 1024;
    info->var.yres = info->var.yres_virtual = 768;
    info->var.bits_per_pixel = 32;
    info->var.height = info->var.width = -1;
    info->screen = vzalloc(VFB_SIZE);
    fb_set_rgb_layout(&info->var);
    vfb_set_par(info);

    int result = info->screen ? register_framebuffer(info) : -ENOMEM;

    if (result < 0)
        vfb_destroy(info);

    return result;
}

// After the real screens, so that it never becomes the first one of them
late_initcall(vfb_init);

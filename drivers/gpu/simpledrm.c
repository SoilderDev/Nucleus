#include "shadow.h"

#include <nucleus/arch/vmm.h>
#include <nucleus/boot/limine_req.h>
#include <nucleus/init.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>

// Every graphics card without a driver of its own: the firmware has set a mode, and the picture
// is somewhere in memory. The mode cannot be changed, but all programs for DRM work.

struct simple_card {
    struct shadow_card shadow;
    struct device* platform;
    struct fb_aperture aperture;
    u8* screen;
    struct simple_card* next;
};

static struct simple_card* cards;
static mutex_t cards_lock = MUTEX_INIT;

static const struct drm_driver simple_driver = {
    .name = "simpledrm", .desc = "DRM driver for simple-framebuffer platform devices", .major = 1, .minor = 0,
    SHADOW_DRIVER,
};

static void simple_release(struct shadow_card* shadow) {
    struct simple_card* card = container_of(shadow, struct simple_card, shadow);

    iounmap(card->screen);
    kfree(card);
}

static const struct shadow_ops simple_ops = { .release = simple_release };

static void release_device(struct device* dev) {
    kfree(dev);
}

static struct device* add_device(u64 number) {
    struct device* dev = kzalloc(sizeof(*dev));

    if (!dev) return NULL;

    snprintf(dev->name, sizeof(dev->name), "simple-framebuffer.%lu", number);
    dev->bus = &platform_bus;
    dev->release = release_device;

    if (!device_register(dev)) return dev;

    put_device(dev);

    return NULL;
}

// A driver for the card has come
static void simple_remove(struct fb_aperture* aperture) {
    struct simple_card* card = container_of(aperture, struct simple_card, aperture);
    struct device* platform = card->platform;

    mutex_lock(&cards_lock);

    for (struct simple_card** at = &cards; *at; at = &(*at)->next) {
        if (*at == card) {
            *at = card->next;
            break;
        }
    }

    mutex_unlock(&cards_lock);
    shadow_card_remove(&card->shadow);
    device_unregister(platform);
}

void simpledrm_pause(u64 start, u64 size, bool pause) {
    mutex_lock(&cards_lock);

    for (struct simple_card* card = cards; card; card = card->next) {
        if (card->aperture.start < start + size && start < card->aperture.start + card->aperture.size)
            shadow_card_pause(&card->shadow, pause);
    }

    mutex_unlock(&cards_lock);
}

static int add_screen(const struct limine_framebuffer* fb, u64 number) {
    u64 phys = (u64)fb->address >= hhdm_offset ? (u64)fb->address - hhdm_offset : (u64)fb->address;
    u64 size = fb->pitch * fb->height;

    if (fb->memory_model != LIMINE_FRAMEBUFFER_RGB || fb->bpp < 16 || fb->bpp % 8) return -EINVAL;

    // A driver for the card was faster if this is not there any more
    if (!fb_remove_conflicting(phys, size)) return -ENODEV;

    struct simple_card* card = kzalloc(sizeof(*card));

    if (!card) return -ENOMEM;

    card->platform = add_device(number);
    card->screen = card->platform ? ioremap_wc(phys, size) : NULL;

    int error = card->screen ? shadow_card_init(&card->shadow, &simple_driver, &simple_ops, card->platform, fb->width,
                                                fb->height) : -ENOMEM;

    if (error) {
        if (card->platform)
            device_unregister(card->platform);
        if (card->screen)
            iounmap(card->screen);

        kfree(card);
        return error;
    }

    struct shadow_output* output = shadow_add_output(&card->shadow, DRM_MODE_CONNECTOR_Unknown, DRM_MODE_ENCODER_NONE);

    if (output) {
        card->shadow.fixed = true;
        output->screen = card->screen;
        output->pitch = fb->pitch;
        output->bits_per_pixel = fb->bpp;
        output->red = (struct fb_bitfield) { fb->red_mask_shift, fb->red_mask_size, 0 };
        output->green = (struct fb_bitfield) { fb->green_mask_shift, fb->green_mask_size, 0 };
        output->blue = (struct fb_bitfield) { fb->blue_mask_shift, fb->blue_mask_size, 0 };
        output->width = fb->width;
        output->height = fb->height;
        error = shadow_card_register(&card->shadow);
    } else {
        error = -ENOMEM;
    }

    if (error) {
        struct device* platform = card->platform;

        drm_dev_put(&card->shadow.drm);
        device_unregister(platform);
        return error;
    }

    card->aperture = (struct fb_aperture) { .start = phys, .size = size, .remove = simple_remove };
    mutex_lock(&cards_lock);
    card->next = cards;
    cards = card;
    mutex_unlock(&cards_lock);
    fb_aperture_add(&card->aperture);

    return 0;
}

static int simple_init(void) {
    const struct limine_framebuffer_response* response = limine_get_fb();

    for (u64 i = 0; response && i < response->framebuffer_count; i++)
        add_screen(response->framebuffers[i], i);

    return 0;
}

// After the drivers for real cards, which do not need it then
late_initcall(simple_init);

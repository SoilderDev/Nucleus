#ifndef _SHADOW_H
#define _SHADOW_H

#include <nucleus/drm/kms.h>
#include <nucleus/errno.h>
#include <nucleus/video/fb.h>

// Graphics cards that show a part of their own memory. Programs draw into normal memory, and
// what has changed is copied to the card. All that is left for a driver is to set modes.

#define SHADOW_MAX_OUTPUTS 8

struct shadow_card;

struct shadow_output {
    struct shadow_card* card;
    u32 index;
    struct drm_plane primary;
    struct drm_crtc crtc;
    struct drm_encoder encoder;
    struct drm_connector connector;

    // Set by the driver, in set_mode() or before. The colors are at these bits of a pixel.
    u8* screen;
    u32 pitch, bits_per_pixel;
    struct fb_bitfield red, green, blue;

    // Of the monitor; with mode_config->mutex
    bool disconnected;
    u8* edid;                       // belongs to the output, or NULL
    usize edid_size;
    u32 width, height;              // the preferred mode without an EDID
    void* priv;                     // of the driver, but freed with kfree()
};

struct shadow_ops {
    bool (*mode_valid)(struct shadow_output* output, const struct drm_mode_modeinfo* mode);
    // Shows output->screen, which it can set, too. If this fails, the output stays dark.
    int (*set_mode)(struct shadow_output* output, const struct drm_mode_modeinfo* mode);
    void (*disable)(struct shadow_output* output);
    // A part was copied, for cards that do not look by themselves. Optional.
    void (*flush)(struct shadow_output* output, const struct drm_rect* rect);
    // Finds out what is connected: sets the fields above. Optional.
    void (*detect)(struct shadow_output* output);
    void (*release)(struct shadow_card* card);  // frees everything of the driver, and the card
};

struct shadow_card {
    struct drm_device drm;
    const struct shadow_ops* ops;
    struct shadow_output* outputs[SHADOW_MAX_OUTPUTS];
    u32 num_outputs;
    bool fixed;                     // there is only one mode
    bool paused;                    // with copy_lock
    mutex_t copy_lock;
};

#define to_shadow_card(dev) container_of(dev, struct shadow_card, drm)

// The functions of a driver that uses this, for its struct drm_driver
int shadow_dumb_create(struct drm_file* file, struct drm_device* dev, struct drm_mode_create_dumb* args);
struct drm_gem_object* shadow_prime_import(struct drm_device* dev, struct dma_buf* buf);
void shadow_panic_flush(struct drm_device* dev, struct drm_framebuffer* fb);
void shadow_release(struct drm_device* dev);

#define SHADOW_DRIVER                                                                                   \
    .features = DRIVER_GEM | DRIVER_MODESET, .dumb_create = shadow_dumb_create,                         \
    .gem_prime_import = shadow_prime_import, .panic_flush = shadow_panic_flush, .release = shadow_release

// `card` is zeros. If this fails, it is up to the caller, and afterwards to shadow_card_remove().
int shadow_card_init(struct shadow_card* card, const struct drm_driver* driver, const struct shadow_ops* ops,
                     struct device* parent, u32 max_width, u32 max_height);
struct shadow_output* shadow_add_output(struct shadow_card* card, u32 connector_type, u32 encoder_type);   // or NULL
int shadow_card_register(struct shadow_card* card);
void shadow_card_remove(struct shadow_card* card);
// Leaves the memory of the card alone for a while. Afterwards, everything is copied again.
void shadow_card_pause(struct shadow_card* card, bool pause);

// For a driver that needs long until it has a picture: until then, the one of the firmware stays,
// but the memory cannot be used while the card is started.
#ifdef CONFIG_DRM_SIMPLE
void simpledrm_pause(u64 start, u64 size, bool pause);
#else
static inline void simpledrm_pause(u64 start, u64 size, bool pause) {
    (void)start, (void)size, (void)pause;
}
#endif

#endif // _SHADOW_H

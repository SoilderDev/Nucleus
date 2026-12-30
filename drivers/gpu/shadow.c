#include "shadow.h"

#include <nucleus/dev/dma_buf.h>
#include <nucleus/arch/vmm.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/mem/slab.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>

// Buffers ------------------------------------------------------------------------------------------

static void free_object(struct drm_gem_object* obj) {
    drm_gem_object_fini(obj);
    kfree(obj);
}

static const struct drm_gem_object_funcs object_funcs = { .free = free_object };

int shadow_dumb_create(struct drm_file* file, struct drm_device* dev, struct drm_mode_create_dumb* args) {
    if (args->bpp != 32) return -EINVAL;

    struct drm_gem_object* obj = kzalloc(sizeof(*obj));

    if (!obj) return -ENOMEM;

    args->pitch = args->width * 4;
    args->size = ((u64)args->pitch * args->height + PAGE_SIZE - 1) & PAGE_MASK;

    int error = drm_gem_object_init(dev, obj, &object_funcs, args->size);

    if (error) {
        kfree(obj);
        return error;
    }

    error = drm_gem_handle_create(file, obj, &args->handle);
    drm_gem_object_put(obj);

    return error;
}

struct drm_gem_object* shadow_prime_import(struct drm_device* dev, struct dma_buf* buf) {
    struct drm_gem_object* obj = kzalloc(sizeof(*obj));

    if (!obj) return ERR_PTR(-ENOMEM);

    int error = drm_gem_object_init_import(dev, obj, &object_funcs, buf);

    if (!error) return obj;

    kfree(obj);

    return ERR_PTR(error);
}

// Copying ----------------------------------------------------------------------------------------------

static bool is_native(const struct shadow_output* output) {
    return output->bits_per_pixel == 32 && output->red.offset == 16 && output->green.offset == 8 &&
           !output->blue.offset && output->red.length == 8;
}

static u32 put_color(u32 value, const struct fb_bitfield* field) {
    if (field->length <= 8) return value >> (8 - field->length) << field->offset;

    return value << (field->length - 8) << field->offset;
}

static void convert_line(const struct shadow_output* output, u8* to, const u32* from, u32 count) {
    u32 bytes = output->bits_per_pixel / 8;

    for (u32 i = 0; i < count; i++, to += bytes) {
        u32 pixel = from[i];
        u32 value = put_color(pixel >> 16 & 0xFF, &output->red) | put_color(pixel >> 8 & 0xFF, &output->green) |
                    put_color(pixel & 0xFF, &output->blue);

        if (bytes == 4) {
            *(volatile u32*)to = value;
        } else if (bytes == 2) {
            *(volatile u16*)to = value;
        } else {
            to[0] = value;
            to[1] = value >> 8;
            to[2] = value >> 16;
        }
    }
}

// The part of a framebuffer from `rect`, whose upper left corner is at (x, y) of the screen
static void copy_part(struct shadow_output* output, const struct drm_framebuffer* fb, const struct drm_rect* rect,
                      int x, int y) {
    const u8* from = (u8*)fb->obj[0]->vaddr + fb->offsets[0] + (u64)rect->y1 * fb->pitches[0] + rect->x1 * 4;
    u32 width = drm_rect_width(rect);
    u8* to = output->screen + (u64)y * output->pitch + x * (output->bits_per_pixel / 8);

    for (int line = rect->y1; line < rect->y2; line++, from += fb->pitches[0], to += output->pitch) {
        if (is_native(output))
            memcpy(to, from, width * 4);
        else
            convert_line(output, to, (const u32*)from, width);
    }

    struct drm_rect shown = { x, y, x + width, y + drm_rect_height(rect) };

    if (output->card->ops->flush)
        output->card->ops->flush(output, &shown);
}

void shadow_panic_flush(struct drm_device* dev, struct drm_framebuffer* fb) {
    struct shadow_card* card = to_shadow_card(dev);

    for (u32 i = 0; i < card->num_outputs && !card->paused; i++) {
        struct shadow_output* output = card->outputs[i];
        const struct drm_crtc_state* state = output->crtc.state;
        struct drm_rect all = { 0, 0, fb->width, fb->height };

        if (!output->screen || !state->active || !fb->obj[0]->vaddr) continue;
        if (all.x2 > state->mode.hdisplay)
            all.x2 = state->mode.hdisplay;
        if (all.y2 > state->mode.vdisplay)
            all.y2 = state->mode.vdisplay;

        copy_part(output, fb, &all, 0, 0);

        if (output->scans_out && card->ops->panic)
            card->ops->panic(output);
    }
}

void shadow_card_pause(struct shadow_card* card, bool pause) {
    struct drm_mode_config* config = card->drm.mode_config;

    mutex_lock(&config->mutex);
    mutex_lock(&card->copy_lock);
    card->paused = pause;

    for (u32 i = 0; !pause && i < card->num_outputs; i++) {
        struct drm_framebuffer* fb = card->outputs[i]->primary.state->fb;

        if (fb)
            shadow_panic_flush(&card->drm, fb);
    }

    mutex_unlock(&card->copy_lock);
    mutex_unlock(&config->mutex);
}

// Planes --------------------------------------------------------------------------------------------------

static int check_fb(struct drm_device* dev, const struct drm_framebuffer* fb) {
    struct shadow_card* card = to_shadow_card(dev);

    return card->ops->check_fb ? card->ops->check_fb(card, fb) : 0;
}

static bool is_live(const struct drm_framebuffer* fb) {
    return check_fb(fb->dev, fb) > 0;
}

static int primary_check(struct drm_plane* plane, struct drm_atomic_state* state) {
    struct drm_plane_state* new = state->planes[plane->index].new_state;

    if (!new->crtc) return 0;

    int error = check_fb(plane->dev, new->fb);

    if (error < 0) return error;

    return drm_atomic_helper_check_plane_state(new, state->crtcs[new->crtc->index].new_state, false, true);
}

static int primary_prepare(struct drm_plane* plane, struct drm_plane_state* state) {
    if (!state->fb || check_fb(plane->dev, state->fb) > 0) return 0;

    return drm_gem_vmap(state->fb->obj[0]) ? 0 : -ENOMEM;
}

static void primary_update(struct drm_plane* plane, struct drm_atomic_state* state) {
    struct shadow_output* output = container_of(plane, struct shadow_output, primary);
    const struct drm_plane_state* old = state->planes[plane->index].old_state;
    const struct drm_plane_state* new = state->planes[plane->index].new_state;
    struct drm_rect damage;

    if (!output->screen || !new->fb || !new->visible) return;

    bool modeset = drm_atomic_crtc_needs_modeset(state->crtcs[new->crtc->index].new_state);
    bool same = !modeset && old->fb == new->fb && old->visible && !memcmp(&old->src, &new->src, sizeof(old->src));

    if (check_fb(plane->dev, new->fb) > 0) {
        if (!same || !output->scans_out)
            output->card->ops->scan_out(output, new->fb, new->src.x1, new->src.y1);

        output->scans_out = true;
        return;
    }

    // Other buffers can tell what has changed as well, but only since the last one was shown
    if (output->scans_out || (!same && (modeset || !old->fb || !old->visible || !new->damage ||
                  memcmp(&old->src, &new->src, sizeof(old->src)))))
        damage = new->src;
    else if (!drm_atomic_helper_damage_merged(old, new, &damage))
        return;

    mutex_lock(&output->card->copy_lock);

    if (!output->card->paused)
        copy_part(output, new->fb, &damage, damage.x1 - new->src.x1 + new->dst.x1,
                  damage.y1 - new->src.y1 + new->dst.y1);

    mutex_unlock(&output->card->copy_lock);

    if (output->scans_out)
        output->card->ops->scan_out(output, NULL, 0, 0);

    output->scans_out = false;
}

static const struct drm_plane_funcs primary_funcs = {
    .atomic_check = primary_check, .prepare_fb = primary_prepare, .atomic_update = primary_update,
};

static int cursor_check(struct drm_plane* plane, struct drm_atomic_state* state) {
    struct drm_plane_state* new = state->planes[plane->index].new_state;
    u32 size = new->fb ? new->fb->width : 0;

    if (!new->crtc) return 0;

    // 32, 64, 128 and so on, without anything between the lines
    if (size != new->fb->height || size != new->crtc_w || size != new->crtc_h || new->src_x || new->src_y ||
        size < 32 || size & (size - 1) || new->fb->pitches[0] != size * 4)
        return -EINVAL;

    return drm_atomic_helper_check_plane_state(new, state->crtcs[new->crtc->index].new_state, true, true);
}

static int cursor_prepare(struct drm_plane* plane, struct drm_plane_state* state) {
    (void)plane;

    return !state->fb || drm_gem_vmap(state->fb->obj[0]) ? 0 : -ENOMEM;
}

static void cursor_update(struct drm_plane* plane, struct drm_atomic_state* state) {
    struct shadow_output* output = container_of(plane, struct shadow_output, cursor);
    const struct drm_plane_state* old = state->planes[plane->index].old_state;
    const struct drm_plane_state* new = state->planes[plane->index].new_state;
    const struct drm_crtc_state* crtc = state->crtcs[output->crtc.index].new_state;

    if (new->fb)
        output->card->ops->move_cursor(output, new->crtc_x, new->crtc_y);
    if (old->fb != new->fb || (crtc && drm_atomic_crtc_needs_modeset(crtc)))
        output->card->ops->set_cursor(output, new->fb);
}

static const struct drm_plane_funcs cursor_funcs = {
    .atomic_check = cursor_check, .prepare_fb = cursor_prepare, .atomic_update = cursor_update,
};

// CRTCs -----------------------------------------------------------------------------------------------------

static struct shadow_output* crtc_to_output(struct drm_crtc* crtc) {
    return container_of(crtc, struct shadow_output, crtc);
}

static bool crtc_mode_valid(struct drm_crtc* crtc, const struct drm_mode_modeinfo* mode) {
    struct shadow_output* output = crtc_to_output(crtc);
    const struct shadow_card* card = output->card;

    if (card->fixed) return mode->hdisplay == output->width && mode->vdisplay == output->height;

    return !card->ops->mode_valid || card->ops->mode_valid(output, mode);
}

static void crtc_enable(struct drm_crtc* crtc, struct drm_atomic_state* state) {
    struct shadow_output* output = crtc_to_output(crtc);
    const struct shadow_ops* ops = output->card->ops;
    int error = ops->set_mode ? ops->set_mode(output, &state->crtcs[crtc->index].new_state->mode) : 0;

    if (error) {
        pr_err("%s: %s: the mode cannot be set: %d\n", crtc->dev->driver->name, output->connector.name, error);
        output->screen = NULL;
    }

    output->scans_out = false;
    drm_crtc_vblank_on(crtc);
}

static void clear_screen(struct shadow_output* output, const struct drm_mode_modeinfo* mode) {
    if (!output->screen) return;

    for (u32 y = 0; y < mode->vdisplay; y++)
        memset(output->screen + (u64)y * output->pitch, 0, mode->hdisplay * (output->bits_per_pixel / 8));

    struct drm_rect all = { 0, 0, mode->hdisplay, mode->vdisplay };

    if (output->card->ops->flush)
        output->card->ops->flush(output, &all);
}

static void crtc_disable(struct drm_crtc* crtc, struct drm_atomic_state* state) {
    struct shadow_output* output = crtc_to_output(crtc);

    drm_crtc_vblank_off(crtc);

    if (output->card->ops->disable)
        output->card->ops->disable(output);
    else
        clear_screen(output, &state->crtcs[crtc->index].old_state->mode);
}

static i64 vblank_time(struct drm_crtc* crtc) {
    struct shadow_output* output = crtc_to_output(crtc);

    return output->card->ops->vblank_time ? output->card->ops->vblank_time(output) : 0;
}

static bool flip_done(struct drm_crtc* crtc) {
    struct shadow_output* output = crtc_to_output(crtc);

    return !output->card->ops->flip_done || output->card->ops->flip_done(output);
}

static const struct drm_crtc_funcs crtc_funcs = {
    .mode_valid = crtc_mode_valid, .atomic_enable = crtc_enable, .atomic_disable = crtc_disable,
    .enable_vblank = drm_crtc_vblank_start_timer, .disable_vblank = drm_crtc_vblank_cancel_timer,
    .vblank_time = vblank_time, .flip_done = flip_done,
};

// Connectors ---------------------------------------------------------------------------------------------------

static enum drm_connector_status detect(struct drm_connector* connector) {
    struct shadow_output* output = container_of(connector, struct shadow_output, connector);

    if (output->card->ops->detect && drm_dev_enter(connector->dev)) {
        output->card->ops->detect(output);
        drm_dev_exit(connector->dev);
    }

    return output->disconnected ? connector_status_disconnected : connector_status_connected;
}

static int get_modes(struct drm_connector* connector) {
    const struct shadow_output* output = container_of(connector, struct shadow_output, connector);
    int count = output->edid ? drm_connector_update_edid(connector, output->edid, output->edid_size) : 0;

    if (count) return count;

    struct drm_display_mode* mode = drm_cvt_mode(output->width ? output->width : 1024,
                                                 output->height ? output->height : 768, 60);

    if (mode) {
        // Its rules round the width, but this is what there is
        if (output->card->fixed)
            mode->info.hdisplay = output->width;

        mode->info.type |= DRM_MODE_TYPE_PREFERRED;
        drm_mode_probed_add(connector, mode);
        count++;
    }

    const struct drm_mode_config* config = connector->dev->mode_config;

    return output->card->fixed ? count : count + drm_add_modes_noedid(connector, config->max_width, config->max_height);
}

static bool connector_mode_valid(struct drm_connector* connector, const struct drm_mode_modeinfo* mode) {
    return crtc_mode_valid(&container_of(connector, struct shadow_output, connector)->crtc, mode);
}

static const struct drm_connector_funcs connector_funcs = {
    .detect = detect, .get_modes = get_modes, .mode_valid = connector_mode_valid,
};

// Setting up ------------------------------------------------------------------------------------------------------

struct shadow_output* shadow_add_output(struct shadow_card* card, u32 connector_type, u32 encoder_type) {
    static const u32 formats[] = { DRM_FORMAT_XRGB8888 }, cursor_formats[] = { DRM_FORMAT_ARGB8888 };
    struct drm_device* dev = &card->drm;
    struct shadow_output* output = card->num_outputs < SHADOW_MAX_OUTPUTS ? kzalloc(sizeof(*output)) : NULL;

    if (!output) return NULL;

    u32 index = card->num_outputs++;

    card->outputs[index] = output;
    output->card = card;
    output->index = index;
    output->bits_per_pixel = 32;
    output->red = (struct fb_bitfield) { 16, 8, 0 };
    output->green = (struct fb_bitfield) { 8, 8, 0 };
    output->blue = (struct fb_bitfield) { 0, 8, 0 };

    if (drm_plane_init(dev, &output->primary, DRM_PLANE_TYPE_PRIMARY, 1U << index, &primary_funcs, formats, 1,
                       card->modifiers, card->modifier_count))
        return NULL;

    if (card->cursor_size && drm_plane_init(dev, &output->cursor, DRM_PLANE_TYPE_CURSOR, 1U << index, &cursor_funcs,
                                            cursor_formats, 1, NULL, 0))
        return NULL;

    drm_plane_enable_fb_damage_clips(&output->primary);

    if (drm_crtc_init(dev, &output->crtc, &output->primary, card->cursor_size ? &output->cursor : NULL, &crtc_funcs) ||
        drm_connector_init(dev, &output->connector, connector_type, &connector_funcs) ||
        drm_encoder_init(dev, &output->encoder, encoder_type, 1U << index, NULL))
        return NULL;

    drm_connector_attach_encoder(&output->connector, &output->encoder);

    return output;
}

int shadow_card_init(struct shadow_card* card, const struct drm_driver* driver, const struct shadow_ops* ops,
                     struct device* parent, u32 max_width, u32 max_height) {
    int error = drm_dev_init(&card->drm, driver, parent);

    if (error) return error;

    error = drm_mode_config_init(&card->drm);

    if (error) {
        drm_dev_put(&card->drm);
        return error;
    }

    struct drm_mode_config* config = card->drm.mode_config;

    card->ops = ops;
    mutex_init(&card->copy_lock);
    config->min_width = config->min_height = 32;
    config->max_width = max_width;
    config->max_height = max_height;
    config->preferred_depth = 24;
    config->fb_modifiers_not_supported = !ops->check_fb;
    config->is_live = is_live;

    return 0;
}

int shadow_card_register(struct shadow_card* card) {
    int error = drm_vblank_init(&card->drm, card->num_outputs);

    card->drm.mode_config->cursor_width = card->drm.mode_config->cursor_height = card->cursor_size;

    if (!error)
        error = drm_dev_register(&card->drm);
    if (!error)
        drm_fbdev_setup(&card->drm);

    return error;
}

void shadow_card_remove(struct shadow_card* card) {
    drm_dev_unplug(&card->drm);
    drm_atomic_helper_shutdown(&card->drm);
    drm_dev_put(&card->drm);
}

void shadow_release(struct drm_device* dev) {
    struct shadow_card* card = to_shadow_card(dev);

    if (dev->mode_config)
        drm_mode_config_cleanup(dev);

    for (u32 i = 0; i < card->num_outputs; i++) {
        kfree(card->outputs[i]->edid);
        kfree(card->outputs[i]->priv);
        kfree(card->outputs[i]);
    }

    // Without these, it was not set up, and is still that of the driver
    if (card->ops)
        card->ops->release(card);
}

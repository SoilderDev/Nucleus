#include "internal.h"

// The ioctls from before there were atomic changes, for programs that still use them. Each
// makes such a change.

#define MAX_COORDINATE 0xFFFF

// Ends a change: does it, or gives it up if there was an error before
static int finish(struct drm_atomic_state* state, int error, bool nonblock) {
    if (error)
        mutex_unlock(&state->dev->mode_config->mutex);
    else
        error = drm_atomic_commit(state, nonblock);

    drm_atomic_state_put(state);

    return error;
}

static struct drm_framebuffer* find_fb(struct drm_device* dev, u32 id) {
    struct drm_mode_object* obj = drm_mode_object_find(dev, id, DRM_MODE_OBJECT_FB);

    return obj ? obj_to_fb(obj) : NULL;
}

// SETCRTC: a mode, a picture and connectors for a CRTC --------------------------------------------

static int read_connectors(struct drm_device* dev, const struct drm_mode_crtc* args, u32* set) {
    for (u32 i = 0; i < args->count_connectors; i++) {
        u32 id;

        if (get_user(id, (u32*)user_ptr(args->set_connectors_ptr) + i)) return -EFAULT;

        struct drm_connector* connector = drm_connector_find(dev, id);

        if (!connector) return -ENOENT;

        *set |= 1U << connector->index;
    }

    return 0;
}

// The CRTC gets exactly these connectors. Others that lose their last one are switched off.
static int set_connectors(struct drm_atomic_state* state, struct drm_crtc* crtc, u32 set) {
    struct drm_mode_config* config = state->dev->mode_config;

    for (u32 i = 0; i < config->num_connector; i++) {
        bool wanted = set & 1U << i, is_there = config->connectors[i]->state->crtc == crtc;

        if (!wanted && !is_there) continue;

        struct drm_connector_state* one = drm_atomic_get_connector_state(state, config->connectors[i]);
        int error = IS_ERR(one) ? PTR_ERR(one) : drm_atomic_set_crtc_for_connector(state, one, wanted ? crtc : NULL);

        if (error) return error;
    }

    for (u32 i = 0; i < config->num_crtc; i++) {
        struct drm_crtc_state* one = state->crtcs[i].new_state;

        if (!one || config->crtcs[i] == crtc || one->connector_mask) continue;

        int error = drm_atomic_set_mode_for_crtc(one, NULL);

        if (error) return error;

        one->active = false;
    }

    return 0;
}

int drm_atomic_set_config(struct drm_atomic_state* state, struct drm_crtc* crtc, const struct drm_mode_modeinfo* mode,
                          struct drm_framebuffer* fb, u32 x, u32 y, u32 connectors) {
    struct drm_crtc_state* crtc_state = drm_atomic_get_crtc_state(state, crtc);

    if (IS_ERR(crtc_state)) return PTR_ERR(crtc_state);

    int error = drm_atomic_set_mode_for_crtc(crtc_state, mode);

    crtc_state->active = mode;

    if (!error && !mode) {
        error = drm_atomic_disable_plane(state, crtc->primary);

        return error ? error : set_connectors(state, crtc, 0);
    }

    struct drm_plane_state* plane_state = error ? NULL : drm_atomic_get_plane_state(state, crtc->primary);

    if (error) return error;
    if (IS_ERR(plane_state)) return PTR_ERR(plane_state);

    drm_atomic_set_fb_for_plane(plane_state, fb);
    plane_state->crtc_x = plane_state->crtc_y = 0;
    plane_state->crtc_w = mode->hdisplay;
    plane_state->crtc_h = mode->vdisplay;
    plane_state->src_x = x << 16;
    plane_state->src_y = y << 16;
    plane_state->src_w = mode->hdisplay << 16;
    plane_state->src_h = mode->vdisplay << 16;
    error = drm_atomic_set_crtc_for_plane(state, plane_state, crtc);

    return error ? error : set_connectors(state, crtc, connectors);
}

static int check_picture(const struct drm_crtc* crtc, const struct drm_mode_crtc* args,
                         const struct drm_framebuffer* fb) {
    if (!drm_plane_has_format(crtc->primary, fb->format->format, fb->modifier)) return -EINVAL;

    return drm_framebuffer_check_src_coords(args->x << 16, args->y << 16, args->mode.hdisplay << 16,
                                            args->mode.vdisplay << 16, fb);
}

int drm_mode_setcrtc(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_mode_crtc* args = data;
    struct drm_mode_config* config = dev->mode_config;
    struct drm_framebuffer* fb = NULL;
    u32 connectors = 0;

    (void)file;

    if (args->x > MAX_COORDINATE || args->y > MAX_COORDINATE) return -ERANGE;

    struct drm_crtc* crtc = drm_crtc_find(dev, args->crtc_id);

    if (!crtc) return -ENOENT;
    if (args->mode_valid ? !args->count_connectors : args->count_connectors) return -EINVAL;
    if (args->count_connectors > config->num_connector) return -EINVAL;

    struct drm_atomic_state* state = drm_atomic_state_alloc(dev);

    if (!state) return -ENOMEM;

    mutex_lock(&config->mutex);

    int error = 0;

    if (args->mode_valid) {
        // -1: the one that is there already
        fb = args->fb_id == (u32)-1 ? drm_framebuffer_get(crtc->primary->state->fb) : find_fb(dev, args->fb_id);

        if (!fb)
            error = args->fb_id == (u32)-1 ? -EINVAL : -ENOENT;
        if (!error)
            error = drm_mode_validate(&args->mode);
        if (!error)
            error = check_picture(crtc, args, fb);

        args->mode.name[sizeof(args->mode.name) - 1] = '\0';
        args->mode.vrefresh = drm_mode_vrefresh(&args->mode);
    }

    if (!error)
        error = read_connectors(dev, args, &connectors);
    if (!error)
        error = drm_atomic_set_config(state, crtc, args->mode_valid ? &args->mode : NULL, fb, args->x, args->y,
                                      connectors);

    error = finish(state, error, false);
    drm_framebuffer_put(fb);

    return error;
}

// Planes, cursors and page flips -------------------------------------------------------------------

static int show_plane(struct drm_atomic_state* state, struct drm_plane* plane, struct drm_crtc* crtc,
                      struct drm_framebuffer* fb, const struct drm_mode_set_plane* at) {
    if (!fb) return drm_atomic_disable_plane(state, plane);

    struct drm_plane_state* plane_state = drm_atomic_get_plane_state(state, plane);

    if (IS_ERR(plane_state)) return PTR_ERR(plane_state);

    drm_atomic_set_fb_for_plane(plane_state, fb);
    plane_state->crtc_x = at->crtc_x;
    plane_state->crtc_y = at->crtc_y;
    plane_state->crtc_w = at->crtc_w;
    plane_state->crtc_h = at->crtc_h;
    plane_state->src_x = at->src_x;
    plane_state->src_y = at->src_y;
    plane_state->src_w = at->src_w;
    plane_state->src_h = at->src_h;

    return drm_atomic_set_crtc_for_plane(state, plane_state, crtc);
}

int drm_mode_setplane(struct drm_device* dev, void* data, struct drm_file* file) {
    const struct drm_mode_set_plane* args = data;
    struct drm_plane* plane = drm_plane_find(dev, args->plane_id);
    struct drm_framebuffer* fb = NULL;
    struct drm_crtc* crtc = NULL;

    (void)file;

    if (!plane) return -ENOENT;

    if (args->fb_id) {
        fb = find_fb(dev, args->fb_id);
        crtc = drm_crtc_find(dev, args->crtc_id);

        if (!fb || !crtc) {
            drm_framebuffer_put(fb);
            return -ENOENT;
        }
    }

    struct drm_atomic_state* state = drm_atomic_state_alloc(dev);
    int error = -ENOMEM;

    if (state) {
        mutex_lock(&dev->mode_config->mutex);

        const struct drm_crtc* shown_on = plane->state->crtc;

        state->legacy_cursor_update = plane->type == DRM_PLANE_TYPE_CURSOR && (!shown_on || shown_on->cursor == plane);
        error = finish(state, show_plane(state, plane, crtc, fb, args), false);
    }

    drm_framebuffer_put(fb);

    return error;
}

static int cursor(struct drm_device* dev, struct drm_file* file, const struct drm_mode_cursor2* args) {
    struct drm_framebuffer* new_fb = NULL;

    if (!args->flags || (args->flags & ~(u32)(DRM_MODE_CURSOR_BO | DRM_MODE_CURSOR_MOVE))) return -EINVAL;

    struct drm_crtc* crtc = drm_crtc_find(dev, args->crtc_id);

    if (!crtc) return -ENOENT;

    struct drm_plane* plane = crtc->cursor;

    if (!plane) return -ENXIO;

    if ((args->flags & DRM_MODE_CURSOR_BO) && args->handle) {
        struct drm_mode_fb_cmd2 cmd = {
            .width = args->width, .height = args->height, .pixel_format = DRM_FORMAT_ARGB8888,
            .handles = { args->handle }, .pitches = { args->width * 4 },
        };
        int error = drm_framebuffer_create(dev, file, &cmd, &new_fb);

        if (error) return error;
    }

    struct drm_atomic_state* state = drm_atomic_state_alloc(dev);

    if (!state) {
        drm_framebuffer_put(new_fb);
        return -ENOMEM;
    }

    state->legacy_cursor_update = true;
    mutex_lock(&dev->mode_config->mutex);

    struct drm_framebuffer* fb = args->flags & DRM_MODE_CURSOR_BO ? new_fb : plane->state->fb;

    if (args->flags & DRM_MODE_CURSOR_MOVE) {
        crtc->cursor_x = args->x;
        crtc->cursor_y = args->y;
    }

    int error;

    if (!fb && !plane->state->fb) {
        // Nothing to see, only the position is new
        mutex_unlock(&dev->mode_config->mutex);
        drm_atomic_state_put(state);
        error = 0;
    } else {
        struct drm_mode_set_plane at = { .crtc_x = crtc->cursor_x, .crtc_y = crtc->cursor_y };

        if (fb) {
            at.crtc_w = fb->width;
            at.crtc_h = fb->height;
            at.src_w = fb->width << 16;
            at.src_h = fb->height << 16;
        }

        error = show_plane(state, plane, crtc, fb, &at);

        if (!error && (args->flags & DRM_MODE_CURSOR_BO) && fb) {
            state->planes[plane->index].new_state->hotspot_x = args->hot_x;
            state->planes[plane->index].new_state->hotspot_y = args->hot_y;
        }

        error = finish(state, error, false);
    }

    drm_framebuffer_put(new_fb);

    return error;
}

int drm_mode_cursor_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    const struct drm_mode_cursor* args = data;
    struct drm_mode_cursor2 full = {
        .flags = args->flags, .crtc_id = args->crtc_id, .x = args->x, .y = args->y,
        .width = args->width, .height = args->height, .handle = args->handle,
    };

    return cursor(dev, file, &full);
}

int drm_mode_cursor2_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    return cursor(dev, file, data);
}

static int flip(struct drm_atomic_state* state, struct drm_file* file, struct drm_crtc* crtc,
                struct drm_framebuffer* fb, const struct drm_mode_crtc_page_flip* args) {
    const struct drm_plane_state* old = crtc->primary->state;

    // Without a picture there is nothing to flip
    if (!old->fb) return -EBUSY;

    int error = drm_framebuffer_check_src_coords(old->src_x, old->src_y, old->src_w, old->src_h, fb);

    if (error) return error;
    if (old->fb->format != fb->format) return -EINVAL;

    struct drm_plane_state* plane_state = drm_atomic_get_plane_state(state, crtc->primary);

    if (IS_ERR(plane_state)) return PTR_ERR(plane_state);

    struct drm_crtc_state* crtc_state = drm_atomic_get_crtc_state(state, crtc);

    if (IS_ERR(crtc_state)) return PTR_ERR(crtc_state);
    if (!crtc_state->active) return -EINVAL;

    crtc_state->async_flip = args->flags & DRM_MODE_PAGE_FLIP_ASYNC;
    drm_atomic_set_fb_for_plane(plane_state, fb);

    return args->flags & DRM_MODE_PAGE_FLIP_EVENT ? drm_atomic_create_event(file, crtc_state, args->user_data) : 0;
}

int drm_mode_page_flip_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    const struct drm_mode_crtc_page_flip* args = data;

    if ((args->flags & ~(u32)(DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_PAGE_FLIP_ASYNC)) || args->reserved) return -EINVAL;
    if ((args->flags & DRM_MODE_PAGE_FLIP_ASYNC) && !dev->mode_config->async_page_flip) return -EINVAL;

    struct drm_crtc* crtc = drm_crtc_find(dev, args->crtc_id);

    if (!crtc) return -ENOENT;

    struct drm_framebuffer* fb = find_fb(dev, args->fb_id);

    if (!fb) return -ENOENT;

    struct drm_atomic_state* state = drm_atomic_state_alloc(dev);
    int error = -ENOMEM;

    if (state) {
        state->allow_modeset = false;
        mutex_lock(&dev->mode_config->mutex);
        error = finish(state, flip(state, file, crtc, fb, args), true);
    }

    drm_framebuffer_put(fb);

    return error;
}

// Damage -----------------------------------------------------------------------------------------------

int drm_atomic_dirty_fb(struct drm_framebuffer* fb, const struct drm_mode_rect* clips, u32 count) {
    struct drm_device* dev = fb->dev;
    struct drm_mode_config* config = dev->mode_config;
    struct drm_property_blob* damage = count ? drm_property_create_blob(dev, count * sizeof(*clips), clips) : NULL;

    if (IS_ERR(damage) && damage) return PTR_ERR(damage);

    struct drm_atomic_state* state = drm_atomic_state_alloc(dev);
    bool found = false;
    int error = 0;

    if (!state) {
        drm_property_blob_put(damage);
        return -ENOMEM;
    }

    mutex_lock(&config->mutex);

    for (u32 i = 0; !error && i < config->num_plane; i++) {
        if (config->planes[i]->state->fb != fb) continue;

        struct drm_plane_state* one = drm_atomic_get_plane_state(state, config->planes[i]);

        if (IS_ERR(one)) {
            error = PTR_ERR(one);
        } else {
            one->damage = drm_property_blob_get(damage);
            found = true;
        }
    }

    if (found) {
        error = finish(state, error, false);
    } else {
        mutex_unlock(&config->mutex);
        drm_atomic_state_put(state);
    }

    drm_property_blob_put(damage);

    return error;
}

int drm_mode_dirtyfb_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    const struct drm_mode_fb_dirty_cmd* args = data;
    const struct drm_clip_rect* user = user_ptr(args->clips_ptr);
    u32 step = args->flags & DRM_MODE_FB_DIRTY_ANNOTATE_COPY ? 2 : 1;

    (void)file;

    struct drm_framebuffer* fb = find_fb(dev, args->fb_id);

    if (!fb) return -ENOENT;

    // What a program gets on Linux if there is nothing to do. It does not try again.
    if (dev->mode_config->is_live && dev->mode_config->is_live(fb)) {
        drm_framebuffer_put(fb);
        return -ENOSYS;
    }

    struct drm_mode_rect* clips = NULL;
    u32 count = args->num_clips / step;
    int error = 0;

    if (!args->num_clips != !user || args->num_clips % step || args->num_clips > DRM_MODE_FB_DIRTY_MAX_CLIPS)
        error = -EINVAL;

    if (!error && count) {
        clips = kmalloc(count * sizeof(*clips));
        error = clips ? 0 : -ENOMEM;
    }

    // Copies have two rectangles: from and to. Only the first matters, as in Linux.
    for (u32 i = 0; !error && i < count; i++) {
        struct drm_clip_rect one;

        if (copy_from_user(&one, user + i * step, sizeof(one)))
            error = -EFAULT;
        else
            clips[i] = (struct drm_mode_rect) { one.x1, one.y1, one.x2, one.y2 };
    }

    if (!error)
        error = drm_atomic_dirty_fb(fb, clips, count);

    kfree(clips);
    drm_framebuffer_put(fb);

    return error;
}

// Gamma and power --------------------------------------------------------------------------------------

int drm_mode_gamma_get_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    const struct drm_mode_crtc_lut* args = data;
    struct drm_crtc* crtc = drm_crtc_find(dev, args->crtc_id);
    int error = 0;

    (void)file;

    if (!crtc) return -ENOENT;
    if (args->gamma_size != crtc->gamma_size) return -EINVAL;

    mutex_lock(&dev->mode_config->mutex);

    const struct drm_color_lut* lut = crtc->state->gamma_lut ? (void*)crtc->state->gamma_lut->data : NULL;

    for (u32 i = 0; !error && i < crtc->gamma_size; i++) {
        u16 same = crtc->gamma_size > 1 ? i * 0xFFFF / (crtc->gamma_size - 1) : 0;

        if (put_user(lut ? lut[i].red : same, (u16*)user_ptr(args->red) + i) ||
            put_user(lut ? lut[i].green : same, (u16*)user_ptr(args->green) + i) ||
            put_user(lut ? lut[i].blue : same, (u16*)user_ptr(args->blue) + i))
            error = -EFAULT;
    }

    mutex_unlock(&dev->mode_config->mutex);

    return error;
}

int drm_mode_gamma_set_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    const struct drm_mode_crtc_lut* args = data;
    struct drm_crtc* crtc = drm_crtc_find(dev, args->crtc_id);

    (void)file;

    if (!crtc) return -ENOENT;
    if (!crtc->gamma_size) return -ENOSYS;
    if (args->gamma_size != crtc->gamma_size) return -EINVAL;

    struct drm_property_blob* blob = drm_property_create_blob(dev, crtc->gamma_size * sizeof(struct drm_color_lut),
                                                              NULL);

    if (IS_ERR(blob)) return PTR_ERR(blob);

    struct drm_color_lut* lut = (void*)blob->data;
    struct drm_atomic_state* state = drm_atomic_state_alloc(dev);
    int error = state ? 0 : -ENOMEM;

    for (u32 i = 0; !error && i < crtc->gamma_size; i++) {
        if (get_user(lut[i].red, (u16*)user_ptr(args->red) + i) ||
            get_user(lut[i].green, (u16*)user_ptr(args->green) + i) ||
            get_user(lut[i].blue, (u16*)user_ptr(args->blue) + i))
            error = -EFAULT;
    }

    if (error) {
        drm_atomic_state_put(state);
    } else {
        mutex_lock(&dev->mode_config->mutex);

        struct drm_crtc_state* crtc_state = drm_atomic_get_crtc_state(state, crtc);

        if (IS_ERR(crtc_state)) {
            error = PTR_ERR(crtc_state);
        } else {
            drm_property_blob_put(crtc_state->gamma_lut);
            crtc_state->gamma_lut = drm_property_blob_get(blob);
            crtc_state->color_mgmt_changed = true;
        }

        error = finish(state, error, false);
    }

    drm_property_blob_put(blob);

    return error;
}

int drm_connector_set_dpms(struct drm_connector* connector, int dpms) {
    struct drm_device* dev = connector->dev;
    struct drm_mode_config* config = dev->mode_config;
    struct drm_crtc* crtc = connector->state->crtc;
    int old = connector->dpms;

    // There are only two states today
    if (dpms != DRM_MODE_DPMS_ON)
        dpms = DRM_MODE_DPMS_OFF;

    if (dpms == old || !crtc) {
        connector->dpms = dpms;
        mutex_unlock(&config->mutex);
        return 0;
    }

    struct drm_atomic_state* state = drm_atomic_state_alloc(dev);

    if (!state) {
        mutex_unlock(&config->mutex);
        return -ENOMEM;
    }

    struct drm_crtc_state* crtc_state = drm_atomic_get_crtc_state(state, crtc);
    int error = IS_ERR(crtc_state) ? PTR_ERR(crtc_state) : 0;

    connector->dpms = dpms;

    if (!error) {
        crtc_state->active = false;

        // One of them is enough
        for (u32 i = 0; i < config->num_connector; i++) {
            if (config->connectors[i]->state->crtc == crtc && config->connectors[i]->dpms == DRM_MODE_DPMS_ON)
                crtc_state->active = true;
        }
    }

    error = finish(state, error, false);

    if (error)
        connector->dpms = old;

    return error;
}

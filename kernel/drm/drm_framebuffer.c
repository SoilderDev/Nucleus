#include "internal.h"

// Framebuffers: a buffer with a size and a format, and what the formats look like

static const struct drm_format_info formats[] = {
    { DRM_FORMAT_C8, 8, 1, { 1 }, 1, 1, false },
    { DRM_FORMAT_XRGB1555, 15, 1, { 2 }, 1, 1, false },
    { DRM_FORMAT_ARGB1555, 0, 1, { 2 }, 1, 1, true },
    { DRM_FORMAT_RGB565, 16, 1, { 2 }, 1, 1, false },
    { DRM_FORMAT_BGR565, 0, 1, { 2 }, 1, 1, false },
    { DRM_FORMAT_RGB888, 24, 1, { 3 }, 1, 1, false },
    { DRM_FORMAT_BGR888, 0, 1, { 3 }, 1, 1, false },
    { DRM_FORMAT_XRGB8888, 24, 1, { 4 }, 1, 1, false },
    { DRM_FORMAT_XBGR8888, 0, 1, { 4 }, 1, 1, false },
    { DRM_FORMAT_RGBX8888, 0, 1, { 4 }, 1, 1, false },
    { DRM_FORMAT_BGRX8888, 0, 1, { 4 }, 1, 1, false },
    { DRM_FORMAT_ARGB8888, 32, 1, { 4 }, 1, 1, true },
    { DRM_FORMAT_ABGR8888, 0, 1, { 4 }, 1, 1, true },
    { DRM_FORMAT_RGBA8888, 0, 1, { 4 }, 1, 1, true },
    { DRM_FORMAT_BGRA8888, 0, 1, { 4 }, 1, 1, true },
    { DRM_FORMAT_XRGB2101010, 30, 1, { 4 }, 1, 1, false },
    { DRM_FORMAT_ARGB2101010, 0, 1, { 4 }, 1, 1, true },
    { DRM_FORMAT_XBGR2101010, 0, 1, { 4 }, 1, 1, false },
    { DRM_FORMAT_ABGR2101010, 0, 1, { 4 }, 1, 1, true },
    { DRM_FORMAT_XRGB16161616F, 0, 1, { 8 }, 1, 1, false },
    { DRM_FORMAT_ARGB16161616F, 0, 1, { 8 }, 1, 1, true },
    { DRM_FORMAT_XBGR16161616F, 0, 1, { 8 }, 1, 1, false },
    { DRM_FORMAT_ABGR16161616F, 0, 1, { 8 }, 1, 1, true },
    { DRM_FORMAT_YUYV, 0, 1, { 2 }, 2, 1, false },
    { DRM_FORMAT_UYVY, 0, 1, { 2 }, 2, 1, false },
    { DRM_FORMAT_NV12, 0, 2, { 1, 2 }, 2, 2, false },
    { DRM_FORMAT_NV21, 0, 2, { 1, 2 }, 2, 2, false },
    { DRM_FORMAT_P010, 0, 2, { 2, 4 }, 2, 2, false },
    { DRM_FORMAT_YUV420, 0, 3, { 1, 1, 1 }, 2, 2, false },
    { DRM_FORMAT_YVU420, 0, 3, { 1, 1, 1 }, 2, 2, false },
};

const struct drm_format_info* drm_format_info(u32 format) {
    for (u32 i = 0; i < sizeof(formats) / sizeof(formats[0]); i++) {
        if (formats[i].format == format) return &formats[i];
    }

    return NULL;
}

static u32 legacy_format(u32 bpp, u32 depth) {
    for (u32 i = 0; i < sizeof(formats) / sizeof(formats[0]); i++) {
        if (formats[i].depth && formats[i].depth == depth && formats[i].cpp[0] * 8 == bpp) return formats[i].format;
    }

    return 0;
}

bool drm_plane_has_format(const struct drm_plane* plane, u32 format, u64 modifier) {
    bool has_format = false, has_modifier = false;

    for (u32 i = 0; i < plane->format_count; i++)
        has_format |= plane->formats[i] == format;
    for (u32 i = 0; i < plane->modifier_count; i++)
        has_modifier |= plane->modifiers[i] == modifier;

    return has_format && has_modifier;
}

static bool any_plane_has_format(const struct drm_device* dev, u32 format, u64 modifier) {
    const struct drm_mode_config* config = dev->mode_config;

    for (u32 i = 0; i < config->num_plane; i++) {
        if (drm_plane_has_format(config->planes[i], format, modifier)) return true;
    }

    return false;
}

// Making and freeing ---------------------------------------------------------------------------

struct drm_framebuffer* drm_framebuffer_get(struct drm_framebuffer* fb) {
    if (fb)
        drm_mode_object_get(&fb->base);

    return fb;
}

void drm_framebuffer_put(struct drm_framebuffer* fb) {
    if (fb)
        drm_mode_object_put(&fb->base);
}

static void put_objects(struct drm_framebuffer* fb) {
    for (int i = 0; i < 4; i++)
        drm_gem_object_put(fb->obj[i]);
}

static void free_fb(struct drm_mode_object* obj) {
    struct drm_framebuffer* fb = obj_to_fb(obj);
    struct drm_mode_config* config = fb->dev->mode_config;

    drm_mode_object_remove(fb->dev, obj);
    mutex_lock(&config->fb_lock);
    list_del(&fb->node);
    config->num_fb--;
    mutex_unlock(&config->fb_lock);
    put_objects(fb);
    kfree(fb);
}

static int check_command(const struct drm_device* dev, const struct drm_mode_fb_cmd2* cmd,
                         const struct drm_format_info* format) {
    const struct drm_mode_config* config = dev->mode_config;
    bool modifiers = cmd->flags & DRM_MODE_FB_MODIFIERS;

    if (!format || (cmd->flags & ~(u32)(DRM_MODE_FB_INTERLACED | DRM_MODE_FB_MODIFIERS))) return -EINVAL;
    if (modifiers && config->fb_modifiers_not_supported) return -EINVAL;
    if (cmd->width < config->min_width || cmd->width > config->max_width || !cmd->width) return -EINVAL;
    if (cmd->height < config->min_height || cmd->height > config->max_height || !cmd->height) return -EINVAL;
    if (cmd->width % format->hsub || cmd->height % format->vsub) return -EINVAL;

    for (u32 i = 0; i < 4; i++) {
        if (i >= format->num_planes) {
            // Old programs leave something there, but those that know modifiers do not
            if (modifiers && (cmd->handles[i] || cmd->pitches[i] || cmd->offsets[i] || cmd->modifier[i]))
                return -EINVAL;
            continue;
        }

        u32 width = i ? cmd->width / format->hsub : cmd->width;
        u32 height = i ? cmd->height / format->vsub : cmd->height;

        if (!cmd->handles[i] || (u64)width * format->cpp[i] > cmd->pitches[i]) return -EINVAL;
        if ((u64)height * cmd->pitches[i] + cmd->offsets[i] > 0xFFFFFFFF) return -EINVAL;
        if (modifiers && cmd->modifier[i] != cmd->modifier[0]) return -EINVAL;
    }

    return any_plane_has_format(dev, format->format, modifiers ? cmd->modifier[0] : 0) ? 0 : -EINVAL;
}

int drm_framebuffer_create(struct drm_device* dev, struct drm_file* file, const struct drm_mode_fb_cmd2* cmd,
                           struct drm_framebuffer** out) {
    struct drm_mode_config* config = dev->mode_config;
    const struct drm_format_info* format = drm_format_info(cmd->pixel_format);
    int error = check_command(dev, cmd, format);

    if (error) return error;

    struct drm_framebuffer* fb = kzalloc(sizeof(*fb));

    if (!fb) return -ENOMEM;

    fb->dev = dev;
    fb->format = format;
    fb->modifier = cmd->modifier[0];
    fb->width = cmd->width;
    fb->height = cmd->height;
    fb->flags = cmd->flags;
    INIT_LIST_HEAD(&fb->file_node);

    for (u32 i = 0; !error && i < format->num_planes; i++) {
        u32 width = i ? cmd->width / format->hsub : cmd->width;
        u32 height = i ? cmd->height / format->vsub : cmd->height;

        fb->pitches[i] = cmd->pitches[i];
        fb->offsets[i] = cmd->offsets[i];
        fb->obj[i] = drm_gem_object_lookup(file, cmd->handles[i]);

        if (!fb->obj[i])
            error = -ENOENT;
        else if ((u64)(height - 1) * cmd->pitches[i] + width * format->cpp[i] + cmd->offsets[i] > fb->obj[i]->size)
            error = -EINVAL;
    }

    if (!error)
        error = drm_mode_object_add(dev, &fb->base, DRM_MODE_OBJECT_FB, free_fb);

    if (error) {
        put_objects(fb);
        kfree(fb);
        return error;
    }

    mutex_lock(&config->fb_lock);
    list_add_tail(&fb->node, &config->fbs);
    config->num_fb++;
    mutex_unlock(&config->fb_lock);
    *out = fb;

    return 0;
}

// For programs -------------------------------------------------------------------------------------

int drm_mode_addfb2_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_mode_fb_cmd2* args = data;
    struct drm_framebuffer* fb;
    int error = drm_framebuffer_create(dev, file, args, &fb);

    if (error) return error;

    args->fb_id = fb->base.id;
    mutex_lock(&dev->mode_config->fb_lock);
    list_add(&fb->file_node, &file->fbs);
    mutex_unlock(&dev->mode_config->fb_lock);

    return 0;
}

int drm_mode_addfb_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_mode_fb_cmd* args = data;
    struct drm_mode_fb_cmd2 cmd = {
        .width = args->width, .height = args->height, .pixel_format = legacy_format(args->bpp, args->depth),
        .handles = { args->handle }, .pitches = { args->pitch },
    };
    int error = drm_mode_addfb2_ioctl(dev, &cmd, file);

    if (!error)
        args->fb_id = cmd.fb_id;

    return error;
}

static struct drm_framebuffer* find_fb(struct drm_device* dev, u32 id) {
    struct drm_mode_object* obj = drm_mode_object_find(dev, id, DRM_MODE_OBJECT_FB);

    return obj ? obj_to_fb(obj) : NULL;
}

// The reference of the file, which does not know it any more, or NULL
static struct drm_framebuffer* take_from_file(struct drm_device* dev, struct drm_file* file, u32 id) {
    struct drm_framebuffer* fb;
    struct drm_framebuffer* found = NULL;

    mutex_lock(&dev->mode_config->fb_lock);

    list_for_each_entry(fb, &file->fbs, file_node) {
        if (fb->base.id == id)
            found = fb;
    }

    if (found)
        list_del(&found->file_node);

    mutex_unlock(&dev->mode_config->fb_lock);

    return found;
}

int drm_mode_rmfb_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_framebuffer* fb = take_from_file(dev, file, *(u32*)data);

    if (!fb) return -ENOENT;

    // Not shown any more, either
    drm_atomic_remove_fb(fb);
    drm_framebuffer_put(fb);

    return 0;
}

int drm_mode_closefb_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    const struct drm_mode_closefb* args = data;

    if (args->pad) return -EINVAL;

    struct drm_framebuffer* fb = take_from_file(dev, file, args->fb_id);

    if (!fb) return -ENOENT;

    drm_framebuffer_put(fb);

    return 0;
}

void drm_fb_close_file(struct drm_file* file) {
    struct drm_mode_config* config = file->dev->mode_config;

    // Nobody else can use the lists now
    while (!list_empty(&file->fbs)) {
        struct drm_framebuffer* fb = list_entry(file->fbs.next, struct drm_framebuffer, file_node);

        mutex_lock(&config->fb_lock);
        list_del(&fb->file_node);
        mutex_unlock(&config->fb_lock);
        drm_atomic_remove_fb(fb);
        drm_framebuffer_put(fb);
    }

    while (!list_empty(&file->blobs)) {
        struct drm_property_blob* blob = list_entry(file->blobs.next, struct drm_property_blob, file_node);

        list_del(&blob->file_node);
        drm_property_blob_put(blob);
    }
}

int drm_mode_getfb2_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_mode_fb_cmd2* args = data;
    struct drm_framebuffer* fb = find_fb(dev, args->fb_id);
    bool allowed = drm_is_current_master(file) || capable(CAP_SYS_ADMIN);
    int error = 0;

    if (!fb) return -ENOENT;

    args->width = fb->width;
    args->height = fb->height;
    args->pixel_format = fb->format->format;
    args->flags = dev->mode_config->fb_modifiers_not_supported ? 0 : DRM_MODE_FB_MODIFIERS;

    for (u32 i = 0; i < 4; i++) {
        bool used = i < fb->format->num_planes;

        args->handles[i] = 0;
        args->pitches[i] = fb->pitches[i];
        args->offsets[i] = fb->offsets[i];
        args->modifier[i] = used && args->flags ? fb->modifier : 0;

        if (!used || !allowed || error) continue;

        // One handle for each object, not for each plane
        for (u32 j = 0; j < i; j++) {
            if (fb->obj[j] == fb->obj[i])
                args->handles[i] = args->handles[j];
        }

        if (!args->handles[i])
            error = drm_gem_handle_create(file, fb->obj[i], &args->handles[i]);
    }

    for (u32 i = 0; error && i < 4; i++) {
        bool seen = !args->handles[i];

        for (u32 j = 0; j < i; j++)
            seen |= args->handles[j] == args->handles[i];

        if (!seen)
            drm_gem_handle_delete(file, args->handles[i]);
    }

    drm_framebuffer_put(fb);

    return error;
}

int drm_mode_getfb(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_mode_fb_cmd* args = data;
    struct drm_framebuffer* fb = find_fb(dev, args->fb_id);
    int error = 0;

    if (!fb) return -ENOENT;

    if (fb->format->num_planes > 1) {
        error = -EINVAL;
    } else {
        args->width = fb->width;
        args->height = fb->height;
        args->pitch = fb->pitches[0];
        args->bpp = fb->format->cpp[0] * 8;
        args->depth = fb->format->depth;
        args->handle = 0;

        // Others must not see what is on the screen
        if (drm_is_current_master(file) || capable(CAP_SYS_ADMIN))
            error = drm_gem_handle_create(file, fb->obj[0], &args->handle);
    }

    drm_framebuffer_put(fb);

    return error;
}

int drm_framebuffer_check_src_coords(u32 src_x, u32 src_y, u32 src_w, u32 src_h, const struct drm_framebuffer* fb) {
    u64 width = (u64)fb->width << 16, height = (u64)fb->height << 16;

    return src_w > width || src_x > width - src_w || src_h > height || src_y > height - src_h ? -ENOSPC : 0;
}

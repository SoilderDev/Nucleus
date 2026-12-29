#include "internal.h"

// What a card has for its screens: planes, CRTCs and encoders. Connectors are in drm_connector.c.

int drm_mode_config_init(struct drm_device* dev) {
    struct drm_mode_config* config = kzalloc(sizeof(*config));

    if (!config) return -ENOMEM;

    dev->mode_config = config;
    mutex_init(&config->mutex);
    mutex_init(&config->idr_mutex);
    mutex_init(&config->fb_lock);
    init_waitqueue_head(&config->commit_wait);
    idr_init(&config->objects);
    INIT_LIST_HEAD(&config->properties);
    INIT_LIST_HEAD(&config->fbs);

    int error = drm_mode_create_standard_properties(dev);

    if (error)
        drm_mode_config_cleanup(dev);

    return error;
}

static void crtc_cleanup(struct drm_crtc* crtc) {
    destroy_workqueue(crtc->wq);
    drm_atomic_crtc_state_destroy(crtc->state);
    drm_crtc_commit_put(crtc->commit);
    drm_crtc_commit_put(crtc->flip_commit);
    drm_mode_object_remove(crtc->dev, &crtc->base);
}

static void connector_cleanup(struct drm_connector* connector) {
    drm_connector_free_modes(connector);
    drm_property_blob_put(connector->edid);
    kfree(connector->state);
    drm_mode_object_remove(connector->dev, &connector->base);
}

static void plane_cleanup(struct drm_plane* plane) {
    drm_atomic_plane_state_destroy(plane->state);
    drm_property_blob_put(plane->in_formats);
    drm_mode_object_remove(plane->dev, &plane->base);
}

void drm_mode_config_cleanup(struct drm_device* dev) {
    struct drm_mode_config* config = dev->mode_config;

    if (!config) return;

    for (u32 i = 0; i < config->num_crtc; i++)
        crtc_cleanup(config->crtcs[i]);
    for (u32 i = 0; i < config->num_connector; i++)
        connector_cleanup(config->connectors[i]);
    for (u32 i = 0; i < config->num_plane; i++)
        plane_cleanup(config->planes[i]);
    for (u32 i = 0; i < config->num_encoder; i++)
        drm_mode_object_remove(dev, &config->encoders[i]->base);

    drm_vblank_cleanup(dev);
    drm_property_destroy_all(dev);
    idr_destroy(&config->objects);
    dev->mode_config = NULL;
    kfree(config);
}

// Planes -------------------------------------------------------------------------------------

static int create_in_formats(struct drm_plane* plane) {
    u32 formats_size = plane->format_count * sizeof(u32);
    u32 modifiers_offset = (sizeof(struct drm_format_modifier_blob) + formats_size + 7) & ~7U;
    u32 parts = (plane->format_count + 63) / 64;    // each entry only has room for 64 formats
    u32 entries = parts * plane->modifier_count;
    struct drm_property_blob* blob = drm_property_create_blob(
        plane->dev, modifiers_offset + entries * sizeof(struct drm_format_modifier), NULL);

    if (IS_ERR(blob)) return PTR_ERR(blob);

    struct drm_format_modifier_blob* header = (void*)blob->data;
    struct drm_format_modifier* entry = (void*)(blob->data + modifiers_offset);

    *header = (struct drm_format_modifier_blob) {
        .version = 1, .count_formats = plane->format_count, .formats_offset = sizeof(*header),
        .count_modifiers = entries, .modifiers_offset = modifiers_offset,
    };
    memcpy(blob->data + sizeof(*header), plane->formats, formats_size);

    for (u32 i = 0; i < plane->modifier_count; i++) {
        for (u32 part = 0; part < parts; part++, entry++) {
            u32 left = plane->format_count - part * 64;

            entry->modifier = plane->modifiers[i];
            entry->offset = part * 64;
            entry->formats = left >= 64 ? ~0ULL : (1ULL << left) - 1;
        }
    }

    plane->in_formats = blob;
    drm_object_attach_property(&plane->base, plane->dev->mode_config->in_formats, blob->base.id);

    return 0;
}

int drm_plane_init(struct drm_device* dev, struct drm_plane* plane, u32 type, u32 possible_crtcs,
                   const struct drm_plane_funcs* funcs, const u32* formats, u32 format_count,
                   const u64* modifiers, u32 modifier_count) {
    static const u64 linear = DRM_FORMAT_MOD_LINEAR;
    struct drm_mode_config* config = dev->mode_config;

    if (config->num_plane == DRM_MAX_PIPES) return -ENOSPC;

    plane->dev = dev;
    plane->type = type;
    plane->possible_crtcs = possible_crtcs;
    plane->funcs = funcs;
    plane->formats = formats;
    plane->format_count = format_count;
    plane->modifiers = modifiers ? modifiers : &linear;
    plane->modifier_count = modifiers ? modifier_count : 1;
    plane->state = kzalloc(sizeof(*plane->state));

    if (!plane->state) return -ENOMEM;

    plane->state->plane = plane;

    int error = drm_mode_object_add(dev, &plane->base, DRM_MODE_OBJECT_PLANE, NULL);

    if (error) {
        kfree(plane->state);
        return error;
    }

    plane->index = config->num_plane;
    config->planes[config->num_plane++] = plane;

    struct drm_property* const properties[] = {
        config->fb_id, config->in_fence_fd, config->crtc_id, config->crtc_x, config->crtc_y, config->crtc_w,
        config->crtc_h, config->src_x, config->src_y, config->src_w, config->src_h,
    };

    drm_object_attach_property(&plane->base, config->plane_type, type);

    for (u32 i = 0; i < sizeof(properties) / sizeof(properties[0]); i++)
        drm_object_attach_property(&plane->base, properties[i], 0);

    if (type == DRM_PLANE_TYPE_CURSOR && drm_core_check_feature(dev, DRIVER_CURSOR_HOTSPOT)) {
        drm_object_attach_property(&plane->base, config->hotspot_x, 0);
        drm_object_attach_property(&plane->base, config->hotspot_y, 0);
    }

    return config->fb_modifiers_not_supported ? 0 : create_in_formats(plane);
}

void drm_plane_enable_fb_damage_clips(struct drm_plane* plane) {
    drm_object_attach_property(&plane->base, plane->dev->mode_config->fb_damage_clips, 0);
}

// CRTCs and encoders -----------------------------------------------------------------------------------

int drm_crtc_init(struct drm_device* dev, struct drm_crtc* crtc, struct drm_plane* primary, struct drm_plane* cursor,
                  const struct drm_crtc_funcs* funcs) {
    struct drm_mode_config* config = dev->mode_config;

    if (config->num_crtc == DRM_MAX_PIPES) return -ENOSPC;

    crtc->dev = dev;
    crtc->index = config->num_crtc;
    crtc->primary = primary;
    crtc->cursor = cursor;
    crtc->funcs = funcs;
    crtc->fence_context = dma_fence_context_alloc(1);
    crtc->state = kzalloc(sizeof(*crtc->state));

    if (!crtc->state) return -ENOMEM;

    char name[24];

    snprintf(name, sizeof(name), "drm-crtc%u", crtc->index);
    crtc->state->crtc = crtc;
    crtc->wq = alloc_ordered_workqueue(name);

    int error = crtc->wq ? drm_mode_object_add(dev, &crtc->base, DRM_MODE_OBJECT_CRTC, NULL) : -ENOMEM;

    if (error) {
        if (crtc->wq)
            destroy_workqueue(crtc->wq);

        kfree(crtc->state);
        return error;
    }

    config->crtcs[config->num_crtc++] = crtc;

    if (primary && !primary->possible_crtcs)
        primary->possible_crtcs = 1U << crtc->index;
    if (cursor && !cursor->possible_crtcs)
        cursor->possible_crtcs = 1U << crtc->index;

    drm_object_attach_property(&crtc->base, config->active, 0);
    drm_object_attach_property(&crtc->base, config->mode_id, 0);
    drm_object_attach_property(&crtc->base, config->out_fence_ptr, 0);

    return 0;
}

int drm_crtc_enable_color_mgmt(struct drm_crtc* crtc, u32 gamma_size) {
    crtc->gamma_size = gamma_size;
    drm_object_attach_property(&crtc->base, crtc->dev->mode_config->gamma_lut, 0);
    drm_object_attach_property(&crtc->base, crtc->dev->mode_config->gamma_lut_size, gamma_size);

    return 0;
}

int drm_encoder_init(struct drm_device* dev, struct drm_encoder* encoder, u32 type, u32 possible_crtcs,
                     const struct drm_encoder_funcs* funcs) {
    struct drm_mode_config* config = dev->mode_config;

    if (config->num_encoder == DRM_MAX_PIPES) return -ENOSPC;

    encoder->dev = dev;
    encoder->encoder_type = type;
    encoder->possible_crtcs = possible_crtcs;
    encoder->funcs = funcs;

    int error = drm_mode_object_add(dev, &encoder->base, DRM_MODE_OBJECT_ENCODER, NULL);

    if (error) return error;

    encoder->index = config->num_encoder;
    encoder->possible_clones = 1U << encoder->index;
    config->encoders[config->num_encoder++] = encoder;

    return 0;
}

// Telling programs ----------------------------------------------------------------------------------------

struct id_list {
    u32* user;
    u32 room, count;
    bool failed;
};

static void add_id(struct id_list* list, u32 id) {
    if (list->count < list->room && put_user(id, list->user + list->count))
        list->failed = true;

    list->count++;
}

int drm_mode_getresources(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_mode_card_res* args = data;
    struct drm_mode_config* config = dev->mode_config;
    struct id_list fbs = { user_ptr(args->fb_id_ptr), args->count_fbs, 0, false };
    struct id_list crtcs = { user_ptr(args->crtc_id_ptr), args->count_crtcs, 0, false };
    struct id_list encoders = { user_ptr(args->encoder_id_ptr), args->count_encoders, 0, false };
    struct id_list connectors = { user_ptr(args->connector_id_ptr), args->count_connectors, 0, false };
    struct drm_framebuffer* fb;

    mutex_lock(&config->fb_lock);

    list_for_each_entry(fb, &file->fbs, file_node)
        add_id(&fbs, fb->base.id);

    mutex_unlock(&config->fb_lock);

    for (u32 i = 0; i < config->num_crtc; i++)
        add_id(&crtcs, config->crtcs[i]->base.id);
    for (u32 i = 0; i < config->num_encoder; i++)
        add_id(&encoders, config->encoders[i]->base.id);
    for (u32 i = 0; i < config->num_connector; i++)
        add_id(&connectors, config->connectors[i]->base.id);

    args->count_fbs = fbs.count;
    args->count_crtcs = crtcs.count;
    args->count_encoders = encoders.count;
    args->count_connectors = connectors.count;
    args->min_width = config->min_width;
    args->max_width = config->max_width;
    args->min_height = config->min_height;
    args->max_height = config->max_height;

    return fbs.failed || crtcs.failed || encoders.failed || connectors.failed ? -EFAULT : 0;
}

int drm_mode_getcrtc(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_mode_crtc* args = data;
    struct drm_crtc* crtc = drm_crtc_find(dev, args->crtc_id);

    (void)file;

    if (!crtc) return -ENOENT;

    mutex_lock(&dev->mode_config->mutex);

    const struct drm_plane_state* plane = crtc->primary ? crtc->primary->state : NULL;

    args->gamma_size = crtc->gamma_size;
    args->fb_id = plane && plane->fb ? plane->fb->base.id : 0;
    args->x = plane ? plane->src_x >> 16 : 0;
    args->y = plane ? plane->src_y >> 16 : 0;
    args->mode_valid = crtc->state->enable;

    if (crtc->state->enable)
        args->mode = crtc->state->mode;

    mutex_unlock(&dev->mode_config->mutex);

    return 0;
}

int drm_mode_getencoder(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_mode_get_encoder* args = data;
    struct drm_mode_config* config = dev->mode_config;
    struct drm_mode_object* obj = drm_mode_object_find(dev, args->encoder_id, DRM_MODE_OBJECT_ENCODER);

    (void)file;

    if (!obj) return -ENOENT;

    const struct drm_encoder* encoder = obj_to_encoder(obj);

    args->encoder_type = encoder->encoder_type;
    args->possible_crtcs = encoder->possible_crtcs;
    args->possible_clones = encoder->possible_clones;
    args->crtc_id = 0;
    mutex_lock(&config->mutex);

    for (u32 i = 0; i < config->num_connector; i++) {
        const struct drm_connector_state* state = config->connectors[i]->state;

        if (state->best_encoder == encoder && state->crtc)
            args->crtc_id = state->crtc->base.id;
    }

    mutex_unlock(&config->mutex);

    return 0;
}

static bool plane_is_hidden(const struct drm_plane* plane, const struct drm_file* file) {
    // Older programs would take it for one more picture
    if (plane->type != DRM_PLANE_TYPE_OVERLAY && !file->universal_planes) return true;

    // The cursor would be at the wrong place, if the program does not know about hotspots
    return plane->type == DRM_PLANE_TYPE_CURSOR && drm_core_check_feature(plane->dev, DRIVER_CURSOR_HOTSPOT) &&
           file->atomic && !file->cursor_hotspot;
}

int drm_mode_getplane_res(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_mode_get_plane_res* args = data;
    struct drm_mode_config* config = dev->mode_config;
    struct id_list planes = { user_ptr(args->plane_id_ptr), args->count_planes, 0, false };

    for (u32 i = 0; i < config->num_plane; i++) {
        if (!plane_is_hidden(config->planes[i], file))
            add_id(&planes, config->planes[i]->base.id);
    }

    args->count_planes = planes.count;

    return planes.failed ? -EFAULT : 0;
}

int drm_mode_getplane(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_mode_get_plane* args = data;
    struct drm_plane* plane = drm_plane_find(dev, args->plane_id);

    (void)file;

    if (!plane) return -ENOENT;

    mutex_lock(&dev->mode_config->mutex);
    args->crtc_id = plane->state->crtc ? plane->state->crtc->base.id : 0;
    args->fb_id = plane->state->fb ? plane->state->fb->base.id : 0;
    mutex_unlock(&dev->mode_config->mutex);

    args->possible_crtcs = plane->possible_crtcs;
    args->gamma_size = 0;

    if (args->count_format_types >= plane->format_count &&
        copy_to_user(user_ptr(args->format_type_ptr), plane->formats, plane->format_count * sizeof(u32)))
        return -EFAULT;

    args->count_format_types = plane->format_count;

    return 0;
}

#include "internal.h"
#include <nucleus/fs/vfs.h>

// Atomic changes by programs: a list of objects with new values for their properties

static cstr fence_driver_name(struct dma_fence* fence) {
    (void)fence;

    return "drm";
}

static cstr fence_timeline_name(struct dma_fence* fence) {
    (void)fence;

    return "crtc";
}

static const struct dma_fence_ops crtc_fence_ops = {
    .get_driver_name = fence_driver_name, .get_timeline_name = fence_timeline_name,
};

// Replaces a blob. The size has to be a multiple of `element`, or exactly `size`.
static int replace_blob(struct drm_device* dev, struct drm_property_blob** blob, u64 id, usize element, usize size) {
    struct drm_property_blob* new = NULL;

    if (id) {
        new = drm_property_lookup_blob(dev, id);

        if (!new) return -EINVAL;

        if (new->length % element || (size && new->length != size)) {
            drm_property_blob_put(new);
            return -EINVAL;
        }
    }

    drm_property_blob_put(*blob);
    *blob = new;

    return 0;
}

static int set_mode_blob(struct drm_crtc_state* state, u64 id) {
    struct drm_property_blob* blob = NULL;
    struct drm_mode_modeinfo mode = { 0 };
    int error = replace_blob(state->crtc->dev, &blob, id, sizeof(mode), sizeof(mode));

    if (error) return error;

    if (blob) {
        memcpy(&mode, blob->data, sizeof(mode));
        error = drm_mode_validate(&mode);

        if (error) {
            drm_property_blob_put(blob);
            return error;
        }

        mode.name[sizeof(mode.name) - 1] = '\0';
        mode.vrefresh = drm_mode_vrefresh(&mode);
    }

    drm_property_blob_put(state->mode_blob);
    state->mode_blob = blob;
    state->mode = mode;
    state->enable = blob;

    return 0;
}

static int set_crtc_property(struct drm_atomic_state* state, struct drm_crtc* crtc, struct drm_property* property,
                             u64 value) {
    struct drm_mode_config* config = state->dev->mode_config;
    struct drm_crtc_state* crtc_state = drm_atomic_get_crtc_state(state, crtc);

    if (IS_ERR(crtc_state)) return PTR_ERR(crtc_state);

    if (property == config->active) {
        crtc_state->active = value;
    } else if (property == config->mode_id) {
        return set_mode_blob(crtc_state, value);
    } else if (property == config->gamma_lut) {
        crtc_state->color_mgmt_changed = true;

        return replace_blob(state->dev, &crtc_state->gamma_lut, value, sizeof(struct drm_color_lut),
                            crtc->gamma_size * sizeof(struct drm_color_lut));
    } else if (property == config->out_fence_ptr) {
        i32* user = user_ptr(value);

        if (!user) return 0;
        if (put_user(-1, user)) return -EFAULT;

        state->crtcs[crtc->index].out_fence_ptr = user;
    } else {
        return -EINVAL;
    }

    return 0;
}

static int set_connector_property(struct drm_atomic_state* state, struct drm_connector* connector,
                                  struct drm_property* property, u64 value) {
    struct drm_mode_config* config = state->dev->mode_config;
    struct drm_connector_state* conn_state = drm_atomic_get_connector_state(state, connector);

    if (IS_ERR(conn_state)) return PTR_ERR(conn_state);

    if (property == config->crtc_id) {
        struct drm_crtc* crtc = value ? drm_crtc_find(state->dev, value) : NULL;

        return value && !crtc ? -EACCES : drm_atomic_set_crtc_for_connector(state, conn_state, crtc);
    }

    // Programs can only say that it is good again
    if (property == config->link_status) {
        if (conn_state->link_status != DRM_MODE_LINK_STATUS_GOOD)
            conn_state->link_status = value;

        return 0;
    }

    return -EINVAL;
}

static int set_plane_property(struct drm_atomic_state* state, struct drm_plane* plane, struct drm_property* property,
                              u64 value) {
    struct drm_device* dev = state->dev;
    struct drm_mode_config* config = dev->mode_config;
    struct drm_plane_state* s = drm_atomic_get_plane_state(state, plane);

    if (IS_ERR(s)) return PTR_ERR(s);

    if (property == config->fb_id) {
        struct drm_mode_object* obj = value ? drm_mode_object_find(dev, value, DRM_MODE_OBJECT_FB) : NULL;

        drm_atomic_set_fb_for_plane(s, obj ? obj_to_fb(obj) : NULL);
        drm_mode_object_put(obj);
    } else if (property == config->in_fence_fd) {
        if (s->fence) return -EINVAL;
        if ((i64)value == -1) return 0;

        s->fence = sync_file_get_fence(value);

        return s->fence ? 0 : -EINVAL;
    } else if (property == config->crtc_id) {
        struct drm_crtc* crtc = value ? drm_crtc_find(dev, value) : NULL;

        return value && !crtc ? -EACCES : drm_atomic_set_crtc_for_plane(state, s, crtc);
    } else if (property == config->fb_damage_clips) {
        return replace_blob(dev, &s->damage, value, sizeof(struct drm_mode_rect), 0);
    } else if (property == config->crtc_x) {
        s->crtc_x = value;
    } else if (property == config->crtc_y) {
        s->crtc_y = value;
    } else if (property == config->crtc_w) {
        s->crtc_w = value;
    } else if (property == config->crtc_h) {
        s->crtc_h = value;
    } else if (property == config->src_x) {
        s->src_x = value;
    } else if (property == config->src_y) {
        s->src_y = value;
    } else if (property == config->src_w) {
        s->src_w = value;
    } else if (property == config->src_h) {
        s->src_h = value;
    } else if (property == config->hotspot_x) {
        s->hotspot_x = value;
    } else if (property == config->hotspot_y) {
        s->hotspot_y = value;
    } else {
        return -EINVAL;
    }

    return 0;
}

int drm_atomic_set_property(struct drm_atomic_state* state, struct drm_file* file, struct drm_mode_object* obj,
                            struct drm_property* property, u64 value) {
    struct drm_mode_object* ref;
    int error = -EINVAL;

    (void)file;

    if (!drm_property_change_valid_get(state->dev, property, value, &ref)) return -EINVAL;

    if (obj->type == DRM_MODE_OBJECT_CRTC)
        error = set_crtc_property(state, obj_to_crtc(obj), property, value);
    else if (obj->type == DRM_MODE_OBJECT_CONNECTOR)
        error = set_connector_property(state, obj_to_connector(obj), property, value);
    else if (obj->type == DRM_MODE_OBJECT_PLANE)
        error = set_plane_property(state, obj_to_plane(obj), property, value);

    drm_mode_object_put(ref);

    return error;
}

static u64 id_or_zero(struct drm_mode_object* obj, const void* container) {
    return container ? obj->id : 0;
}

#define ID(pointer) id_or_zero(&(pointer)->base, pointer)

static bool get_plane_property(const struct drm_mode_config* config, const struct drm_plane_state* s,
                               const struct drm_property* property, u64* value) {
    const struct { const struct drm_property* property; u64 value; } values[] = {
        { config->fb_id, ID(s->fb) }, { config->crtc_id, ID(s->crtc) }, { config->in_fence_fd, (u64)-1 },
        { config->crtc_x, (i64)s->crtc_x }, { config->crtc_y, (i64)s->crtc_y },
        { config->crtc_w, s->crtc_w }, { config->crtc_h, s->crtc_h },
        { config->src_x, s->src_x }, { config->src_y, s->src_y }, { config->src_w, s->src_w },
        { config->src_h, s->src_h }, { config->hotspot_x, (i64)s->hotspot_x },
        { config->hotspot_y, (i64)s->hotspot_y }, { config->fb_damage_clips, ID(s->damage) },
    };

    for (u32 i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
        if (values[i].property == property) {
            *value = values[i].value;
            return true;
        }
    }

    return false;
}

void drm_atomic_get_property(struct drm_mode_object* obj, struct drm_property* property, u64* value) {
    if (obj->type == DRM_MODE_OBJECT_PLANE) {
        const struct drm_plane* plane = obj_to_plane(obj);

        if (get_plane_property(plane->dev->mode_config, plane->state, property, value)) return;
    } else if (obj->type == DRM_MODE_OBJECT_CRTC) {
        const struct drm_crtc* crtc = obj_to_crtc(obj);
        const struct drm_mode_config* config = crtc->dev->mode_config;

        *value = 0;

        if (property == config->out_fence_ptr) return;

        if (property == config->active) {
            *value = crtc->state->active;
            return;
        }

        if (property == config->mode_id) {
            *value = ID(crtc->state->mode_blob);
            return;
        }

        if (property == config->gamma_lut) {
            *value = ID(crtc->state->gamma_lut);
            return;
        }
    } else if (obj->type == DRM_MODE_OBJECT_CONNECTOR) {
        const struct drm_connector* connector = obj_to_connector(obj);
        const struct drm_mode_config* config = connector->dev->mode_config;

        if (property == config->dpms) {
            *value = connector->dpms;
            return;
        }

        if (property == config->crtc_id) {
            *value = ID(connector->state->crtc);
            return;
        }

        if (property == config->link_status) {
            *value = connector->state->link_status;
            return;
        }
    }

    for (u32 i = 0; i < obj->property_count; i++) {
        if (obj->properties[i] == property)
            *value = obj->values[i];
    }
}

// The ioctl ----------------------------------------------------------------------------------------

static int read_properties(struct drm_atomic_state* state, struct drm_file* file, const struct drm_mode_atomic* args) {
    const u32* objects = user_ptr(args->objs_ptr);
    const u32* counts = user_ptr(args->count_props_ptr);
    const u32* ids = user_ptr(args->props_ptr);
    const u64* values = user_ptr(args->prop_values_ptr);
    int error = 0;

    for (u32 i = 0; !error && i < args->count_objs; i++) {
        u32 id, count;

        if (get_user(id, objects + i)) return -EFAULT;

        struct drm_mode_object* obj = drm_mode_object_find(state->dev, id, DRM_MODE_OBJECT_ANY);

        if (!obj) return -ENOENT;

        if (!obj->property_count)
            error = -ENOENT;
        else if (get_user(count, counts + i))
            error = -EFAULT;

        for (u32 j = 0; !error && j < count; j++, ids++, values++) {
            u32 property_id;
            u64 value;

            if (get_user(property_id, ids) || get_user(value, values)) {
                error = -EFAULT;
                break;
            }

            struct drm_property* property = drm_mode_obj_find_property(obj, property_id);

            error = property ? drm_atomic_set_property(state, file, obj, property, value) : -ENOENT;
        }

        drm_mode_object_put(obj);
    }

    return error;
}

struct out_fences {
    struct { i32* user; int fd; } list[DRM_MAX_PIPES];
    u32 count;
};

// A descriptor that tells when the picture is on the screen
static int create_out_fence(struct drm_crtc* crtc, struct drm_crtc_state* state, i32* user, struct out_fences* out) {
    struct dma_fence* fence = kzalloc(sizeof(*fence));

    if (!fence) return -ENOMEM;

    dma_fence_init(fence, &crtc_fence_ops, crtc->fence_context, ++crtc->fence_seqno);
    state->event->base.fence = fence;

    int fd = sync_file_create(fence);

    if (fd < 0) return fd;

    out->list[out->count].user = user;
    out->list[out->count++].fd = fd;

    return put_user(fd, user) ? -EFAULT : 0;
}

static int prepare_events(struct drm_atomic_state* state, struct drm_file* file, const struct drm_mode_atomic* args,
                          struct out_fences* out) {
    struct drm_mode_config* config = state->dev->mode_config;
    bool wants_event = args->flags & DRM_MODE_PAGE_FLIP_EVENT, any = false;

    for (u32 i = 0; i < config->num_crtc; i++) {
        struct drm_crtc_state* crtc_state = state->crtcs[i].new_state;
        i32* user = state->crtcs[i].out_fence_ptr;

        if (!crtc_state) continue;

        any = true;

        if (!wants_event && !user) continue;

        int error = drm_atomic_create_event(wants_event ? file : NULL, crtc_state, args->user_data);

        if (!error && user)
            error = create_out_fence(config->crtcs[i], crtc_state, user, out);
        if (error) return error;
    }

    // Nobody would ever send it
    return wants_event && !any ? -EINVAL : 0;
}

static void drop_out_fences(struct out_fences* out) {
    for (u32 i = 0; i < out->count; i++) {
        put_user(-1, out->list[i].user);
        vfs_close(out->list[i].fd);
    }
}

int drm_mode_atomic_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    const struct drm_mode_atomic* args = data;
    struct drm_mode_config* config = dev->mode_config;
    struct out_fences out = { .count = 0 };
    bool test = args->flags & DRM_MODE_ATOMIC_TEST_ONLY;

    if (!file->atomic || (args->flags & ~(u32)DRM_MODE_ATOMIC_FLAGS) || args->reserved) return -EINVAL;
    if ((args->flags & DRM_MODE_PAGE_FLIP_ASYNC) && !config->async_page_flip) return -EINVAL;
    if (test && (args->flags & DRM_MODE_PAGE_FLIP_EVENT)) return -EINVAL;

    struct drm_atomic_state* state = drm_atomic_state_alloc(dev);

    if (!state) return -ENOMEM;

    state->allow_modeset = args->flags & DRM_MODE_ATOMIC_ALLOW_MODESET;
    mutex_lock(&config->mutex);

    int error = read_properties(state, file, args);

    for (u32 i = 0; !error && i < config->num_crtc; i++) {
        if (state->crtcs[i].new_state)
            state->crtcs[i].new_state->async_flip = args->flags & DRM_MODE_PAGE_FLIP_ASYNC;
    }

    if (!error && test)
        error = drm_atomic_check_only(state);
    else if (!error)
        error = prepare_events(state, file, args, &out);

    if (error || test)
        mutex_unlock(&config->mutex);
    else
        error = drm_atomic_commit(state, args->flags & DRM_MODE_ATOMIC_NONBLOCK);

    drm_atomic_state_put(state);

    if (error)
        drop_out_fences(&out);

    return error;
}

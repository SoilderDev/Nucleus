#include "virtgpu.h"

// Screens: each scanout of the host is a CRTC with a connector

#define MAX_SIZE     8192
#define CURSOR_SIZE  64

static struct vgpu_output* crtc_to_output(struct drm_crtc* crtc) {
    return container_of(crtc, struct vgpu_output, crtc);
}

static void set_scanout(struct vgpu_output* output, u32 resource, const struct gpu_rect* rect) {
    struct vgpu_command* command = vgpu_command_alloc(CMD_SET_SCANOUT, sizeof(struct gpu_set_scanout));

    if (!command) return;

    struct gpu_set_scanout* scanout = (void*)command->command;

    scanout->scanout_id = output->index;
    scanout->resource_id = resource;

    if (rect)
        scanout->rect = *rect;

    vgpu_send(output->gpu, command, NULL);
}

static void flush(struct vgpu* gpu, u32 resource, const struct gpu_rect* rect) {
    struct vgpu_command* command = vgpu_command_alloc(CMD_RESOURCE_FLUSH, sizeof(struct gpu_resource_flush));

    if (!command) return;

    struct gpu_resource_flush* request = (void*)command->command;

    request->resource_id = resource;
    request->rect = *rect;
    vgpu_send(gpu, command, NULL);
}

static struct gpu_rect to_gpu_rect(const struct drm_rect* rect) {
    return (struct gpu_rect) { rect->x1, rect->y1, drm_rect_width(rect), drm_rect_height(rect) };
}

static u64 offset_in(const struct drm_framebuffer* fb, const struct gpu_rect* rect) {
    return fb->offsets[0] + (u64)rect->y * fb->pitches[0] + rect->x * 4;
}

// Planes ------------------------------------------------------------------------------------------

static int primary_check(struct drm_plane* plane, struct drm_atomic_state* state) {
    struct drm_plane_state* new = state->planes[plane->index].new_state;

    if (!new->crtc) return 0;

    // The host has no idea of a distance between lines, so it has to fit to the resource
    if (new->fb->pitches[0] % 4 || new->fb->offsets[0] % 4) return -EINVAL;

    return drm_atomic_helper_check_plane_state(new, state->crtcs[new->crtc->index].new_state, false, true);
}

static void primary_update(struct drm_plane* plane, struct drm_atomic_state* state) {
    struct vgpu_output* output = container_of(plane, struct vgpu_output, primary);
    struct vgpu* gpu = output->gpu;
    const struct drm_plane_state* old = state->planes[plane->index].old_state;
    const struct drm_plane_state* new = state->planes[plane->index].new_state;
    struct drm_rect damage;

    if (!new->fb || !new->visible) {
        set_scanout(output, 0, NULL);
        return;
    }

    bool modeset = drm_atomic_crtc_needs_modeset(state->crtcs[new->crtc->index].new_state);
    bool same = !modeset && old->fb == new->fb && old->visible && !memcmp(&old->src, &new->src, sizeof(old->src));
    const struct vgpu_object* obj = to_vgpu_object(new->fb->obj[0]);

    // Another resource does not have what has changed before in this one
    if (!same)
        damage = new->src;
    else if (!drm_atomic_helper_damage_merged(old, new, &damage))
        return;

    struct gpu_rect rect = to_gpu_rect(&damage), all = to_gpu_rect(&new->src);

    if (obj->dumb) {
        struct vgpu_command* transfer = vgpu_transfer_2d(obj, &rect, offset_in(new->fb, &rect));

        if (transfer)
            vgpu_send(gpu, transfer, NULL);
    }

    if (!same)
        set_scanout(output, obj->resource, &all);

    flush(gpu, obj->resource, &rect);
}

static const struct drm_plane_funcs primary_funcs = { .atomic_check = primary_check, .atomic_update = primary_update };

static int cursor_check(struct drm_plane* plane, struct drm_atomic_state* state) {
    struct drm_plane_state* new = state->planes[plane->index].new_state;

    if (!new->crtc) return 0;

    return drm_atomic_helper_check_plane_state(new, state->crtcs[new->crtc->index].new_state, true, true);
}

static void cursor_update(struct drm_plane* plane, struct drm_atomic_state* state) {
    struct vgpu_output* output = container_of(plane, struct vgpu_output, cursor);
    struct vgpu* gpu = output->gpu;
    const struct drm_plane_state* old = state->planes[plane->index].old_state;
    const struct drm_plane_state* new = state->planes[plane->index].new_state;
    const struct vgpu_object* obj = new->fb ? to_vgpu_object(new->fb->obj[0]) : NULL;
    u32 crtc = output->crtc.index;
    bool modeset = state->crtcs[crtc].new_state && drm_atomic_crtc_needs_modeset(state->crtcs[crtc].new_state);
    bool changed = old->fb != new->fb || modeset;

    if (obj && obj->dumb && changed) {
        // The other queue does not wait for this one, so we have to
        struct gpu_rect all = { 0, 0, new->crtc_w, new->crtc_h };
        struct vgpu_command* transfer = vgpu_transfer_2d(obj, &all, new->fb->offsets[0]);

        if (transfer)
            vgpu_call(gpu, transfer, NULL, 0);

        vgpu_command_put(transfer);
    }

    struct vgpu_command* command = vgpu_command_alloc(changed ? CMD_UPDATE_CURSOR : CMD_MOVE_CURSOR,
                                                      sizeof(struct gpu_update_cursor));

    if (!command) return;

    struct gpu_update_cursor* update = (void*)command->command;

    update->pos.scanout_id = output->index;
    update->pos.x = new->crtc_x;
    update->pos.y = new->crtc_y;
    update->resource_id = obj ? obj->resource : 0;
    update->hot_x = new->hotspot_x;
    update->hot_y = new->hotspot_y;
    vgpu_send_cursor(gpu, command);
}

static const struct drm_plane_funcs cursor_funcs = { .atomic_check = cursor_check, .atomic_update = cursor_update };

// CRTCs ----------------------------------------------------------------------------------------------

static void crtc_enable(struct drm_crtc* crtc, struct drm_atomic_state* state) {
    (void)state;
    drm_crtc_vblank_on(crtc);
}

static void crtc_disable(struct drm_crtc* crtc, struct drm_atomic_state* state) {
    (void)state;
    drm_crtc_vblank_off(crtc);
    set_scanout(crtc_to_output(crtc), 0, NULL);
}

static const struct drm_crtc_funcs crtc_funcs = {
    .atomic_enable = crtc_enable, .atomic_disable = crtc_disable,
    .enable_vblank = drm_crtc_vblank_start_timer, .disable_vblank = drm_crtc_vblank_cancel_timer,
};

// Connectors --------------------------------------------------------------------------------------------

static enum drm_connector_status detect(struct drm_connector* connector) {
    const struct vgpu_output* output = container_of(connector, struct vgpu_output, connector);

    return output->enabled ? connector_status_connected : connector_status_disconnected;
}

static int get_modes(struct drm_connector* connector) {
    const struct vgpu_output* output = container_of(connector, struct vgpu_output, connector);
    int count = drm_connector_update_edid(connector, output->edid, output->edid_size);

    if (count) return count;

    // The size of the window on the host, and others that it takes as well
    u32 width = output->rect.width ? output->rect.width : 1024;
    u32 height = output->rect.height ? output->rect.height : 768;
    struct drm_display_mode* mode = drm_cvt_mode(width, height, 60);

    count = drm_add_modes_noedid(connector, MAX_SIZE, MAX_SIZE);

    if (mode) {
        mode->info.type |= DRM_MODE_TYPE_PREFERRED;
        drm_mode_probed_add(connector, mode);
        count++;
    }

    return count;
}

static const struct drm_connector_funcs connector_funcs = { .detect = detect, .get_modes = get_modes };

static int read_edid(struct vgpu* gpu, struct vgpu_output* output) {
    struct vgpu_command* command = vgpu_command_alloc(CMD_GET_EDID, sizeof(struct gpu_get_edid));
    struct gpu_resp_edid* response = kzalloc(sizeof(*response));
    int error = command && response ? 0 : -ENOMEM;

    if (!error) {
        ((struct gpu_get_edid*)command->command)->scanout = output->index;
        error = vgpu_call(gpu, command, response, sizeof(*response));
    }

    if (!error && response->size <= sizeof(response->edid)) {
        u8* edid = kmalloc(sizeof(response->edid));

        if (edid)
            memcpy(edid, response->edid, sizeof(response->edid));

        mutex_lock(&gpu->config->mutex);

        u8* old = output->edid;

        output->edid = edid;
        output->edid_size = edid ? response->size : 0;
        mutex_unlock(&gpu->config->mutex);
        kfree(old);
    }

    vgpu_command_put(command);
    kfree(response);

    return error;
}

// What the host would like to have on its screens
int vgpu_read_displays(struct vgpu* gpu) {
    struct vgpu_command* command = vgpu_command_alloc(CMD_GET_DISPLAY_INFO, sizeof(struct gpu_ctrl_hdr));
    struct gpu_resp_display_info* info = kzalloc(sizeof(*info));
    int error = command && info ? vgpu_call(gpu, command, info, sizeof(*info)) : -ENOMEM;

    if (!error) {
        mutex_lock(&gpu->config->mutex);

        for (u32 i = 0; i < gpu->num_outputs; i++) {
            gpu->outputs[i].rect = info->modes[i].rect;
            gpu->outputs[i].enabled = info->modes[i].enabled;
        }

        mutex_unlock(&gpu->config->mutex);
    }

    for (u32 i = 0; !error && gpu->has_edid && i < gpu->num_outputs; i++)
        error = read_edid(gpu, &gpu->outputs[i]);

    vgpu_command_put(command);
    kfree(info);

    return error;
}

// Setting up ------------------------------------------------------------------------------------------------

static int init_output(struct vgpu* gpu, u32 index) {
    static const u32 primary_formats[] = { DRM_FORMAT_XRGB8888 };
    static const u32 cursor_formats[] = { DRM_FORMAT_ARGB8888 };
    struct drm_device* dev = &gpu->drm;
    struct vgpu_output* output = &gpu->outputs[index];

    output->gpu = gpu;
    output->index = index;

    int error = drm_plane_init(dev, &output->primary, DRM_PLANE_TYPE_PRIMARY, 1U << index, &primary_funcs,
                               primary_formats, 1, NULL, 0);

    if (error) return error;

    drm_plane_enable_fb_damage_clips(&output->primary);
    error = drm_plane_init(dev, &output->cursor, DRM_PLANE_TYPE_CURSOR, 1U << index, &cursor_funcs, cursor_formats, 1,
                           NULL, 0);

    if (!error)
        error = drm_crtc_init(dev, &output->crtc, &output->primary, &output->cursor, &crtc_funcs);
    if (!error)
        error = drm_connector_init(dev, &output->connector, DRM_MODE_CONNECTOR_VIRTUAL, &connector_funcs);
    if (!error)
        error = drm_encoder_init(dev, &output->encoder, DRM_MODE_ENCODER_VIRTUAL, 1U << index, NULL);
    if (!error)
        drm_connector_attach_encoder(&output->connector, &output->encoder);

    return error;
}

int vgpu_modeset_init(struct vgpu* gpu) {
    int error = drm_mode_config_init(&gpu->drm);

    if (error) return error;

    struct drm_mode_config* config = gpu->config = gpu->drm.mode_config;

    config->min_width = config->min_height = 32;
    config->max_width = config->max_height = MAX_SIZE;
    config->cursor_width = config->cursor_height = CURSOR_SIZE;
    config->fb_modifiers_not_supported = true;

    for (u32 i = 0; !error && i < gpu->num_outputs; i++)
        error = init_output(gpu, i);

    return error ? error : drm_vblank_init(&gpu->drm, gpu->num_outputs);
}

void vgpu_panic_flush(struct drm_device* dev, struct drm_framebuffer* fb) {
    struct vgpu* gpu = to_vgpu(dev);
    struct gpu_rect all = { 0, 0, fb->width, fb->height };
    u32 resource = to_vgpu_object(fb->obj[0])->resource;
    struct gpu_transfer_2d* transfer = (void*)gpu->panic_commands[0]->command;
    struct gpu_set_scanout* scanout = (void*)gpu->panic_commands[1]->command;
    struct gpu_resource_flush* request = (void*)gpu->panic_commands[2]->command;

    transfer->rect = scanout->rect = request->rect = all;
    transfer->resource_id = scanout->resource_id = request->resource_id = resource;
    vgpu_panic_send(gpu, gpu->panic_commands, 3);
}

#include "internal.h"

// Changes of what the screens show. A change goes through these steps:
//
//   1. drm_atomic_get_*_state() copies the state of what changes, and the caller edits it
//   2. drm_atomic_check_only() finds out whether it is possible, without any effect
//   3. drm_atomic_commit() makes it the current state. Until here with mode_config->mutex.
//   4. commit_tail() programs the hardware: at once, or in the work queue of the CRTC. It
//      waits for earlier changes of the same CRTCs, and for the pictures to be ready.
//   5. The next vblank shows the picture. Then the event is sent, and the old buffers are free.

#define PATIENCE ns_to_ticks(10000000000ULL)    // for something that should not take long

// The parts of a change that are there
#define for_each_crtc_in(state, i) \
    for (u32 i = 0; i < (state)->dev->mode_config->num_crtc; i++) if ((state)->crtcs[i].new_state)
#define for_each_plane_in(state, i) \
    for (u32 i = 0; i < (state)->dev->mode_config->num_plane; i++) if ((state)->planes[i].new_state)
#define for_each_connector_in(state, i) \
    for (u32 i = 0; i < (state)->dev->mode_config->num_connector; i++) if ((state)->connectors[i].new_state)

// States -----------------------------------------------------------------------------------------

struct drm_crtc_state* drm_atomic_crtc_state_duplicate(struct drm_crtc* crtc) {
    struct drm_crtc_state* state = kmalloc(sizeof(*state));

    if (!state) return NULL;

    *state = *crtc->state;
    drm_property_blob_get(state->mode_blob);
    drm_property_blob_get(state->gamma_lut);
    state->planes_changed = state->mode_changed = state->active_changed = false;
    state->connectors_changed = state->color_mgmt_changed = state->async_flip = false;
    state->event = NULL;

    return state;
}

void drm_atomic_crtc_state_destroy(struct drm_crtc_state* state) {
    if (!state) return;

    // It was not used
    if (state->event)
        drm_event_cancel_free(state->crtc->dev, &state->event->base);

    drm_property_blob_put(state->mode_blob);
    drm_property_blob_put(state->gamma_lut);
    kfree(state);
}

static struct drm_plane_state* duplicate_plane_state(struct drm_plane* plane) {
    struct drm_plane_state* state = kmalloc(sizeof(*state));

    if (!state) return NULL;

    *state = *plane->state;
    drm_framebuffer_get(state->fb);
    state->fence = NULL;
    state->damage = NULL;

    return state;
}

void drm_atomic_plane_state_destroy(struct drm_plane_state* state) {
    if (!state) return;

    drm_framebuffer_put(state->fb);
    dma_fence_put(state->fence);
    drm_property_blob_put(state->damage);
    kfree(state);
}

struct drm_atomic_state* drm_atomic_state_alloc(struct drm_device* dev) {
    struct drm_atomic_state* state = kzalloc(sizeof(*state));

    if (!state) return NULL;

    state->count = 1;
    state->dev = dev;
    state->allow_modeset = true;

    return state;
}

void drm_atomic_state_put(struct drm_atomic_state* state) {
    if (!state || __atomic_sub_fetch(&state->count, 1, __ATOMIC_ACQ_REL)) return;

    for (u32 i = 0; i < DRM_MAX_PIPES; i++) {
        drm_atomic_plane_state_destroy(state->planes[i].state);
        kfree(state->connectors[i].state);
        drm_atomic_crtc_state_destroy(state->crtcs[i].state);
        drm_crtc_commit_put(state->crtcs[i].commit);
        drm_crtc_commit_put(state->crtcs[i].previous);
        drm_crtc_commit_put(state->crtcs[i].previous_flip);
    }

    kfree(state);
}

struct drm_crtc_state* drm_atomic_get_crtc_state(struct drm_atomic_state* state, struct drm_crtc* crtc) {
    u32 i = crtc->index;

    if (state->crtcs[i].new_state) return state->crtcs[i].new_state;

    struct drm_crtc_state* copy = drm_atomic_crtc_state_duplicate(crtc);

    if (!copy) return ERR_PTR(-ENOMEM);

    state->crtcs[i].old_state = crtc->state;
    state->crtcs[i].state = state->crtcs[i].new_state = copy;

    return copy;
}

struct drm_plane_state* drm_atomic_get_plane_state(struct drm_atomic_state* state, struct drm_plane* plane) {
    u32 i = plane->index;

    if (state->planes[i].new_state) return state->planes[i].new_state;

    struct drm_plane_state* copy = duplicate_plane_state(plane);

    if (!copy) return ERR_PTR(-ENOMEM);

    state->planes[i].old_state = plane->state;
    state->planes[i].state = state->planes[i].new_state = copy;

    // The CRTC takes part in everything that its planes do
    if (copy->crtc) {
        struct drm_crtc_state* crtc_state = drm_atomic_get_crtc_state(state, copy->crtc);

        if (IS_ERR(crtc_state)) return (void*)crtc_state;
    }

    return copy;
}

struct drm_connector_state* drm_atomic_get_connector_state(struct drm_atomic_state* state,
                                                           struct drm_connector* connector) {
    u32 i = connector->index;

    if (state->connectors[i].new_state) return state->connectors[i].new_state;

    struct drm_connector_state* copy = kmalloc(sizeof(*copy));

    if (!copy) return ERR_PTR(-ENOMEM);

    *copy = *connector->state;
    state->connectors[i].old_state = connector->state;
    state->connectors[i].state = state->connectors[i].new_state = copy;

    if (copy->crtc) {
        struct drm_crtc_state* crtc_state = drm_atomic_get_crtc_state(state, copy->crtc);

        if (IS_ERR(crtc_state)) return (void*)crtc_state;
    }

    return copy;
}

int drm_atomic_set_mode_for_crtc(struct drm_crtc_state* state, const struct drm_mode_modeinfo* mode) {
    struct drm_property_blob* blob = NULL;

    if (mode) {
        if (state->mode_blob && !memcmp(&state->mode, mode, sizeof(*mode))) return 0;

        blob = drm_property_create_blob(state->crtc->dev, sizeof(*mode), mode);

        if (IS_ERR(blob)) return PTR_ERR(blob);
    }

    drm_property_blob_put(state->mode_blob);
    state->mode_blob = blob;
    state->enable = mode;

    if (mode)
        state->mode = *mode;
    else
        memset(&state->mode, 0, sizeof(state->mode));

    return 0;
}

int drm_atomic_set_crtc_for_plane(struct drm_atomic_state* state, struct drm_plane_state* plane_state,
                                  struct drm_crtc* crtc) {
    struct drm_plane* plane = plane_state->plane;

    if (plane_state->crtc == crtc) return 0;

    if (plane_state->crtc) {
        struct drm_crtc_state* crtc_state = drm_atomic_get_crtc_state(state, plane_state->crtc);

        if (IS_ERR(crtc_state)) return PTR_ERR(crtc_state);

        crtc_state->plane_mask &= ~(1U << plane->index);
    }

    plane_state->crtc = crtc;

    if (crtc) {
        struct drm_crtc_state* crtc_state = drm_atomic_get_crtc_state(state, crtc);

        if (IS_ERR(crtc_state)) return PTR_ERR(crtc_state);

        crtc_state->plane_mask |= 1U << plane->index;
    }

    return 0;
}

void drm_atomic_set_fb_for_plane(struct drm_plane_state* state, struct drm_framebuffer* fb) {
    struct drm_framebuffer* old = state->fb;

    state->fb = drm_framebuffer_get(fb);
    drm_framebuffer_put(old);
}

int drm_atomic_set_crtc_for_connector(struct drm_atomic_state* state, struct drm_connector_state* conn_state,
                                      struct drm_crtc* crtc) {
    u32 bit = 1U << conn_state->connector->index;

    if (conn_state->crtc == crtc) return 0;

    if (conn_state->crtc) {
        struct drm_crtc_state* crtc_state = drm_atomic_get_crtc_state(state, conn_state->crtc);

        if (IS_ERR(crtc_state)) return PTR_ERR(crtc_state);

        crtc_state->connector_mask &= ~bit;
    }

    conn_state->crtc = crtc;

    if (crtc) {
        struct drm_crtc_state* crtc_state = drm_atomic_get_crtc_state(state, crtc);

        if (IS_ERR(crtc_state)) return PTR_ERR(crtc_state);

        crtc_state->connector_mask |= bit;
    }

    return 0;
}

int drm_atomic_disable_plane(struct drm_atomic_state* state, struct drm_plane* plane) {
    struct drm_plane_state* plane_state = drm_atomic_get_plane_state(state, plane);

    if (IS_ERR(plane_state)) return PTR_ERR(plane_state);

    drm_atomic_set_fb_for_plane(plane_state, NULL);
    plane_state->crtc_x = plane_state->crtc_y = 0;
    plane_state->crtc_w = plane_state->crtc_h = 0;
    plane_state->src_x = plane_state->src_y = plane_state->src_w = plane_state->src_h = 0;

    return drm_atomic_set_crtc_for_plane(state, plane_state, NULL);
}

// Checking ------------------------------------------------------------------------------------------

static int check_plane(const struct drm_plane_state* old, const struct drm_plane_state* new) {
    const struct drm_framebuffer* fb = new->fb;

    if (!new->crtc != !fb) return -EINVAL;
    if (!new->crtc) return 0;
    if (!(new->plane->possible_crtcs & 1U << new->crtc->index)) return -EINVAL;
    if (!drm_plane_has_format(new->plane, fb->format->format, fb->modifier)) return -EINVAL;

    if (new->crtc_w > INT32_MAX || new->crtc_x > INT32_MAX - (i32)new->crtc_w || new->crtc_h > INT32_MAX ||
        new->crtc_y > INT32_MAX - (i32)new->crtc_h) return -ERANGE;

    int error = drm_framebuffer_check_src_coords(new->src_x, new->src_y, new->src_w, new->src_h, fb);

    if (error) return error;

    const struct drm_mode_rect* clips = new->damage ? (void*)new->damage->data : NULL;
    u32 count = new->damage ? new->damage->length / sizeof(*clips) : 0;

    // Too large ones are fine on Linux as well, and are cut later
    for (u32 i = 0; i < count; i++) {
        if (clips[i].x1 < 0 || clips[i].y1 < 0 || clips[i].x1 >= clips[i].x2 || clips[i].y1 >= clips[i].y2)
            return -EINVAL;
    }

    // It has to be off in between
    return old->crtc && old->crtc != new->crtc ? -EINVAL : 0;
}

static int check_crtc(const struct drm_crtc_state* old, const struct drm_crtc_state* new) {
    if (new->active && !new->enable) return -EINVAL;

    // There will be no vblank to send it
    return new->event && !new->active && !old->active ? -EINVAL : 0;
}

static struct drm_encoder* pick_encoder(struct drm_connector* connector, const struct drm_crtc* crtc) {
    struct drm_mode_config* config = connector->dev->mode_config;

    for (u32 i = 0; i < config->num_encoder; i++) {
        if ((connector->possible_encoders & 1U << i) && (config->encoders[i]->possible_crtcs & 1U << crtc->index))
            return config->encoders[i];
    }

    return NULL;
}

// Finds the encoder between a connector and its CRTC
static int route(struct drm_atomic_state* state, u32 index) {
    struct drm_mode_config* config = state->dev->mode_config;
    const struct drm_connector_state* old = state->connectors[index].old_state;
    struct drm_connector_state* new = state->connectors[index].new_state;

    if (old->crtc != new->crtc || old->link_status != new->link_status) {
        if (old->crtc)
            state->crtcs[old->crtc->index].new_state->connectors_changed = true;
        if (new->crtc)
            state->crtcs[new->crtc->index].new_state->connectors_changed = true;
    }

    if (!new->crtc) {
        new->best_encoder = NULL;
        return 0;
    }

    struct drm_encoder* encoder = pick_encoder(new->connector, new->crtc);

    if (!encoder) return -EINVAL;

    // Each only has one signal
    for (u32 i = 0; i < config->num_connector; i++) {
        const struct drm_connector_state* other = state->connectors[i].new_state;

        if (!other)
            other = config->connectors[i]->state;
        if (i != index && other->crtc && other->best_encoder == encoder) return -EINVAL;
    }

    if (new->best_encoder != encoder)
        state->crtcs[new->crtc->index].new_state->connectors_changed = true;

    new->best_encoder = encoder;

    return 0;
}

static int add_affected(struct drm_atomic_state* state, u32 connectors, u32 planes) {
    struct drm_mode_config* config = state->dev->mode_config;

    for (u32 i = 0; i < config->num_connector; i++) {
        if (!(connectors & 1U << i)) continue;

        struct drm_connector_state* one = drm_atomic_get_connector_state(state, config->connectors[i]);

        if (IS_ERR(one)) return PTR_ERR(one);
    }

    for (u32 i = 0; i < config->num_plane; i++) {
        if (!(planes & 1U << i)) continue;

        struct drm_plane_state* one = drm_atomic_get_plane_state(state, config->planes[i]);

        if (IS_ERR(one)) return PTR_ERR(one);
    }

    return 0;
}

static int check_modeset(struct drm_atomic_state* state) {
    struct drm_mode_config* config = state->dev->mode_config;

    for_each_crtc_in(state, i) {
        const struct drm_crtc_state* old = state->crtcs[i].old_state;
        struct drm_crtc_state* new = state->crtcs[i].new_state;

        if (!drm_mode_equal(&old->mode, &new->mode) || old->enable != new->enable)
            new->mode_changed = true;
        if (old->enable != new->enable)
            new->connectors_changed = true;
        if (old->active != new->active)
            new->active_changed = true;
        if (new->enable != !!new->connector_mask) return -EINVAL;
    }

    for_each_connector_in(state, i) {
        int error = route(state, i);

        if (error) return error;
    }

    for_each_crtc_in(state, i) {
        const struct drm_crtc_state* old = state->crtcs[i].old_state;
        struct drm_crtc_state* new = state->crtcs[i].new_state;

        if (!drm_atomic_crtc_needs_modeset(new)) continue;
        if (!state->allow_modeset) return -EINVAL;

        const struct drm_crtc_funcs* funcs = config->crtcs[i]->funcs;

        if (new->enable && funcs->mode_valid && !funcs->mode_valid(config->crtcs[i], &new->mode)) return -EINVAL;

        // Everything on it is switched off and on again
        int error = add_affected(state, old->connector_mask | new->connector_mask, new->plane_mask);

        if (error) return error;
    }

    // Now that all connectors are there
    for_each_crtc_in(state, i) {
        struct drm_crtc_state* new = state->crtcs[i].new_state;

        new->encoder_mask = 0;

        for (u32 j = 0; j < config->num_connector; j++) {
            const struct drm_connector_state* one = state->connectors[j].new_state;

            if (!one)
                one = config->connectors[j]->state;
            if (one->crtc == config->crtcs[i] && one->best_encoder)
                new->encoder_mask |= 1U << one->best_encoder->index;
        }
    }

    return 0;
}

int drm_atomic_check_only(struct drm_atomic_state* state) {
    struct drm_mode_config* config = state->dev->mode_config;
    int error = 0;

    for_each_plane_in(state, i) {
        error = check_plane(state->planes[i].old_state, state->planes[i].new_state);
        if (error) return error;
    }

    for_each_crtc_in(state, i) {
        error = check_crtc(state->crtcs[i].old_state, state->crtcs[i].new_state);
        if (error) return error;
    }

    error = check_modeset(state);

    if (error) return error;

    for_each_plane_in(state, i) {
        const struct drm_crtc* old_crtc = state->planes[i].old_state->crtc;
        const struct drm_crtc* new_crtc = state->planes[i].new_state->crtc;
        struct drm_plane* plane = config->planes[i];

        if (old_crtc)
            state->crtcs[old_crtc->index].new_state->planes_changed = true;
        if (new_crtc)
            state->crtcs[new_crtc->index].new_state->planes_changed = true;
        if (plane->funcs->atomic_check)
            error = plane->funcs->atomic_check(plane, state);
        if (error) return error;
    }

    for_each_crtc_in(state, i) {
        struct drm_crtc* crtc = config->crtcs[i];

        if (crtc->funcs->atomic_check)
            error = crtc->funcs->atomic_check(crtc, state);
        if (error) return error;
    }

    return 0;
}

int drm_atomic_helper_check_plane_state(struct drm_plane_state* state, const struct drm_crtc_state* crtc_state,
                                        bool can_position, bool can_update_disabled) {
    struct drm_rect* src = &state->src;
    struct drm_rect* dst = &state->dst;
    int width = crtc_state && crtc_state->enable ? crtc_state->mode.hdisplay : 0;
    int height = crtc_state && crtc_state->enable ? crtc_state->mode.vdisplay : 0;

    state->visible = false;

    if (!state->fb) return 0;
    if (!crtc_state->enable && !can_update_disabled) return -EINVAL;
    if (state->src_w >> 16 != state->crtc_w || state->src_h >> 16 != state->crtc_h) return -ERANGE;

    *src = (struct drm_rect) { state->src_x >> 16, state->src_y >> 16, 0, 0 };
    *dst = (struct drm_rect) {
        state->crtc_x, state->crtc_y, state->crtc_x + (int)state->crtc_w, state->crtc_y + (int)state->crtc_h,
    };

    if (!can_position && (dst->x1 || dst->y1 || dst->x2 != width || dst->y2 != height)) return -EINVAL;

    if (dst->x1 < 0) {
        src->x1 -= dst->x1;
        dst->x1 = 0;
    }

    if (dst->y1 < 0) {
        src->y1 -= dst->y1;
        dst->y1 = 0;
    }

    if (dst->x2 > width)
        dst->x2 = width;
    if (dst->y2 > height)
        dst->y2 = height;

    src->x2 = src->x1 + drm_rect_width(dst);
    src->y2 = src->y1 + drm_rect_height(dst);
    state->visible = drm_rect_visible(dst);

    return 0;
}

bool drm_atomic_helper_damage_merged(const struct drm_plane_state* old, const struct drm_plane_state* state,
                                     struct drm_rect* rect) {
    if (!state->fb || !state->visible) return false;

    *rect = state->src;

    bool moved = !old->visible || memcmp(&old->src, &state->src, sizeof(old->src));

    if (moved || !state->damage) return true;

    const struct drm_mode_rect* clips = (void*)state->damage->data;
    struct drm_rect all = { INT32_MAX, INT32_MAX, 0, 0 };

    for (u32 i = 0; i < state->damage->length / sizeof(*clips); i++) {
        struct drm_rect one = { clips[i].x1, clips[i].y1, clips[i].x2, clips[i].y2 };

        // Only what can be seen
        if (one.x1 < rect->x1) one.x1 = rect->x1;
        if (one.y1 < rect->y1) one.y1 = rect->y1;
        if (one.x2 > rect->x2) one.x2 = rect->x2;
        if (one.y2 > rect->y2) one.y2 = rect->y2;
        if (!drm_rect_visible(&one)) continue;

        if (one.x1 < all.x1) all.x1 = one.x1;
        if (one.y1 < all.y1) all.y1 = one.y1;
        if (one.x2 > all.x2) all.x2 = one.x2;
        if (one.y2 > all.y2) all.y2 = one.y2;
    }

    *rect = all;

    return drm_rect_visible(rect);
}

// Doing it --------------------------------------------------------------------------------------------

void drm_crtc_commit_put(struct drm_crtc_commit* commit) {
    if (commit && !__atomic_sub_fetch(&commit->count, 1, __ATOMIC_ACQ_REL))
        kfree(commit);
}

static struct drm_crtc_commit* commit_get(struct drm_crtc_commit* commit) {
    if (commit)
        __atomic_add_fetch(&commit->count, 1, __ATOMIC_RELAXED);

    return commit;
}

static void set_done(struct drm_device* dev, bool* flag) {
    __atomic_store_n(flag, true, __ATOMIC_RELEASE);
    wake_up_all(&dev->mode_config->commit_wait);
}

void drm_crtc_commit_flip_done(struct drm_device* dev, struct drm_crtc_commit* commit) {
    set_done(dev, &commit->flip_done);
}

static bool is_done(const bool* flag) {
    return __atomic_load_n(flag, __ATOMIC_ACQUIRE);
}

static void wait_done(struct drm_device* dev, u32 crtc, const bool* flag, cstr what) {
    if (!wait_event_deadline(dev->mode_config->commit_wait, is_done(flag), timer_ticks() + PATIENCE))
        pr_err("drm: card%d: CRTC %u: timeout while waiting for %s\n", dev->index, crtc, what);
}

int drm_atomic_create_event(struct drm_file* file, struct drm_crtc_state* state, u64 user_data) {
    struct drm_pending_vblank_event* event = kzalloc(sizeof(*event));

    if (!event) return -ENOMEM;

    event->event.base.type = DRM_EVENT_FLIP_COMPLETE;
    event->event.base.length = sizeof(event->event.vbl);
    event->event.vbl.user_data = user_data;
    event->event.vbl.crtc_id = state->crtc->base.id;

    int error = file ? drm_event_reserve_init(file, &event->base, &event->event.base) : 0;

    if (error) {
        kfree(event);
        return error;
    }

    state->event = event;

    return 0;
}

// So that others can wait for this change, and this one for the others
static int setup_commits(struct drm_atomic_state* state, bool nonblock) {
    for_each_crtc_in(state, i) {
        struct drm_crtc* crtc = state->dev->mode_config->crtcs[i];
        struct drm_crtc_state* new = state->crtcs[i].new_state;
        bool cursor = state->legacy_cursor_update;

        if (nonblock && !cursor && crtc->flip_commit && !is_done(&crtc->flip_commit->flip_done)) return -EBUSY;

        struct drm_crtc_commit* commit = kzalloc(sizeof(*commit));

        if (!commit) return -ENOMEM;

        commit->count = 1;
        state->crtcs[i].commit = commit;

        if (cursor || (!new->active && !state->crtcs[i].old_state->active)) {
            commit->flip_done = true;
            continue;
        }

        if (!new->event) {
            int error = drm_atomic_create_event(NULL, new, 0);

            if (error) return error;
        }

        new->event->base.commit = commit_get(commit);
    }

    return 0;
}

// Drawing into a buffer can still be going on. Older programs do not say so, but the buffer knows.
static int find_fences(struct drm_plane_state* state) {
    if (state->fence || !state->fb) return 0;

    struct dma_fence* fences[4];
    u32 count = 0;
    int error = 0;

    for (u32 i = 0; !error && i < state->fb->format->num_planes; i++) {
        struct dma_fence* fence = NULL;

        error = dma_resv_get_singleton(state->fb->obj[i]->resv, DMA_RESV_USAGE_WRITE, &fence);

        if (!error && fence)
            fences[count++] = fence;
    }

    if (!error && count) {
        state->fence = dma_fence_merge(fences, count);
        error = state->fence ? 0 : -ENOMEM;
    }

    while (count)
        dma_fence_put(fences[--count]);

    return error;
}

static void cleanup_plane(struct drm_plane* plane, struct drm_plane_state* state) {
    if (state->fb && plane->funcs->cleanup_fb)
        plane->funcs->cleanup_fb(plane, state);
}

static int prepare_planes(struct drm_atomic_state* state) {
    struct drm_plane** planes = state->dev->mode_config->planes;
    u32 failed = 0;
    int error = 0;

    for_each_plane_in(state, i) {
        struct drm_plane_state* new = state->planes[i].new_state;

        error = find_fences(new);

        if (!error && new->fb && planes[i]->funcs->prepare_fb)
            error = planes[i]->funcs->prepare_fb(planes[i], new);

        if (error) {
            failed = i;
            break;
        }
    }

    for (u32 i = 0; error && i < failed; i++) {
        if (state->planes[i].new_state)
            cleanup_plane(planes[i], state->planes[i].new_state);
    }

    return error;
}

static void swap_states(struct drm_atomic_state* state) {
    struct drm_mode_config* config = state->dev->mode_config;

    for_each_plane_in(state, i) {
        config->planes[i]->state = state->planes[i].new_state;
        state->planes[i].state = state->planes[i].old_state;
    }

    for_each_connector_in(state, i) {
        const struct drm_connector_state* new = state->connectors[i].new_state;

        config->connectors[i]->state = state->connectors[i].new_state;
        state->connectors[i].state = state->connectors[i].old_state;

        if (new->crtc && state->crtcs[new->crtc->index].new_state->active)
            config->connectors[i]->dpms = DRM_MODE_DPMS_ON;
        else if (new->crtc || state->connectors[i].old_state->crtc)
            config->connectors[i]->dpms = DRM_MODE_DPMS_OFF;
    }

    for_each_crtc_in(state, i) {
        struct drm_crtc* crtc = config->crtcs[i];

        crtc->state = state->crtcs[i].new_state;
        state->crtcs[i].state = state->crtcs[i].old_state;

        // This change takes over the references to the last ones
        state->crtcs[i].previous = crtc->commit;
        crtc->commit = commit_get(state->crtcs[i].commit);

        if (state->legacy_cursor_update) continue;

        state->crtcs[i].previous_flip = crtc->flip_commit;
        crtc->flip_commit = commit_get(state->crtcs[i].commit);
    }
}

static void wait_for_others(struct drm_atomic_state* state) {
    for_each_plane_in(state, i) {
        struct dma_fence* fence = state->planes[i].new_state->fence;

        if (fence && dma_fence_wait(fence, false, timer_ticks() + PATIENCE))
            pr_err("drm: card%d: plane %u: the picture does not get ready\n", state->dev->index, i);
    }

    for_each_crtc_in(state, i) {
        if (state->crtcs[i].previous)
            wait_done(state->dev, i, &state->crtcs[i].previous->hw_done, "the last change");
        if (state->crtcs[i].previous_flip)
            wait_done(state->dev, i, &state->crtcs[i].previous_flip->flip_done, "the last picture");
    }
}

static void switch_off(struct drm_atomic_state* state) {
    struct drm_mode_config* config = state->dev->mode_config;

    for_each_connector_in(state, i) {
        const struct drm_connector_state* old = state->connectors[i].old_state;

        if (!old->crtc) continue;

        u32 crtc = old->crtc->index;
        struct drm_encoder* encoder = old->best_encoder;

        if (state->crtcs[crtc].old_state->active && drm_atomic_crtc_needs_modeset(state->crtcs[crtc].new_state) &&
            encoder->funcs && encoder->funcs->atomic_disable)
            encoder->funcs->atomic_disable(encoder, state);
    }

    for_each_crtc_in(state, i) {
        struct drm_crtc* crtc = config->crtcs[i];

        if (state->crtcs[i].old_state->active && drm_atomic_crtc_needs_modeset(state->crtcs[i].new_state) &&
            crtc->funcs->atomic_disable)
            crtc->funcs->atomic_disable(crtc, state);
    }
}

static void switch_on(struct drm_atomic_state* state) {
    struct drm_mode_config* config = state->dev->mode_config;

    for_each_crtc_in(state, i) {
        struct drm_crtc* crtc = config->crtcs[i];
        const struct drm_crtc_state* new = state->crtcs[i].new_state;

        if (!new->active || !drm_atomic_crtc_needs_modeset(new)) continue;

        drm_crtc_set_vblank_timing(crtc, &new->mode);

        if (crtc->funcs->atomic_enable)
            crtc->funcs->atomic_enable(crtc, state);
    }

    for_each_connector_in(state, i) {
        const struct drm_connector_state* new = state->connectors[i].new_state;

        if (!new->crtc) continue;

        const struct drm_crtc_state* crtc_state = state->crtcs[new->crtc->index].new_state;
        struct drm_encoder* encoder = new->best_encoder;

        if (crtc_state->active && drm_atomic_crtc_needs_modeset(crtc_state) && encoder->funcs &&
            encoder->funcs->atomic_enable)
            encoder->funcs->atomic_enable(encoder, state);
    }
}

static void update_planes(struct drm_atomic_state* state) {
    struct drm_mode_config* config = state->dev->mode_config;

    for_each_crtc_in(state, i) {
        if (state->crtcs[i].new_state->active && config->crtcs[i]->funcs->atomic_begin)
            config->crtcs[i]->funcs->atomic_begin(config->crtcs[i], state);
    }

    for_each_plane_in(state, i) {
        struct drm_plane* plane = config->planes[i];
        const struct drm_crtc* old_crtc = state->planes[i].old_state->crtc;
        const struct drm_crtc* new_crtc = state->planes[i].new_state->crtc;
        const struct drm_crtc* crtc = new_crtc ? new_crtc : old_crtc;

        // One that is off is only told when it is on again
        if (!crtc || !state->crtcs[crtc->index].new_state->active) continue;

        if (!new_crtc && plane->funcs->atomic_disable)
            plane->funcs->atomic_disable(plane, state);
        else
            plane->funcs->atomic_update(plane, state);
    }

    for_each_crtc_in(state, i) {
        if (state->crtcs[i].new_state->active && config->crtcs[i]->funcs->atomic_flush)
            config->crtcs[i]->funcs->atomic_flush(config->crtcs[i], state);
    }
}

// The driver has not taken the events, so the picture is there with the next vblank
static void send_events(struct drm_atomic_state* state, bool present) {
    struct drm_device* dev = state->dev;

    for_each_crtc_in(state, i) {
        struct drm_crtc* crtc = dev->mode_config->crtcs[i];
        struct drm_crtc_state* new = state->crtcs[i].new_state;
        struct drm_pending_vblank_event* event = new->event;

        if (!event) continue;

        bool wait = present && new->active && !new->async_flip && !drm_crtc_vblank_get(crtc);
        u64 flags = lock_acquire_irqsave(&dev->event_lock);

        new->event = NULL;

        if (wait)
            drm_crtc_arm_vblank_event(crtc, event);
        else
            drm_crtc_send_vblank_event(crtc, event);

        lock_release_irqrestore(&dev->event_lock, flags);
    }
}

static void commit_tail(struct drm_atomic_state* state) {
    struct drm_device* dev = state->dev;

    wait_for_others(state);

    bool present = drm_dev_enter(dev);

    if (present) {
        switch_off(state);
        switch_on(state);
        update_planes(state);
    }

    send_events(state, present);

    if (present)
        drm_dev_exit(dev);

    // From here on, the new states can belong to the next change
    for_each_crtc_in(state, i)
        set_done(dev, &state->crtcs[i].commit->hw_done);

    for_each_crtc_in(state, i)
        wait_done(dev, i, &state->crtcs[i].commit->flip_done, "the picture");

    for_each_plane_in(state, i)
        cleanup_plane(dev->mode_config->planes[i], state->planes[i].old_state);

    drm_atomic_state_put(state);
}

static void commit_work(struct work_struct* work) {
    commit_tail(container_of(work, struct drm_atomic_state, commit_work));
}

int drm_atomic_commit(struct drm_atomic_state* state, bool nonblock) {
    struct drm_mode_config* config = state->dev->mode_config;
    int error = drm_atomic_check_only(state);

    if (!error)
        error = setup_commits(state, nonblock);
    if (!error)
        error = prepare_planes(state);

    if (error) {
        mutex_unlock(&config->mutex);
        return error;
    }

    swap_states(state);
    __atomic_add_fetch(&state->count, 1, __ATOMIC_RELAXED);     // for commit_tail()

    if (nonblock) {
        // One queue is enough: with several CRTCs, others wait for hw_done
        struct workqueue_struct* wq = NULL;

        for_each_crtc_in(state, i) {
            if (!wq)
                wq = config->crtcs[i]->wq;
        }

        if (wq) {
            init_work(&state->commit_work, commit_work);
            queue_work(wq, &state->commit_work);
            mutex_unlock(&config->mutex);

            return 0;
        }
    }

    mutex_unlock(&config->mutex);
    commit_tail(state);

    return 0;
}

// Switching off ---------------------------------------------------------------------------------------

int drm_atomic_disable_crtc(struct drm_atomic_state* state, struct drm_crtc* crtc) {
    struct drm_mode_config* config = state->dev->mode_config;
    struct drm_crtc_state* crtc_state = drm_atomic_get_crtc_state(state, crtc);

    if (IS_ERR(crtc_state)) return PTR_ERR(crtc_state);

    int error = add_affected(state, crtc_state->connector_mask, 0);

    for (u32 i = 0; !error && i < config->num_connector; i++) {
        struct drm_connector_state* one = state->connectors[i].new_state;

        if (one && one->crtc == crtc)
            error = drm_atomic_set_crtc_for_connector(state, one, NULL);
    }

    crtc_state->active = false;

    return error ? error : drm_atomic_set_mode_for_crtc(crtc_state, NULL);
}

static int remove_fb(struct drm_framebuffer* fb, bool with_crtc) {
    struct drm_mode_config* config = fb->dev->mode_config;
    struct drm_atomic_state* state = drm_atomic_state_alloc(fb->dev);
    bool found = false;
    int error = 0;

    if (!state) return -ENOMEM;

    mutex_lock(&config->mutex);

    for (u32 i = 0; !error && i < config->num_plane; i++) {
        struct drm_plane* plane = config->planes[i];
        struct drm_crtc* crtc = plane->state->crtc;

        if (plane->state->fb != fb) continue;

        found = true;
        error = drm_atomic_disable_plane(state, plane);

        if (!error && with_crtc && crtc && crtc->primary == plane)
            error = drm_atomic_disable_crtc(state, crtc);
    }

    if (found && !error)
        error = drm_atomic_commit(state, false);
    else
        mutex_unlock(&config->mutex);

    drm_atomic_state_put(state);

    return error;
}

int drm_atomic_remove_fb(struct drm_framebuffer* fb) {
    int error = remove_fb(fb, false);

    // Many cannot show nothing
    return error == -EINVAL ? remove_fb(fb, true) : error;
}

void drm_atomic_helper_shutdown(struct drm_device* dev) {
    struct drm_mode_config* config = dev->mode_config;
    struct drm_atomic_state* state = drm_atomic_state_alloc(dev);
    int error = 0;

    if (!state) return;

    mutex_lock(&config->mutex);

    for (u32 i = 0; !error && i < config->num_plane; i++)
        error = drm_atomic_disable_plane(state, config->planes[i]);
    for (u32 i = 0; !error && i < config->num_crtc; i++)
        error = drm_atomic_disable_crtc(state, config->crtcs[i]);

    if (error)
        mutex_unlock(&config->mutex);
    else
        error = drm_atomic_commit(state, false);

    if (error)
        pr_err("drm: card%d: cannot switch off the screens: %d\n", dev->index, error);

    drm_atomic_state_put(state);
}

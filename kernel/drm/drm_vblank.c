#include "internal.h"
#include <nucleus/proc/sched.h>

// Vertical blanks: counts them, and tells who waits for one. The interrupts are only on
// while somebody is interested, and the count continues by the clock in the meantime.
//
// dev->event_lock is taken before the lock of a vblank.

#define LATE_FRAMES   10                                // then a picture counts as shown
#define DISABLE_TICKS ns_to_ticks(5000000000ULL)    // since the last one was interested

static struct drm_vblank_crtc* get_vblank(const struct drm_crtc* crtc) {
    return &crtc->dev->vblank[crtc->index];
}

static u32 vblank_index(const struct drm_vblank_crtc* vblank) {
    return vblank - vblank->dev->vblank;
}

static struct drm_crtc* vblank_crtc(const struct drm_vblank_crtc* vblank) {
    return vblank->dev->mode_config->crtcs[vblank_index(vblank)];
}

static bool passed(u64 count, u64 sequence) {
    return (i64)(count - sequence) >= 0;
}

// Counts those that nobody has told us about. The clock of the card is not exactly ours, so if
// it can tell when the last one was, that is better than an ideal time.
static bool catch_up(struct drm_vblank_crtc* vblank) {
    struct drm_crtc* crtc = vblank_crtc(vblank);
    i64 frame = vblank->framedur_ns, last = crtc->funcs->vblank_time ? crtc->funcs->vblank_time(crtc) : 0;
    i64 frames = last ? (last - vblank->time + frame / 2) / frame : ((i64)ktime_get_ns() - vblank->time) / frame;

    if (frames <= 0) return false;

    vblank->count += frames;
    vblank->time = last ? last : vblank->time + frames * frame;

    return true;
}

static void disable_locked(struct drm_vblank_crtc* vblank) {
    struct drm_crtc* crtc = vblank_crtc(vblank);

    if (!vblank->enabled) return;

    vblank->enabled = false;

    if (crtc->funcs->disable_vblank)
        crtc->funcs->disable_vblank(crtc);
}

static void disable_unused(struct timer_list* timer) {
    struct drm_vblank_crtc* vblank = container_of(timer, struct drm_vblank_crtc, disable_timer);
    u64 flags = lock_acquire_irqsave(&vblank->lock);

    if (!vblank->refcount)
        disable_locked(vblank);

    lock_release_irqrestore(&vblank->lock, flags);
}

static int get_locked(struct drm_vblank_crtc* vblank) {
    struct drm_crtc* crtc = vblank_crtc(vblank);

    if (!vblank->on) return -EINVAL;

    if (!vblank->enabled) {
        int error = crtc->funcs->enable_vblank ? crtc->funcs->enable_vblank(crtc) : -EINVAL;

        if (error) return error;

        catch_up(vblank);
        vblank->enabled = true;
    }

    vblank->refcount++;

    return 0;
}

int drm_crtc_vblank_get(struct drm_crtc* crtc) {
    if (!crtc->dev->vblank) return -EINVAL;

    struct drm_vblank_crtc* vblank = get_vblank(crtc);
    u64 flags = lock_acquire_irqsave(&vblank->lock);
    int error = get_locked(vblank);

    lock_release_irqrestore(&vblank->lock, flags);

    return error;
}

static void put_locked(struct drm_vblank_crtc* vblank) {
    if (!--vblank->refcount && vblank->enabled)
        mod_timer(&vblank->disable_timer, timer_ticks() + DISABLE_TICKS);
}

void drm_crtc_vblank_put(struct drm_crtc* crtc) {
    struct drm_vblank_crtc* vblank = get_vblank(crtc);
    u64 flags = lock_acquire_irqsave(&vblank->lock);

    put_locked(vblank);
    lock_release_irqrestore(&vblank->lock, flags);
}

static u64 count_and_time(struct drm_vblank_crtc* vblank, i64* time) {
    u64 flags = lock_acquire_irqsave(&vblank->lock);
    u64 count = vblank->count;

    *time = vblank->time;
    lock_release_irqrestore(&vblank->lock, flags);

    return count;
}

u64 drm_crtc_vblank_count(struct drm_crtc* crtc) {
    i64 time;

    return crtc->dev->vblank ? count_and_time(get_vblank(crtc), &time) : 0;
}

// Events --------------------------------------------------------------------------------------

static void send_event(struct drm_device* dev, struct drm_pending_vblank_event* event, u64 count, i64 time) {
    if (event->event.base.type == DRM_EVENT_CRTC_SEQUENCE) {
        event->event.seq.sequence = count;
        event->event.seq.time_ns = time;
    } else {
        event->event.vbl.sequence = count;
        event->event.vbl.tv_sec = time / 1000000000;
        event->event.vbl.tv_usec = time % 1000000000 / 1000;
    }

    drm_send_event_locked(dev, &event->base, time);
}

void drm_crtc_send_vblank_event(struct drm_crtc* crtc, struct drm_pending_vblank_event* event) {
    i64 time = ktime_get_ns();
    u64 count = 0;

    if (crtc->dev->vblank) {
        struct drm_vblank_crtc* vblank = get_vblank(crtc);
        u64 flags = lock_acquire_irqsave(&vblank->lock);

        if (vblank->on) {
            if (!vblank->enabled)
                catch_up(vblank);

            time = vblank->time;
        }

        count = vblank->count;
        lock_release_irqrestore(&vblank->lock, flags);
    }

    send_event(crtc->dev, event, count, time);
}

void drm_crtc_arm_vblank_event(struct drm_crtc* crtc, struct drm_pending_vblank_event* event) {
    struct drm_vblank_crtc* vblank = get_vblank(crtc);
    u64 flags = lock_acquire_irqsave(&vblank->lock);

    event->pipe = crtc->index;
    event->sequence = vblank->count + 1;
    list_add_tail(&event->base.link, &vblank->events);
    lock_release_irqrestore(&vblank->lock, flags);
}

// The picture can be late. But a screen that hangs should not take the programs with it.
static bool is_shown(struct drm_vblank_crtc* vblank, const struct drm_pending_vblank_event* event) {
    struct drm_crtc* crtc = vblank_crtc(vblank);

    return event->event.base.type != DRM_EVENT_FLIP_COMPLETE || !crtc->funcs->flip_done ||
           crtc->funcs->flip_done(crtc) || passed(vblank->count, event->sequence + LATE_FRAMES);
}

// Sends what is due, or all, and returns whether something is late. With both locks.
static bool send_events(struct drm_vblank_crtc* vblank, bool all) {
    struct drm_pending_vblank_event* event;
    struct drm_pending_vblank_event* next;
    bool late = false;

    list_for_each_entry_safe(event, next, &vblank->events, base.link) {
        if (!all && !passed(vblank->count, event->sequence)) continue;

        if (!all && !is_shown(vblank, event)) {
            late = true;
            continue;
        }

        list_del(&event->base.link);
        put_locked(vblank);
        send_event(vblank->dev, event, vblank->count, vblank->time);
    }

    return late;
}

void drm_crtc_handle_vblank(struct drm_crtc* crtc) {
    struct drm_vblank_crtc* vblank = get_vblank(crtc);
    u64 flags = lock_acquire_irqsave(&crtc->dev->event_lock);

    lock_acquire(&vblank->lock);

    if (vblank->enabled) {
        vblank->count++;
        vblank->time = ktime_get_ns();
        send_events(vblank, false);
        wake_up_all(&vblank->queue);
    }

    lock_release(&vblank->lock);
    lock_release_irqrestore(&crtc->dev->event_lock, flags);
}

// Setting up ------------------------------------------------------------------------------------

static void timer_vblank(struct timer_list* timer);

int drm_vblank_init(struct drm_device* dev, u32 num_crtcs) {
    dev->vblank = kzalloc(num_crtcs * sizeof(*dev->vblank));

    if (!dev->vblank) return -ENOMEM;

    dev->num_crtcs = num_crtcs;

    for (u32 i = 0; i < num_crtcs; i++) {
        struct drm_vblank_crtc* vblank = &dev->vblank[i];

        vblank->dev = dev;
        vblank->framedur_ns = 16666667;
        lock_init(&vblank->lock);
        init_waitqueue_head(&vblank->queue);
        INIT_LIST_HEAD(&vblank->events);
        timer_setup(&vblank->disable_timer, disable_unused);
        timer_setup(&vblank->timer, timer_vblank);
    }

    return 0;
}

void drm_vblank_cleanup(struct drm_device* dev) {
    for (u32 i = 0; i < dev->num_crtcs; i++) {
        del_timer_sync(&dev->vblank[i].disable_timer);
        del_timer_sync(&dev->vblank[i].timer);
    }

    kfree(dev->vblank);
    dev->vblank = NULL;
    dev->num_crtcs = 0;
}

void drm_crtc_set_vblank_timing(struct drm_crtc* crtc, const struct drm_mode_modeinfo* mode) {
    if (!crtc->dev->vblank) return;

    struct drm_vblank_crtc* vblank = get_vblank(crtc);
    u64 flags = lock_acquire_irqsave(&vblank->lock);

    vblank->framedur_ns = mode->clock ? (u64)mode->htotal * mode->vtotal * 1000000 / mode->clock : 16666667;
    lock_release_irqrestore(&vblank->lock, flags);
}

void drm_crtc_vblank_on(struct drm_crtc* crtc) {
    struct drm_vblank_crtc* vblank = get_vblank(crtc);
    u64 flags = lock_acquire_irqsave(&vblank->lock);

    vblank->time = ktime_get_ns();
    vblank->on = true;
    lock_release_irqrestore(&vblank->lock, flags);
}

static void switch_off(struct drm_vblank_crtc* vblank) {
    struct drm_device* dev = vblank->dev;
    u64 flags = lock_acquire_irqsave(&dev->event_lock);

    lock_acquire(&vblank->lock);

    if (vblank->on) {
        catch_up(vblank);
        disable_locked(vblank);
        vblank->on = false;
        send_events(vblank, true);
        wake_up_all(&vblank->queue);
    }

    lock_release(&vblank->lock);
    lock_release_irqrestore(&dev->event_lock, flags);
}

void drm_crtc_vblank_off(struct drm_crtc* crtc) {
    switch_off(get_vblank(crtc));
}

void drm_vblank_device_gone(struct drm_device* dev) {
    for (u32 i = 0; i < dev->num_crtcs; i++)
        switch_off(&dev->vblank[i]);
}

// A timer instead of interrupts -------------------------------------------------------------------

static u64 ticks_until(i64 time) {
    i64 left = time - (i64)ktime_get_ns();

    return timer_ticks() + (left > 0 ? ns_to_ticks(left) : 0) + 1;
}

static void timer_vblank(struct timer_list* timer) {
    struct drm_vblank_crtc* vblank = container_of(timer, struct drm_vblank_crtc, timer);
    struct drm_device* dev = vblank->dev;
    u64 flags = lock_acquire_irqsave(&dev->event_lock);

    lock_acquire(&vblank->lock);

    if (vblank->enabled) {
        if (catch_up(vblank))
            wake_up_all(&vblank->queue);

        // Something late is looked at with every tick
        bool late = send_events(vblank, false);

        mod_timer(&vblank->timer, late ? timer_ticks() + 1 : ticks_until(vblank->time + vblank->framedur_ns));
    }

    lock_release(&vblank->lock);
    lock_release_irqrestore(&dev->event_lock, flags);
}

int drm_crtc_vblank_start_timer(struct drm_crtc* crtc) {
    struct drm_vblank_crtc* vblank = get_vblank(crtc);

    catch_up(vblank);
    mod_timer(&vblank->timer, ticks_until(vblank->time + vblank->framedur_ns));

    return 0;
}

void drm_crtc_vblank_cancel_timer(struct drm_crtc* crtc) {
    del_timer(&get_vblank(crtc)->timer);
}

// For programs ----------------------------------------------------------------------------------------

// Takes over the reference to the vblank. `sequence` gets the one when it is sent.
static int queue_event(struct drm_crtc* crtc, struct drm_file* file, u32 type, u64 user_data, u64* sequence) {
    struct drm_device* dev = crtc->dev;
    struct drm_vblank_crtc* vblank = get_vblank(crtc);
    struct drm_pending_vblank_event* event = kzalloc(sizeof(*event));
    int error = -ENOMEM;

    if (!event) goto failed;

    event->pipe = crtc->index;
    event->sequence = *sequence;
    event->event.base.type = type;

    if (type == DRM_EVENT_CRTC_SEQUENCE) {
        event->event.base.length = sizeof(event->event.seq);
        event->event.seq.user_data = user_data;
    } else {
        event->event.base.length = sizeof(event->event.vbl);
        event->event.vbl.user_data = user_data;
        event->event.vbl.crtc_id = crtc->base.id;
    }

    error = drm_event_reserve_init(file, &event->base, &event->event.base);

    if (error) goto failed;

    u64 flags = lock_acquire_irqsave(&dev->event_lock);

    lock_acquire(&vblank->lock);

    if (!vblank->on || passed(vblank->count, *sequence)) {
        put_locked(vblank);
        *sequence = vblank->count;
        send_event(dev, event, vblank->count, vblank->time);
    } else {
        list_add_tail(&event->base.link, &vblank->events);
    }

    lock_release(&vblank->lock);
    lock_release_irqrestore(&dev->event_lock, flags);

    return 0;

failed:
    kfree(event);
    drm_crtc_vblank_put(crtc);

    return error;
}

static bool is_over(struct drm_vblank_crtc* vblank, u64 sequence) {
    u64 flags = lock_acquire_irqsave(&vblank->lock);
    bool result = !vblank->on || passed(vblank->count, sequence);

    lock_release_irqrestore(&vblank->lock, flags);

    return result;
}

int drm_wait_vblank_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    const u32 known = DRM_VBLANK_RELATIVE | DRM_VBLANK_EVENT | DRM_VBLANK_FLIP | DRM_VBLANK_NEXTONMISS |
                      DRM_VBLANK_SECONDARY | DRM_VBLANK_HIGH_CRTC_MASK;
    union drm_wait_vblank* args = data;
    u32 type = args->request.type;

    if (!dev->vblank) return -EOPNOTSUPP;
    if (type & ~known) return -EINVAL;

    u32 pipe = (type & DRM_VBLANK_HIGH_CRTC_MASK) >> DRM_VBLANK_HIGH_CRTC_SHIFT;

    if (!pipe && (type & DRM_VBLANK_SECONDARY))
        pipe = 1;
    if (pipe >= dev->num_crtcs) return -EINVAL;

    struct drm_crtc* crtc = dev->mode_config->crtcs[pipe];
    struct drm_vblank_crtc* vblank = &dev->vblank[pipe];
    int error = drm_crtc_vblank_get(crtc);

    if (error) return error;

    u64 now = drm_crtc_vblank_count(crtc);
    // Programs only have the lower half
    u64 sequence = type & DRM_VBLANK_RELATIVE ? now + args->request.sequence
                                              : now + (i32)(args->request.sequence - (u32)now);

    if ((type & DRM_VBLANK_NEXTONMISS) && passed(now, sequence))
        sequence = now + 1;

    if (type & DRM_VBLANK_EVENT) {
        error = queue_event(crtc, file, DRM_EVENT_VBLANK, args->request.signal, &sequence);
        args->reply.type = type & ~(u32)DRM_VBLANK_RELATIVE;
        args->reply.sequence = sequence;

        return error;
    }

    if (sequence != now)
        error = wait_event_interruptible_deadline(vblank->queue, is_over(vblank, sequence),
                                                  timer_ticks() + ns_to_ticks(3000000000ULL));

    if (error == -ETIME)
        error = -EBUSY;

    if (!error) {
        i64 time;

        args->reply.sequence = count_and_time(vblank, &time);
        args->reply.type = type & ~(u32)DRM_VBLANK_RELATIVE;
        args->reply.tval_sec = time / 1000000000;
        args->reply.tval_usec = time % 1000000000 / 1000;
    }

    drm_crtc_vblank_put(crtc);

    return error;
}

int drm_crtc_get_sequence_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_crtc_get_sequence* args = data;

    (void)file;

    if (!dev->vblank) return -EOPNOTSUPP;

    struct drm_crtc* crtc = drm_crtc_find(dev, args->crtc_id);

    if (!crtc) return -ENOENT;

    int error = drm_crtc_vblank_get(crtc);

    if (error) return error;

    mutex_lock(&dev->mode_config->mutex);
    args->active = crtc->state->active;
    mutex_unlock(&dev->mode_config->mutex);
    args->sequence = count_and_time(get_vblank(crtc), &args->sequence_ns);
    drm_crtc_vblank_put(crtc);

    return 0;
}

int drm_crtc_queue_sequence_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_crtc_queue_sequence* args = data;

    if (!dev->vblank) return -EOPNOTSUPP;

    struct drm_crtc* crtc = drm_crtc_find(dev, args->crtc_id);

    if (!crtc) return -ENOENT;
    if (args->flags & ~(u32)(DRM_CRTC_SEQUENCE_RELATIVE | DRM_CRTC_SEQUENCE_NEXT_ON_MISS)) return -EINVAL;

    int error = drm_crtc_vblank_get(crtc);

    if (error) return error;

    u64 now = drm_crtc_vblank_count(crtc);
    u64 sequence = args->flags & DRM_CRTC_SEQUENCE_RELATIVE ? now + args->sequence : args->sequence;

    if ((args->flags & DRM_CRTC_SEQUENCE_NEXT_ON_MISS) && passed(now, sequence))
        sequence = now + 1;

    error = queue_event(crtc, file, DRM_EVENT_CRTC_SEQUENCE, args->user_data, &sequence);
    args->sequence = sequence;

    return error;
}

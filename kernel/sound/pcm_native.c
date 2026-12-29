#include <nucleus/mem/mm.h>
#include <nucleus/mem/pmm.h>
#include "internal.h"

// /dev/snd/pcmC*D*: what programs do with a stream, and the states it goes through

struct pcm_file {
    struct snd_pcm_substream* substream;
    u32 user_version;
};

static mutex_t link_mutex = MUTEX_INIT;     // changes of groups. Before buffer_mutex.

// Groups -----------------------------------------------------------------------------------

void snd_pcm_group_init(struct snd_pcm_group* group) {
    lock_init(&group->lock);
    INIT_LIST_HEAD(&group->substreams);
    group->count = 0;
}

static void free_group(struct rcu_head* head) {
    kfree(container_of(head, struct snd_pcm_group, rcu));
}

u64 snd_pcm_stream_lock_irqsave(struct snd_pcm_substream* substream) {
    for (;;) {
        // It stays in memory for as long as this does not sleep
        struct snd_pcm_group* group = rcu_dereference(substream->group);
        u64 flags = lock_acquire_irqsave(&group->lock);

        if (group == rcu_dereference(substream->group)) return flags;

        lock_release_irqrestore(&group->lock, flags);
    }
}

void snd_pcm_stream_unlock_irqrestore(struct snd_pcm_substream* substream, u64 flags) {
    lock_release_irqrestore(&substream->group->lock, flags);
}

static void move_to_group(struct snd_pcm_substream* substream, struct snd_pcm_group* group) {
    list_del(&substream->link_list);
    substream->group->count--;
    list_add_tail(&substream->link_list, &group->substreams);
    group->count++;
    rcu_assign_pointer(substream->group, group);
}

// `substream` joins the group of `target`. The caller holds link_mutex.
static int link_streams(struct snd_pcm_substream* substream, struct snd_pcm_substream* target) {
    int error = 0;

    if (substream->group != &substream->self_group) return -EALREADY;
    if (substream == target) return -EINVAL;

    if (target->group == &target->self_group) {
        struct snd_pcm_group* group = kmalloc(sizeof(*group));

        if (!group) return -ENOMEM;

        snd_pcm_group_init(group);

        // Who waits for the old lock sees then that it is the wrong one
        u64 flags = lock_acquire_irqsave(&target->self_group.lock);
        lock_acquire(&group->lock);
        move_to_group(target, group);
        lock_release(&group->lock);
        lock_release_irqrestore(&target->self_group.lock, flags);
    }

    struct snd_pcm_group* group = target->group;
    u64 flags = lock_acquire_irqsave(&substream->self_group.lock);

    lock_acquire(&group->lock);

    if (substream->runtime->state == SNDRV_PCM_STATE_OPEN || substream->runtime->state != target->runtime->state)
        error = -EBADFD;
    else
        move_to_group(substream, group);

    lock_release(&group->lock);
    lock_release_irqrestore(&substream->self_group.lock, flags);

    return error;
}

static void leave_group(struct snd_pcm_substream* substream, struct snd_pcm_group* group) {
    lock_acquire(&substream->self_group.lock);
    move_to_group(substream, &substream->self_group);
    lock_release(&substream->self_group.lock);
}

// The caller holds link_mutex
static int unlink_stream(struct snd_pcm_substream* substream) {
    struct snd_pcm_group* group = substream->group;

    if (group == &substream->self_group) return -EALREADY;

    u64 flags = lock_acquire_irqsave(&group->lock);

    leave_group(substream, group);

    // The last one needs no group
    if (group->count == 1)
        leave_group(list_entry(group->substreams.next, struct snd_pcm_substream, link_list), group);

    bool unused = !group->count;

    lock_release_irqrestore(&group->lock, flags);

    if (unused)
        call_rcu(&group->rcu, free_group);

    return 0;
}

// States -----------------------------------------------------------------------------------
//
// The functions in this part are called with the lock of the stream, and act on all streams
// of its group.

#define for_each_linked(s, substream) list_for_each_entry(s, &(substream)->group->substreams, link_list)

static bool is_running(const struct snd_pcm_substream* substream) {
    int state = substream->runtime->state;

    return state == SNDRV_PCM_STATE_RUNNING ||
           (state == SNDRV_PCM_STATE_DRAINING && substream->stream == SNDRV_PCM_STREAM_PLAYBACK);
}

static void set_state(struct snd_pcm_runtime* runtime, int state) {
    runtime->state = state;
    __atomic_store_n(&runtime->status->state, state, __ATOMIC_RELEASE);
}

static void notify_timer(struct snd_pcm_substream* substream, int event) {
    if (substream->timer)
        snd_timer_notify(substream->timer, event, ktime_get_ns());
}

static void stop_one(struct snd_pcm_substream* substream, int state) {
    struct snd_pcm_runtime* runtime = substream->runtime;

    if (is_running(substream) || runtime->state == SNDRV_PCM_STATE_PAUSED) {
        substream->ops->trigger(substream, SNDRV_PCM_TRIGGER_STOP);
        runtime->stop_operating = true;
    }

    if (runtime->state != state) {
        runtime->trigger_time = snd_pcm_now(runtime);
        set_state(runtime, state);
        notify_timer(substream, SNDRV_TIMER_EVENT_MSTOP);
    }
}

static void wake_group(struct snd_pcm_substream* substream) {
    struct snd_pcm_substream* s;

    for_each_linked(s, substream) {
        wake_up_all(&s->runtime->sleep);
        wake_up_all(&s->runtime->tsleep);
    }
}

int snd_pcm_stop(struct snd_pcm_substream* substream, int state) {
    struct snd_pcm_substream* s;

    for_each_linked(s, substream)
        stop_one(s, state);

    wake_group(substream);

    return 0;
}

int snd_pcm_drain_done(struct snd_pcm_substream* substream) {
    stop_one(substream, SNDRV_PCM_STATE_SETUP);
    wake_group(substream);

    return 0;
}

void snd_pcm_stop_xrun(struct snd_pcm_substream* substream) {
    u64 flags = snd_pcm_stream_lock_irqsave(substream);

    if (substream->runtime && is_running(substream))
        snd_pcm_stop(substream, SNDRV_PCM_STATE_XRUN);

    snd_pcm_stream_unlock_irqrestore(substream, flags);
}

static int bad_state(const struct snd_pcm_runtime* runtime) {
    return runtime->state == SNDRV_PCM_STATE_DISCONNECTED ? -ENODEV : -EBADFD;
}

// Calls trigger() for all, and if one fails, takes it back for the others
static int trigger_all(struct snd_pcm_substream* substream, int command, int undo) {
    struct snd_pcm_substream* s;
    struct snd_pcm_substream* failed = NULL;
    int error = 0;

    for_each_linked(s, substream) {
        error = s->ops->trigger(s, command);

        if (error < 0) {
            failed = s;
            break;
        }
    }

    if (!failed) return 0;

    for_each_linked(s, substream) {
        if (s == failed) break;

        s->ops->trigger(s, undo);
        s->runtime->stop_operating = true;
    }

    return error;
}

static void mark_started(struct snd_pcm_substream* substream, int state) {
    struct snd_pcm_runtime* runtime = substream->runtime;

    runtime->trigger_time = snd_pcm_now(runtime);
    runtime->hw_ptr_time = ktime_get_ns();
    set_state(runtime, state);
}

static int start_as(struct snd_pcm_substream* substream, int state) {
    struct snd_pcm_substream* s;

    for_each_linked(s, substream) {
        if (s->runtime->state != SNDRV_PCM_STATE_PREPARED) return bad_state(s->runtime);

        // With a threshold like this, it also runs without data
        if (s->stream == SNDRV_PCM_STREAM_PLAYBACK && s->runtime->stop_threshold < s->runtime->boundary &&
            snd_pcm_avail(s) >= s->runtime->buffer_size)
            return -EPIPE;
    }

    for_each_linked(s, substream) {
        if (s->stream == SNDRV_PCM_STREAM_PLAYBACK && s->runtime->silence_size)
            snd_pcm_playback_silence(s, -1);
    }

    int error = trigger_all(substream, SNDRV_PCM_TRIGGER_START, SNDRV_PCM_TRIGGER_STOP);

    if (error) return error;

    for_each_linked(s, substream) {
        mark_started(s, s->stream == SNDRV_PCM_STREAM_PLAYBACK ? state : SNDRV_PCM_STATE_RUNNING);
        notify_timer(s, SNDRV_TIMER_EVENT_MSTART);
    }

    return 0;
}

int snd_pcm_start(struct snd_pcm_substream* substream) {
    return start_as(substream, SNDRV_PCM_STATE_RUNNING);
}

static int pause_streams(struct snd_pcm_substream* substream, bool push) {
    struct snd_pcm_substream* s;

    for_each_linked(s, substream) {
        if (!(s->runtime->info & SNDRV_PCM_INFO_PAUSE)) return -ENOSYS;
        if (s->runtime->state != (push ? SNDRV_PCM_STATE_RUNNING : SNDRV_PCM_STATE_PAUSED)) return bad_state(s->runtime);
    }

    if (push) {
        // This can also find out that it has just stopped
        for_each_linked(s, substream) {
            int error = snd_pcm_update_hw_ptr(s, false);

            if (error) return error;
        }
    }

    int error = trigger_all(substream, push ? SNDRV_PCM_TRIGGER_PAUSE_PUSH : SNDRV_PCM_TRIGGER_PAUSE_RELEASE,
                            push ? SNDRV_PCM_TRIGGER_PAUSE_RELEASE : SNDRV_PCM_TRIGGER_PAUSE_PUSH);

    if (error) return error;

    for_each_linked(s, substream) {
        mark_started(s, push ? SNDRV_PCM_STATE_PAUSED : SNDRV_PCM_STATE_RUNNING);
        notify_timer(s, push ? SNDRV_TIMER_EVENT_MPAUSE : SNDRV_TIMER_EVENT_MCONTINUE);
    }

    if (push)
        wake_group(substream);

    return 0;
}

// Parameters -------------------------------------------------------------------------------

// The driver may still be busy with stopping. Not with the lock of the stream.
static void sync_stop(struct snd_pcm_substream* substream) {
    struct snd_pcm_runtime* runtime = substream->runtime;

    if (!runtime->stop_operating) return;

    runtime->stop_operating = false;

    if (substream->ops->sync_stop)
        substream->ops->sync_stop(substream);
}

// Keeps read() and write() away from the buffer
static int lock_buffer(struct snd_pcm_runtime* runtime) {
    int none = 0;

    return __atomic_compare_exchange_n(&runtime->buffer_accessing, &none, -1, false, __ATOMIC_ACQUIRE,
                                       __ATOMIC_RELAXED) ? 0 : -EBUSY;
}

static void unlock_buffer(struct snd_pcm_runtime* runtime) {
    __atomic_store_n(&runtime->buffer_accessing, 0, __ATOMIC_RELEASE);
}

static int get_state(struct snd_pcm_substream* substream) {
    u64 flags = snd_pcm_stream_lock_irqsave(substream);
    int state = substream->runtime->state;

    snd_pcm_stream_unlock_irqrestore(substream, flags);

    return state;
}

static void change_state(struct snd_pcm_substream* substream, int state) {
    u64 flags = snd_pcm_stream_lock_irqsave(substream);

    set_state(substream->runtime, state);
    snd_pcm_stream_unlock_irqrestore(substream, flags);
}

#define STATE(name) (1U << SNDRV_PCM_STATE_##name)

// Goes from one of these states to another. A stream that is prepared can be started at any
// time, so it has to leave that state before anything about it changes.
static int leave_state(struct snd_pcm_substream* substream, u32 from, int to) {
    u64 flags = snd_pcm_stream_lock_irqsave(substream);
    int state = substream->runtime->state;
    int error = from & 1U << state ? 0 : bad_state(substream->runtime);

    if (!error && state != SNDRV_PCM_STATE_OPEN)
        set_state(substream->runtime, to);

    snd_pcm_stream_unlock_irqrestore(substream, flags);

    return error;
}

static int free_hw(struct snd_pcm_substream* substream) {
    sync_stop(substream);

    int result = substream->ops->hw_free ? substream->ops->hw_free(substream) : 0;

    substream->runtime->dma_area = NULL;
    substream->runtime->dma_bytes = 0;

    return result;
}

static int interval_value(struct snd_pcm_hw_params* params, int var) {
    return hw_param_interval(params, var)->min;
}

static void use_params(struct snd_pcm_substream* substream, struct snd_pcm_hw_params* params) {
    struct snd_pcm_runtime* runtime = substream->runtime;
    struct snd_mask* access = hw_param_mask(params, SNDRV_PCM_HW_PARAM_ACCESS);

    runtime->access = __builtin_ctz(access->bits[0]);
    runtime->format = params_format(params);
    runtime->subformat = 0;
    runtime->channels = params_channels(params);
    runtime->rate = params_rate(params);
    runtime->period_size = interval_value(params, SNDRV_PCM_HW_PARAM_PERIOD_SIZE);
    runtime->periods = interval_value(params, SNDRV_PCM_HW_PARAM_PERIODS);
    runtime->buffer_size = interval_value(params, SNDRV_PCM_HW_PARAM_BUFFER_SIZE);
    runtime->info = params->info | (runtime->hw.info & SNDRV_PCM_INFO_DRAIN_TRIGGER);
    runtime->rate_num = params->rate_num;
    runtime->rate_den = params->rate_den;
    runtime->no_period_wakeup = (params->info & SNDRV_PCM_INFO_NO_PERIOD_WAKEUP) &&
                                (params->flags & SNDRV_PCM_HW_PARAMS_NO_PERIOD_WAKEUP);
    runtime->no_drain_silence = params->flags & SNDRV_PCM_HW_PARAMS_NO_DRAIN_SILENCE;
    runtime->sample_bits = snd_pcm_format_physical_width(runtime->format);
    runtime->frame_bits = runtime->sample_bits * runtime->channels;
    runtime->min_align = 1;

    // Samples smaller than a byte
    while (runtime->frame_bits * runtime->min_align % 8)
        runtime->min_align *= 2;

    // Until the program says something else
    runtime->tstamp_mode = SNDRV_PCM_TSTAMP_NONE;
    runtime->period_step = 1;
    runtime->control->avail_min = runtime->period_size;
    runtime->start_threshold = 1;
    runtime->stop_threshold = runtime->buffer_size;
    runtime->silence_threshold = 0;
    runtime->silence_size = 0;
    runtime->silence_start = 0;
    runtime->silence_filled = 0;
    runtime->boundary = runtime->buffer_size;

    while (runtime->boundary * 2 <= (snd_pcm_uframes_t)INT64_MAX - runtime->buffer_size)
        runtime->boundary *= 2;

    if (substream->timer)
        substream->timer->resolution = (u64)NSEC_PER_SEC * runtime->period_size / runtime->rate;
}

static int set_params_locked(struct snd_pcm_substream* substream, struct snd_pcm_hw_params* params) {
    struct snd_pcm_runtime* runtime = substream->runtime;
    int error = leave_state(substream, STATE(OPEN) | STATE(SETUP) | STATE(PREPARED), SNDRV_PCM_STATE_SETUP);

    if (error) return error;

    sync_stop(substream);
    params->rmask = ~0U;
    error = snd_pcm_hw_refine(runtime, params);

    if (!error)
        error = snd_pcm_hw_choose(runtime, params);

    if (!error) {
        usize bytes = params_buffer_bytes(params);

        error = bytes && bytes <= substream->dma_buffer.bytes ? 0 : -ENOMEM;

        if (!error) {
            runtime->dma_area = substream->dma_buffer.area;
            runtime->dma_addr = substream->dma_buffer.addr;
            runtime->dma_bytes = bytes;
        }
    }

    if (!error && substream->ops->hw_params)
        error = substream->ops->hw_params(substream, params);

    if (error < 0) {
        change_state(substream, SNDRV_PCM_STATE_OPEN);
        free_hw(substream);
        return error;
    }

    u64 flags = snd_pcm_stream_lock_irqsave(substream);
    use_params(substream, params);
    runtime->hw_ptr = runtime->hw_ptr_base = 0;
    runtime->status->hw_ptr = 0;
    runtime->control->appl_ptr = 0;
    set_state(runtime, SNDRV_PCM_STATE_SETUP);
    snd_pcm_stream_unlock_irqrestore(substream, flags);

    // What the last program has played is nobody's business
    snd_pcm_format_set_silence(runtime->format, runtime->dma_area, runtime->dma_bytes * 8 / runtime->sample_bits);

    return 0;
}

static int hw_params(struct snd_pcm_substream* substream, struct snd_pcm_hw_params* arg, bool only_refine) {
    struct snd_pcm_runtime* runtime = substream->runtime;
    struct snd_pcm_hw_params* params = kmalloc(sizeof(*params));

    if (!params) return -ENOMEM;

    int error = copy_from_user(params, arg, sizeof(*params)) ? -EFAULT : 0;

    if (!error) {
        mutex_lock(&runtime->buffer_mutex);

        if (only_refine) {
            error = snd_pcm_hw_refine(runtime, params);
        } else {
            error = lock_buffer(runtime);

            if (!error) {
                error = set_params_locked(substream, params);
                unlock_buffer(runtime);
            }
        }

        mutex_unlock(&runtime->buffer_mutex);
    }

    // Also after an error, so that the program sees which parameter is the problem
    if (error != -EFAULT && copy_to_user(arg, params, sizeof(*params)))
        error = -EFAULT;

    kfree(params);

    return error;
}

static int hw_free(struct snd_pcm_substream* substream) {
    struct snd_pcm_runtime* runtime = substream->runtime;

    mutex_lock(&runtime->buffer_mutex);

    int error = lock_buffer(runtime);

    if (!error) {
        error = leave_state(substream, STATE(SETUP) | STATE(PREPARED), SNDRV_PCM_STATE_OPEN);

        if (!error)
            error = free_hw(substream);

        unlock_buffer(runtime);
    }

    mutex_unlock(&runtime->buffer_mutex);

    return error;
}

static int sw_params(struct snd_pcm_substream* substream, struct snd_pcm_sw_params* arg) {
    struct snd_pcm_runtime* runtime = substream->runtime;
    struct snd_pcm_sw_params params;
    int error = 0;

    if (copy_from_user(&params, arg, sizeof(params))) return -EFAULT;

    if (params.tstamp_mode < 0 || params.tstamp_mode > SNDRV_PCM_TSTAMP_ENABLE || !params.avail_min) return -EINVAL;
    if (params.proto >= SNDRV_PROTOCOL_VERSION(2, 0, 12) &&
        params.tstamp_type > SNDRV_PCM_TSTAMP_TYPE_MONOTONIC_RAW) return -EINVAL;

    u64 flags = snd_pcm_stream_lock_irqsave(substream);

    if (runtime->state == SNDRV_PCM_STATE_OPEN || runtime->state == SNDRV_PCM_STATE_DISCONNECTED)
        error = bad_state(runtime);
    else if (params.silence_size >= runtime->boundary)
        error = params.silence_threshold ? -EINVAL : 0;
    else if (params.silence_size > params.silence_threshold || params.silence_threshold > runtime->buffer_size)
        error = -EINVAL;

    if (!error) {
        runtime->tstamp_mode = params.tstamp_mode;

        if (params.proto >= SNDRV_PROTOCOL_VERSION(2, 0, 12))
            runtime->tstamp_type = params.tstamp_type;

        runtime->period_step = params.period_step;
        runtime->control->avail_min = params.avail_min;
        runtime->start_threshold = params.start_threshold;
        runtime->stop_threshold = params.stop_threshold;
        runtime->silence_threshold = params.silence_threshold;
        runtime->silence_size = params.silence_size < runtime->boundary ? params.silence_size : runtime->boundary;
        params.boundary = runtime->boundary;

        if (is_running(substream)) {
            if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK && runtime->silence_size)
                snd_pcm_playback_silence(substream, -1);

            error = snd_pcm_update_state(substream);
        }
    }

    snd_pcm_stream_unlock_irqrestore(substream, flags);

    return copy_to_user(arg, &params, sizeof(params)) ? -EFAULT : error;
}

// Operations -------------------------------------------------------------------------------

static int prepare_one(struct snd_pcm_substream* substream) {
    struct snd_pcm_runtime* runtime = substream->runtime;

    mutex_lock(&runtime->buffer_mutex);

    int error = leave_state(substream, STATE(SETUP) | STATE(PREPARED) | STATE(XRUN) |
                            (substream->stream == SNDRV_PCM_STREAM_CAPTURE ? STATE(DRAINING) : 0),
                            SNDRV_PCM_STATE_SETUP);

    if (error == -EBADFD && get_state(substream) != SNDRV_PCM_STATE_OPEN)
        error = -EBUSY;

    if (!error) {
        sync_stop(substream);
        error = substream->ops->prepare(substream);
    }

    if (!error) {
        u64 flags = snd_pcm_stream_lock_irqsave(substream);

        runtime->hw_ptr = runtime->hw_ptr_base = 0;
        runtime->status->hw_ptr = 0;
        runtime->control->appl_ptr = 0;
        runtime->silence_start = runtime->silence_filled = 0;
        runtime->avail_max = 0;
        runtime->delay = 0;
        set_state(runtime, SNDRV_PCM_STATE_PREPARED);
        snd_pcm_stream_unlock_irqrestore(substream, flags);
    }

    mutex_unlock(&runtime->buffer_mutex);

    return error;
}

static int stream_prepare(struct snd_pcm_substream* substream) {
    struct snd_pcm_substream* s;
    int error = 0;
    u64 flags = snd_pcm_stream_lock_irqsave(substream);

    // A pause ends here
    if (substream->runtime->state == SNDRV_PCM_STATE_PAUSED)
        snd_pcm_stop(substream, SNDRV_PCM_STATE_SETUP);

    snd_pcm_stream_unlock_irqrestore(substream, flags);
    mutex_lock(&link_mutex);

    if (substream->group == &substream->self_group) {
        mutex_unlock(&link_mutex);
        return prepare_one(substream);
    }

    for_each_linked(s, substream) {
        error = prepare_one(s);

        if (error) break;
    }

    mutex_unlock(&link_mutex);

    return error;
}

static int stream_drop(struct snd_pcm_substream* substream) {
    struct snd_pcm_runtime* runtime = substream->runtime;
    u64 flags = snd_pcm_stream_lock_irqsave(substream);
    int error = 0;

    if (runtime->state == SNDRV_PCM_STATE_OPEN || runtime->state == SNDRV_PCM_STATE_DISCONNECTED)
        error = bad_state(runtime);
    else
        snd_pcm_stop(substream, SNDRV_PCM_STATE_SETUP);

    snd_pcm_stream_unlock_irqrestore(substream, flags);

    return error;
}

// The program has written everything, or does not want to record any more
static int begin_drain(struct snd_pcm_substream* substream) {
    struct snd_pcm_substream* s;

    for_each_linked(s, substream) {
        struct snd_pcm_runtime* runtime = s->runtime;
        bool playback = s->stream == SNDRV_PCM_STREAM_PLAYBACK;

        switch (runtime->state) {
        case SNDRV_PCM_STATE_PREPARED:
            if (playback && snd_pcm_avail(s) < runtime->buffer_size) {
                int error = start_as(s, SNDRV_PCM_STATE_DRAINING);

                if (error) return error;
            } else {
                stop_one(s, SNDRV_PCM_STATE_SETUP);
            }
            break;
        case SNDRV_PCM_STATE_RUNNING:
            if (playback)
                set_state(runtime, SNDRV_PCM_STATE_DRAINING);
            else
                stop_one(s, snd_pcm_avail(s) ? SNDRV_PCM_STATE_DRAINING : SNDRV_PCM_STATE_SETUP);
            break;
        case SNDRV_PCM_STATE_XRUN:
            stop_one(s, SNDRV_PCM_STATE_SETUP);
            break;
        }

        if (playback && runtime->state == SNDRV_PCM_STATE_DRAINING) {
            if (runtime->info & SNDRV_PCM_INFO_DRAIN_TRIGGER)
                s->ops->trigger(s, SNDRV_PCM_TRIGGER_DRAIN);
            else
                snd_pcm_playback_silence(s, runtime->hw_ptr);

            snd_pcm_update_hw_ptr(s, false);
        }
    }

    return 0;
}

static bool still_draining(struct snd_pcm_substream* substream) {
    struct snd_pcm_substream* s;
    bool result = false;
    u64 flags = snd_pcm_stream_lock_irqsave(substream);

    for_each_linked(s, substream)
        result = result || (s->stream == SNDRV_PCM_STREAM_PLAYBACK && s->runtime->state == SNDRV_PCM_STATE_DRAINING);

    snd_pcm_stream_unlock_irqrestore(substream, flags);

    return result;
}

static int stream_drain(struct snd_pcm_substream* substream, bool nonblock) {
    struct snd_pcm_runtime* runtime = substream->runtime;
    u64 flags = snd_pcm_stream_lock_irqsave(substream);
    int error = runtime->state == SNDRV_PCM_STATE_OPEN || runtime->state == SNDRV_PCM_STATE_DISCONNECTED ||
                runtime->state == SNDRV_PCM_STATE_SUSPENDED ? bad_state(runtime) : 0;

    if (!error && runtime->state == SNDRV_PCM_STATE_PAUSED)
        error = pause_streams(substream, false);
    if (!error)
        error = begin_drain(substream);

    u64 limit = error ? 0 : 2000ULL * runtime->buffer_size / runtime->rate;     // ms

    snd_pcm_stream_unlock_irqrestore(substream, flags);

    if (error) return error;
    if (nonblock) return still_draining(substream) ? -EAGAIN : 0;

    // Everybody in the group wakes all others when it stops
    error = wait_event_interruptible_deadline(runtime->sleep, !still_draining(substream),
                                              timer_ticks() + (limit + 10000) * TIMER_HZ / 1000);

    if (error != -ETIME) return get_state(substream) == SNDRV_PCM_STATE_DISCONNECTED ? -ENODEV : error;

    pr_warn("snd: pcmC%dD%dp: the hardware does not finish\n", substream->pcm->card->number, substream->pcm->device);
    flags = snd_pcm_stream_lock_irqsave(substream);
    snd_pcm_stop(substream, SNDRV_PCM_STATE_SETUP);
    snd_pcm_stream_unlock_irqrestore(substream, flags);

    return -EIO;
}

// Brings hw_ptr up to date, with the lock
static int do_hwsync(struct snd_pcm_substream* substream) {
    switch (substream->runtime->state) {
    case SNDRV_PCM_STATE_DRAINING:
        if (substream->stream == SNDRV_PCM_STREAM_CAPTURE) return -EBADFD;
        // fall through
    case SNDRV_PCM_STATE_RUNNING:   return snd_pcm_update_hw_ptr(substream, false);
    case SNDRV_PCM_STATE_PREPARED:
    case SNDRV_PCM_STATE_PAUSED:    return 0;
    case SNDRV_PCM_STATE_SUSPENDED: return -ESTRPIPE;
    case SNDRV_PCM_STATE_XRUN:      return -EPIPE;
    default:                        return bad_state(substream->runtime);
    }
}

static snd_pcm_sframes_t get_delay(struct snd_pcm_substream* substream) {
    snd_pcm_sframes_t queued = substream->stream == SNDRV_PCM_STREAM_PLAYBACK ? snd_pcm_hw_avail(substream)
                                                                              : (snd_pcm_sframes_t)snd_pcm_avail(substream);

    return queued + substream->runtime->delay;
}

static int stream_delay(struct snd_pcm_substream* substream, snd_pcm_sframes_t* arg) {
    snd_pcm_sframes_t delay = 0;
    u64 flags = snd_pcm_stream_lock_irqsave(substream);
    int error = do_hwsync(substream);

    if (!error)
        delay = get_delay(substream);

    snd_pcm_stream_unlock_irqrestore(substream, flags);

    return error ? error : !arg ? 0 : put_user(delay, arg);
}

static int stream_status(struct snd_pcm_substream* substream, struct snd_pcm_status* arg, bool extended) {
    struct snd_pcm_runtime* runtime = substream->runtime;
    struct snd_pcm_status status = { 0 };

    if (extended && get_user(status.audio_tstamp_data, &arg->audio_tstamp_data)) return -EFAULT;

    // The only kind of time there is: the position in the stream
    status.audio_tstamp_data = extended ? 1 << 4 : 0;

    u64 flags = snd_pcm_stream_lock_irqsave(substream);

    if (is_running(substream))
        snd_pcm_update_hw_ptr(substream, false);

    status.state = runtime->state;
    status.suspended_state = runtime->status->suspended_state;

    if (runtime->state != SNDRV_PCM_STATE_OPEN && runtime->rate) {
        i64 now = is_running(substream) && runtime->tstamp_mode == SNDRV_PCM_TSTAMP_ENABLE ? runtime->tstamp
                                                                                           : snd_pcm_now(runtime);

        status.trigger_tstamp = snd_ns_to_timespec(runtime->trigger_time);
        status.tstamp = snd_ns_to_timespec(now);
        status.driver_tstamp = status.tstamp;
        status.audio_tstamp.tv_sec = runtime->hw_ptr / runtime->rate;
        status.audio_tstamp.tv_nsec = runtime->hw_ptr % runtime->rate * NSEC_PER_SEC / runtime->rate;
        status.appl_ptr = runtime->control->appl_ptr;
        status.hw_ptr = runtime->hw_ptr;
        status.avail = snd_pcm_avail(substream);
        status.delay = is_running(substream) || runtime->state == SNDRV_PCM_STATE_PAUSED ||
                       substream->stream == SNDRV_PCM_STREAM_CAPTURE ? get_delay(substream) : 0;
        status.avail_max = runtime->avail_max;
        status.overrange = runtime->overrange;
        runtime->avail_max = 0;
        runtime->overrange = 0;
    }

    snd_pcm_stream_unlock_irqrestore(substream, flags);

    return copy_to_user(arg, &status, sizeof(status)) ? -EFAULT : 0;
}

static int sync_ptr(struct snd_pcm_substream* substream, struct snd_pcm_sync_ptr* arg) {
    struct snd_pcm_runtime* runtime = substream->runtime;
    struct snd_pcm_sync_ptr sync = { 0 };
    int error = 0;

    if (get_user(sync.flags, &arg->flags) || copy_from_user(&sync.c.control, &arg->c.control, sizeof(sync.c.control)))
        return -EFAULT;

    u64 flags = snd_pcm_stream_lock_irqsave(substream);

    if (sync.flags & SNDRV_PCM_SYNC_PTR_HWSYNC)
        error = do_hwsync(substream);

    if (!error && !(sync.flags & SNDRV_PCM_SYNC_PTR_APPL)) {
        bool usable = runtime->state != SNDRV_PCM_STATE_OPEN && runtime->state != SNDRV_PCM_STATE_DISCONNECTED;

        // alsa-lib does this right after open(), when there is nothing to move yet
        if (usable)
            error = snd_pcm_apply_appl_ptr(substream, sync.c.control.appl_ptr);
        else if (sync.c.control.appl_ptr != runtime->control->appl_ptr)
            error = bad_state(runtime);
    }

    if (!error) {
        if (!(sync.flags & SNDRV_PCM_SYNC_PTR_AVAIL_MIN) && sync.c.control.avail_min)
            runtime->control->avail_min = sync.c.control.avail_min;

        sync.c.control = *runtime->control;
        sync.s.status = *runtime->status;
        sync.s.status.state = runtime->state;
        sync.s.status.hw_ptr = runtime->hw_ptr;
    }

    snd_pcm_stream_unlock_irqrestore(substream, flags);

    if (error) return error;

    return copy_to_user(arg, &sync, sizeof(sync)) ? -EFAULT : 0;
}

// Moves appl_ptr, to replace data that is not played yet or to leave some out
static int move_appl_ptr(struct snd_pcm_substream* substream, snd_pcm_uframes_t* arg, bool forward) {
    struct snd_pcm_runtime* runtime = substream->runtime;
    snd_pcm_uframes_t frames;

    if (get_user(frames, arg)) return -EFAULT;
    if (put_user(0UL, arg)) return -EFAULT;

    u64 flags = snd_pcm_stream_lock_irqsave(substream);
    int error = frames ? do_hwsync(substream) : 0;

    if (!error && frames) {
        snd_pcm_uframes_t appl_ptr = runtime->control->appl_ptr;
        snd_pcm_sframes_t avail = snd_pcm_avail(substream);
        snd_pcm_sframes_t room = forward ? avail : (snd_pcm_sframes_t)runtime->buffer_size - avail;

        // It would have to know what the driver has passed on already
        if (!forward && (runtime->info & SNDRV_PCM_INFO_NO_REWINDS))
            room = 0;

        frames = room <= 0 ? 0 : frames > (snd_pcm_uframes_t)room ? (snd_pcm_uframes_t)room : frames;

        if (forward)
            appl_ptr = appl_ptr + frames >= runtime->boundary ? appl_ptr + frames - runtime->boundary : appl_ptr + frames;
        else
            appl_ptr = appl_ptr >= frames ? appl_ptr - frames : appl_ptr + runtime->boundary - frames;

        error = snd_pcm_apply_appl_ptr(substream, appl_ptr);
    }

    snd_pcm_stream_unlock_irqrestore(substream, flags);

    return error ? error : put_user(frames, arg);
}

static int stream_reset(struct snd_pcm_substream* substream) {
    struct snd_pcm_runtime* runtime = substream->runtime;
    u64 flags = snd_pcm_stream_lock_irqsave(substream);
    int error = 0;

    if (runtime->state != SNDRV_PCM_STATE_RUNNING && runtime->state != SNDRV_PCM_STATE_PREPARED &&
        runtime->state != SNDRV_PCM_STATE_PAUSED) {
        error = bad_state(runtime);
    } else {
        if (is_running(substream))
            error = snd_pcm_update_hw_ptr(substream, false);
        if (!error)
            error = snd_pcm_apply_appl_ptr(substream, runtime->hw_ptr);

        runtime->silence_start = runtime->hw_ptr;
        runtime->silence_filled = 0;
    }

    snd_pcm_stream_unlock_irqrestore(substream, flags);

    return error;
}

static int force_xrun(struct snd_pcm_substream* substream) {
    u64 flags = snd_pcm_stream_lock_irqsave(substream);
    int state = substream->runtime->state;

    if (state == SNDRV_PCM_STATE_RUNNING)
        snd_pcm_stop(substream, SNDRV_PCM_STATE_XRUN);

    snd_pcm_stream_unlock_irqrestore(substream, flags);

    return state == SNDRV_PCM_STATE_RUNNING || state == SNDRV_PCM_STATE_XRUN ? 0 : -EBADFD;
}

static int start_or_pause(struct snd_pcm_substream* substream, int action) {
    u64 flags = snd_pcm_stream_lock_irqsave(substream);
    int error = action < 0 ? snd_pcm_start(substream) : pause_streams(substream, action);

    snd_pcm_stream_unlock_irqrestore(substream, flags);

    return error;
}

static int channel_info(struct snd_pcm_substream* substream, struct snd_pcm_channel_info* arg) {
    struct snd_pcm_runtime* runtime = substream->runtime;
    struct snd_pcm_channel_info info;
    int error = 0;

    if (copy_from_user(&info, arg, sizeof(info))) return -EFAULT;

    mutex_lock(&runtime->buffer_mutex);

    if (runtime->state == SNDRV_PCM_STATE_OPEN || runtime->state == SNDRV_PCM_STATE_DISCONNECTED) {
        error = bad_state(runtime);
    } else if (info.channel >= runtime->channels) {
        error = -EINVAL;
    } else {
        bool interleaved = runtime->access == SNDRV_PCM_ACCESS_MMAP_INTERLEAVED ||
                           runtime->access == SNDRV_PCM_ACCESS_RW_INTERLEAVED;

        info.offset = 0;
        info.first = info.channel * (interleaved ? runtime->sample_bits : runtime->dma_bytes / runtime->channels * 8);
        info.step = interleaved ? runtime->frame_bits : runtime->sample_bits;
    }

    mutex_unlock(&runtime->buffer_mutex);

    return error ? error : copy_to_user(arg, &info, sizeof(info)) ? -EFAULT : 0;
}

static const struct file_operations* stream_of(struct file* file) {
    for (int i = 0; i < SNDRV_PCM_STREAM_COUNT; i++) {
        if (file->f_op == &snd_pcm_fops[i]) return file->f_op;
    }

    return NULL;
}

static int stream_link(struct snd_pcm_substream* substream, int fd) {
    struct file* other = fget(fd);

    if (!other) return -EBADFD;

    int error = -EBADFD;

    if (stream_of(other)) {
        mutex_lock(&link_mutex);
        error = link_streams(substream, ((struct pcm_file*)other->private_data)->substream);
        mutex_unlock(&link_mutex);
    }

    fput(other);

    return error;
}

static int stream_unlink(struct snd_pcm_substream* substream) {
    mutex_lock(&link_mutex);

    int error = unlink_stream(substream);

    mutex_unlock(&link_mutex);

    return error;
}

static int transfer(struct file* file, struct snd_pcm_substream* substream, void* arg, bool interleaved) {
    struct snd_xferi* user = arg;       // the same as snd_xfern
    struct snd_xferi xfer;

    if (copy_from_user(&xfer, user, sizeof(xfer)) || put_user(0L, &user->result)) return -EFAULT;
    if ((snd_pcm_sframes_t)xfer.frames < 0) return -EINVAL;

    snd_pcm_sframes_t result = snd_pcm_lib_xfer(substream, xfer.buf, true, interleaved, xfer.frames,
                                                file->flags & O_NONBLOCK);

    if (put_user(result, &user->result)) return -EFAULT;

    return result < 0 ? result : 0;
}

static int pcm_ioctl(struct file* file, u64 cmd, void* arg) {
    struct pcm_file* pcm_file = file->private_data;
    struct snd_pcm_substream* substream = pcm_file->substream;
    struct snd_pcm_runtime* runtime = substream->runtime;
    int value;

    if (get_state(substream) == SNDRV_PCM_STATE_DISCONNECTED) return -ENODEV;

    switch (cmd) {
    case SNDRV_PCM_IOCTL_PVERSION:      return put_user((int)SNDRV_PCM_VERSION, (int*)arg);
    case SNDRV_PCM_IOCTL_INFO:          return snd_pcm_info_user(substream, arg);
    case SNDRV_PCM_IOCTL_TSTAMP:        return 0;
    case SNDRV_PCM_IOCTL_TTSTAMP:
        if (get_user(value, (int*)arg)) return -EFAULT;
        if (value < 0 || value > SNDRV_PCM_TSTAMP_TYPE_MONOTONIC_RAW) return -EINVAL;

        runtime->tstamp_type = value;
        return 0;
    case SNDRV_PCM_IOCTL_USER_PVERSION: return get_user(pcm_file->user_version, (u32*)arg);
    case SNDRV_PCM_IOCTL_HW_REFINE:     return hw_params(substream, arg, true);
    case SNDRV_PCM_IOCTL_HW_PARAMS:     return hw_params(substream, arg, false);
    case SNDRV_PCM_IOCTL_HW_FREE:       return hw_free(substream);
    case SNDRV_PCM_IOCTL_SW_PARAMS:     return sw_params(substream, arg);
    case SNDRV_PCM_IOCTL_STATUS:        return stream_status(substream, arg, false);
    case SNDRV_PCM_IOCTL_STATUS_EXT:    return stream_status(substream, arg, true);
    case SNDRV_PCM_IOCTL_DELAY:         return stream_delay(substream, arg);
    case SNDRV_PCM_IOCTL_HWSYNC:        return stream_delay(substream, NULL);
    case SNDRV_PCM_IOCTL_SYNC_PTR:      return sync_ptr(substream, arg);
    case SNDRV_PCM_IOCTL_CHANNEL_INFO:  return channel_info(substream, arg);
    case SNDRV_PCM_IOCTL_PREPARE:       return stream_prepare(substream);
    case SNDRV_PCM_IOCTL_RESET:         return stream_reset(substream);
    case SNDRV_PCM_IOCTL_START:         return start_or_pause(substream, -1);
    case SNDRV_PCM_IOCTL_DROP:          return stream_drop(substream);
    case SNDRV_PCM_IOCTL_DRAIN:         return stream_drain(substream, file->flags & O_NONBLOCK);
    case SNDRV_PCM_IOCTL_PAUSE:         return start_or_pause(substream, (u32)(u64)arg != 0);
    case SNDRV_PCM_IOCTL_REWIND:        return move_appl_ptr(substream, arg, false);
    case SNDRV_PCM_IOCTL_FORWARD:       return move_appl_ptr(substream, arg, true);
    case SNDRV_PCM_IOCTL_RESUME:        return -ENOSYS;
    case SNDRV_PCM_IOCTL_XRUN:          return force_xrun(substream);
    case SNDRV_PCM_IOCTL_LINK:          return stream_link(substream, (int)(u64)arg);
    case SNDRV_PCM_IOCTL_UNLINK:        return stream_unlink(substream);
    case SNDRV_PCM_IOCTL_WRITEI_FRAMES: // the direction is that of the stream
    case SNDRV_PCM_IOCTL_READI_FRAMES:  return transfer(file, substream, arg, true);
    case SNDRV_PCM_IOCTL_WRITEN_FRAMES:
    case SNDRV_PCM_IOCTL_READN_FRAMES:  return transfer(file, substream, arg, false);
    default:                            return -ENOTTY;
    }
}

// Files ------------------------------------------------------------------------------------

// The caller holds open_mutex
static void close_hw(struct snd_pcm_substream* substream) {
    struct snd_pcm_runtime* runtime = substream->runtime;

    if (!substream->hw_opened) return;

    mutex_lock(&runtime->buffer_mutex);

    bool has_params = get_state(substream) != SNDRV_PCM_STATE_OPEN;
    u64 flags = snd_pcm_stream_lock_irqsave(substream);

    if (has_params)
        stop_one(substream, SNDRV_PCM_STATE_SETUP);

    substream->hw_opened = false;
    set_state(runtime, SNDRV_PCM_STATE_DISCONNECTED);
    wake_group(substream);
    snd_pcm_stream_unlock_irqrestore(substream, flags);

    sync_stop(substream);

    // The memory stays, for those who copy right now
    if (substream->ops->hw_free)
        substream->ops->hw_free(substream);
    if (substream->ops->close)
        substream->ops->close(substream);

    mutex_unlock(&runtime->buffer_mutex);
}

void snd_pcm_disconnect_substream(struct snd_pcm_substream* substream) {
    if (!substream->runtime) return;

    mutex_lock(&link_mutex);
    unlink_stream(substream);
    mutex_unlock(&link_mutex);
    close_hw(substream);
}

static int open_hw(struct snd_pcm_substream* substream) {
    struct snd_pcm_runtime* runtime = substream->runtime;
    int error = snd_pcm_hw_constraints_init(runtime);

    if (error < 0) return error;

    error = substream->ops->open(substream);

    if (error < 0) return error;

    substream->hw_opened = true;

    if (runtime->hw.buffer_bytes_max > substream->dma_buffer.bytes)
        runtime->hw.buffer_bytes_max = substream->dma_buffer.bytes;

    return snd_pcm_hw_constraints_complete(runtime);
}

static int pcm_open(struct file* file, int stream) {
    struct snd_pcm* pcm = file->private_data;
    struct snd_pcm_substream* substream;
    struct pcm_file* pcm_file = kzalloc(sizeof(*pcm_file));
    int error;

    if (!pcm_file) return -ENOMEM;

    for (;;) {
        wait_entry_t entry;

        init_wait_entry(&entry);
        add_wait_queue(&pcm->open_wait, &entry);
        mutex_lock(&pcm->open_mutex);

        if (snd_card_gone(pcm->card)) {
            error = -ENODEV;
        } else {
            error = snd_pcm_attach_substream(pcm, stream, file, &substream);

            if (!error && substream->ref_count == 1) {
                error = open_hw(substream);

                if (error < 0) {
                    close_hw(substream);
                    snd_pcm_detach_substream(substream);

                    // Nobody would wake us
                    if (error == -EAGAIN)
                        error = -EBUSY;
                }
            }
        }

        mutex_unlock(&pcm->open_mutex);

        // Somebody else has it: wait, unless the program does not want to
        bool again = error == -EAGAIN && !(file->flags & O_NONBLOCK);

        if (again)
            error = wait_sleep_interruptible(&entry.woken, 0);

        else if (error == -EAGAIN)
            error = -EBUSY;

        remove_wait_queue(&pcm->open_wait, &entry);

        if (!again || error) break;
    }

    if (error) {
        kfree(pcm_file);
        return error;
    }

    pcm_file->substream = substream;
    file->private_data = pcm_file;

    return 0;
}

static int playback_open(struct inode* inode, struct file* file) {
    (void)inode;

    return pcm_open(file, SNDRV_PCM_STREAM_PLAYBACK);
}

static int capture_open(struct inode* inode, struct file* file) {
    (void)inode;

    return pcm_open(file, SNDRV_PCM_STREAM_CAPTURE);
}

static void pcm_release(struct inode* inode, struct file* file) {
    (void)inode;

    struct pcm_file* pcm_file = file->private_data;
    struct snd_pcm_substream* substream = pcm_file->substream;
    struct snd_pcm* pcm = substream->pcm;

    mutex_lock(&pcm->open_mutex);

    if (!--substream->ref_count) {
        mutex_lock(&link_mutex);
        unlink_stream(substream);
        mutex_unlock(&link_mutex);
        close_hw(substream);
        snd_pcm_detach_substream(substream);
    }

    mutex_unlock(&pcm->open_mutex);
    wake_up_all(&pcm->open_wait);
    kfree(pcm_file);
    snd_card_unref(pcm->card);
}

// Wakes when there is something to write or read, or never will be
static short pcm_poll(struct file* file, poll_table_t* table) {
    struct snd_pcm_substream* substream = ((struct pcm_file*)file->private_data)->substream;
    struct snd_pcm_runtime* runtime = substream->runtime;
    bool playback = substream->stream == SNDRV_PCM_STREAM_PLAYBACK;
    short ready = playback ? POLLOUT | POLLWRNORM : POLLIN | POLLRDNORM;
    short mask = 0;

    poll_wait(file, &runtime->sleep, table);

    u64 flags = snd_pcm_stream_lock_irqsave(substream);
    bool usable = runtime->state != SNDRV_PCM_STATE_OPEN && runtime->state != SNDRV_PCM_STATE_DISCONNECTED;
    snd_pcm_uframes_t avail = usable ? snd_pcm_avail(substream) : 0;

    switch (runtime->state) {
    case SNDRV_PCM_STATE_RUNNING:
    case SNDRV_PCM_STATE_PREPARED:
    case SNDRV_PCM_STATE_PAUSED:
        if (avail >= runtime->control->avail_min)
            mask = ready;
        break;
    case SNDRV_PCM_STATE_DRAINING:
        if (!playback)
            mask = avail ? ready : ready | POLLERR;
        break;
    default:
        mask = ready | POLLERR;
        break;
    }

    snd_pcm_stream_unlock_irqrestore(substream, flags);

    return mask;
}

static ssize_t plain_rw(struct file* file, void* buf, usize count, int stream) {
    struct snd_pcm_substream* substream = ((struct pcm_file*)file->private_data)->substream;
    struct snd_pcm_runtime* runtime = substream->runtime;

    if (substream->stream != stream) return -EINVAL;

    int state = get_state(substream);

    if (state == SNDRV_PCM_STATE_OPEN || state == SNDRV_PCM_STATE_DISCONNECTED) return bad_state(runtime);

    // Large transfers come in pieces that need not end with a frame. The rest is not
    // taken, and the program sees that less was done.
    snd_pcm_uframes_t frames = bytes_to_frames(runtime, count);

    if (!frames) return count ? -EINVAL : 0;

    snd_pcm_sframes_t result = snd_pcm_lib_xfer(substream, buf, false, true, frames, file->flags & O_NONBLOCK);

    return result < 0 ? result : (ssize_t)frames_to_bytes(runtime, result);
}

static ssize_t pcm_read(struct file* file, void* buf, usize count, off_t* pos) {
    (void)pos;

    return plain_rw(file, buf, count, SNDRV_PCM_STREAM_CAPTURE);
}

static ssize_t pcm_write(struct file* file, const void* buf, usize count, off_t* pos) {
    (void)pos;

    return plain_rw(file, (void*)buf, count, SNDRV_PCM_STREAM_PLAYBACK);
}

// Memory that programs share: the buffer, and the pointers
static int pcm_get_page(struct file* file, u64 index, u64* phys) {
    struct snd_pcm_substream* substream = ((struct pcm_file*)file->private_data)->substream;
    struct snd_pcm_runtime* runtime = substream->runtime;
    int error = 0;

    switch (index * PAGE_SIZE) {
    case SNDRV_PCM_MMAP_OFFSET_STATUS_OLD:
    case SNDRV_PCM_MMAP_OFFSET_STATUS_NEW:
        *phys = runtime->status_phys;
        break;
    case SNDRV_PCM_MMAP_OFFSET_CONTROL_OLD:
    case SNDRV_PCM_MMAP_OFFSET_CONTROL_NEW:
        *phys = runtime->control_phys;
        break;
    default:
        mutex_lock(&runtime->buffer_mutex);

        int state = get_state(substream);

        if (state == SNDRV_PCM_STATE_OPEN || state == SNDRV_PCM_STATE_DISCONNECTED)
            error = bad_state(runtime);
        else if (!(runtime->info & SNDRV_PCM_INFO_MMAP))
            error = -ENXIO;
        else if (index >= (runtime->dma_bytes + PAGE_SIZE - 1) / PAGE_SIZE)
            error = -EIO;
        else
            *phys = runtime->dma_addr + index * PAGE_SIZE;

        mutex_unlock(&runtime->buffer_mutex);
        break;
    }

    if (!error)
        pmm_get_page((void*)*phys);

    return error;
}

static int pcm_mmap_check(struct file* file, off_t offset, u64 length, u64* flags) {
    struct pcm_file* pcm_file = file->private_data;
    struct snd_pcm_runtime* runtime = pcm_file->substream->runtime;

    switch (offset) {
    case SNDRV_PCM_MMAP_OFFSET_STATUS_OLD:
    case SNDRV_PCM_MMAP_OFFSET_STATUS_NEW:
        // Older programs cannot do with only one of both pages
        if ((runtime->hw.info & SNDRV_PCM_INFO_SYNC_APPLPTR) &&
            pcm_file->user_version < SNDRV_PROTOCOL_VERSION(2, 0, 14)) return -ENXIO;

        // Nobody but the kernel writes there
        *flags &= ~VM_MAYWRITE;

        return length > PAGE_SIZE ? -EINVAL : 0;
    case SNDRV_PCM_MMAP_OFFSET_CONTROL_OLD:
    case SNDRV_PCM_MMAP_OFFSET_CONTROL_NEW:
        // If the driver has to notice every change, they are made with an ioctl
        if (runtime->hw.info & SNDRV_PCM_INFO_SYNC_APPLPTR) return -ENXIO;

        return length > PAGE_SIZE ? -EINVAL : 0;
    }

    mutex_lock(&runtime->buffer_mutex);

    usize size = (runtime->dma_bytes + PAGE_SIZE - 1) & ~(usize)(PAGE_SIZE - 1);
    int error = 0;

    if (runtime->state == SNDRV_PCM_STATE_OPEN || runtime->state == SNDRV_PCM_STATE_DISCONNECTED)
        error = bad_state(runtime);
    else if (!(runtime->info & SNDRV_PCM_INFO_MMAP))
        error = -ENXIO;
    else if (offset < 0 || length > size || (u64)offset > size - length)
        error = -EINVAL;

    mutex_unlock(&runtime->buffer_mutex);

    return error;
}

const struct file_operations snd_pcm_fops[SNDRV_PCM_STREAM_COUNT] = {
    [SNDRV_PCM_STREAM_PLAYBACK] = {
        .open = playback_open, .release = pcm_release, .write = pcm_write, .poll = pcm_poll, .ioctl = pcm_ioctl,
        .get_page = pcm_get_page, .mmap_check = pcm_mmap_check,
    },
    [SNDRV_PCM_STREAM_CAPTURE] = {
        .open = capture_open, .release = pcm_release, .read = pcm_read, .poll = pcm_poll, .ioctl = pcm_ioctl,
        .get_page = pcm_get_page, .mmap_check = pcm_mmap_check,
    },
};

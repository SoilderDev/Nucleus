#include "internal.h"

// The two pointers into the ring buffer, and copying to and from it. Most functions are
// called with the lock of the stream.

i64 snd_pcm_now(const struct snd_pcm_runtime* runtime) {
    return runtime->tstamp_type == SNDRV_PCM_TSTAMP_TYPE_GETTIMEOFDAY ? ktime_get_real_ns() : (i64)ktime_get_ns();
}

// Where the hardware is ---------------------------------------------------------------------

static void fill_silence(struct snd_pcm_runtime* runtime, snd_pcm_uframes_t offset, snd_pcm_uframes_t frames) {
    if (runtime->access == SNDRV_PCM_ACCESS_RW_INTERLEAVED || runtime->access == SNDRV_PCM_ACCESS_MMAP_INTERLEAVED) {
        snd_pcm_format_set_silence(runtime->format, runtime->dma_area + frames_to_bytes(runtime, offset),
                                   frames * runtime->channels);
        return;
    }

    for (u32 channel = 0; channel < runtime->channels; channel++)
        snd_pcm_format_set_silence(runtime->format, runtime->dma_area + runtime->dma_bytes / runtime->channels *
                                   channel + offset * runtime->sample_bits / 8, frames);
}

static snd_pcm_uframes_t distance(const struct snd_pcm_runtime* runtime, snd_pcm_uframes_t from,
                                  snd_pcm_uframes_t to) {
    return to >= from ? to - from : to + runtime->boundary - from;
}

// The hardware goes on until the end of the period, so it must not find old samples there
static bool needs_drain_silence(const struct snd_pcm_runtime* runtime) {
    return runtime->state == SNDRV_PCM_STATE_DRAINING && !(runtime->info & SNDRV_PCM_INFO_DRAIN_TRIGGER) &&
           !runtime->no_drain_silence;
}

// Writes silence in front of the hardware, for programs that are too slow. Either there is
// always at least silence_threshold with data or silence, or (with silence_size equal to
// the boundary) everything that was played becomes silence. `new_hw_ptr` is where the
// hardware is now, or -1 if it starts.
void snd_pcm_playback_silence(struct snd_pcm_substream* substream, snd_pcm_uframes_t new_hw_ptr) {
    struct snd_pcm_runtime* runtime = substream->runtime;
    bool starts = new_hw_ptr == (snd_pcm_uframes_t)-1;
    snd_pcm_uframes_t threshold = runtime->silence_threshold, limit = runtime->silence_size, frames;

    if (needs_drain_silence(runtime) && limit < runtime->boundary) {
        // Some hardware reads ahead
        threshold = runtime->period_size * 2 + runtime->rate / 100;
        limit = runtime->buffer_size;

        if (threshold > limit)
            threshold = limit;
    }

    if (runtime->silence_size < runtime->boundary) {
        snd_pcm_uframes_t appl_ptr = runtime->control->appl_ptr % runtime->boundary;
        snd_pcm_uframes_t added = distance(runtime, runtime->silence_start, appl_ptr);
        snd_pcm_uframes_t hw_ptr = starts ? runtime->hw_ptr : new_hw_ptr;

        runtime->silence_filled -= added < runtime->silence_filled ? added : runtime->silence_filled;
        runtime->silence_start = appl_ptr;

        // The hardware can already be behind the data
        snd_pcm_sframes_t ahead = distance(runtime, hw_ptr, appl_ptr);

        if ((snd_pcm_uframes_t)ahead > runtime->boundary / 2)
            ahead -= runtime->boundary;

        ahead += runtime->silence_filled;

        if (ahead >= (snd_pcm_sframes_t)threshold || runtime->silence_filled >= runtime->buffer_size)
            return;

        frames = threshold - ahead;

        if (frames > limit)
            frames = limit;
    } else {
        if (starts) {
            snd_pcm_sframes_t ahead = snd_pcm_hw_avail(substream);

            runtime->silence_filled = ahead > 0 ? ahead : 0;
            runtime->silence_start = runtime->hw_ptr;
        } else {
            snd_pcm_uframes_t played = distance(runtime, runtime->hw_ptr, new_hw_ptr);

            runtime->silence_filled -= played < runtime->silence_filled ? played : runtime->silence_filled;
            runtime->silence_start = new_hw_ptr;
        }

        frames = runtime->buffer_size - runtime->silence_filled;
    }

    if (runtime->silence_filled + frames > runtime->buffer_size)
        frames = runtime->buffer_size - runtime->silence_filled;

    snd_pcm_uframes_t offset = (runtime->silence_start + runtime->silence_filled) % runtime->buffer_size;

    runtime->silence_filled += frames;

    while (frames) {
        snd_pcm_uframes_t part = runtime->buffer_size - offset;

        if (part > frames)
            part = frames;

        fill_silence(runtime, offset, part);
        frames -= part;
        offset = 0;
    }
}

// Something changed: the stream may have run dry or be finished, or a program can go on
int snd_pcm_update_state(struct snd_pcm_substream* substream) {
    struct snd_pcm_runtime* runtime = substream->runtime;
    snd_pcm_uframes_t avail = snd_pcm_avail(substream);

    if (avail > runtime->avail_max)
        runtime->avail_max = avail;

    if (runtime->state == SNDRV_PCM_STATE_DRAINING) {
        if (avail >= runtime->buffer_size) {
            snd_pcm_drain_done(substream);
            return -EPIPE;
        }
    } else if (avail >= runtime->stop_threshold) {
        snd_pcm_stop(substream, SNDRV_PCM_STATE_XRUN);
        return -EPIPE;
    }

    if (runtime->twake && avail >= runtime->twake)
        wake_up_all(&runtime->tsleep);
    if (avail >= runtime->control->avail_min)
        wake_up_all(&runtime->sleep);

    return 0;
}

// Asks the driver where the hardware is
int snd_pcm_update_hw_ptr(struct snd_pcm_substream* substream, bool in_interrupt) {
    struct snd_pcm_runtime* runtime = substream->runtime;
    snd_pcm_uframes_t old = runtime->hw_ptr;
    snd_pcm_uframes_t base = runtime->hw_ptr_base;
    snd_pcm_uframes_t size = runtime->buffer_size;
    snd_pcm_uframes_t pos = substream->ops->pointer(substream);
    u64 now = ktime_get_ns();
    u64 elapsed = (now - runtime->hw_ptr_time) / NSEC_PER_USEC * runtime->rate / 1000000;     // frames

    if (pos == SNDRV_PCM_POS_XRUN) {
        snd_pcm_stop(substream, SNDRV_PCM_STATE_XRUN);
        return -EPIPE;
    }

    if (pos >= size) {
        pr_err("snd: pcmC%dD%d%c: the position %llu is outside of the buffer\n", substream->pcm->card->number,
               substream->pcm->device, substream->stream ? 'c' : 'p', (u64)pos);
        pos = 0;
    }

    pos -= pos % runtime->min_align;

    snd_pcm_uframes_t new = base + pos;

    if (new < old)
        base += size;

    // Exactly one round, or nobody has looked for longer than one
    if ((in_interrupt && new == old && elapsed > size / 2) ||
        (runtime->no_period_wakeup && elapsed > size))
        base += runtime->no_period_wakeup && elapsed > size ? elapsed / size * size : size;

    while (base >= runtime->boundary)
        base -= runtime->boundary;

    new = base + pos;
    runtime->hw_ptr_time = now;

    if (runtime->tstamp_mode == SNDRV_PCM_TSTAMP_ENABLE)
        runtime->tstamp = snd_pcm_now(runtime);

    if (new != old && substream->stream == SNDRV_PCM_STREAM_PLAYBACK &&
        (runtime->silence_size || needs_drain_silence(runtime)))
        snd_pcm_playback_silence(substream, new);

    runtime->hw_ptr_base = base;
    runtime->hw_ptr = new;
    runtime->status->hw_ptr = new;
    runtime->status->tstamp = snd_ns_to_timespec(runtime->tstamp);

    return snd_pcm_update_state(substream);
}

static bool is_running(const struct snd_pcm_substream* substream) {
    int state = substream->runtime->state;

    return state == SNDRV_PCM_STATE_RUNNING ||
           (state == SNDRV_PCM_STATE_DRAINING && substream->stream == SNDRV_PCM_STREAM_PLAYBACK);
}

void snd_pcm_period_elapsed(struct snd_pcm_substream* substream) {
    u64 flags = snd_pcm_stream_lock_irqsave(substream);

    if (substream->runtime && is_running(substream)) {
        snd_pcm_update_hw_ptr(substream, true);

        if (substream->timer && substream->timer->running)
            snd_timer_interrupt(substream->timer, 1);
    }

    snd_pcm_stream_unlock_irqrestore(substream, flags);
}

// Where the program is ----------------------------------------------------------------------

int snd_pcm_apply_appl_ptr(struct snd_pcm_substream* substream, snd_pcm_uframes_t appl_ptr) {
    struct snd_pcm_runtime* runtime = substream->runtime;
    snd_pcm_uframes_t old = runtime->control->appl_ptr;

    if (appl_ptr == old) return 0;
    if (appl_ptr >= runtime->boundary) return -EINVAL;

    if ((runtime->info & SNDRV_PCM_INFO_NO_REWINDS) && distance(runtime, old, appl_ptr) > runtime->buffer_size)
        return -EINVAL;

    runtime->control->appl_ptr = appl_ptr;

    if (substream->ops->ack) {
        int error = substream->ops->ack(substream);

        if (error < 0) {
            runtime->control->appl_ptr = old;

            if (error == -EPIPE)
                snd_pcm_stop(substream, SNDRV_PCM_STATE_XRUN);

            return error;
        }
    }

    return 0;
}

static int state_error(const struct snd_pcm_runtime* runtime) {
    switch (runtime->state) {
    case SNDRV_PCM_STATE_PREPARED:
    case SNDRV_PCM_STATE_RUNNING:
    case SNDRV_PCM_STATE_PAUSED:       return 0;
    case SNDRV_PCM_STATE_XRUN:         return -EPIPE;
    case SNDRV_PCM_STATE_SUSPENDED:    return -ESTRPIPE;
    case SNDRV_PCM_STATE_DISCONNECTED: return -ENODEV;
    default:                           return -EBADFD;
    }
}

// Waits until there is something to do. The lock is held before and after it, but not
// meanwhile. Returns 0 with `avail` 0 when the last data of a recording was read.
static int wait_for_avail(struct snd_pcm_substream* substream, snd_pcm_uframes_t* avail, u64* flags) {
    struct snd_pcm_runtime* runtime = substream->runtime;
    bool playback = substream->stream == SNDRV_PCM_STREAM_PLAYBACK;
    u64 limit = 2000ULL * runtime->period_size / runtime->rate;     // ms
    u64 deadline = timer_ticks() + (limit > 10000 ? limit : 10000) * TIMER_HZ / 1000;

    for (;;) {
        wait_entry_t entry;
        int error;

        init_wait_entry(&entry);
        add_wait_queue(&runtime->tsleep, &entry);

        if (runtime->state == SNDRV_PCM_STATE_DRAINING)
            error = playback ? -EPIPE : 0;
        else
            error = state_error(runtime);

        *avail = snd_pcm_avail(substream);

        if (error || *avail >= runtime->twake || (runtime->state == SNDRV_PCM_STATE_DRAINING)) {
            remove_wait_queue(&runtime->tsleep, &entry);
            return error;
        }

        snd_pcm_stream_unlock_irqrestore(substream, *flags);
        error = wait_sleep_interruptible(&entry.woken, deadline);
        remove_wait_queue(&runtime->tsleep, &entry);
        *flags = snd_pcm_stream_lock_irqsave(substream);

        if (error) return error;

        // A pause can take any time
        if (!entry.woken && timer_ticks() >= deadline) {
            if (runtime->state != SNDRV_PCM_STATE_PAUSED) {
                pr_warn("snd: pcmC%dD%d%c: the hardware does not go on\n", substream->pcm->card->number,
                        substream->pcm->device, playback ? 'p' : 'c');
                return -EIO;
            }

            deadline = timer_ticks() + 10 * TIMER_HZ;
        }
    }
}

// Copying -----------------------------------------------------------------------------------

static int copy_piece(struct snd_pcm_substream* substream, u8* dma, void* memory, bool user, usize offset,
                      usize bytes) {
    bool playback = substream->stream == SNDRV_PCM_STREAM_PLAYBACK;
    u8* buf = (u8*)memory + offset;

    if (!user) {
        memcpy(playback ? dma : buf, playback ? buf : dma, bytes);
        return 0;
    }

    return (playback ? copy_from_user(dma, buf, bytes) : copy_to_user(buf, dma, bytes)) ? -EFAULT : 0;
}

// `offset` is where in the memory of the program, in frames
static int copy_frames(struct snd_pcm_substream* substream, void* buf, bool user, bool interleaved,
                       snd_pcm_uframes_t offset, snd_pcm_uframes_t position, snd_pcm_uframes_t frames) {
    struct snd_pcm_runtime* runtime = substream->runtime;

    if (interleaved)
        return copy_piece(substream, runtime->dma_area + frames_to_bytes(runtime, position), buf, user,
                          frames_to_bytes(runtime, offset), frames_to_bytes(runtime, frames));

    u32 sample = runtime->sample_bits / 8;

    for (u32 channel = 0; channel < runtime->channels; channel++) {
        u8* dma = runtime->dma_area + runtime->dma_bytes / runtime->channels * channel + position * sample;
        void* memory;

        if (get_user(memory, (void**)buf + channel)) return -EFAULT;

        // Without memory, this channel is silent, or not wanted
        if (!memory) {
            if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK)
                snd_pcm_format_set_silence(runtime->format, dma, frames);

            continue;
        }

        int error = copy_piece(substream, dma, memory, true, offset * sample, frames * sample);

        if (error) return error;
    }

    return 0;
}

static int check_access(const struct snd_pcm_runtime* runtime, bool interleaved) {
    if (runtime->state == SNDRV_PCM_STATE_OPEN) return -EBADFD;
    if (runtime->state == SNDRV_PCM_STATE_DISCONNECTED) return -ENODEV;

    bool fits = interleaved ? runtime->access == SNDRV_PCM_ACCESS_RW_INTERLEAVED || runtime->channels == 1
                            : runtime->access == SNDRV_PCM_ACCESS_RW_NONINTERLEAVED;

    return fits ? 0 : -EINVAL;
}

// The buffer is not replaced while somebody copies
static bool begin_access(struct snd_pcm_runtime* runtime) {
    int count = __atomic_load_n(&runtime->buffer_accessing, __ATOMIC_RELAXED);

    do {
        if (count < 0) return false;
    } while (!__atomic_compare_exchange_n(&runtime->buffer_accessing, &count, count + 1, false, __ATOMIC_ACQUIRE,
                                          __ATOMIC_RELAXED));

    return true;
}

snd_pcm_sframes_t snd_pcm_lib_xfer(struct snd_pcm_substream* substream, void* buf, bool user, bool interleaved,
                                   snd_pcm_uframes_t frames, bool nonblock) {
    struct snd_pcm_runtime* runtime = substream->runtime;
    bool playback = substream->stream == SNDRV_PCM_STREAM_PLAYBACK;
    snd_pcm_uframes_t done = 0;

    if (!begin_access(runtime)) return -EBUSY;

    u64 flags = snd_pcm_stream_lock_irqsave(substream);
    int error = check_access(runtime, interleaved);

    if (!error && frames && !(runtime->state == SNDRV_PCM_STATE_DRAINING && !playback))
        error = state_error(runtime);

    if (!error && is_running(substream))
        error = snd_pcm_update_hw_ptr(substream, false);

    if (!error && !playback && runtime->state == SNDRV_PCM_STATE_PREPARED && frames >= runtime->start_threshold)
        error = snd_pcm_start(substream);

    snd_pcm_uframes_t avail = error ? 0 : snd_pcm_avail(substream);

    while (!error && done < frames) {
        if (!avail) {
            if (!playback && runtime->state == SNDRV_PCM_STATE_DRAINING) {
                snd_pcm_stop(substream, SNDRV_PCM_STATE_SETUP);
                break;
            }

            if (nonblock) {
                error = -EAGAIN;
                break;
            }

            snd_pcm_uframes_t wanted = runtime->control->avail_min;

            // More than the buffer will never be there
            if (wanted > runtime->buffer_size)
                wanted = runtime->buffer_size;
            if (wanted > frames - done)
                wanted = frames - done;

            runtime->twake = wanted ? wanted : 1;
            error = wait_for_avail(substream, &avail, &flags);
            continue;
        }

        snd_pcm_uframes_t appl_ptr = runtime->control->appl_ptr % runtime->boundary;
        snd_pcm_uframes_t position = appl_ptr % runtime->buffer_size;
        snd_pcm_uframes_t part = runtime->buffer_size - position;

        if (part > avail)
            part = avail;
        if (part > frames - done)
            part = frames - done;

        snd_pcm_stream_unlock_irqrestore(substream, flags);
        error = copy_frames(substream, buf, user, interleaved, done, position, part);
        flags = snd_pcm_stream_lock_irqsave(substream);

        if (error) break;

        // A lot can have happened meanwhile
        if (runtime->state != SNDRV_PCM_STATE_DRAINING || playback)
            error = state_error(runtime);
        if (error) break;

        appl_ptr += part;

        error = snd_pcm_apply_appl_ptr(substream, appl_ptr >= runtime->boundary ? appl_ptr - runtime->boundary
                                                                                : appl_ptr);
        if (error) break;

        done += part;
        avail -= part;

        if (playback && runtime->state == SNDRV_PCM_STATE_PREPARED &&
            snd_pcm_hw_avail(substream) >= (snd_pcm_sframes_t)runtime->start_threshold)
            error = snd_pcm_start(substream);
    }

    runtime->twake = 0;

    if (done && !error && is_running(substream))
        snd_pcm_update_state(substream);

    snd_pcm_stream_unlock_irqrestore(substream, flags);
    __atomic_sub_fetch(&runtime->buffer_accessing, 1, __ATOMIC_RELEASE);

    return done ? (snd_pcm_sframes_t)done : error;
}

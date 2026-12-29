#include "usb_audio.h"

#include <nucleus/errno.h>
#include <nucleus/mem/slab.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/time/timer.h>

// Streams of USB sound cards. A packet goes to or from the device in every frame of 1 ms, or up
// to eight times as often with high speed. A few URBs with several packets each are always
// under way.
//
// For playing, the position is that of the next frame to be copied into a URB. If the program
// has not written enough yet, nothing is sent ahead of time; ack() goes on with it.
//
// The clock of the device never runs exactly like that of the bus. An asynchronous one says how
// much it wants, at an extra endpoint ("feedback").

#define BUFFER_BYTES  (512U << 10)
#define URB_MS        5
#define MAX_URB_BYTES (64U << 10)
#define DRAIN_MS      200

// Formats ------------------------------------------------------------------------------------------------

static const u32 standard_rates[] = {
    8000, 11025, 16000, 22050, 32000, 44100, 48000, 64000, 88200, 96000, 176400, 192000, 352800, 384000, 705600, 768000,
};

static void add_rate(struct usb_audio_format* format, u32 rate) {
    if (!rate || format->rate_count == USB_AUDIO_MAX_RATES) return;

    for (u32 i = 0; i < format->rate_count; i++) {
        if (format->rates[i] == rate) return;
    }

    format->rates[format->rate_count++] = rate;
}

// What feeds the clock: selectors have several inputs, of which one is chosen
static u8 find_clock(struct usb_audio* chip, u8 id) {
    for (int depth = 0; depth < 8; depth++) {
        const u8* unit = usb_audio_find_unit(chip, id);

        if (!unit) return 0;
        if (unit[2] == UAC2_CLOCK_SOURCE) return id;

        if (unit[2] == UAC2_CLOCK_MULTIPLIER) {
            id = unit[4];
        } else if (unit[2] == UAC2_CLOCK_SELECTOR) {
            u8 pin = 1;

            if (usb_audio_get(chip, UAC2_CUR, 1 << 8, id << 8, &pin, 1) != 1 || !pin || pin > unit[4])
                pin = 1;
            if (unit[0] < 5 + pin) return 0;

            id = unit[4 + pin];
        } else {
            return 0;
        }
    }

    return 0;
}

static void read_clock_rates(struct usb_audio* chip, struct usb_audio_format* format) {
    usize size = 2 + 32 * 12;
    u8* data = kzalloc(size);
    int length = data ? usb_audio_get(chip, UAC2_RANGE, 1 << 8, format->clock << 8, data, size) : -ENOMEM;

    for (int i = 0; length >= 14 && i < (int)uac_u16(data) && 14 + i * 12 <= length; i++) {
        u32 min = uac_u32(data + 2 + i * 12), max = uac_u32(data + 6 + i * 12);

        if (min == max) {
            add_rate(format, min);
            continue;
        }

        // Some give the smallest and the largest, with steps of 1
        for (u32 r = 0; r < sizeof(standard_rates) / sizeof(standard_rates[0]); r++) {
            if (standard_rates[r] >= min && standard_rates[r] <= max)
                add_rate(format, standard_rates[r]);
        }
    }

    kfree(data);
}

// Finds the clock that the terminal of the stream runs with
static bool parse_v2(struct usb_audio* chip, struct usb_audio_format* format, const u8* general, const u8* type) {
    if (general[0] < 16 || type[0] < 6 || type[3] != 1) return false;

    const u8* terminal = usb_audio_find_unit(chip, general[3]);
    u32 kinds = uac_u32(general + 6);

    if (!terminal) return false;

    if (terminal[2] == UAC_INPUT_TERMINAL && terminal[0] >= 8)
        format->clock = find_clock(chip, terminal[7]);
    else if (terminal[2] == UAC_OUTPUT_TERMINAL && terminal[0] >= 9)
        format->clock = find_clock(chip, terminal[8]);

    if (!format->clock) return false;

    format->channels = general[10];
    format->bits = type[5];
    format->format = kinds & 4 && type[4] == 4 ? SNDRV_PCM_FORMAT_FLOAT_LE : kinds & 2 ? SNDRV_PCM_FORMAT_U8 : -1;
    format->frame_bytes = format->channels * type[4];

    // Samples with less bits are at the upper end
    if (kinds & 1)
        format->format = type[4] == 1 ? SNDRV_PCM_FORMAT_S8 : type[4] == 2 ? SNDRV_PCM_FORMAT_S16_LE :
                         type[4] == 3 ? SNDRV_PCM_FORMAT_S24_3LE : type[4] == 4 ? SNDRV_PCM_FORMAT_S32_LE : -1;

    if (format->format < 0) return false;

    read_clock_rates(chip, format);

    return true;
}

static bool parse_v1(struct usb_audio_format* format, const u8* general, const u8* type) {
    if (general[0] < 7 || type[0] < 8 || type[3] != 1) return false;

    u32 kind = uac_u16(general + 5), count = type[7];

    format->channels = type[4];
    format->bits = type[6];
    format->frame_bytes = format->channels * type[5];

    if (kind == 1)
        format->format = type[5] == 1 ? SNDRV_PCM_FORMAT_S8 : type[5] == 2 ? SNDRV_PCM_FORMAT_S16_LE :
                         type[5] == 3 ? SNDRV_PCM_FORMAT_S24_3LE : type[5] == 4 ? SNDRV_PCM_FORMAT_S32_LE : -1;
    else if (kind == 2 && type[5] == 1)
        format->format = SNDRV_PCM_FORMAT_U8;
    else if (kind == 3 && type[5] == 4)
        format->format = SNDRV_PCM_FORMAT_FLOAT_LE;
    else
        return false;

    if (format->format < 0) return false;

    // None means the smallest and the largest
    format->continuous = !count;

    for (u32 i = 0; i < (count ? count : 2) && type[0] >= 11 + i * 3; i++)
        add_rate(format, uac_u24(type + 8 + i * 3));

    if (format->continuous && format->rate_count < 2)
        format->continuous = false;

    return true;
}

static bool find_endpoints(struct usb_audio* chip, struct usb_audio_format* format,
                           const struct usb_host_interface* alt) {
    const struct usb_host_endpoint* data = NULL;
    bool fast = chip->udev->speed >= USB_SPEED_HIGH;

    for (int i = 0; i < alt->desc.bNumEndpoints; i++) {
        const struct usb_host_endpoint* ep = &alt->endpoint[i];

        if (!usb_endpoint_xfer_isoc(&ep->desc)) continue;

        // The first one is for data, unless it says otherwise
        if (!data && (ep->desc.bmAttributes >> 4 & 3) != 1) {
            data = ep;
        } else if (data && (data->desc.bmAttributes >> 2 & 3) == 1 && !usb_endpoint_dir_in(&data->desc) &&
                   usb_endpoint_dir_in(&ep->desc) && (ep->desc.bmAttributes >> 4 & 3) != 2) {
            format->sync_endpoint = ep->desc.bEndpointAddress;
            format->sync_interval = ep->desc.bInterval ? (ep->desc.bInterval - 1) & 15 : 0;
        }
    }

    if (!data) return false;

    int mult = chip->udev->speed == USB_SPEED_HIGH ? usb_endpoint_maxp_mult(&data->desc) :
               chip->udev->speed >= USB_SPEED_SUPER ? (data->ss_ep_comp.bMaxBurst + 1) *
               ((data->ss_ep_comp.bmAttributes & 3) + 1) : 1;

    format->endpoint = data->desc.bEndpointAddress;
    format->attributes = data->desc.bmAttributes;
    format->max_packet = usb_endpoint_maxp(&data->desc) * mult;
    format->interval = fast && data->desc.bInterval >= 1 && data->desc.bInterval <= 4 ? data->desc.bInterval - 1 : 0;

    const u8* general = usb_audio_find(data->extra, data->extralen, NULL, UAC_CS_ENDPOINT, UAC_AS_GENERAL);

    format->set_rate = general && general[0] >= 4 && general[3] & 1;

    return format->max_packet;
}

static struct usb_audio_format* parse_format(struct usb_audio* chip, const struct usb_host_interface* alt) {
    const u8* general = usb_audio_find(alt->extra, alt->extralen, NULL, UAC_CS_INTERFACE, UAC_AS_GENERAL);
    const u8* type = usb_audio_find(alt->extra, alt->extralen, NULL, UAC_CS_INTERFACE, UAC_FORMAT_TYPE);

    if (!general || !type) return NULL;

    struct usb_audio_format* format = kzalloc(sizeof(*format));

    if (!format) return NULL;

    format->interface = alt->desc.bInterfaceNumber;
    format->alternate = alt->desc.bAlternateSetting;
    format->protocol = chip->protocol;

    bool good = find_endpoints(chip, format, alt) &&
                (chip->protocol == UAC1 ? parse_v1(format, general, type) : parse_v2(chip, format, general, type)) &&
                format->rate_count && format->channels && format->channels <= 32 &&
                format->max_packet >= format->frame_bytes;

    if (good) return format;

    kfree(format);

    return NULL;
}

// Rules for parameters -----------------------------------------------------------------------------------------

static bool in_interval(const struct snd_interval* i, u32 value) {
    return !(value < i->min || (value == i->min && i->openmin) || value > i->max || (value == i->max && i->openmax));
}

// Another stream that has the same clock leaves no choice
static u32 fixed_rate(const struct usb_audio_stream* stream, const struct usb_audio_format* format) {
    struct usb_audio* chip = stream->chip;

    for (u32 i = 0; format->clock && i < chip->stream_count; i++) {
        const struct usb_audio_stream* other = &chip->streams[i];
        const struct usb_audio_format* used = __atomic_load_n(&other->format, __ATOMIC_ACQUIRE);

        if (other != stream && used && used->clock == format->clock) return other->rate;
    }

    return 0;
}

// Widens [low, high] by the rates of a format that are in the interval. False if there are none.
static bool add_rates(const struct usb_audio_stream* stream, const struct usb_audio_format* format,
                      const struct snd_interval* rate, u32* low, u32* high) {
    u32 fixed = fixed_rate(stream, format);
    bool found = false;

    if (format->continuous) {
        u32 min = rate->min > format->rates[0] ? rate->min : format->rates[0];
        u32 max = rate->max < format->rates[1] ? rate->max : format->rates[1];

        if (min > max) return false;

        *low = min < *low ? min : *low;
        *high = max > *high ? max : *high;
        return true;
    }

    for (u32 i = 0; i < format->rate_count; i++) {
        u32 value = format->rates[i];

        if (!in_interval(rate, value) || (fixed && value != fixed)) continue;

        *low = value < *low ? value : *low;
        *high = value > *high ? value : *high;
        found = true;
    }

    return found;
}

// Leaves what the formats have that fit to the other parameters
static int rule_formats(struct snd_pcm_hw_params* params, struct snd_pcm_hw_rule* rule) {
    const struct usb_audio_stream* stream = rule->private_data;
    struct snd_mask* mask = hw_param_mask(params, SNDRV_PCM_HW_PARAM_FORMAT);
    struct snd_interval* channels = hw_param_interval(params, SNDRV_PCM_HW_PARAM_CHANNELS);
    struct snd_interval* rate = hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE);
    struct snd_interval channel_range = { .min = UINT32_MAX }, rate_range = { .min = UINT32_MAX };
    struct snd_mask formats = { 0 };
    const struct usb_audio_format* format;
    bool found = false;

    list_for_each_entry(format, &stream->formats, node) {
        if (!(mask->bits[format->format / 32] & 1U << format->format % 32) ||
            !in_interval(channels, format->channels) ||
            !add_rates(stream, format, rate, &rate_range.min, &rate_range.max))
            continue;

        found = true;
        formats.bits[format->format / 32] |= 1U << format->format % 32;
        channel_range.min = format->channels < channel_range.min ? format->channels : channel_range.min;
        channel_range.max = format->channels > channel_range.max ? format->channels : channel_range.max;
    }

    if (rule->var == SNDRV_PCM_HW_PARAM_FORMAT) {
        int changed = 0;

        for (u32 i = 0; i < sizeof(formats.bits) / sizeof(formats.bits[0]); i++) {
            changed |= (mask->bits[i] & formats.bits[i]) != mask->bits[i];
            mask->bits[i] &= formats.bits[i];
        }

        return found ? changed : -EINVAL;
    }

    struct snd_interval* i = rule->var == SNDRV_PCM_HW_PARAM_RATE ? rate : channels;

    if (found) return snd_interval_refine(i, i == rate ? &rate_range : &channel_range);

    i->empty = 1;

    return -EINVAL;
}

static const struct usb_audio_format* choose_format(struct usb_audio_stream* stream, struct snd_pcm_hw_params* params) {
    struct snd_interval rate = { .min = params_rate(params), .max = params_rate(params) };
    const struct usb_audio_format* format;

    list_for_each_entry(format, &stream->formats, node) {
        u32 low = UINT32_MAX, high = 0;

        if (format->format == (int)params_format(params) && format->channels == params_channels(params) &&
            add_rates(stream, format, &rate, &low, &high))
            return format;
    }

    return NULL;
}

// Transfers ----------------------------------------------------------------------------------------------------

static void advance(struct usb_audio_stream* stream, u32 frames) {
    struct snd_pcm_runtime* runtime = stream->substream->runtime;

    stream->position = (stream->position + frames) % runtime->buffer_size;
    stream->period_position += frames;

    if (stream->period_position >= runtime->period_size) {
        stream->period_position %= runtime->period_size;
        stream->period_pending = true;
    }
}

// Between the buffer, which is a ring, and a URB
static void copy_frames(struct usb_audio_stream* stream, u8* data, u32 frames) {
    struct snd_pcm_runtime* runtime = stream->substream->runtime;
    u32 size = stream->format->frame_bytes;
    u32 first = runtime->buffer_size - stream->position;

    first = first < frames ? first : frames;

    u8* at = runtime->dma_area + stream->position * size;

    if (stream->playback) {
        memcpy(data, at, first * size);
        memcpy(data + first * size, runtime->dma_area, (frames - first) * size);
    } else {
        memcpy(at, data, first * size);
        memcpy(runtime->dma_area, data + first * size, (frames - first) * size);
    }

    advance(stream, frames);
}

// Frames that the program has written and that are not in a URB yet
static u32 frames_ready(struct usb_audio_stream* stream) {
    struct snd_pcm_runtime* runtime = stream->substream->runtime;

    // It wants the hardware to go on forever
    if (runtime->stop_threshold > runtime->buffer_size) return UINT32_MAX;

    snd_pcm_uframes_t old = runtime->hw_ptr % runtime->buffer_size;
    snd_pcm_sframes_t ready = snd_pcm_hw_avail(stream->substream);

    ready -= (stream->position + runtime->buffer_size - old) % runtime->buffer_size;

    return ready < 0 ? 0 : ready > (snd_pcm_sframes_t)runtime->buffer_size ? runtime->buffer_size : ready;
}

// The number of frames of a packet, so that the average is right
static u32 next_packet(struct usb_audio_stream* stream, u32* phase) {
    *phase = (*phase & 0xFFFF) + (stream->wanted << stream->format->interval);

    u32 frames = *phase >> 16, most = stream->format->max_packet / stream->format->frame_bytes;

    return frames < most ? frames : most;
}

// Puts the next frames into a URB. False if there are not enough.
static bool fill(struct usb_audio_stream* stream, struct usb_audio_urb* u, bool force) {
    struct snd_pcm_runtime* runtime = stream->substream->runtime;
    struct urb* urb = u->urb;
    u32 size = stream->format->frame_bytes, ready = frames_ready(stream), filled = 0, packets = 0;
    bool draining = runtime->state == SNDRV_PCM_STATE_DRAINING;

    // At the end, silence follows the last frame
    if (!ready && !force) return false;

    u->frames = 0;

    while (packets < stream->packets) {
        u32 phase = stream->phase, frames = next_packet(stream, &phase);

        bool enough = frames <= ready;
        u32 real = enough ? frames : draining ? ready : 0;

        // Something has to be sent if a program starts with less than one packet
        if (!enough && !draining && (!force || packets)) break;
        if (draining && packets && !ready) break;

        copy_frames(stream, (u8*)urb->transfer_buffer + filled * size, real);
        snd_pcm_format_set_silence(runtime->format, (u8*)urb->transfer_buffer + (filled + real) * size,
                                   (frames - real) * runtime->channels);
        urb->iso_frame_desc[packets].offset = filled * size;
        urb->iso_frame_desc[packets].length = frames * size;
        stream->phase = phase;
        u->frames += real;
        filled += frames;
        packets++;

        if (ready != UINT32_MAX)
            ready -= real;
        if (draining && !ready)
            stream->period_pending = true;
        if (!enough) break;
    }

    urb->number_of_packets = packets;
    urb->transfer_buffer_length = filled * size;

    return packets;
}

static int submit(struct usb_audio_stream* stream, struct usb_audio_urb* u) {
    u->busy = true;
    stream->in_flight += u->frames;

    int error = usb_submit_urb(u->urb);

    if (error) {
        u->busy = false;
        stream->in_flight -= u->frames;
    }

    return error;
}

static bool is_idle(const struct usb_audio_stream* stream) {
    for (u32 i = 0; i < stream->urb_count; i++) {
        if (stream->urbs[i].busy) return false;
    }

    return true;
}

// Sends whatever is there. The URBs take turns, because they also come back in this order.
static int queue_playback(struct usb_audio_stream* stream, bool force) {
    while (!stream->urbs[stream->next_urb].busy) {
        struct usb_audio_urb* u = &stream->urbs[stream->next_urb];

        if (!fill(stream, u, force)) return 0;

        int error = submit(stream, u);

        if (error) return error;

        stream->next_urb = (stream->next_urb + 1) % stream->urb_count;
        force = false;
    }

    return 0;
}

static bool is_gone(int status) {
    return status == -ENOENT || status == -ECONNRESET || status == -ESHUTDOWN || status == -ENODEV;
}

// Tells programs about it, without the lock
static void finish(struct usb_audio_stream* stream, bool period, bool failed) {
    if (period)
        snd_pcm_period_elapsed(stream->substream);
    if (failed)
        snd_pcm_stop_xrun(stream->substream);
}

static void playback_complete(struct urb* urb) {
    struct usb_audio_urb* u = urb->context;
    struct usb_audio_stream* stream = u->stream;
    u64 flags = snd_pcm_stream_lock_irqsave(stream->substream);
    bool failed = false;

    u->busy = false;
    stream->in_flight -= u->frames;

    if (stream->running)
        failed = is_gone(urb->status) || queue_playback(stream, false);

    bool period = stream->period_pending;

    if (stream->running) {
        // Nothing is left to be played. That only matters if it was not the end.
        failed |= is_idle(stream);
        period |= stream->substream->runtime->state == SNDRV_PCM_STATE_DRAINING && !frames_ready(stream);
    }

    stream->period_pending = false;
    snd_pcm_stream_unlock_irqrestore(stream->substream, flags);
    finish(stream, period, failed);
}

static void capture_complete(struct urb* urb) {
    struct usb_audio_urb* u = urb->context;
    struct usb_audio_stream* stream = u->stream;
    u64 flags = snd_pcm_stream_lock_irqsave(stream->substream);
    bool failed = false;

    u->busy = false;

    if (stream->running) {
        for (int i = 0; i < urb->number_of_packets && !is_gone(urb->status); i++) {
            struct usb_iso_packet_descriptor* packet = &urb->iso_frame_desc[i];
            u32 frames = packet->status ? 0 : packet->actual_length / stream->format->frame_bytes;

            if (frames)
                copy_frames(stream, (u8*)urb->transfer_buffer + packet->offset, frames);
        }

        failed = is_gone(urb->status) || submit(stream, u);
    }

    bool period = stream->period_pending;

    stream->period_pending = false;
    snd_pcm_stream_unlock_irqrestore(stream->substream, flags);
    finish(stream, period, failed);
}

// The numbers are in frames for each (micro)frame, with 14 or 16 bits behind the point, and some
// devices use yet another format. The first one shows which.
static void take_feedback(struct usb_audio_stream* stream, u32 value) {
    if (!value) return;

    if (!stream->feedback_known) {
        int shift = 0;

        for (; shift < 16 && value << shift < stream->nominal - stream->nominal / 4 && !(value << shift >> 31); shift++);

        if (!shift)
            for (; shift > -16 && value >> -shift > stream->nominal + stream->nominal / 2; shift--);

        stream->feedback_shift = shift;
        stream->feedback_known = true;
    }

    value = stream->feedback_shift >= 0 ? value << stream->feedback_shift : value >> -stream->feedback_shift;

    if (value >= stream->nominal - stream->nominal / 8 && value <= stream->nominal + stream->nominal / 8)
        stream->wanted = value;
    else
        stream->feedback_known = false;
}

static void sync_complete(struct urb* urb) {
    struct usb_audio_urb* u = urb->context;
    struct usb_audio_stream* stream = u->stream;
    u64 flags = snd_pcm_stream_lock_irqsave(stream->substream);
    const struct usb_iso_packet_descriptor* packet = &urb->iso_frame_desc[0];

    u->busy = false;

    if (stream->running && !is_gone(urb->status)) {
        if (!packet->status && packet->actual_length >= 3)
            take_feedback(stream, packet->actual_length == 3 ? uac_u24(urb->transfer_buffer) :
                                  uac_u32(urb->transfer_buffer) & 0x0FFFFFFF);

        u->busy = !usb_submit_urb(urb);
    }

    snd_pcm_stream_unlock_irqrestore(stream->substream, flags);
}

static void free_urbs(struct usb_audio_stream* stream) {
    struct usb_audio_urb* all[] = { stream->urbs, stream->sync };
    u32 counts[] = { USB_AUDIO_MAX_URBS, USB_AUDIO_SYNC_URBS };

    for (int kind = 0; kind < 2; kind++) {
        for (u32 i = 0; i < counts[kind]; i++) {
            struct usb_audio_urb* u = &all[kind][i];

            if (!u->urb) continue;

            usb_kill_urb(u->urb);
            usb_free_urb(u->urb);
            u->urb = NULL;
            u->busy = false;
        }
    }
}

static struct urb* make_urb(struct usb_audio_stream* stream, struct usb_audio_urb* u, u32 packets, u32 size,
                            u8 endpoint, u32 interval, void (*complete)(struct urb*)) {
    struct usb_device* udev = stream->chip->udev;
    struct urb* urb = usb_alloc_urb(packets);

    if (!urb) return NULL;

    urb->dev = udev;
    urb->pipe = endpoint & USB_DIR_IN ? usb_rcvisocpipe(udev, endpoint & 0xF) : usb_sndisocpipe(udev, endpoint & 0xF);
    urb->transfer_flags = URB_ISO_ASAP | URB_FREE_BUFFER;
    urb->transfer_buffer = kzalloc(packets * size);
    urb->transfer_buffer_length = packets * size;
    urb->number_of_packets = packets;
    urb->interval = 1 << interval;
    urb->complete = complete;
    urb->context = u;
    u->stream = stream;
    u->urb = urb;

    for (u32 i = 0; i < packets; i++) {
        urb->iso_frame_desc[i].offset = i * size;
        urb->iso_frame_desc[i].length = size;
    }

    return urb->transfer_buffer ? urb : NULL;
}

// A URB lasts for a period, but not longer than some ms, and all of them for less than half of
// the buffer when playing.
static int make_urbs(struct usb_audio_stream* stream, u32 period, u32 buffer) {
    const struct usb_audio_format* format = stream->format;
    u32 per_second = (stream->chip->udev->speed >= USB_SPEED_HIGH ? 8000 : 1000) >> format->interval;
    u32 size = format->max_packet - (stream->playback ? format->max_packet % format->frame_bytes : 0);
    u32 packets = (u64)period * per_second / stream->rate, most = per_second * URB_MS / 1000;

    most = most > MAX_URB_BYTES / size ? MAX_URB_BYTES / size : most;
    packets = packets > most ? most : packets;
    stream->packets = packets ? packets : 1;
    stream->urb_count = USB_AUDIO_MAX_URBS;

    u32 frames = stream->packets * stream->rate / per_second + 1;

    if (stream->playback && buffer / 2 / frames < stream->urb_count)
        stream->urb_count = buffer / 2 / frames > 2 ? buffer / 2 / frames : 2;

    for (u32 i = 0; i < stream->urb_count; i++) {
        if (!make_urb(stream, &stream->urbs[i], stream->packets, size, format->endpoint, format->interval,
                      stream->playback ? playback_complete : capture_complete))
            return -ENOMEM;
    }

    for (u32 i = 0; format->sync_endpoint && i < USB_AUDIO_SYNC_URBS; i++) {
        if (!make_urb(stream, &stream->sync[i], 1, 4, format->sync_endpoint, format->sync_interval, sync_complete))
            return -ENOMEM;
    }

    return 0;
}

// Settings of the device ----------------------------------------------------------------------------------------

static int set_rate_v1(struct usb_audio* chip, const struct usb_audio_format* format, u32 rate) {
    u8 data[3] = { rate, rate >> 8, rate >> 16 };

    if (!format->set_rate) return 0;

    int result = usb_control_msg(chip->udev, usb_sndctrlpipe(chip->udev, 0), UAC1_SET_CUR,
                                 UAC_OUT | USB_RECIP_ENDPOINT, 1 << 8, format->endpoint, data, 3, 1000);

    return result < 0 ? result : 0;
}

static int set_rate_v2(struct usb_audio* chip, const struct usb_audio_format* format, u32 rate) {
    const u8* clock = usb_audio_find_unit(chip, format->clock);
    u8 data[4] = { rate, rate >> 8, rate >> 16, rate >> 24 }, now[4];
    int result = 0;

    // Some can only be read
    if (clock && clock[0] >= 6 && (clock[5] & 3) == 3)
        result = usb_audio_set(chip, UAC2_CUR, 1 << 8, format->clock << 8, data, 4);
    if (result < 0) return result;
    if (usb_audio_get(chip, UAC2_CUR, 1 << 8, format->clock << 8, now, 4) == 4 && uac_u32(now) != rate)
        pr_warn("usb-audio %s: the clock runs with %u Hz instead of %u\n", chip->udev->dev.name, uac_u32(now), rate);

    return 0;
}

static void release_stream(struct usb_audio_stream* stream) {
    const struct usb_audio_format* format = stream->format;

    free_urbs(stream);

    if (!format) return;

    // Without this, the bandwidth on the bus stays reserved
    if (!snd_card_gone(stream->chip->card))
        usb_set_interface(stream->chip->udev, format->interface, 0);

    __atomic_store_n(&stream->format, NULL, __ATOMIC_RELEASE);
}

static int usb_stream_hw_params(struct snd_pcm_substream* substream, struct snd_pcm_hw_params* params) {
    struct usb_audio_stream* stream = substream->private_data;
    struct usb_audio* chip = stream->chip;

    mutex_lock(&chip->mutex);
    release_stream(stream);

    const struct usb_audio_format* format = choose_format(stream, params);
    int error = format ? 0 : -EINVAL;

    if (format) {
        u32 rate = params_rate(params);

        stream->rate = rate;
        stream->nominal = ((u64)rate << 16) / (chip->udev->speed >= USB_SPEED_HIGH ? 8000 : 1000);
        __atomic_store_n(&stream->format, format, __ATOMIC_RELEASE);

        // The clock before the stream, but the control of an endpoint is only there with it
        if (chip->protocol == UAC2)
            error = set_rate_v2(chip, format, rate);
        if (!error)
            error = usb_set_interface(chip->udev, format->interface, format->alternate);
        if (!error && chip->protocol == UAC1)
            error = set_rate_v1(chip, format, rate);
        if (!error)
            error = make_urbs(stream, params_period_bytes(params) / format->frame_bytes,
                              params_buffer_bytes(params) / format->frame_bytes);
        if (error)
            release_stream(stream);
    }

    mutex_unlock(&chip->mutex);

    return error;
}

static int usb_stream_hw_free(struct snd_pcm_substream* substream) {
    struct usb_audio_stream* stream = substream->private_data;

    mutex_lock(&stream->chip->mutex);
    release_stream(stream);
    mutex_unlock(&stream->chip->mutex);

    return 0;
}

// PCM ----------------------------------------------------------------------------------------------------------------

static int usb_stream_open(struct snd_pcm_substream* substream) {
    struct usb_audio_stream* stream = substream->private_data;
    struct snd_pcm_runtime* runtime = substream->runtime;
    struct snd_pcm_hardware* hw = &runtime->hw;
    const struct usb_audio_format* format;

    *hw = (struct snd_pcm_hardware) {
        .info = SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_MMAP_VALID | SNDRV_PCM_INFO_BATCH | SNDRV_PCM_INFO_INTERLEAVED |
                SNDRV_PCM_INFO_BLOCK_TRANSFER | SNDRV_PCM_INFO_PAUSE,
        .rate_min = UINT32_MAX, .channels_min = UINT32_MAX,
        .buffer_bytes_max = BUFFER_BYTES, .period_bytes_min = 64, .period_bytes_max = BUFFER_BYTES / 2,
        .periods_min = 2, .periods_max = 1024,
    };

    list_for_each_entry(format, &stream->formats, node) {
        hw->formats |= SNDRV_PCM_FMTBIT(format->format);
        hw->channels_min = format->channels < hw->channels_min ? format->channels : hw->channels_min;
        hw->channels_max = format->channels > hw->channels_max ? format->channels : hw->channels_max;

        if (format->continuous)
            hw->rates |= SNDRV_PCM_RATE_CONTINUOUS;

        for (u32 i = 0; i < format->rate_count; i++) {
            u32 bit = snd_pcm_rate_to_rate_bit(format->rates[i]);

            hw->rates |= bit ? bit : SNDRV_PCM_RATE_KNOT;
            hw->rate_min = format->rates[i] < hw->rate_min ? format->rates[i] : hw->rate_min;
            hw->rate_max = format->rates[i] > hw->rate_max ? format->rates[i] : hw->rate_max;
        }
    }

    static const int vars[] = { SNDRV_PCM_HW_PARAM_FORMAT, SNDRV_PCM_HW_PARAM_CHANNELS, SNDRV_PCM_HW_PARAM_RATE };
    int error = snd_pcm_hw_constraint_minmax(runtime, SNDRV_PCM_HW_PARAM_PERIOD_TIME, 1000, UINT32_MAX);

    for (int i = 0; error >= 0 && i < 3; i++)
        error = snd_pcm_hw_rule_add(runtime, vars[i], rule_formats, stream, vars[0], vars[1], vars[2]);

    return error < 0 ? error : 0;
}

static int usb_stream_close(struct snd_pcm_substream* substream) {
    (void)substream;

    return 0;
}

static int usb_stream_prepare(struct snd_pcm_substream* substream) {
    struct usb_audio_stream* stream = substream->private_data;

    if (!stream->format) return -EIO;

    stream->position = stream->period_position = 0;
    stream->period_pending = false;
    stream->next_urb = 0;
    stream->phase = 0;
    stream->wanted = stream->nominal;
    stream->feedback_known = false;

    return 0;
}

static int start(struct usb_audio_stream* stream) {
    int error = 0;

    stream->running = true;

    for (u32 i = 0; stream->format->sync_endpoint && i < USB_AUDIO_SYNC_URBS && !error; i++) {
        if (stream->sync[i].busy) continue;

        error = usb_submit_urb(stream->sync[i].urb);
        stream->sync[i].busy = !error;
    }

    if (stream->playback && !error) {
        // At least one has to be under way, whose end goes on with the others
        error = queue_playback(stream, is_idle(stream));
    } else {
        for (u32 i = 0; i < stream->urb_count && !error; i++) {
            if (!stream->urbs[i].busy)
                error = submit(stream, &stream->urbs[i]);
        }
    }

    if (error) {
        stream->running = false;

        if (error == -EOPNOTSUPP)
            pr_warn("usb-audio %s: sound needs a port at an xHCI controller\n", stream->chip->udev->dev.name);
    }

    return error;
}

// Transfers that are under way when it stops are not taken back: they are over soon, and at the
// end of a stream, they have its last frames.
static int usb_stream_trigger(struct snd_pcm_substream* substream, int command) {
    struct usb_audio_stream* stream = substream->private_data;

    switch (command) {
    case SNDRV_PCM_TRIGGER_START:
    case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
        return stream->format ? start(stream) : -EIO;
    case SNDRV_PCM_TRIGGER_STOP:
    case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
        stream->running = false;
        return 0;
    default:
        return -EINVAL;
    }
}

static int usb_stream_ack(struct snd_pcm_substream* substream) {
    struct usb_audio_stream* stream = substream->private_data;

    // An error comes up again when the next one is over
    if (stream->running && stream->playback)
        queue_playback(stream, false);

    return 0;
}

static int usb_stream_sync_stop(struct snd_pcm_substream* substream) {
    struct usb_audio_stream* stream = substream->private_data;
    u32 limit = snd_card_gone(stream->chip->card) ? 0 : DRAIN_MS;

    for (u32 i = 0; i < limit; i++) {
        u64 flags = snd_pcm_stream_lock_irqsave(substream);
        bool idle = is_idle(stream);

        snd_pcm_stream_unlock_irqrestore(substream, flags);

        if (idle) break;

        timer_sleep_ms(1);
    }

    for (u32 i = 0; i < USB_AUDIO_MAX_URBS; i++)
        usb_kill_urb(stream->urbs[i].urb);
    for (u32 i = 0; i < USB_AUDIO_SYNC_URBS; i++)
        usb_kill_urb(stream->sync[i].urb);

    return 0;
}

static snd_pcm_uframes_t usb_stream_pointer(struct snd_pcm_substream* substream) {
    struct usb_audio_stream* stream = substream->private_data;

    if (stream->playback)
        substream->runtime->delay = stream->in_flight;

    return stream->position;
}

static const struct snd_pcm_ops usb_stream_ops = {
    .open = usb_stream_open, .close = usb_stream_close, .hw_params = usb_stream_hw_params,
    .hw_free = usb_stream_hw_free, .prepare = usb_stream_prepare, .trigger = usb_stream_trigger,
    .sync_stop = usb_stream_sync_stop, .pointer = usb_stream_pointer, .ack = usb_stream_ack,
};

// All of a card -----------------------------------------------------------------------------------------------------

// Those that play have even numbers, and those that record have odd ones
static struct usb_audio_stream* find_stream(struct usb_audio* chip, const struct usb_audio_format* format) {
    for (u32 i = !!(format->endpoint & USB_DIR_IN); i < chip->stream_count; i += 2) {
        struct usb_audio_stream* stream = &chip->streams[i];

        if (!stream->used) return stream;

        const struct usb_audio_format* first = list_entry(stream->formats.next, struct usb_audio_format, node);

        if (first->interface == format->interface) return stream;
    }

    return NULL;
}

static int make_pcm(struct usb_audio* chip, u32 device) {
    struct usb_audio_stream* streams = &chip->streams[device * 2];
    struct snd_pcm* pcm;

    if (!streams[0].used && !streams[1].used) return 0;

    int error = snd_pcm_new(chip->card, "USB Audio", device, streams[0].used, streams[1].used, &pcm);

    if (error) return error;

    if (device)
        snprintf(pcm->name, sizeof(pcm->name), "USB Audio #%u", device);
    else
        strcpy(pcm->name, "USB Audio");

    for (int i = 0; i < 2; i++) {
        struct snd_pcm_substream* substream = pcm->streams[i].substream;

        if (!streams[i].used) continue;

        streams[i].substream = substream;
        substream->private_data = &streams[i];
        snd_pcm_set_ops(pcm, i, &usb_stream_ops);
    }

    return snd_pcm_set_managed_buffer_all(pcm, ~0ULL, BUFFER_BYTES);
}

int usb_audio_add_streams(struct usb_audio* chip) {
    if (!chip->interface_count) return 0;

    chip->streams = kzalloc(chip->interface_count * 2 * sizeof(chip->streams[0]));

    if (!chip->streams) return -ENOMEM;

    chip->stream_count = chip->interface_count * 2;

    for (u32 i = 0; i < chip->stream_count; i++) {
        chip->streams[i].chip = chip;
        chip->streams[i].playback = i % 2 == SNDRV_PCM_STREAM_PLAYBACK;
        INIT_LIST_HEAD(&chip->streams[i].formats);
    }

    for (u32 i = 0; i < chip->interface_count; i++) {
        struct usb_interface* intf = chip->interfaces[i];

        for (u32 a = 0; a < intf->num_altsetting; a++) {
            struct usb_audio_format* format = parse_format(chip, &intf->altsetting[a]);
            struct usb_audio_stream* stream = format ? find_stream(chip, format) : NULL;

            if (!stream) {
                kfree(format);
                continue;
            }

            stream->used = true;
            list_add_tail(&format->node, &stream->formats);
        }

        // Some start with a setting that takes bandwidth
        usb_set_interface(chip->udev, intf->altsetting[0].desc.bInterfaceNumber, 0);
    }

    for (u32 i = 0; i < chip->interface_count; i++) {
        int error = make_pcm(chip, i);

        if (error) return error;
    }

    return 0;
}

void usb_audio_free_streams(struct usb_audio* chip) {
    for (u32 i = 0; i < chip->stream_count; i++) {
        struct list_head* formats = &chip->streams[i].formats;

        free_urbs(&chip->streams[i]);

        while (!list_empty(formats)) {
            struct usb_audio_format* format = list_entry(formats->next, struct usb_audio_format, node);

            list_del(&format->node);
            kfree(format);
        }
    }

    kfree(chip->streams);
}

#include "usb_audio.h"

#include <nucleus/errno.h>
#include <nucleus/mem/slab.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>

// Controls of USB sound cards. Volumes and switches belong to "feature units", which are
// somewhere on the way from an input to an output. What is at its ends gives the name.

#define CONTROL_MUTE   1                // selectors of feature units
#define CONTROL_VOLUME 2
#define CONTROL_AGC    7
#define MAX_CHANNELS   16
#define MAX_DEPTH      10
#define STATUS_BYTES   6

struct usb_mixer_control {
    struct list_head node;
    struct usb_audio* chip;
    struct snd_kcontrol* control;
    u8 unit, selector;                  // 0 for a selector unit
    u8 channels[MAX_CHANNELS];          // the numbers; 0 is all of them
    u32 count;
    int min, max, step;                 // of a volume, in 1/256 dB
    int values[MAX_CHANNELS];
    u32 tlv[4];
    char (*names)[44];                  // of the inputs of a selector unit
    u32 name_count;
};

// The topology -------------------------------------------------------------------------------------

// The units before this one. Returns how many.
static u32 get_sources(struct usb_audio* chip, const u8* unit, const u8** out) {
    u8 type = unit[2];
    u32 at = 0, count = 1;

    if (type == UAC_OUTPUT_TERMINAL) {
        at = 7;
    } else if (type == UAC_FEATURE) {
        at = 4;
    } else if (type == UAC_MIXER || type == UAC_SELECTOR) {
        at = 5;
        count = unit[4];
    } else if (chip->protocol == UAC2 && type == UAC2_EFFECT) {
        at = 6;
    } else if (type == UAC_PROCESSING || type == UAC_EXTENSION ||
               (chip->protocol == UAC2 && type == UAC2_EXTENSION)) {
        at = 7;
        count = unit[0] > 6 ? unit[6] : 0;
    }

    if (!at || at + count > unit[0]) return 0;

    *out = unit + at;

    return count;
}

static bool leads_to(struct usb_audio* chip, u8 from, u8 id, int depth) {
    if (from == id) return true;

    const u8* unit = usb_audio_find_unit(chip, from);
    const u8* sources;
    u32 count = unit && depth < MAX_DEPTH ? get_sources(chip, unit, &sources) : 0;

    for (u32 i = 0; i < count; i++) {
        if (leads_to(chip, sources[i], id, depth + 1)) return true;
    }

    return false;
}

// The type of the output that a unit is for, or 0
static u32 find_output(struct usb_audio* chip, u8 id) {
    const struct usb_host_interface* alt = &chip->control->altsetting[0];
    const u8* terminal = NULL;

    while ((terminal = usb_audio_find(alt->extra, alt->extralen, terminal, UAC_CS_INTERFACE, UAC_OUTPUT_TERMINAL))) {
        if (terminal[0] >= 8 && leads_to(chip, terminal[7], id, 0)) return uac_u16(terminal + 4);
    }

    return 0;
}

// And of the input, or 0 if there are several
static u32 find_input(struct usb_audio* chip, u8 id) {
    for (int depth = 0; depth < MAX_DEPTH; depth++) {
        const u8* unit = usb_audio_find_unit(chip, id);
        const u8* sources;

        if (!unit) return 0;
        if (unit[2] == UAC_INPUT_TERMINAL) return unit[0] >= 6 ? uac_u16(unit + 4) : 0;
        if (get_sources(chip, unit, &sources) != 1) return 0;

        id = sources[0];
    }

    return 0;
}

static cstr terminal_name(u32 type) {
    switch (type) {
    case UAC_TERMINAL_STREAMING: return "PCM";
    case 0x0301: case 0x0304: case 0x0305: case 0x0306: return "Speaker";
    case 0x0302: return "Headphone";
    case 0x0307: return "LFE";
    case 0x0603: return "Line";
    case 0x0605: return "IEC958 In";
    case 0x0703: return "CD";
    }

    switch (type >> 8) {
    case 0x02: return "Mic";
    case 0x04: return "Headset";
    case 0x06: return "Line";
    default:   return NULL;
    }
}

// Requests ----------------------------------------------------------------------------------------------

static u16 to_value(const struct usb_mixer_control* c, u32 i) {
    // Of a selector unit, only version 2 has a number for it
    if (!c->selector) return c->chip->protocol == UAC2 ? 1 << 8 : 0;

    return c->selector << 8 | c->channels[i];
}

static u32 value_size(const struct usb_mixer_control* c) { return c->selector == CONTROL_VOLUME ? 2 : 1; }

static int read_one(struct usb_mixer_control* c, u8 request, u32 i, int* out) {
    u8 data[2] = { 0 };
    int size = value_size(c);
    int result = usb_audio_get(c->chip, request, to_value(c, i), c->unit << 8, data, size);

    if (result != size) return result < 0 ? result : -EIO;

    *out = size == 2 ? (int)(i16)uac_u16(data) : data[0];

    return 0;
}

static int write_one(struct usb_mixer_control* c, u32 i, int value) {
    u8 data[2] = { value, value >> 8 };
    int result = usb_audio_set(c->chip, UAC1_SET_CUR, to_value(c, i), c->unit << 8, data, value_size(c));

    return result < 0 ? result : 0;
}

static int read_range(struct usb_mixer_control* c) {
    if (c->chip->protocol == UAC1) {
        int error = read_one(c, UAC1_GET_MIN, 0, &c->min);

        if (!error)
            error = read_one(c, UAC1_GET_MAX, 0, &c->max);
        if (error || read_one(c, UAC1_GET_RES, 0, &c->step))
            c->step = 0;
        if (error) return error;
    } else {
        // Only the first range
        u8 data[8];
        int result = usb_audio_get(c->chip, UAC2_RANGE, to_value(c, 0), c->unit << 8, data, sizeof(data));

        if (result != sizeof(data)) return result < 0 ? result : -EIO;

        c->min = (i16)uac_u16(data + 2);
        c->max = (i16)uac_u16(data + 4);
        c->step = uac_u16(data + 6);
    }

    if (c->step <= 0)
        c->step = 1;

    return c->max > c->min ? 0 : -EINVAL;
}

static void read_values(struct usb_mixer_control* c) {
    u8 request = c->chip->protocol == UAC1 ? UAC1_GET_CUR : UAC2_CUR;

    for (u32 i = 0; i < c->count; i++) {
        int value;

        // The old one stays if the device does not want to tell
        if (!read_one(c, request, i, &value))
            c->values[i] = value;
    }
}

// Controls ----------------------------------------------------------------------------------------------------

static int to_steps(const struct usb_mixer_control* c, int value) {
    value = value < c->min ? c->min : value > c->max ? c->max : value;

    return (value - c->min) / c->step;
}

static int mixer_info(struct snd_kcontrol* control, struct snd_ctl_elem_info* info) {
    struct usb_mixer_control* c = control->private_data;

    if (!c->selector) {
        const cstr names[1] = { c->names[info->value.enumerated.item < c->name_count ? info->value.enumerated.item :
                                         c->name_count - 1] };
        u32 item = info->value.enumerated.item < c->name_count ? info->value.enumerated.item : c->name_count - 1;

        info->value.enumerated.item = 0;

        int error = snd_ctl_enum_info(info, 1, 1, names);

        info->value.enumerated.items = c->name_count;
        info->value.enumerated.item = item;
        return error;
    }

    info->type = c->selector == CONTROL_VOLUME ? SNDRV_CTL_ELEM_TYPE_INTEGER : SNDRV_CTL_ELEM_TYPE_BOOLEAN;
    info->count = c->count;
    info->value.integer.max = c->selector == CONTROL_VOLUME ? to_steps(c, c->max) : 1;

    return 0;
}

static int mixer_get(struct snd_kcontrol* control, struct snd_ctl_elem_value* value) {
    struct usb_mixer_control* c = control->private_data;

    mutex_lock(&c->chip->mutex);

    for (u32 i = 0; i < c->count; i++) {
        if (!c->selector)
            value->value.enumerated[i] = c->values[i] > 0 && c->values[i] <= (int)c->name_count ? c->values[i] - 1 : 0;
        else if (c->selector == CONTROL_VOLUME)
            value->value.integer[i] = to_steps(c, c->values[i]);
        else
            value->value.integer[i] = c->selector == CONTROL_MUTE ? !c->values[i] : !!c->values[i];
    }

    mutex_unlock(&c->chip->mutex);

    return 0;
}

static int mixer_put(struct snd_kcontrol* control, struct snd_ctl_elem_value* value) {
    struct usb_mixer_control* c = control->private_data;
    int wanted[MAX_CHANNELS], changed = 0, error = 0;

    for (u32 i = 0; i < c->count; i++) {
        long number = c->selector ? value->value.integer[i] : (long)value->value.enumerated[i];

        if (!c->selector) {
            if (number >= c->name_count) return -EINVAL;

            wanted[i] = number + 1;
        } else if (c->selector == CONTROL_VOLUME) {
            if (number < 0 || number > to_steps(c, c->max)) return -EINVAL;

            wanted[i] = c->min + number * c->step;
        } else {
            wanted[i] = c->selector == CONTROL_MUTE ? !number : !!number;
        }
    }

    mutex_lock(&c->chip->mutex);

    for (u32 i = 0; i < c->count && !error; i++) {
        bool same = c->selector == CONTROL_VOLUME ? to_steps(c, wanted[i]) == to_steps(c, c->values[i]) :
                    wanted[i] == c->values[i];

        if (same) continue;

        error = write_one(c, i, wanted[i]);

        if (!error) {
            c->values[i] = wanted[i];
            changed = 1;
        }
    }

    mutex_unlock(&c->chip->mutex);

    return error ? error : changed;
}

static void free_control(struct usb_mixer_control* c) {
    kfree(c->names);
    kfree(c);
}

// The next free index for controls with the same name
static u32 next_index(struct usb_audio* chip, cstr name) {
    const struct usb_mixer_control* other;
    u32 index = 0;

    list_for_each_entry(other, &chip->mixer, node) {
        index += !strcmp((cstr)other->control->id.name, name);
    }

    return index;
}

static int add(struct usb_mixer_control* c, cstr name) {
    struct snd_kcontrol_new template = {
        .iface = SNDRV_CTL_ELEM_IFACE_MIXER, .name = name, .index = next_index(c->chip, name),
        .access = SNDRV_CTL_ELEM_ACCESS_READWRITE, .info = mixer_info, .get = mixer_get, .put = mixer_put,
    };

    if (c->selector == CONTROL_VOLUME) {
        // -128 dB is silence
        int min = c->min * 100 / 256, max = c->max * 100 / 256;

        c->tlv[0] = SNDRV_CTL_TLVT_DB_MINMAX;
        c->tlv[1] = 8;
        c->tlv[2] = min;
        c->tlv[3] = max;
        template.tlv.p = c->tlv;
        template.access |= SNDRV_CTL_ELEM_ACCESS_TLV_READ;
    }

    c->control = snd_ctl_new1(&template, c);

    if (!c->control) {
        free_control(c);
        return -ENOMEM;
    }

    int error = snd_ctl_add(c->chip->card, c->control);

    if (error) {
        free_control(c);
        return error;
    }

    list_add_tail(&c->node, &c->chip->mixer);

    return 0;
}

static struct usb_mixer_control* new_control(struct usb_audio* chip, u8 unit, u8 selector) {
    struct usb_mixer_control* c = kzalloc(sizeof(*c));

    if (!c) return NULL;

    c->chip = chip;
    c->unit = unit;
    c->selector = selector;

    return c;
}

// Units ---------------------------------------------------------------------------------------------------------

// Whether the control can be changed. Channel 0 stands for all.
static bool has_control(struct usb_audio* chip, const u8* unit, u32 channel, u32 selector) {
    if (chip->protocol == UAC2) {
        u32 at = 5 + channel * 4;

        return at + 4 <= unit[0] && (uac_u32(unit + at) >> (selector - 1) * 2 & 3) == 3;
    }

    u32 size = unit[5], at = 6 + channel * size;

    return size && at + size <= unit[0] && unit[at] & 1 << (selector - 1);
}

static int add_feature(struct usb_audio* chip, const u8* unit, u8 selector, bool master) {
    struct usb_mixer_control* c = new_control(chip, unit[3], selector);
    char name[44];

    if (!c) return -ENOMEM;

    for (u32 channel = master ? 0 : 1; channel <= (master ? 0 : MAX_CHANNELS); channel++) {
        if (c->count < MAX_CHANNELS && has_control(chip, unit, channel, selector))
            c->channels[c->count++] = channel;
    }

    if (!c->count || (selector == CONTROL_VOLUME && read_range(c))) {
        free_control(c);
        return 0;
    }

    u32 output = find_output(chip, unit[3]), input = find_input(chip, unit[4]);
    bool capture = output == UAC_TERMINAL_STREAMING;
    // What is played has the name of the output, everything else that of the input
    cstr what = terminal_name(!capture && (!input || input == UAC_TERMINAL_STREAMING) ? output : input);

    if (!what && !capture)
        what = "PCM";

    snprintf(name, sizeof(name), "%s%s%s%s", what ? what : "", what ? " " : "",
             selector == CONTROL_AGC ? "Auto Gain Control" : capture ? "Capture" : "Playback",
             selector == CONTROL_VOLUME ? " Volume" : selector == CONTROL_MUTE ? " Switch" : "");

    for (u32 i = 0; i < c->count; i++)
        c->values[i] = selector == CONTROL_VOLUME ? c->max : 0;

    read_values(c);

    return add(c, name);
}

static int add_selector(struct usb_audio* chip, const u8* unit) {
    if (unit[0] < 6 || unit[4] < 2 || unit[0] < 5 + unit[4]) return 0;

    struct usb_mixer_control* c = new_control(chip, unit[3], 0);

    if (!c) return -ENOMEM;

    c->count = 1;
    c->values[0] = 1;
    c->name_count = unit[4];
    c->names = kzalloc(c->name_count * sizeof(c->names[0]));

    if (!c->names) {
        free_control(c);
        return -ENOMEM;
    }

    for (u32 i = 0; i < c->name_count; i++) {
        cstr name = terminal_name(find_input(chip, unit[5 + i]));

        if (name)
            snprintf(c->names[i], sizeof(c->names[i]), "%s", name);
        else
            snprintf(c->names[i], sizeof(c->names[i]), "Input %u", i);
    }

    read_values(c);

    return add(c, find_output(chip, unit[3]) == UAC_TERMINAL_STREAMING ? "PCM Capture Source" : "PCM Playback Source");
}

int usb_mixer_create(struct usb_audio* chip) {
    static const u8 selectors[] = { CONTROL_MUTE, CONTROL_VOLUME, CONTROL_AGC };
    const struct usb_host_interface* alt = &chip->control->altsetting[0];
    const u8* unit = NULL;
    int error = 0;

    while (!error && (unit = usb_audio_find(alt->extra, alt->extralen, unit, UAC_CS_INTERFACE, UAC_FEATURE))) {
        if (unit[0] < 7) continue;

        for (u32 i = 0; i < sizeof(selectors) && !error; i++) {
            error = add_feature(chip, unit, selectors[i], true);

            if (!error)
                error = add_feature(chip, unit, selectors[i], false);
        }
    }

    while (!error && (unit = usb_audio_find(alt->extra, alt->extralen, unit, UAC_CS_INTERFACE, UAC_SELECTOR)))
        error = add_selector(chip, unit);

    return error;
}

// Changes on the device, by its own buttons --------------------------------------------------------------------------

static void status_work(struct work_struct* work) {
    struct usb_audio* chip = container_of(work, struct usb_audio, status_work);
    u32 changed[8];
    struct usb_mixer_control* c;

    for (u32 i = 0; i < 8; i++)
        changed[i] = __atomic_exchange_n(&chip->changed[i], 0, __ATOMIC_ACQ_REL);

    list_for_each_entry(c, &chip->mixer, node) {
        if (!(changed[c->unit / 32] & 1U << c->unit % 32)) continue;

        mutex_lock(&chip->mutex);
        read_values(c);
        mutex_unlock(&chip->mutex);
        snd_ctl_notify(chip->card, SNDRV_CTL_EVENT_MASK_VALUE, &c->control->id);
    }
}

static void status_complete(struct urb* urb) {
    struct usb_audio* chip = urb->context;
    const u8* data = chip->status_buffer;
    int unit = -1;

    if (urb->status == -ENOENT || urb->status == -ECONNRESET || urb->status == -ESHUTDOWN || urb->status == -ENODEV)
        return;

    // Version 1: something is new, and it is about the control interface. Version 2: a value.
    if (!urb->status && chip->protocol == UAC1 && urb->actual_length >= 2 && (data[0] & 0x8F) == 0x80)
        unit = data[1];
    else if (!urb->status && chip->protocol == UAC2 && urb->actual_length >= 6 && !(data[0] & 3) && data[1] == UAC2_CUR)
        unit = data[5];

    if (unit >= 0) {
        __atomic_or_fetch(&chip->changed[unit / 32], 1U << unit % 32, __ATOMIC_ACQ_REL);
        schedule_work(&chip->status_work);
    }

    usb_submit_urb(urb);
}

void usb_mixer_start(struct usb_audio* chip) {
    struct usb_endpoint_descriptor* ep;

    init_work(&chip->status_work, status_work);

    if (usb_find_common_endpoints(&chip->control->altsetting[0], NULL, NULL, &ep, NULL)) return;

    chip->status_urb = usb_alloc_urb(0);
    chip->status_buffer = kzalloc(STATUS_BYTES);

    if (!chip->status_urb || !chip->status_buffer) return;

    u32 pipe = usb_rcvintpipe(chip->udev, ep->bEndpointAddress & 0xF);
    int size = usb_maxpacket(chip->udev, pipe);

    usb_fill_int_urb(chip->status_urb, chip->udev, pipe, chip->status_buffer, size < STATUS_BYTES ? size : STATUS_BYTES,
                     status_complete, chip, ep->bInterval);
    usb_submit_urb(chip->status_urb);
}

void usb_mixer_stop(struct usb_audio* chip) {
    usb_kill_urb(chip->status_urb);
    cancel_work_sync(&chip->status_work);
}

void usb_mixer_free(struct usb_audio* chip) {
    while (!list_empty(&chip->mixer)) {
        struct usb_mixer_control* c = list_entry(chip->mixer.next, struct usb_mixer_control, node);

        list_del(&c->node);
        free_control(c);
    }

    usb_free_urb(chip->status_urb);
    kfree(chip->status_buffer);
}

#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/mem/slab.h>
#include "hda.h"

// Sound through HDMI and DisplayPort. The codec is a part of the graphics card. Its pins are
// the connectors, and each can use any converter. The monitor says what it can play (ELD),
// which the driver for the screens has to pass on: without that one, there is no sound.

#define MAX_PINS     SNDRV_PCM_DEVICES
#define MAX_ELD      256
#define FIRST_DEVICE 3              // as everywhere, with a gap up to 7

#define DIP_AUDIO    0x84
#define DIP_SEND     0xC0
#define VENDOR_ATI   0x1002
#define ATI_SET_CHANNEL_ALLOCATION 0x771
#define ATI_SET_DOWNMIX            0x772

struct hdmi_pin {
    struct hda_codec* codec;
    u16 nid;
    u16 converter;                  // while a program plays
    int device;
    bool present, eld_valid;
    char monitor[17];
    u32 channels, rates;            // what the monitor can play
    bool more_bits;                 // than 16
    struct snd_kcontrol* jack;
    mutex_t mutex;
};

struct hdmi {
    struct hda_codec* codec;
    mutex_t mutex;                  // who has which converter
    struct hdmi_pin pins[MAX_PINS];
    u32 count;
};

// What the monitor says -----------------------------------------------------------------------

static void parse_eld(struct hdmi_pin* pin, const u8* eld, u32 size) {
    static const u32 rates[] = { 32000, 44100, 48000, 88200, 96000, 176400, 192000 };
    u32 name = eld[4] & 0x1F, count = eld[5] >> 4;

    if (name > 16)
        name = 16;
    if (20 + name <= size)
        memcpy(pin->monitor, eld + 20, name);

    pin->monitor[name] = 0;
    pin->channels = 2;
    pin->rates = SNDRV_PCM_RATE_32000 | SNDRV_PCM_RATE_44100 | SNDRV_PCM_RATE_48000;
    pin->more_bits = false;

    for (u32 i = 0; i < count && 20 + (eld[4] & 0x1F) + i * 3 + 3 <= size; i++) {
        const u8* sad = eld + 20 + (eld[4] & 0x1F) + i * 3;

        if ((sad[0] >> 3 & 0xF) != 1) continue;         // compressed

        if ((sad[0] & 7) + 1U > pin->channels)
            pin->channels = (sad[0] & 7) + 1;
        if (sad[2] & 6)
            pin->more_bits = true;

        for (u32 k = 0; k < sizeof(rates) / sizeof(rates[0]); k++) {
            if (sad[1] >> k & 1)
                pin->rates |= snd_pcm_rate_to_rate_bit(rates[k]);
        }
    }
}

// Returns whether a monitor has come or gone
static bool look(struct hdmi_pin* pin) {
    struct hda_codec* codec = pin->codec;
    u32 sense = hda_command(codec, pin->nid, AC_VERB_GET_PIN_SENSE, 0);
    bool present = sense & AC_PINSENSE_PRESENCE, valid = present && sense & AC_PINSENSE_ELDV;
    u8 eld[MAX_ELD];
    u32 size = valid ? hda_command(codec, pin->nid, AC_VERB_GET_HDMI_DIP_SIZE, 0x08) & 0xFF : 0;

    if (valid && !size)
        size = 128;

    for (u32 i = 0; i < size; i++) {
        u32 answer = hda_command(codec, pin->nid, AC_VERB_GET_HDMI_ELD, i);

        // The upper bit says that there is a byte
        if (!(answer & 0x80000000U)) {
            size = i;
            break;
        }

        eld[i] = answer;
    }

    mutex_lock(&pin->mutex);

    bool changed = pin->present != present || pin->eld_valid != (size >= 20);

    pin->present = present;
    pin->eld_valid = size >= 20;

    if (pin->eld_valid)
        parse_eld(pin, eld, size);

    mutex_unlock(&pin->mutex);

    if (changed && present)
        pr_info("hda: %s, pin 0x%02x: %s\n", codec->name, pin->nid,
                !pin->eld_valid ? "a monitor that says nothing about sound" :
                pin->monitor[0] ? pin->monitor : "a monitor with sound");

    return changed;
}

static void monitor_changed(struct hda_codec* codec, u32 response) {
    struct hdmi* hdmi = codec->private_data;
    u32 at = (response >> 26) - 1;

    if (at < hdmi->count && look(&hdmi->pins[at]) && hdmi->pins[at].jack)
        snd_ctl_notify(codec->card, SNDRV_CTL_EVENT_MASK_VALUE, &hdmi->pins[at].jack->id);
}

// Streams -----------------------------------------------------------------------------------------

// Tells the monitor which channels there are (audio infoframe)
static void send_infoframe(struct hdmi_pin* pin, u32 channels) {
    struct hda_codec* codec = pin->codec;
    bool dp = hda_widget(codec, pin->nid)->pin_caps & AC_PINCAP_DP &&
              !(hda_widget(codec, pin->nid)->pin_caps & AC_PINCAP_HDMI);
    u32 allocation = channels == 8 ? 0x13 : channels == 6 ? 0x0B : 0;
    // The type, version and length, a checksum for HDMI, and then the contents
    u8 frame[14] = { DIP_AUDIO, 0x01, 0x0A, 0, channels - 1, 0, 0, allocation };
    u32 size = sizeof(frame);

    if (dp) {
        u8 packet[13] = { DIP_AUDIO, 0x1B, 0x11 << 2, channels - 1, 0, 0, allocation };

        memcpy(frame, packet, sizeof(packet));
        size = sizeof(packet);
    } else {
        u8 sum = 0;

        for (u32 i = 0; i < size; i++)
            sum += frame[i];

        frame[3] = -sum;
    }

    hda_command(codec, pin->nid, AC_VERB_SET_HDMI_DIP_INDEX, 0);
    hda_command(codec, pin->nid, AC_VERB_SET_HDMI_DIP_XMIT, 0);
    hda_command(codec, pin->nid, AC_VERB_SET_HDMI_DIP_INDEX, 0);

    for (u32 i = 0; i < size; i++)
        hda_command(codec, pin->nid, AC_VERB_SET_HDMI_DIP_DATA, frame[i]);

    hda_command(codec, pin->nid, AC_VERB_SET_HDMI_DIP_INDEX, 0);
    hda_command(codec, pin->nid, AC_VERB_SET_HDMI_DIP_XMIT, DIP_SEND);
}

static void set_channels(struct hdmi_pin* pin, u32 channels) {
    // HDMI has the LFE before the center, and both before the rear
    static const u8 order[8] = { 0, 1, 5, 4, 2, 3, 6, 7 };
    struct hda_codec* codec = pin->codec;

    hda_command(codec, pin->converter, AC_VERB_SET_CHANNEL_COUNT, channels - 1);

    if (codec->vendor >> 16 == VENDOR_ATI) {
        hda_command(codec, pin->nid, ATI_SET_DOWNMIX, 0);
        hda_command(codec, pin->nid, ATI_SET_CHANNEL_ALLOCATION, channels == 8 ? 0x13 : channels == 6 ? 0x0B : 0);
        return;
    }

    for (u32 slot = 0; slot < 8; slot++) {
        u32 channel = channels == 2 ? slot : order[slot];

        hda_command(codec, pin->nid, AC_VERB_SET_HDMI_CHAN_SLOT, (channel < channels ? channel : 0xF) << 4 | slot);
    }
}

static bool converter_is_free(struct hdmi* hdmi, u32 nid) {
    for (u32 i = 0; i < hdmi->count; i++) {
        if (hdmi->pins[i].converter == nid) return false;
    }

    return true;
}

static int take_converter(struct hdmi* hdmi, struct hdmi_pin* pin) {
    const struct hda_widget* widget = hda_widget(hdmi->codec, pin->nid);
    int error = -EBUSY;

    mutex_lock(&hdmi->mutex);

    for (u32 i = 0; error && i < widget->count; i++) {
        if (!converter_is_free(hdmi, widget->connections[i])) continue;

        pin->converter = widget->connections[i];
        error = 0;

        if (widget->count > 1)
            hda_command(hdmi->codec, pin->nid, AC_VERB_SET_CONNECT_SEL, i);
    }

    mutex_unlock(&hdmi->mutex);

    return error;
}

static void hdmi_close(struct hda_pcm* pcm, struct snd_pcm_substream* substream) {
    struct hdmi* hdmi = pcm->codec->private_data;

    (void)substream;

    mutex_lock(&hdmi->mutex);
    ((struct hdmi_pin*)pcm->private_data)->converter = 0;
    mutex_unlock(&hdmi->mutex);
}

static int hdmi_open(struct hda_pcm* pcm, struct snd_pcm_substream* substream) {
    static const u32 counts[] = { 2, 6, 8 };
    static const struct snd_pcm_hw_constraint_list channels = { 3, counts };
    struct hdmi_pin* pin = pcm->private_data;
    struct snd_pcm_hardware* hw = &substream->runtime->hw;
    int error = take_converter(pcm->codec->private_data, pin);

    if (error) return error;

    mutex_lock(&pin->mutex);

    if (pin->eld_valid) {
        if (pin->channels < hw->channels_max)
            hw->channels_max = pin->channels;
        if (!pin->more_bits && hw->formats & SNDRV_PCM_FMTBIT(SNDRV_PCM_FORMAT_S16_LE))
            hw->formats = SNDRV_PCM_FMTBIT(SNDRV_PCM_FORMAT_S16_LE);

        hw->rates &= pin->rates;
    }

    mutex_unlock(&pin->mutex);
    error = snd_pcm_hw_constraint_list(substream->runtime, SNDRV_PCM_HW_PARAM_CHANNELS, &channels);

    if (error >= 0) return 0;

    hdmi_close(pcm, substream);

    return error;
}

static int hdmi_prepare(struct hda_pcm* pcm, struct snd_pcm_substream* substream, u32 tag, u32 format) {
    struct hdmi_pin* pin = pcm->private_data;
    struct hda_codec* codec = pcm->codec;
    const struct hda_widget* widget = hda_widget(codec, pin->nid);
    u32 channels = substream->runtime->channels;

    hda_command(codec, pin->nid, AC_VERB_SET_PIN_CONTROL, AC_PINCTL_OUT);

    if (widget->amp_out & AC_AMP_MUTE)
        hda_set_amp(codec, pin->nid, AC_AMP_SET_OUTPUT, 0, 3, AC_AMP_OFFSET(widget->amp_out));

    hda_command(codec, pin->converter, AC_VERB_SET_DIGITAL, 0);
    set_channels(pin, channels);
    send_infoframe(pin, channels);
    hda_set_converter(codec, pin->converter, tag, 0, format);
    hda_command(codec, pin->converter, AC_VERB_SET_DIGITAL, 0x01);

    return 0;
}

static void hdmi_cleanup(struct hda_pcm* pcm, struct snd_pcm_substream* substream) {
    struct hdmi_pin* pin = pcm->private_data;

    (void)substream;

    if (!pin->converter) return;

    hda_set_converter(pcm->codec, pin->converter, 0, 0, 0);
    hda_command(pcm->codec, pin->nid, AC_VERB_SET_HDMI_DIP_INDEX, 0);
    hda_command(pcm->codec, pin->nid, AC_VERB_SET_HDMI_DIP_XMIT, 0);
    hda_command(pcm->codec, pin->nid, AC_VERB_SET_PIN_CONTROL, 0);
}

static const struct hda_pcm_ops hdmi_ops = {
    .open = hdmi_open, .close = hdmi_close, .prepare = hdmi_prepare, .cleanup = hdmi_cleanup,
};

// Setting up ----------------------------------------------------------------------------------------

static int jack_get(struct snd_kcontrol* control, struct snd_ctl_elem_value* value) {
    value->value.integer[0] = ((struct hdmi_pin*)control->private_data)->present;

    return 0;
}

static int add_pin(struct hdmi* hdmi, u32 nid) {
    struct hda_codec* codec = hdmi->codec;
    const struct hda_widget* widget = hda_widget(codec, nid);
    struct hdmi_pin* pin = &hdmi->pins[hdmi->count];
    struct hda_pcm pcm = { .codec = codec, .private_data = pin };
    char name[44];

    *pin = (struct hdmi_pin) { .codec = codec, .nid = nid };
    mutex_init(&pin->mutex);
    pin->device = hdmi->count ? 6 + hdmi->count : FIRST_DEVICE;

    if (!widget->count || pin->device >= SNDRV_PCM_DEVICES ||
        !hda_query_formats(codec, widget->connections[0], &pcm.streams[0].rates, &pcm.streams[0].formats,
                           &pcm.streams[0].max_bits))
        return 0;

    u32 converter_caps = hda_widget(codec, widget->connections[0]) ? hda_widget(codec, widget->connections[0])->caps : 0;

    pcm.streams[0].ops = &hdmi_ops;
    pcm.streams[0].channels_max = ((converter_caps >> 13 & 7) << 1 | (converter_caps & 1)) + 1;

    if (pcm.streams[0].channels_max < 2)
        pcm.streams[0].channels_max = 2;

    snprintf(name, sizeof(name), "HDMI %u", hdmi->count);

    int error = hda_add_pcm(&pcm, name, pin->device);

    if (error) return error;

    // With several monitors behind one connector, the first one is meant
    hda_command(codec, nid, AC_VERB_SET_DEVICE_SEL, 0);
    snprintf(name, sizeof(name), "HDMI/DP,pcm=%d Jack", pin->device);

    struct snd_kcontrol_new template = {
        .iface = SNDRV_CTL_ELEM_IFACE_CARD, .name = name, .access = SNDRV_CTL_ELEM_ACCESS_READ,
        .info = snd_ctl_boolean_mono_info, .get = jack_get,
    };
    struct snd_kcontrol* control = snd_ctl_new1(&template, pin);

    if (!control) return -ENOMEM;

    error = snd_ctl_add(codec->card, control);

    if (error) return error;

    pin->jack = control;
    hdmi->count++;

    if (widget->caps & AC_WCAP_UNSOLICITED)
        hda_command(codec, nid, AC_VERB_SET_UNSOLICITED, 0x80 | hdmi->count);

    look(pin);

    return 0;
}

static void hdmi_free(struct hda_codec* codec) {
    codec->unsolicited = NULL;
    kfree(codec->private_data);
    codec->private_data = NULL;
}

int hda_hdmi_setup(struct hda_codec* codec) {
    struct hdmi* hdmi = NULL;

    for (u32 nid = codec->start; nid < codec->end; nid++) {
        const struct hda_widget* widget = hda_widget(codec, nid);

        if (hda_widget_type(widget) != AC_WID_PIN || !(widget->pin_caps & (AC_PINCAP_HDMI | AC_PINCAP_DP)) ||
            AC_DEFCFG_CONNECTIVITY(widget->config) == AC_JACK_PORT_NONE)
            continue;

        if (!hdmi) {
            hdmi = kzalloc(sizeof(*hdmi));

            if (!hdmi) return -ENOMEM;

            hdmi->codec = codec;
            mutex_init(&hdmi->mutex);
            codec->private_data = hdmi;
            codec->free = hdmi_free;
        }

        if (hdmi->count == MAX_PINS) break;

        int error = add_pin(hdmi, nid);

        if (error) return error;
    }

    if (!hdmi) return -ENODEV;

    codec->unsolicited = monitor_changed;
    pr_info("hda: %s with %u connectors for monitors\n", codec->name, hdmi->count);

    return hdmi->count ? 0 : -ENXIO;
}

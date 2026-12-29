#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/fs/proc_fs.h>
#include <nucleus/mem/slab.h>
#include <nucleus/time/timer.h>
#include "hda.h"

// What all codecs have in common: finding out which nodes there are and what they can do

#define MAX_NID         0x80
#define MAX_CONNECTIONS 64

static const struct { u16 vendor; cstr name; } vendors[] = {
    { 0x1002, "ATI" }, { 0x1013, "Cirrus Logic" }, { 0x1057, "Motorola" }, { 0x1095, "Silicon Image" },
    { 0x10DE, "Nvidia" }, { 0x10EC, "Realtek" }, { 0x1102, "Creative" }, { 0x1106, "VIA" }, { 0x111D, "IDT" },
    { 0x11D4, "Analog Devices" }, { 0x14F1, "Conexant" }, { 0x1AF4, "QEMU" }, { 0x8086, "Intel" },
    { 0x8384, "SigmaTel" },
};

int hda_connection_index(struct hda_codec* codec, u32 nid, u32 from) {
    const struct hda_widget* widget = hda_widget(codec, nid);

    for (u32 i = 0; widget && i < widget->count; i++) {
        if (widget->connections[i] == from) return i;
    }

    return -1;
}

// A list can have ranges: the last bit of an entry says that all since the one before are meant
static int read_connections(struct hda_codec* codec, u32 nid, struct hda_widget* widget) {
    u32 length = hda_parameter(codec, nid, AC_PAR_CONNLIST_LEN);
    bool wide = length & 0x80;
    u32 per_answer = wide ? 2 : 4, bits = wide ? 16 : 8, range = 1U << (bits - 1);
    u16 list[MAX_CONNECTIONS];
    u32 count = 0, answer = 0;

    length &= 0x7F;

    for (u32 i = 0; i < length; i++) {
        if (i % per_answer == 0)
            answer = hda_command(codec, nid, AC_VERB_GET_CONNECT_LIST, i);

        u32 entry = answer >> i % per_answer * bits & ((1ULL << bits) - 1);
        u32 last = entry & ~range;

        if (entry & range && count) {
            for (u32 next = list[count - 1] + 1; next < last && count < MAX_CONNECTIONS; next++)
                list[count++] = next;
        }

        if (last && count < MAX_CONNECTIONS)
            list[count++] = last;
    }

    if (!count) return 0;

    widget->connections = kmalloc(count * sizeof(u16));

    if (!widget->connections) return -ENOMEM;

    memcpy(widget->connections, list, count * sizeof(u16));
    widget->count = count;

    return 0;
}

static int read_widget(struct hda_codec* codec, u32 nid) {
    struct hda_widget* widget = &codec->widgets[nid];

    widget->caps = hda_parameter(codec, nid, AC_PAR_WIDGET_CAP);

    u32 type = hda_widget_type(widget);
    u32 amp_from = widget->caps & AC_WCAP_AMP_OVERRIDE ? nid : codec->function;

    if (widget->caps & AC_WCAP_IN_AMP)
        widget->amp_in = hda_parameter(codec, amp_from, AC_PAR_AMP_IN_CAP);
    if (widget->caps & AC_WCAP_OUT_AMP)
        widget->amp_out = hda_parameter(codec, amp_from, AC_PAR_AMP_OUT_CAP);

    if (type == AC_WID_PIN) {
        widget->pin_caps = hda_parameter(codec, nid, AC_PAR_PIN_CAP);
        widget->config = hda_command(codec, nid, AC_VERB_GET_CONFIG_DEFAULT, 0);
    }

    if (type == AC_WID_AUD_OUT || type == AC_WID_AUD_IN) {
        u32 from = widget->caps & AC_WCAP_FORMAT_OVERRIDE ? nid : codec->function;

        widget->pcm = hda_parameter(codec, from, AC_PAR_PCM);
        widget->stream = hda_parameter(codec, from, AC_PAR_STREAM);

        // Some say they have formats of their own, and then say nothing
        if (!widget->pcm || widget->pcm == ~0U)
            widget->pcm = hda_parameter(codec, codec->function, AC_PAR_PCM);
        if (!widget->stream || widget->stream == ~0U)
            widget->stream = hda_parameter(codec, codec->function, AC_PAR_STREAM);
    }

    return widget->caps & AC_WCAP_CONN_LIST ? read_connections(codec, nid, widget) : 0;
}

struct hda_codec* hda_codec_new(struct hda* hda, struct snd_card* card, u8 address) {
    struct hda_codec* codec = kzalloc(sizeof(*codec));

    if (!codec) return NULL;

    codec->hda = hda;
    codec->card = card;
    codec->address = address;
    strcpy(codec->name, "unknown");

    return codec;
}

static void set_name(struct hda_codec* codec) {
    cstr vendor = NULL;
    u32 device = codec->vendor & 0xFFFF;

    for (u32 i = 0; i < sizeof(vendors) / sizeof(vendors[0]); i++) {
        if (vendors[i].vendor == codec->vendor >> 16)
            vendor = vendors[i].name;
    }

    // Realtek has made their names the number
    if (codec->vendor >> 16 == 0x10EC)
        snprintf(codec->name, sizeof(codec->name), "Realtek ALC%x", device >= 0x0A00 ? device : device & 0xFFF);
    else if (vendor)
        snprintf(codec->name, sizeof(codec->name), "%s ID %x", vendor, device);
    else
        snprintf(codec->name, sizeof(codec->name), "Generic %04x ID %x", codec->vendor >> 16, device);
}

static int find_function(struct hda_codec* codec) {
    u32 nodes = hda_parameter(codec, 0, AC_PAR_NODE_COUNT);
    u32 first = nodes >> 16 & 0xFF, count = nodes & 0xFF;

    for (u32 nid = first; nid < first + count && nid < MAX_NID; nid++) {
        if ((hda_parameter(codec, nid, AC_PAR_FUNCTION_TYPE) & 0xFF) != AC_GRP_AUDIO) continue;

        codec->function = nid;

        return 0;
    }

    return -ENODEV;
}

int hda_codec_setup(struct hda_codec* codec) {
    codec->vendor = hda_parameter(codec, 0, AC_PAR_VENDOR_ID);

    // The first command after a reset can get lost
    if (!codec->vendor || codec->vendor == ~0U)
        codec->vendor = hda_parameter(codec, 0, AC_PAR_VENDOR_ID);
    if (!codec->vendor || codec->vendor == ~0U) return -ENODEV;

    codec->revision = hda_parameter(codec, 0, AC_PAR_REVISION);
    set_name(codec);

    if (find_function(codec)) return -ENODEV;       // a modem

    codec->subsystem = hda_command(codec, codec->function, AC_VERB_GET_SUBSYSTEM, 0);
    hda_command(codec, codec->function, AC_VERB_SET_POWER_STATE, 0);
    timer_sleep_ms(10);

    u32 nodes = hda_parameter(codec, codec->function, AC_PAR_NODE_COUNT);

    codec->start = nodes >> 16 & 0xFF;
    codec->end = codec->start + (nodes & 0xFF);

    if (codec->start == codec->end || codec->end > MAX_NID * 2) return -ENODEV;

    codec->widgets = kcalloc(codec->end, sizeof(*codec->widgets));

    if (!codec->widgets) return -ENOMEM;

    for (u32 nid = codec->start; nid < codec->end; nid++) {
        int error = read_widget(codec, nid);

        if (error) return error;

        if (codec->widgets[nid].caps & AC_WCAP_POWER)
            hda_command(codec, nid, AC_VERB_SET_POWER_STATE, 0);
    }

    if (!codec->card->mixername[0])
        strcpy(codec->card->mixername, codec->name);

    usize used = strlen(codec->card->components);

    snprintf(codec->card->components + used, sizeof(codec->card->components) - used, "%sHDA:%08x,%08x,%08x",
             used ? " " : "", codec->vendor, codec->subsystem, codec->revision);

    int error = hda_hdmi_setup(codec);

    return error == -ENODEV ? hda_generic_setup(codec) : error;
}

void hda_codec_free(struct hda_codec* codec) {
    if (codec->free)
        codec->free(codec);

    for (u32 nid = codec->start; codec->widgets && nid < codec->end; nid++)
        kfree(codec->widgets[nid].connections);

    kfree(codec->widgets);
    kfree(codec);
}

// Helpers -----------------------------------------------------------------------------------------

// `direction` is AC_AMP_SET_OUTPUT or INPUT, `sides` has bit 0 for left and bit 1 for right, and
// `value` is the step, with AC_AMP_SET_MUTE
void hda_set_amp(struct hda_codec* codec, u32 nid, u32 direction, u32 index, u32 sides, u32 value) {
    u32 which = (sides & 1 ? AC_AMP_SET_LEFT : 0) | (sides & 2 ? AC_AMP_SET_RIGHT : 0);
    u32 data = direction | which | index << 8 | value;

    hda_command(codec, nid, AC_VERB_SET_AMP | data >> 8, data & 0xFF);
}

// A tag of 0 disconnects it
void hda_set_converter(struct hda_codec* codec, u32 nid, u32 tag, u32 channel, u32 format) {
    if (tag)
        hda_command(codec, nid, AC_VERB_SET_STREAM_FORMAT | format >> 8, format & 0xFF);

    hda_command(codec, nid, AC_VERB_SET_CONV, tag << 4 | channel);
}

bool hda_jack_detectable(struct hda_codec* codec, u32 nid) {
    const struct hda_widget* widget = hda_widget(codec, nid);

    return widget->pin_caps & AC_PINCAP_PRESENCE && !(widget->config & AC_DEFCFG_NO_PRESENCE) &&
           AC_DEFCFG_CONNECTIVITY(widget->config) != AC_JACK_PORT_FIXED;
}

bool hda_jack_present(struct hda_codec* codec, u32 nid) {
    if (hda_widget(codec, nid)->pin_caps & AC_PINCAP_TRIGGER)
        hda_command(codec, nid, AC_VERB_SET_PIN_SENSE, 0);

    return hda_command(codec, nid, AC_VERB_GET_PIN_SENSE, 0) & AC_PINSENSE_PRESENCE;
}

bool hda_query_formats(struct hda_codec* codec, u32 nid, u32* rates, u64* formats, u32* bits) {
    // By bit [7.3.4.7]
    static const u32 rate_table[] = { 8000, 11025, 16000, 22050, 32000, 44100, 48000, 88200, 96000, 176400, 192000 };
    const struct hda_widget* widget = hda_widget(codec, nid);
    u32 pcm = widget->pcm;

    *rates = 0;
    *formats = 0;
    *bits = 0;

    for (u32 i = 0; i < sizeof(rate_table) / sizeof(rate_table[0]); i++) {
        if (pcm >> i & 1)
            *rates |= snd_pcm_rate_to_rate_bit(rate_table[i]);
    }

    if (!(widget->stream & 1)) return false;

    if (pcm >> 16 & 1)
        *formats |= SNDRV_PCM_FMTBIT(SNDRV_PCM_FORMAT_U8);
    if (pcm >> 17 & 1) {
        *formats |= SNDRV_PCM_FMTBIT(SNDRV_PCM_FORMAT_S16_LE);
        *bits = 16;
    }

    // Everything larger is in the upper part of 32 bits
    if (pcm >> 18 & 7) {
        *formats |= SNDRV_PCM_FMTBIT(SNDRV_PCM_FORMAT_S32_LE);
        *bits = pcm >> 20 & 1 ? 32 : pcm >> 19 & 1 ? 24 : 20;
    }

    return *rates && *formats;
}

// /proc/asound/cardN/codec#N ----------------------------------------------------------------------

static void show_amp(struct seq_file* m, cstr name, u32 caps) {
    if (caps)
        seq_printf(m, "  Amp-%s caps: ofs=0x%02x, nsteps=0x%02x, stepsize=0x%02x, mute=%x\n", name, AC_AMP_OFFSET(caps),
                   AC_AMP_STEPS(caps), AC_AMP_STEP_SIZE(caps), caps >> 31);
}

static void show_amp_values(struct seq_file* m, struct hda_codec* codec, u32 nid, bool output, u32 count) {
    seq_printf(m, "  Amp-%s vals: ", output ? "Out" : "In");

    for (u32 i = 0; i < count; i++) {
        u32 from = (output ? 0x80 : 0);
        u32 left = hda_command(codec, nid, AC_VERB_GET_AMP | from | 0x20, i) & 0xFF;

        if (codec->widgets[nid].caps & AC_WCAP_STEREO)
            seq_printf(m, " [0x%02x 0x%02x]", left, hda_command(codec, nid, AC_VERB_GET_AMP | from, i) & 0xFF);
        else
            seq_printf(m, " [0x%02x]", left);
    }

    seq_printf(m, "\n");
}

static void show_pin(struct seq_file* m, struct hda_codec* codec, u32 nid) {
    static const cstr devices[] = {
        "Line Out", "Speaker", "HP Out", "CD", "SPDIF Out", "Digital Out", "Modem Line", "Modem Hand", "Line In", "Aux",
        "Mic", "Telephony", "SPDIF In", "Digital In", "Reserved", "Other",
    };
    static const cstr ports[] = { "Jack", "N/A", "Fixed", "Both" };
    static const cstr places[] = { "Ext", "Int", "Sep", "Oth" };
    static const cstr sides[] = { "N/A", "Rear", "Front", "Left", "Right", "Top", "Bottom", "Special" };
    const struct hda_widget* widget = &codec->widgets[nid];
    u32 caps = widget->pin_caps, config = widget->config, location = AC_DEFCFG_LOCATION(config);

    seq_printf(m, "  Pincap 0x%08x:%s%s%s%s%s%s%s%s\n", caps, caps & AC_PINCAP_IN ? " IN" : "",
               caps & AC_PINCAP_OUT ? " OUT" : "", caps & AC_PINCAP_HP ? " HP" : "", caps & AC_PINCAP_EAPD ? " EAPD" : "",
               caps & AC_PINCAP_PRESENCE ? " Detect" : "", caps & AC_PINCAP_HDMI ? " HDMI" : "",
               caps & AC_PINCAP_DP ? " DP" : "", caps & AC_PINCAP_TRIGGER ? " Trigger" : "");
    seq_printf(m, "  Pin Default 0x%08x: [%s] %s at %s %s\n", config, ports[AC_DEFCFG_CONNECTIVITY(config)],
               devices[AC_DEFCFG_DEVICE(config)], places[location >> 4], sides[location & 7]);
    seq_printf(m, "    DefAssociation = 0x%x, Sequence = 0x%x\n", AC_DEFCFG_ASSOCIATION(config),
               AC_DEFCFG_SEQUENCE(config));

    u32 control = hda_command(codec, nid, AC_VERB_GET_PIN_CONTROL, 0);

    seq_printf(m, "  Pin-ctls: 0x%02x:%s%s%s\n", control, control & AC_PINCTL_IN ? " IN" : "",
               control & AC_PINCTL_OUT ? " OUT" : "", control & AC_PINCTL_HP ? " HP" : "");

    if (caps & AC_PINCAP_PRESENCE)
        seq_printf(m, "  Pin-sense: 0x%08x\n", hda_command(codec, nid, AC_VERB_GET_PIN_SENSE, 0));
}

static void show_widget(struct seq_file* m, struct hda_codec* codec, u32 nid) {
    static const cstr types[16] = {
        "Audio Output", "Audio Input", "Audio Mixer", "Audio Selector", "Pin Complex", "Power Widget",
        "Volume Knob Widget", "Beep Generator Widget", [AC_WID_VENDOR] = "Vendor Defined Widget",
    };
    const struct hda_widget* widget = &codec->widgets[nid];
    u32 type = hda_widget_type(widget), caps = widget->caps;

    seq_printf(m, "Node 0x%02x [%s] wcaps 0x%x: %s%s%s%s\n", nid, types[type] ? types[type] : "UNKNOWN Widget", caps,
               caps & AC_WCAP_STEREO ? "Stereo" : "Mono", caps & AC_WCAP_DIGITAL ? " Digital" : "",
               caps & AC_WCAP_IN_AMP ? " Amp-In" : "", caps & AC_WCAP_OUT_AMP ? " Amp-Out" : "");

    if (caps & AC_WCAP_IN_AMP) {
        show_amp(m, "In", widget->amp_in);
        show_amp_values(m, codec, nid, false, type == AC_WID_PIN || !widget->count ? 1 : widget->count);
    }
    if (caps & AC_WCAP_OUT_AMP) {
        show_amp(m, "Out", widget->amp_out);
        show_amp_values(m, codec, nid, true, 1);
    }

    if (type == AC_WID_PIN)
        show_pin(m, codec, nid);

    if (type == AC_WID_AUD_OUT || type == AC_WID_AUD_IN) {
        u32 stream = hda_command(codec, nid, AC_VERB_GET_CONV, 0);

        seq_printf(m, "  Converter: stream=%u, channel=%u\n", stream >> 4 & 0xF, stream & 0xF);
        seq_printf(m, "  PCM:\n    rates [0x%x]\n    bits [0x%x]\n    formats [0x%x]\n", widget->pcm & 0xFFFF,
                   widget->pcm >> 16 & 0x1F, widget->stream);
    }

    if (!widget->count) return;

    u32 selected = type == AC_WID_AUD_MIX ? ~0U : hda_command(codec, nid, AC_VERB_GET_CONNECT_SEL, 0);

    seq_printf(m, "  Connection: %u\n    ", widget->count);

    for (u32 i = 0; i < widget->count; i++)
        seq_printf(m, " 0x%02x%s", widget->connections[i], i == selected && widget->count > 1 ? "*" : "");

    seq_printf(m, "\n");
}

static void codec_show(struct seq_file* m, void* data) {
    struct hda_codec* codec = data;

    seq_printf(m, "Codec: %s\nAddress: %u\nAFG Function Id: 0x1 (unsol 1)\nVendor Id: 0x%08x\nSubsystem Id: 0x%08x\n"
               "Revision Id: 0x%x\n", codec->name, codec->address, codec->vendor, codec->subsystem, codec->revision);

    for (u32 nid = codec->start; nid < codec->end; nid++)
        show_widget(m, codec, nid);
}

// The card takes them away again
void hda_codec_add_files(struct hda_codec* codec) {
    char name[16];

    snprintf(name, sizeof(name), "codec#%u", codec->address);
    proc_create_single_data(name, 0444, codec->card->proc, codec_show, codec);
}

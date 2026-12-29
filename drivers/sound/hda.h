#ifndef _HDA_H
#define _HDA_H

#include <nucleus/errno.h>
#include <nucleus/sound/control.h>
#include <nucleus/sound/pcm.h>
#include <nucleus/util/workqueue.h>

// High Definition Audio. A controller (hda_controller.c) moves samples between memory and a
// link, on which there are up to 15 codecs. A codec has nodes called widgets: converters (DAC,
// ADC), mixers, selectors, and pins, where the jacks are. They are controlled by commands
// ("verbs") and connected in a way that is different for each chip. It can be asked for, so
// hda_generic.c finds out by itself how the sound gets from a converter to a jack.
//
// The numbers in brackets are chapters of the specification.

// Commands with 8 bits of data, and answers for GET [7.3.3]
#define AC_VERB_GET_STREAM_FORMAT   0xA00
#define AC_VERB_GET_AMP             0xB00
#define AC_VERB_PARAMETERS          0xF00
#define AC_VERB_GET_CONNECT_SEL     0xF01
#define AC_VERB_GET_CONNECT_LIST    0xF02
#define AC_VERB_GET_POWER_STATE     0xF05
#define AC_VERB_GET_CONV            0xF06
#define AC_VERB_GET_PIN_CONTROL     0xF07
#define AC_VERB_GET_UNSOLICITED     0xF08
#define AC_VERB_GET_PIN_SENSE       0xF09
#define AC_VERB_GET_EAPD            0xF0C
#define AC_VERB_GET_DIGITAL         0xF0D
#define AC_VERB_GET_CONFIG_DEFAULT  0xF1C
#define AC_VERB_GET_SUBSYSTEM       0xF20
#define AC_VERB_GET_HDMI_DIP_SIZE   0xF2E
#define AC_VERB_GET_HDMI_ELD        0xF2F
#define AC_VERB_SET_CONNECT_SEL     0x701
#define AC_VERB_SET_POWER_STATE     0x705
#define AC_VERB_SET_CONV            0x706
#define AC_VERB_SET_PIN_CONTROL     0x707
#define AC_VERB_SET_UNSOLICITED     0x708
#define AC_VERB_SET_PIN_SENSE       0x709
#define AC_VERB_SET_EAPD            0x70C
#define AC_VERB_SET_DIGITAL         0x70D
#define AC_VERB_SET_CHANNEL_COUNT   0x72D
#define AC_VERB_SET_HDMI_DIP_INDEX  0x730
#define AC_VERB_SET_HDMI_DIP_DATA   0x731
#define AC_VERB_SET_HDMI_DIP_XMIT   0x732
#define AC_VERB_SET_HDMI_CHAN_SLOT  0x734
#define AC_VERB_SET_DEVICE_SEL      0x735

// And with 16 bits
#define AC_VERB_SET_STREAM_FORMAT   0x200
#define AC_VERB_SET_AMP             0x300

// Parameters [7.3.4]
#define AC_PAR_VENDOR_ID     0x00
#define AC_PAR_REVISION      0x02
#define AC_PAR_NODE_COUNT    0x04
#define AC_PAR_FUNCTION_TYPE 0x05
#define AC_PAR_WIDGET_CAP    0x09
#define AC_PAR_PCM           0x0A
#define AC_PAR_STREAM        0x0B
#define AC_PAR_PIN_CAP       0x0C
#define AC_PAR_AMP_IN_CAP    0x0D
#define AC_PAR_CONNLIST_LEN  0x0E
#define AC_PAR_POWER_STATE   0x0F
#define AC_PAR_AMP_OUT_CAP   0x12

#define AC_GRP_AUDIO         0x01

// Widgets [7.3.4.6]
enum {
    AC_WID_AUD_OUT, AC_WID_AUD_IN, AC_WID_AUD_MIX, AC_WID_AUD_SEL, AC_WID_PIN, AC_WID_POWER, AC_WID_VOL_KNB,
    AC_WID_BEEP, AC_WID_VENDOR = 15,
};

#define AC_WCAP_STEREO       0x0001
#define AC_WCAP_IN_AMP       0x0002
#define AC_WCAP_OUT_AMP      0x0004
#define AC_WCAP_AMP_OVERRIDE 0x0008
#define AC_WCAP_FORMAT_OVERRIDE 0x0010
#define AC_WCAP_UNSOLICITED  0x0080
#define AC_WCAP_CONN_LIST    0x0100
#define AC_WCAP_DIGITAL      0x0200
#define AC_WCAP_POWER        0x0400

// Amplifiers: 0 dB is at step OFFSET, and a step is (STEP_SIZE + 1) / 4 dB [7.3.4.10]
#define AC_AMP_OFFSET(caps)    ((caps) & 0x7F)
#define AC_AMP_STEPS(caps)     ((caps) >> 8 & 0x7F)
#define AC_AMP_STEP_SIZE(caps) ((caps) >> 16 & 0x7F)
#define AC_AMP_MUTE            0x80000000U

#define AC_AMP_SET_OUTPUT 0x8000
#define AC_AMP_SET_INPUT  0x4000
#define AC_AMP_SET_LEFT   0x2000
#define AC_AMP_SET_RIGHT  0x1000
#define AC_AMP_SET_MUTE   0x0080

// Pins [7.3.4.9, 7.3.3.13, 7.3.3.31]
#define AC_PINCAP_TRIGGER    0x00000002
#define AC_PINCAP_PRESENCE   0x00000004
#define AC_PINCAP_HP         0x00000008
#define AC_PINCAP_OUT        0x00000010
#define AC_PINCAP_IN         0x00000020
#define AC_PINCAP_HDMI       0x00000080
#define AC_PINCAP_VREF_50    0x00000200
#define AC_PINCAP_VREF_80    0x00001000
#define AC_PINCAP_EAPD       0x00010000
#define AC_PINCAP_DP         0x01000000

#define AC_PINCTL_IN         0x20
#define AC_PINCTL_OUT        0x40
#define AC_PINCTL_HP         0x80
#define AC_PINCTL_VREF_50    0x01
#define AC_PINCTL_VREF_80    0x04

#define AC_PINSENSE_PRESENCE 0x80000000U
#define AC_PINSENSE_ELDV     0x40000000U

enum {
    AC_JACK_LINE_OUT, AC_JACK_SPEAKER, AC_JACK_HP_OUT, AC_JACK_CD, AC_JACK_SPDIF_OUT, AC_JACK_DIG_OTHER_OUT,
    AC_JACK_LINE_IN = 8, AC_JACK_AUX, AC_JACK_MIC_IN, AC_JACK_SPDIF_IN = 12, AC_JACK_DIG_OTHER_IN,
};

// What the maker of the board says about a pin
#define AC_DEFCFG_SEQUENCE(c)     ((c) & 0xF)
#define AC_DEFCFG_ASSOCIATION(c)  ((c) >> 4 & 0xF)
#define AC_DEFCFG_NO_PRESENCE     0x100
#define AC_DEFCFG_DEVICE(c)       ((c) >> 20 & 0xF)
#define AC_DEFCFG_LOCATION(c)     ((c) >> 24 & 0x3F)
#define AC_DEFCFG_CONNECTIVITY(c) ((c) >> 30 & 3)
#define AC_JACK_PORT_NONE  1
#define AC_JACK_PORT_FIXED 2

struct hda;

struct hda_widget {
    u32 caps;                       // 0 if there is none with this number
    u32 pin_caps, config;           // of pins
    u32 amp_in, amp_out;            // capabilities, or 0
    u32 pcm, stream;                // of converters
    u32 count;
    u16* connections;               // where its inputs come from
};

struct hda_codec {
    struct hda* hda;
    struct snd_card* card;
    u8 address;
    u32 vendor, subsystem, revision;
    char name[48];
    u16 function;                   // the node for all of it
    u16 start, end;                 // the last one is end - 1
    struct hda_widget* widgets;     // by number, from 0 on

    // Set by the part that knows this kind of codec
    void* private_data;
    void (*unsolicited)(struct hda_codec* codec, u32 response);     // in a task
    void (*free)(struct hda_codec* codec);
    void (*quiet)(struct hda_codec* codec);                         // the power goes off
};

static inline u32 hda_widget_type(const struct hda_widget* widget) {
    return widget->caps >> 20 & 0xF;
}

static inline struct hda_widget* hda_widget(struct hda_codec* codec, u32 nid) {
    return nid >= codec->start && nid < codec->end ? &codec->widgets[nid] : NULL;
}

// One direction of a PCM device, which belongs to a codec
struct hda_pcm;

struct hda_pcm_ops {
    int (*open)(struct hda_pcm* pcm, struct snd_pcm_substream* substream);     // can restrict runtime->hw. Optional.
    void (*close)(struct hda_pcm* pcm, struct snd_pcm_substream* substream);   // optional
    // Connects the converters with a stream of the link
    int (*prepare)(struct hda_pcm* pcm, struct snd_pcm_substream* substream, u32 tag, u32 format);
    void (*cleanup)(struct hda_pcm* pcm, struct snd_pcm_substream* substream);
};

struct hda_pcm {
    struct hda_codec* codec;
    struct snd_pcm* pcm;
    void* private_data;
    struct {
        const struct hda_pcm_ops* ops;      // NULL if there is no such direction
        u32 channels_max, max_bits, rates;
        u64 formats;
    } streams[SNDRV_PCM_STREAM_COUNT];
};

// The controller ------------------------------------------------------------------------------

// Sends a command and returns the answer, or 0 if there is none. Can sleep.
u32 hda_command(struct hda_codec* codec, u32 nid, u32 verb, u32 data);
// Makes a PCM device. `pcm` is copied.
int hda_add_pcm(const struct hda_pcm* pcm, cstr name, int device);

// Codecs --------------------------------------------------------------------------------------

struct hda_codec* hda_codec_new(struct hda* hda, struct snd_card* card, u8 address);     // or NULL
int hda_codec_setup(struct hda_codec* codec);       // finds out what it is, and adds PCMs and controls
void hda_codec_add_files(struct hda_codec* codec);  // in /proc, once the card is registered
void hda_codec_free(struct hda_codec* codec);

static inline u32 hda_parameter(struct hda_codec* codec, u32 nid, u32 parameter) {
    return hda_command(codec, nid, AC_VERB_PARAMETERS, parameter);
}

// The index of an input of a widget, or -1
int hda_connection_index(struct hda_codec* codec, u32 nid, u32 from);
void hda_set_amp(struct hda_codec* codec, u32 nid, u32 direction, u32 index, u32 sides, u32 value);
void hda_set_converter(struct hda_codec* codec, u32 nid, u32 tag, u32 channel, u32 format);
bool hda_jack_present(struct hda_codec* codec, u32 nid);
bool hda_jack_detectable(struct hda_codec* codec, u32 nid);
// What a converter can do. False if it knows no samples.
bool hda_query_formats(struct hda_codec* codec, u32 nid, u32* rates, u64* formats, u32* bits);

int hda_generic_setup(struct hda_codec* codec);
int hda_hdmi_setup(struct hda_codec* codec);        // -ENODEV if it has no such pins

#endif // _HDA_H

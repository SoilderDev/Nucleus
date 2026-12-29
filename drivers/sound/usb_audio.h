#ifndef _USB_AUDIO_H
#define _USB_AUDIO_H

#include <nucleus/sound/control.h>
#include <nucleus/sound/pcm.h>
#include <nucleus/usb/usb.h>
#include <nucleus/util/workqueue.h>

// Sound cards for USB, which all follow the "Audio Device Class", version 1 or 2

#define UAC1 0x00                       // bInterfaceProtocol
#define UAC2 0x20

#define USB_SUBCLASS_AUDIOCONTROL   1
#define USB_SUBCLASS_AUDIOSTREAMING 2

// Descriptors of the class. Byte 2 is the kind, and in those of units, byte 3 is the ID.
#define UAC_CS_INTERFACE 0x24
#define UAC_CS_ENDPOINT  0x25

enum {
    UAC_HEADER = 1, UAC_INPUT_TERMINAL, UAC_OUTPUT_TERMINAL, UAC_MIXER, UAC_SELECTOR, UAC_FEATURE, UAC_PROCESSING,
    UAC_EXTENSION, UAC2_EXTENSION, UAC2_CLOCK_SOURCE, UAC2_CLOCK_SELECTOR, UAC2_CLOCK_MULTIPLIER,
};

#define UAC2_EFFECT     7
#define UAC2_PROCESSING 8

#define UAC_AS_GENERAL  1               // of a streaming interface
#define UAC_FORMAT_TYPE 2

#define UAC_TERMINAL_STREAMING 0x0101   // types of terminals

// Requests
#define UAC1_SET_CUR 0x01
#define UAC1_GET_CUR 0x81
#define UAC1_GET_MIN 0x82
#define UAC1_GET_MAX 0x83
#define UAC1_GET_RES 0x84
#define UAC2_CUR     0x01
#define UAC2_RANGE   0x02

#define UAC_IN  (USB_DIR_IN | USB_TYPE_CLASS)
#define UAC_OUT (USB_DIR_OUT | USB_TYPE_CLASS)

#define USB_AUDIO_MAX_INTERFACES 16
#define USB_AUDIO_MAX_RATES      24
#define USB_AUDIO_MAX_URBS       6
#define USB_AUDIO_SYNC_URBS      4

// One setting of a streaming interface
struct usb_audio_format {
    struct list_head node;
    u8 interface, alternate, protocol;
    u8 endpoint, attributes, sync_endpoint; // with the direction; 0 if there is no sync_endpoint
    u8 sync_interval, interval;             // as a power of 2
    u8 clock;                               // version 2: the unit
    bool set_rate;                          // version 1: the endpoint has a control for it
    int format;                             // SNDRV_PCM_FORMAT_*
    u32 bits, channels, frame_bytes, max_packet;
    bool continuous;                        // rates[0] to rates[1]
    u32 rates[USB_AUDIO_MAX_RATES], rate_count;
};

struct usb_audio;

struct usb_audio_urb {
    struct usb_audio_stream* stream;
    struct urb* urb;
    u32 frames;                             // for playing: that are in there
    bool busy;
};

// A direction of a PCM device. Everything about its transfers is protected by the lock of the
// PCM stream, which the functions at the end of transfers take, too.
struct usb_audio_stream {
    struct usb_audio* chip;
    struct snd_pcm_substream* substream;
    struct list_head formats;
    bool playback, used;

    const struct usb_audio_format* format;  // while it has parameters
    u32 rate;
    struct usb_audio_urb urbs[USB_AUDIO_MAX_URBS], sync[USB_AUDIO_SYNC_URBS];
    u32 urb_count, packets, buffer_bytes, next_urb;

    bool running, period_pending;
    snd_pcm_uframes_t position, period_position;    // in the buffer, since the last period
    u32 in_flight;                          // frames

    // How many frames the device wants in a packet, with 16 bits behind the point
    u32 nominal, wanted, phase;
    int feedback_shift;
    bool feedback_known;
};

struct usb_audio {
    struct usb_device* udev;
    struct usb_interface* control;
    struct usb_interface* interfaces[USB_AUDIO_MAX_INTERFACES];     // for streams
    u32 interface_count;
    struct snd_card* card;
    u8 protocol;
    mutex_t mutex;                          // settings of the device
    struct usb_audio_stream* streams;
    u32 stream_count;

    struct list_head mixer;                 // struct usb_mixer_control
    struct urb* status_urb;                 // tells about buttons on the device
    u8* status_buffer;
    struct work_struct status_work;
    u32 changed[8];                         // units, as bits
};

extern struct usb_driver usb_audio_driver;

// Finds the next descriptor of a kind, after `after` or from the start
const u8* usb_audio_find(const u8* extra, int length, const u8* after, u8 type, u8 subtype);
const u8* usb_audio_find_unit(struct usb_audio* chip, u8 id);

int usb_audio_get(struct usb_audio* chip, u8 request, u16 value, u16 index, void* data, u16 size);
int usb_audio_set(struct usb_audio* chip, u8 request, u16 value, u16 index, const void* data, u16 size);

int usb_audio_add_streams(struct usb_audio* chip);
void usb_audio_free_streams(struct usb_audio* chip);

int usb_mixer_create(struct usb_audio* chip);
void usb_mixer_start(struct usb_audio* chip);
void usb_mixer_stop(struct usb_audio* chip);
void usb_mixer_free(struct usb_audio* chip);

static inline u32 uac_u16(const u8* p) { return p[0] | p[1] << 8; }
static inline u32 uac_u24(const u8* p) { return uac_u16(p) | p[2] << 16; }
static inline u32 uac_u32(const u8* p) { return uac_u24(p) | (u32)p[3] << 24; }

#endif // _USB_AUDIO_H

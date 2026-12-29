#include "usb_audio.h"

#include <nucleus/errno.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/init.h>
#include <nucleus/mem/slab.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>

// Finds the interfaces of a sound card, and puts streams and mixer together

#define REQUEST_MS 1000

const u8* usb_audio_find(const u8* extra, int length, const u8* after, u8 type, u8 subtype) {
    const u8* end = extra + length;
    const u8* p = after ? after + after[0] : extra;

    for (; p && p + 2 <= end && p[0] >= 2 && p + p[0] <= end; p += p[0]) {
        if (p[0] >= 3 && p[1] == type && p[2] == subtype) return p;
    }

    return NULL;
}

const u8* usb_audio_find_unit(struct usb_audio* chip, u8 id) {
    const struct usb_host_interface* alt = &chip->control->altsetting[0];
    const u8* end = alt->extra + alt->extralen;

    for (const u8* p = alt->extra; p && p + 2 <= end && p[0] >= 2 && p + p[0] <= end; p += p[0]) {
        if (p[0] >= 5 && p[1] == UAC_CS_INTERFACE && p[2] != UAC_HEADER && p[3] == id) return p;
    }

    return NULL;
}

// Requests to units of the control interface
int usb_audio_get(struct usb_audio* chip, u8 request, u16 value, u16 index, void* data, u16 size) {
    return usb_control_msg(chip->udev, usb_rcvctrlpipe(chip->udev, 0), request, UAC_IN | USB_RECIP_INTERFACE, value,
                           index | chip->control->altsetting[0].desc.bInterfaceNumber, data, size, REQUEST_MS);
}

int usb_audio_set(struct usb_audio* chip, u8 request, u16 value, u16 index, const void* data, u16 size) {
    return usb_control_msg(chip->udev, usb_sndctrlpipe(chip->udev, 0), request, UAC_OUT | USB_RECIP_INTERFACE, value,
                           index | chip->control->altsetting[0].desc.bInterfaceNumber, (void*)data, size, REQUEST_MS);
}

static int claim(struct usb_audio* chip, u32 number) {
    struct usb_interface* intf = usb_ifnum_to_if(chip->udev, number);

    if (!intf || intf == chip->control || chip->interface_count == USB_AUDIO_MAX_INTERFACES) return 0;

    const struct usb_interface_descriptor* desc = &intf->altsetting[0].desc;

    // Others are for MIDI
    if (desc->bInterfaceClass != USB_CLASS_AUDIO || desc->bInterfaceSubClass != USB_SUBCLASS_AUDIOSTREAMING) return 0;

    int error = usb_driver_claim_interface(&usb_audio_driver, intf, chip);

    if (!error)
        chip->interfaces[chip->interface_count++] = intf;

    return error;
}

// The streams that belong to the control interface: version 1 has a list, and in version 2,
// they come right behind it.
static int claim_interfaces(struct usb_audio* chip) {
    const struct usb_host_interface* alt = &chip->control->altsetting[0];
    const u8* header = usb_audio_find(alt->extra, alt->extralen, NULL, UAC_CS_INTERFACE, UAC_HEADER);

    if (!header) return -ENODEV;

    if (chip->protocol == UAC1) {
        for (int i = 8; i < header[0] && header[0] >= 8 && i < 8 + header[7]; i++) {
            int error = claim(chip, header[i]);

            if (error) return error;
        }

        return 0;
    }

    for (u32 number = alt->desc.bInterfaceNumber + 1; number < 256; number++) {
        struct usb_interface* intf = usb_ifnum_to_if(chip->udev, number);

        if (!intf || intf->altsetting[0].desc.bInterfaceClass != USB_CLASS_AUDIO ||
            intf->altsetting[0].desc.bInterfaceSubClass == USB_SUBCLASS_AUDIOCONTROL)
            break;

        int error = claim(chip, number);

        if (error) return error;
    }

    return 0;
}

// All but the one that is being removed right now
static void release_interfaces(struct usb_audio* chip, struct usb_interface* current) {
    for (u32 i = 0; i < chip->interface_count; i++) {
        usb_set_intfdata(chip->interfaces[i], NULL);

        if (chip->interfaces[i] != current)
            usb_driver_release_interface(&usb_audio_driver, chip->interfaces[i]);
    }
}

// Files in /proc/asound/cardN ----------------------------------------------------------------------

static void show_formats(struct seq_file* m, const struct usb_audio_stream* stream) {
    static const cstr kinds[] = { "NONE", "ASYNC", "ADAPTIVE", "SYNC" };
    const struct usb_audio_format* format;

    seq_printf(m, "\n%s:\n", stream->playback ? "Playback" : "Capture");

    list_for_each_entry(format, &stream->formats, node) {
        seq_printf(m, "  Interface %u\n    Altset %u\n    Format: %s\n    Channels: %u\n", format->interface,
                   format->alternate, snd_pcm_format_name(format->format), format->channels);
        seq_printf(m, "    Endpoint: 0x%02x (%u %s) (%s)\n    Rates: ", format->endpoint, format->endpoint & 0xF,
                   format->endpoint & USB_DIR_IN ? "IN" : "OUT", kinds[format->attributes >> 2 & 3]);

        for (u32 i = 0; i < format->rate_count; i++)
            seq_printf(m, "%s%u", i ? format->continuous ? " - " : ", " : "", format->rates[i]);

        seq_printf(m, "%s\n    Bits: %u\n", format->continuous ? " (continuous)" : "", format->bits);

        if (format->sync_endpoint)
            seq_printf(m, "    Sync Endpoint: 0x%02x (%u IN)\n", format->sync_endpoint, format->sync_endpoint & 0xF);
    }
}

static void stream_show(struct seq_file* m, void* data) {
    struct usb_audio_stream* streams = data;

    seq_printf(m, "%s : USB Audio\n", streams->chip->card->longname);

    for (int i = 0; i < 2; i++) {
        if (streams[i].used)
            show_formats(m, &streams[i]);
    }
}

static void id_show(struct seq_file* m, void* data) {
    struct usb_audio* chip = data;

    seq_printf(m, "%04x:%04x\n", chip->udev->descriptor.idVendor, chip->udev->descriptor.idProduct);
}

static void add_files(struct usb_audio* chip) {
    char name[16];

    for (u32 i = 0; i < chip->stream_count; i += 2) {
        snprintf(name, sizeof(name), "stream%u", i / 2);
        proc_create_single_data(name, 0444, chip->card->proc, stream_show, &chip->streams[i]);
    }

    proc_create_single_data("usbid", 0444, chip->card->proc, id_show, chip);
}

// The card ------------------------------------------------------------------------------------------------

static void set_names(struct usb_audio* chip) {
    struct snd_card* card = chip->card;
    struct usb_device* udev = chip->udev;
    char path[48];

    strcpy(card->driver, "USB-Audio");
    strcpy(card->mixername, "USB Mixer");
    snprintf(card->components, sizeof(card->components), "USB%04x:%04x", udev->descriptor.idVendor,
             udev->descriptor.idProduct);

    if (udev->product)
        snprintf(card->shortname, sizeof(card->shortname), "%s", udev->product);
    else
        snprintf(card->shortname, sizeof(card->shortname), "USB Device 0x%04x:0x%04x", udev->descriptor.idVendor,
                 udev->descriptor.idProduct);

    usb_make_path(udev, path, sizeof(path));
    snprintf(card->longname, sizeof(card->longname), "%s%s%s at %s, %s speed",
             udev->manufacturer ? udev->manufacturer : "", udev->manufacturer ? " " : "", card->shortname, path,
             udev->speed == USB_SPEED_FULL ? "full" : udev->speed == USB_SPEED_HIGH ? "high" : "super");
}

static void free_chip(struct snd_card* card) {
    struct usb_audio* chip = card->private_data;

    usb_audio_free_streams(chip);
    usb_mixer_free(chip);
    usb_put_dev(chip->udev);
}

static int usb_audio_probe(struct usb_interface* intf, const struct usb_device_id* id) {
    struct usb_device* udev = interface_to_usbdev(intf);
    u8 protocol = intf->altsetting[0].desc.bInterfaceProtocol;
    struct snd_card* card;

    (void)id;

    if (protocol != UAC1 && protocol != UAC2) {
        pr_info("usb-audio %s: version %x of the audio class is not supported\n", udev->dev.name, protocol >> 4);
        return -ENODEV;
    }

    int error = snd_card_new(&intf->dev, -1, NULL, sizeof(struct usb_audio), &card);

    if (error) return error;

    struct usb_audio* chip = card->private_data;

    chip->card = card;
    chip->udev = usb_get_dev(udev);
    chip->control = intf;
    chip->protocol = protocol;
    mutex_init(&chip->mutex);
    INIT_LIST_HEAD(&chip->mixer);
    card->private_free = free_chip;
    set_names(chip);
    error = claim_interfaces(chip);

    if (!error)
        error = usb_audio_add_streams(chip);
    if (!error)
        error = usb_mixer_create(chip);
    if (!error)
        error = snd_card_register(card);

    if (error) {
        release_interfaces(chip, NULL);
        snd_card_free(card);
        return error;
    }

    add_files(chip);
    usb_set_intfdata(intf, chip);
    usb_mixer_start(chip);

    return 0;
}

// Called for each interface, and the first one ends all
static void usb_audio_disconnect(struct usb_interface* intf) {
    struct usb_audio* chip = usb_get_intfdata(intf);

    if (!chip) return;

    struct snd_card* card = chip->card;

    usb_set_intfdata(chip->control, NULL);
    snd_card_disconnect(card);
    usb_mixer_stop(chip);

    struct usb_interface* control = chip->control;

    release_interfaces(chip, intf);

    if (control != intf)
        usb_driver_release_interface(&usb_audio_driver, control);

    snd_card_free_when_closed(card);
}

static const struct usb_device_id usb_audio_ids[] = {
    { .match_flags = USB_DEVICE_ID_MATCH_INT_CLASS | USB_DEVICE_ID_MATCH_INT_SUBCLASS,
      .bInterfaceClass = USB_CLASS_AUDIO, .bInterfaceSubClass = USB_SUBCLASS_AUDIOCONTROL },
    { .match_flags = 0 },
};

struct usb_driver usb_audio_driver = {
    .name = "snd-usb-audio", .probe = usb_audio_probe, .disconnect = usb_audio_disconnect, .id_table = usb_audio_ids,
};

static int usb_audio_init(void) {
    return usb_register(&usb_audio_driver);
}

device_initcall(usb_audio_init);

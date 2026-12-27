#include <nucleus/mem/slab.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include "internal.h"

// Reads the descriptors of a device. They come from outside, so nothing in them can be
// trusted.

int usb_get_device_descriptor(struct usb_device* dev, struct usb_device_descriptor* out) {
    struct usb_device_descriptor* desc = kmalloc(sizeof(*desc));
    if (!desc) return -ENOMEM;

    int result = usb_get_descriptor(dev, USB_DT_DEVICE, 0, desc, sizeof(*desc));

    if (result == (int)sizeof(*desc))
        *out = *desc;
    else if (result >= 0)
        result = -EMSGSIZE;

    kfree(desc);

    return result;
}

const void* usb_find_descriptor(const u8* buffer, int size, u8 type) {
    while (size >= 2 && buffer[0] >= 2 && buffer[0] <= size) {
        if (buffer[1] == type) return buffer;

        size -= buffer[0];
        buffer += buffer[0];
    }

    return NULL;
}

// The bytes up to the next descriptor of one of two types
static int skip_to(const u8* buffer, int size, u8 type1, u8 type2) {
    int done = 0;

    while (size - done >= 2 && buffer[done] >= 2 && buffer[done] <= size - done) {
        if (buffer[done + 1] == type1 || buffer[done + 1] == type2) return done;

        done += buffer[done];
    }

    return size;
}

// Corrects values that a controller could stumble over
static bool check_endpoint(struct usb_device* dev, struct usb_host_interface* alt,
                           struct usb_endpoint_descriptor* desc) {
    static const u16 bulk_sizes[] = { 0, 8, 64, 512, 512, 1024, 1024 };
    static const u16 int_sizes[] = { 0, 8, 64, 1024, 1024, 1024, 1024 };
    static const u16 iso_sizes[] = { 0, 0, 1023, 1024, 1024, 1024, 1024 };
    cstr name = dev->dev.name;

    if (!usb_endpoint_num(desc) || (desc->bEndpointAddress & 0x70)) return false;

    for (int i = 0; i < alt->desc.bNumEndpoints; i++) {
        if (alt->endpoint[i].desc.bEndpointAddress == desc->bEndpointAddress) {
            pr_warn("usb %s: endpoint 0x%02x appears twice\n", name, desc->bEndpointAddress);
            return false;
        }
    }

    int limit = usb_endpoint_xfer_bulk(desc) ? bulk_sizes[dev->speed] : usb_endpoint_xfer_int(desc)
              ? int_sizes[dev->speed] : usb_endpoint_xfer_isoc(desc) ? iso_sizes[dev->speed] : 64;

    if (usb_endpoint_maxp(desc) > limit) {
        pr_warn("usb %s: endpoint 0x%02x has packets of %d bytes, using %d\n", name, desc->bEndpointAddress,
                usb_endpoint_maxp(desc), limit);
        desc->wMaxPacketSize = (desc->wMaxPacketSize & ~0x7FF) | limit;
    }

    // Only fast periodic endpoints can have several packets at a time
    if (dev->speed != USB_SPEED_HIGH || usb_endpoint_xfer_bulk(desc) || usb_endpoint_xfer_control(desc) ||
        usb_endpoint_maxp_mult(desc) > 3)
        desc->wMaxPacketSize &= 0x7FF;

    if (usb_endpoint_xfer_int(desc) || usb_endpoint_xfer_isoc(desc)) {
        bool power = dev->speed >= USB_SPEED_HIGH || usb_endpoint_xfer_isoc(desc);

        // For keyboards, 32 ms
        if (!desc->bInterval || (power && desc->bInterval > 16))
            desc->bInterval = dev->speed >= USB_SPEED_HIGH ? 9 : power ? 6 : 32;
    }

    return true;
}

static int parse_endpoint(struct usb_device* dev, struct usb_host_interface* alt, int wanted, const u8* buffer,
                          int size) {
    int length = buffer[0];
    int rest = skip_to(buffer + length, size - length, USB_DT_ENDPOINT, USB_DT_INTERFACE);
    struct usb_host_endpoint* ep = &alt->endpoint[alt->desc.bNumEndpoints];
    int copied = length < (int)sizeof(ep->desc) ? length : (int)sizeof(ep->desc);

    if (length < USB_DT_ENDPOINT_SIZE || alt->desc.bNumEndpoints >= wanted) return length + rest;

    memcpy(&ep->desc, buffer, copied);

    if (!check_endpoint(dev, alt, &ep->desc)) {
        memset(&ep->desc, 0, sizeof(ep->desc));
        return length + rest;
    }

    INIT_LIST_HEAD(&ep->urb_list);
    ep->extra = buffer + length;
    ep->extralen = rest;

    if (dev->speed >= USB_SPEED_SUPER) {
        const struct usb_ss_ep_comp_descriptor* comp =
            usb_find_descriptor(ep->extra, ep->extralen, USB_DT_SS_ENDPOINT_COMP);

        if (comp && comp->bLength >= USB_DT_SS_EP_COMP_SIZE)
            ep->ss_ep_comp = *comp;
        else
            ep->ss_ep_comp = (struct usb_ss_ep_comp_descriptor) {
                .bLength = USB_DT_SS_EP_COMP_SIZE, .bDescriptorType = USB_DT_SS_ENDPOINT_COMP,
                .wBytesPerInterval = usb_endpoint_maxp(&ep->desc),
            };

        if (ep->ss_ep_comp.bMaxBurst > 15)
            ep->ss_ep_comp.bMaxBurst = 15;
    }

    alt->desc.bNumEndpoints++;

    return length + rest;
}

static int parse_interface(struct usb_device* dev, struct usb_host_config* config, const u8* numbers, const u8* buffer,
                           int size) {
    const struct usb_interface_descriptor* desc = (const void*)buffer;
    int done = buffer[0];
    struct usb_interface_cache* cache = NULL;

    for (int i = 0; i < config->desc.bNumInterfaces; i++) {
        if (buffer[0] >= USB_DT_INTERFACE_SIZE && numbers[i] == desc->bInterfaceNumber)
            cache = &config->intf_cache[i];
    }

    if (!cache) return done + skip_to(buffer + done, size - done, USB_DT_INTERFACE, USB_DT_INTERFACE);

    struct usb_host_interface* alt = &cache->altsetting[cache->num_altsetting++];
    int wanted = desc->bNumEndpoints < USB_MAXENDPOINTS ? desc->bNumEndpoints : USB_MAXENDPOINTS;

    alt->desc = *desc;
    alt->desc.bNumEndpoints = 0;
    alt->extra = buffer + done;
    alt->extralen = skip_to(buffer + done, size - done, USB_DT_ENDPOINT, USB_DT_INTERFACE);
    done += alt->extralen;

    if (wanted) {
        alt->endpoint = kcalloc(wanted, sizeof(*alt->endpoint));
        if (!alt->endpoint) return -ENOMEM;
    }

    while (size - done >= 2 && buffer[done + 1] == USB_DT_ENDPOINT)
        done += parse_endpoint(dev, alt, wanted, buffer + done, size - done);

    return done;
}

static int parse_configuration(struct usb_device* dev, struct usb_host_config* config, const u8* buffer, int size) {
    u8 numbers[USB_MAXINTERFACES], settings[USB_MAXINTERFACES];
    int count = 0;

    config->desc = *(const struct usb_config_descriptor*)buffer;

    // First count, for the memory. Interfaces need not be in order.
    for (int at = 0; size - at >= 2 && buffer[at] >= 2 && buffer[at] <= size - at; at += buffer[at]) {
        const struct usb_interface_descriptor* desc = (const void*)(buffer + at);
        int i = 0;

        if (desc->bDescriptorType != USB_DT_INTERFACE || desc->bLength < USB_DT_INTERFACE_SIZE) continue;

        while (i < count && numbers[i] != desc->bInterfaceNumber)
            i++;

        if (i == count) {
            if (count == USB_MAXINTERFACES) continue;

            numbers[count] = desc->bInterfaceNumber;
            settings[count++] = 0;
        }

        if (settings[i] < USB_MAXALTSETTING)
            settings[i]++;
        else
            return -EINVAL;
    }

    if (count != config->desc.bNumInterfaces)
        pr_warn("usb %s: configuration %d has %d interfaces, not %d\n", dev->dev.name,
                config->desc.bConfigurationValue, count, config->desc.bNumInterfaces);

    config->desc.bNumInterfaces = count;

    for (int i = 0; i < count; i++) {
        config->intf_cache[i].altsetting = kcalloc(settings[i], sizeof(struct usb_host_interface));
        if (!config->intf_cache[i].altsetting) return -ENOMEM;
    }

    int at = buffer[0];

    config->extra = buffer + at;
    config->extralen = skip_to(buffer + at, size - at, USB_DT_INTERFACE, USB_DT_INTERFACE);
    at += config->extralen;

    while (size - at >= 2) {
        int length = parse_interface(dev, config, numbers, buffer + at, size - at);
        if (length < 0) return length;

        at += length;
    }

    return 0;
}

int usb_get_configurations(struct usb_device* dev) {
    int count = dev->descriptor.bNumConfigurations;

    if (count > USB_MAXCONFIG)
        count = dev->descriptor.bNumConfigurations = USB_MAXCONFIG;
    if (!count) return -EINVAL;

    dev->config = kcalloc(count, sizeof(*dev->config));
    dev->rawdescriptors = kcalloc(count, sizeof(*dev->rawdescriptors));
    if (!dev->config || !dev->rawdescriptors) return -ENOMEM;

    for (int i = 0; i < count; i++) {
        struct usb_config_descriptor head;
        int result = usb_get_descriptor(dev, USB_DT_CONFIG, i, &head, sizeof(head));

        if (result < (int)sizeof(head) || head.bLength < USB_DT_CONFIG_SIZE || head.wTotalLength < sizeof(head)) {
            pr_err("usb %s: cannot read configuration %d (%d)\n", dev->dev.name, i, result);

            // The others may be good
            if (result == -EPIPE && i) {
                dev->descriptor.bNumConfigurations = i;
                break;
            }

            return result < 0 ? result : -EINVAL;
        }

        u8* raw = kmalloc(head.wTotalLength);
        if (!raw) return -ENOMEM;

        dev->rawdescriptors[i] = raw;
        result = usb_get_descriptor(dev, USB_DT_CONFIG, i, raw, head.wTotalLength);

        if (result < (int)sizeof(head) || raw[0] < USB_DT_CONFIG_SIZE || raw[0] > result)
            return result < 0 ? result : -EINVAL;

        // Not more than was allocated and received
        ((struct usb_config_descriptor*)raw)->wTotalLength = result;
        result = parse_configuration(dev, &dev->config[i], raw, result);
        if (result < 0) return result;
    }

    return 0;
}

void usb_destroy_configurations(struct usb_device* dev) {
    for (int i = 0; i < USB_MAXCONFIG && i < dev->descriptor.bNumConfigurations; i++) {
        if (dev->rawdescriptors)
            kfree(dev->rawdescriptors[i]);
        if (!dev->config) continue;

        struct usb_host_config* config = &dev->config[i];

        for (int j = 0; j < USB_MAXINTERFACES; j++) {
            struct usb_interface_cache* cache = &config->intf_cache[j];

            for (u32 k = 0; k < cache->num_altsetting; k++) {
                kfree(cache->altsetting[k].endpoint);
                kfree(cache->altsetting[k].string);
            }

            kfree(cache->altsetting);
        }

        kfree(config->string);
    }

    kfree(dev->config);
    kfree(dev->rawdescriptors);
    dev->config = NULL;
    dev->rawdescriptors = NULL;
}

void usb_release_interface(struct device* dev) {
    kfree(to_usb_interface(dev));
}

#include <nucleus/mem/slab.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include "internal.h"

// Transfers that wait for their end, the standard requests, and configurations

struct waiter {
    struct completion done;
    int status;
};

static void wake_waiter(struct urb* urb) {
    struct waiter* waiter = urb->context;

    waiter->status = urb->status;
    complete(&waiter->done);
}

static int submit_and_wait(struct urb* urb, int timeout, int* actual) {
    struct waiter waiter;

    init_completion(&waiter.done);
    urb->context = &waiter;

    int result = usb_submit_urb(urb);

    if (!result) {
        if (!timeout) {
            wait_for_completion(&waiter.done);
            result = waiter.status;
        } else if (wait_for_completion_timeout(&waiter.done, timeout)) {
            result = waiter.status;
        } else {
            usb_kill_urb(urb);
            // It may have come to its end just now
            result = waiter.status == -ENOENT ? -ETIMEDOUT : waiter.status;
        }
    }

    if (actual)
        *actual = urb->actual_length;

    usb_free_urb(urb);

    return result;
}

int usb_control_msg(struct usb_device* dev, u32 pipe, u8 request, u8 type, u16 value, u16 index, void* data,
                    u16 size, int timeout) {
    struct usb_ctrlrequest* setup = kmalloc(sizeof(*setup));
    struct urb* urb = usb_alloc_urb(0);
    int actual = 0;
    int result = -ENOMEM;

    if (setup && urb) {
        *setup = (struct usb_ctrlrequest) { type, request, value, index, size };
        usb_fill_control_urb(urb, dev, pipe, (u8*)setup, data, size, wake_waiter, NULL);
        result = submit_and_wait(urb, timeout, &actual);
    } else {
        usb_free_urb(urb);
    }

    kfree(setup);

    return result < 0 ? result : actual;
}

int usb_bulk_msg(struct usb_device* dev, u32 pipe, void* data, int length, int* actual, int timeout) {
    struct usb_host_endpoint* ep = usb_pipe_endpoint(dev, pipe);

    if (!ep || length < 0) return -EINVAL;

    struct urb* urb = usb_alloc_urb(0);
    if (!urb) return -ENOMEM;

    if (usb_endpoint_xfer_int(&ep->desc)) {
        pipe = (pipe & ~(3U << 30)) | (u32)PIPE_INTERRUPT << 30;
        usb_fill_int_urb(urb, dev, pipe, data, length, wake_waiter, NULL, ep->desc.bInterval);
    } else {
        usb_fill_bulk_urb(urb, dev, pipe, data, length, wake_waiter, NULL);
    }

    return submit_and_wait(urb, timeout, actual);
}

int usb_interrupt_msg(struct usb_device* dev, u32 pipe, void* data, int length, int* actual, int timeout) {
    return usb_bulk_msg(dev, pipe, data, length, actual, timeout);
}

// Requests ----------------------------------------------------------------------------

// Some devices need several attempts
int usb_get_descriptor(struct usb_device* dev, u8 type, u8 index, void* buf, int size) {
    int result = -EINVAL;

    memset(buf, 0, size);

    for (int i = 0; i < 3; i++) {
        result = usb_control_msg(dev, usb_rcvctrlpipe(dev, 0), USB_REQ_GET_DESCRIPTOR, USB_DIR_IN, type << 8 | index, 0,
                                 buf, size, USB_CTRL_GET_TIMEOUT);

        if (result <= 0 && result != -ETIMEDOUT) continue;

        if (result > 1 && ((u8*)buf)[1] != type) {
            result = -ENODATA;
            continue;
        }

        break;
    }

    return result;
}

int usb_get_status(struct usb_device* dev, int recipient, int target, u16* status) {
    u16 data;
    int result = usb_control_msg(dev, usb_rcvctrlpipe(dev, 0), USB_REQ_GET_STATUS, USB_DIR_IN | recipient, 0, target,
                                 &data, sizeof(data), USB_CTRL_GET_TIMEOUT);

    if (result != 2) return result < 0 ? result : -EIO;

    *status = data;

    return 0;
}

static int get_string(struct usb_device* dev, int language, int index, u8* buf) {
    int result = -EPIPE;

    // First all of it, and then what the device says it has
    for (int size = 255; size; size = size == 255 ? 2 : 0) {
        result = usb_control_msg(dev, usb_rcvctrlpipe(dev, 0), USB_REQ_GET_DESCRIPTOR, USB_DIR_IN,
                                 USB_DT_STRING << 8 | index, language, buf, size, USB_CTRL_GET_TIMEOUT);

        if (size == 2 && result == 2 && buf[1] == USB_DT_STRING && buf[0] > 2)
            result = usb_control_msg(dev, usb_rcvctrlpipe(dev, 0), USB_REQ_GET_DESCRIPTOR, USB_DIR_IN,
                                     USB_DT_STRING << 8 | index, language, buf, buf[0], USB_CTRL_GET_TIMEOUT);

        if (result >= 2 && buf[1] == USB_DT_STRING) return buf[0] < result ? buf[0] : result;
        if (result == -ENODEV || result == -ESHUTDOWN) break;
    }

    return result < 0 ? result : -EINVAL;
}

static usize put_utf8(char* out, u32 c) {
    if (c < 0x80) {
        out[0] = c;
        return 1;
    }

    if (c < 0x800) {
        out[0] = 0xC0 | c >> 6;
        out[1] = 0x80 | (c & 0x3F);
        return 2;
    }

    if (c < 0x10000) {
        out[0] = 0xE0 | c >> 12;
        out[1] = 0x80 | (c >> 6 & 0x3F);
        out[2] = 0x80 | (c & 0x3F);
        return 3;
    }

    out[0] = 0xF0 | c >> 18;
    out[1] = 0x80 | (c >> 12 & 0x3F);
    out[2] = 0x80 | (c >> 6 & 0x3F);
    out[3] = 0x80 | (c & 0x3F);

    return 4;
}

int usb_string(struct usb_device* dev, int index, char* buf, usize size) {
    if (dev->state < USB_STATE_ADDRESS) return -EHOSTUNREACH;
    if (!buf || !size || !index) return -EINVAL;

    u8* data = kmalloc(256);
    if (!data) return -ENOMEM;

    buf[0] = 0;

    // String 0 is a list of languages. Without it, US English is the best guess.
    if (!dev->have_langid) {
        int length = get_string(dev, 0, 0, data);

        dev->string_langid = length >= 4 ? data[2] | data[3] << 8 : length < 0 && length != -EPIPE ? -1 : 0x0409;
        dev->have_langid = true;
    }

    int length = dev->string_langid < 0 ? -EPIPE : get_string(dev, dev->string_langid, index, data);
    usize done = 0;

    for (int i = 2; i + 1 < length; i += 2) {
        u32 c = data[i] | data[i + 1] << 8;
        char bytes[4];

        if (c >= 0xD800 && c < 0xDC00 && i + 3 < length) {
            u32 low = data[i + 2] | data[i + 3] << 8;

            if (low >= 0xDC00 && low < 0xE000) {
                c = 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00);
                i += 2;
            }
        }

        if (!c) break;

        // Control characters could confuse those who show the text
        usize count = put_utf8(bytes, c < 0x20 || c == 0x7F ? '?' : c);

        if (done + count >= size) break;

        memcpy(buf + done, bytes, count);
        done += count;
    }

    buf[done] = 0;
    kfree(data);

    return length < 0 ? length : (int)done;
}

char* usb_cache_string(struct usb_device* dev, int index) {
    if (!index) return NULL;

    char* buf = kmalloc(384);
    char* result = NULL;

    if (buf && usb_string(dev, index, buf, 384) > 0)
        result = kstrdup(buf);

    kfree(buf);

    return result;
}

// Endpoints ----------------------------------------------------------------------------

void usb_reset_endpoint(struct usb_device* dev, u8 address) {
    struct usb_host_endpoint* ep = (address & USB_DIR_IN ? dev->ep_in : dev->ep_out)[address & 15];

    if (ep)
        usb_hcd_reset_endpoint(dev, ep);
}

int usb_clear_halt(struct usb_device* dev, u32 pipe) {
    u8 address = usb_pipeendpoint(pipe) | usb_pipein(pipe);
    int result = usb_control_msg(dev, usb_sndctrlpipe(dev, 0), USB_REQ_CLEAR_FEATURE, USB_RECIP_ENDPOINT,
                                 USB_ENDPOINT_HALT, address, NULL, 0, USB_CTRL_SET_TIMEOUT);

    if (result < 0) return result;

    usb_reset_endpoint(dev, address);

    return 0;
}

void usb_enable_endpoint(struct usb_device* dev, struct usb_host_endpoint* ep, bool reset) {
    int number = usb_endpoint_num(&ep->desc);
    bool control = usb_endpoint_xfer_control(&ep->desc);

    if (reset)
        usb_hcd_reset_endpoint(dev, ep);
    if (usb_endpoint_dir_in(&ep->desc) || control)
        dev->ep_in[number] = ep;
    if (!usb_endpoint_dir_in(&ep->desc) || control)
        dev->ep_out[number] = ep;

    __atomic_store_n(&ep->enabled, true, __ATOMIC_RELEASE);
}

// With `reset`, the controller forgets the endpoint; otherwise it only stops the URBs
void usb_disable_endpoint(struct usb_device* dev, u8 address, bool reset) {
    int number = address & 15;
    struct usb_host_endpoint** table = address & USB_DIR_IN ? dev->ep_in : dev->ep_out;
    struct usb_host_endpoint* ep = table[number];

    if (!ep) return;

    if (reset) {
        table[number] = NULL;

        // Control endpoints have both directions
        if (usb_endpoint_xfer_control(&ep->desc))
            dev->ep_in[number] = dev->ep_out[number] = NULL;
    }

    __atomic_store_n(&ep->enabled, false, __ATOMIC_RELEASE);
    usb_hcd_flush_endpoint(dev, ep);

    if (reset)
        usb_hcd_disable_endpoint(dev, ep);
}

void usb_disable_interface(struct usb_device* dev, struct usb_interface* intf, bool reset) {
    for (int i = 0; i < intf->cur_altsetting->desc.bNumEndpoints; i++)
        usb_disable_endpoint(dev, intf->cur_altsetting->endpoint[i].desc.bEndpointAddress, reset);
}

void usb_enable_interface(struct usb_device* dev, struct usb_interface* intf, bool reset) {
    for (int i = 0; i < intf->cur_altsetting->desc.bNumEndpoints; i++)
        usb_enable_endpoint(dev, &intf->cur_altsetting->endpoint[i], reset);
}

// Takes the interfaces away, and stops everything. Endpoint 0 stays usable unless `ep0`
// is set.
void usb_disable_device(struct usb_device* dev, bool ep0) {
    struct usb_host_config* config = dev->actconfig;

    if (config) {
        for (int i = 0; i < config->desc.bNumInterfaces; i++) {
            struct usb_interface* intf = config->interface[i];

            if (!intf) continue;

            intf->unregistering = true;
            usb_remove_ep_devs(intf->cur_altsetting);
            get_device(&intf->dev);
            device_unregister(&intf->dev);
            config->interface[i] = NULL;
            put_device(&intf->dev);
        }

        dev->actconfig = NULL;

        if (dev->state == USB_STATE_CONFIGURED)
            usb_set_device_state(dev, USB_STATE_ADDRESS);
    }

    // The controller can only forget endpoints that are quiet, and that we still know
    for (int i = 1; i < 16; i++) {
        usb_disable_endpoint(dev, i, false);
        usb_disable_endpoint(dev, i | USB_DIR_IN, false);
    }

    if (config && dev->state != USB_STATE_NOTATTACHED)
        usb_hcd_alloc_bandwidth(dev, NULL, NULL, NULL);

    for (int i = ep0 ? 0 : 1; i < 16; i++) {
        usb_disable_endpoint(dev, i, true);
        usb_disable_endpoint(dev, i | USB_DIR_IN, true);
    }
}

// Interfaces ------------------------------------------------------------------------------

int usb_set_interface(struct usb_device* dev, int number, int alternate) {
    struct usb_interface* intf = usb_ifnum_to_if(dev, number);

    if (dev->state != USB_STATE_CONFIGURED) return -EHOSTUNREACH;
    if (!intf) return -EINVAL;
    if (intf->unregistering) return -ENODEV;

    struct usb_host_interface* alt = usb_altnum_to_altsetting(intf, alternate);
    if (!alt) return -EINVAL;

    // The controller needs quiet endpoints to change them
    usb_disable_interface(dev, intf, false);

    int result = usb_hcd_alloc_bandwidth(dev, NULL, intf->cur_altsetting, alt);
    bool allocated = result >= 0;

    if (allocated)
        result = usb_control_msg(dev, usb_sndctrlpipe(dev, 0), USB_REQ_SET_INTERFACE, USB_RECIP_INTERFACE, alternate,
                                 number, NULL, 0, USB_CTRL_SET_TIMEOUT);

    // Devices with only one setting may refuse
    bool manual = result == -EPIPE && intf->num_altsetting == 1;

    if (result < 0 && !manual) {
        if (allocated)
            usb_hcd_alloc_bandwidth(dev, NULL, alt, intf->cur_altsetting);

        usb_enable_interface(dev, intf, false);
        return result;
    }

    usb_remove_ep_devs(intf->cur_altsetting);
    usb_disable_interface(dev, intf, true);
    intf->cur_altsetting = alt;

    if (manual) {
        for (int i = 0; i < alt->desc.bNumEndpoints; i++) {
            u8 address = alt->endpoint[i].desc.bEndpointAddress;

            usb_control_msg(dev, usb_sndctrlpipe(dev, 0), USB_REQ_CLEAR_FEATURE, USB_RECIP_ENDPOINT, USB_ENDPOINT_HALT,
                            address, NULL, 0, USB_CTRL_SET_TIMEOUT);
        }
    }

    usb_enable_interface(dev, intf, true);
    usb_create_ep_devs(&intf->dev, alt);

    return 0;
}

// Configurations -----------------------------------------------------------------------------

// Nearly all devices have one. Otherwise take the first that is not for a class of
// its vendor only.
int usb_choose_configuration(struct usb_device* dev) {
    struct usb_host_config* best = NULL;

    for (int i = 0; i < dev->descriptor.bNumConfigurations; i++) {
        struct usb_host_config* config = &dev->config[i];

        if (!config->desc.bLength) continue;

        struct usb_host_interface* first = config->desc.bNumInterfaces && config->intf_cache[0].num_altsetting
                                         ? config->intf_cache[0].altsetting : NULL;

        if (!best) {
            best = config;
        } else if (dev->descriptor.bDeviceClass != USB_CLASS_VENDOR_SPEC && first &&
                   first->desc.bInterfaceClass != USB_CLASS_VENDOR_SPEC) {
            best = config;
            break;
        }
    }

    return best ? best->desc.bConfigurationValue : -1;
}

static struct usb_interface* make_interface(struct usb_device* dev, struct usb_host_config* config, int index) {
    struct usb_interface_cache* cache = &config->intf_cache[index];
    struct usb_interface* intf = kzalloc(sizeof(*intf));

    if (!intf) return NULL;

    intf->altsetting = cache->altsetting;
    intf->num_altsetting = cache->num_altsetting;
    intf->cur_altsetting = usb_altnum_to_altsetting(intf, 0);

    if (!intf->cur_altsetting)
        intf->cur_altsetting = &intf->altsetting[0];

    snprintf(intf->dev.name, sizeof(intf->dev.name), "%d-%s:%d.%d", dev->bus->busnum, dev->devpath,
             config->desc.bConfigurationValue, intf->cur_altsetting->desc.bInterfaceNumber);

    intf->dev.parent = &dev->dev;
    intf->dev.bus = &usb_bus_type;
    intf->dev.groups = usb_interface_groups;
    intf->dev.release = usb_release_interface;
    device_initialize(&intf->dev);

    return intf;
}

int usb_set_configuration(struct usb_device* dev, int value) {
    struct usb_host_config* config = NULL;

    if (dev->state < USB_STATE_ADDRESS) return -ENODEV;

    for (int i = 0; value > 0 && i < dev->descriptor.bNumConfigurations; i++) {
        if (dev->config[i].desc.bLength && dev->config[i].desc.bConfigurationValue == value)
            config = &dev->config[i];
    }

    if (value > 0 && !config) return -EINVAL;

    usb_disable_device(dev, false);

    int result = usb_hcd_alloc_bandwidth(dev, config, NULL, NULL);

    if (result < 0) {
        pr_warn("usb %s: not enough bandwidth for configuration %d\n", dev->dev.name, value);
        return result;
    }

    result = usb_control_msg(dev, usb_sndctrlpipe(dev, 0), USB_REQ_SET_CONFIGURATION, 0, value > 0 ? value : 0, 0, NULL,
                             0, USB_CTRL_SET_TIMEOUT);

    if (result < 0) {
        usb_hcd_drop_configuration(dev, config);
        return result;
    }

    if (!config) return 0;

    dev->actconfig = config;
    usb_set_device_state(dev, USB_STATE_CONFIGURED);

    if (!config->string)
        config->string = usb_cache_string(dev, config->desc.iConfiguration);

    // All of them exist before the first driver starts, as it may need several
    for (int i = 0; i < config->desc.bNumInterfaces; i++) {
        config->interface[i] = make_interface(dev, config, i);
        if (!config->interface[i]) continue;

        struct usb_host_interface* alt = config->interface[i]->cur_altsetting;

        if (!alt->string)
            alt->string = usb_cache_string(dev, alt->desc.iInterface);

        usb_enable_interface(dev, config->interface[i], true);
    }

    for (int i = 0; i < config->desc.bNumInterfaces; i++) {
        struct usb_interface* intf = config->interface[i];

        if (!intf) continue;

        result = device_add(&intf->dev);

        if (result) {
            pr_warn("usb %s: cannot add interface %d (%d)\n", dev->dev.name, i, result);
            config->interface[i] = NULL;
            intf->dev.parent = NULL;
            put_device(&intf->dev);
            continue;
        }

        usb_create_ep_devs(&intf->dev, intf->cur_altsetting);
    }

    return 0;
}

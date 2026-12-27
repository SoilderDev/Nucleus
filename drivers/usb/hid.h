#ifndef _USB_HID_H
#define _USB_HID_H

#include <nucleus/stdio.h>
#include <nucleus/usb/usb.h>

// What drivers for keyboards, mice and the like (human interface devices) share

#define HID_SUBCLASS_BOOT     1
#define HID_PROTOCOL_KEYBOARD 1
#define HID_PROTOCOL_MOUSE    2

#define HID_GET_REPORT   0x01
#define HID_SET_REPORT   0x09
#define HID_SET_IDLE     0x0A
#define HID_SET_PROTOCOL 0x0B
#define HID_OUTPUT_REPORT 2
#define HID_BOOT_PROTOCOL   0
#define HID_REPORT_PROTOCOL 1

#define HID_DT_HID    0x21
#define HID_DT_REPORT 0x22

static inline int hid_class_request(struct usb_device* dev, u8 request, u16 value, int number) {
    return usb_control_msg(dev, usb_sndctrlpipe(dev, 0), request, USB_TYPE_CLASS | USB_RECIP_INTERFACE, value, number,
                           NULL, 0, USB_CTRL_SET_TIMEOUT);
}

static inline void hid_set_name(struct usb_device* dev, cstr kind, char* name, usize size) {
    if (dev->manufacturer && dev->product)
        snprintf(name, size, "%s %s", dev->manufacturer, dev->product);
    else if (dev->product)
        snprintf(name, size, "%s", dev->product);
    else
        snprintf(name, size, "USB %s %04x:%04x", kind, dev->descriptor.idVendor, dev->descriptor.idProduct);
}

static inline void hid_set_phys(struct usb_device* dev, int number, char* phys, usize size) {
    int length = usb_make_path(dev, phys, size);

    if (length < (int)size)
        snprintf(phys + length, size - length, "/input%d", number);
}

#endif // _USB_HID_H

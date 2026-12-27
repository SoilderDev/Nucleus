#ifndef _USB_CH9_H
#define _USB_CH9_H

#include <nucleus/kernel.h>

// What the USB specifications define in chapter 9: requests and descriptors that
// are the same for all devices. All numbers are little-endian, as on x86.

#define USB_DIR_OUT 0
#define USB_DIR_IN  0x80

#define USB_TYPE_MASK     0x60
#define USB_TYPE_STANDARD 0x00
#define USB_TYPE_CLASS    0x20
#define USB_TYPE_VENDOR   0x40

#define USB_RECIP_MASK      0x1F
#define USB_RECIP_DEVICE    0
#define USB_RECIP_INTERFACE 1
#define USB_RECIP_ENDPOINT  2
#define USB_RECIP_OTHER     3

#define USB_REQ_GET_STATUS        0x00
#define USB_REQ_CLEAR_FEATURE     0x01
#define USB_REQ_SET_FEATURE       0x03
#define USB_REQ_SET_ADDRESS       0x05
#define USB_REQ_GET_DESCRIPTOR    0x06
#define USB_REQ_SET_DESCRIPTOR    0x07
#define USB_REQ_GET_CONFIGURATION 0x08
#define USB_REQ_SET_CONFIGURATION 0x09
#define USB_REQ_GET_INTERFACE     0x0A
#define USB_REQ_SET_INTERFACE     0x0B
#define USB_REQ_SET_SEL           0x30
#define USB_REQ_SET_ISOCH_DELAY   0x31

#define USB_DEVICE_SELF_POWERED  0
#define USB_DEVICE_REMOTE_WAKEUP 1
#define USB_ENDPOINT_HALT        0      // for CLEAR_FEATURE

#define USB_DT_DEVICE           0x01
#define USB_DT_CONFIG           0x02
#define USB_DT_STRING           0x03
#define USB_DT_INTERFACE        0x04
#define USB_DT_ENDPOINT         0x05
#define USB_DT_DEVICE_QUALIFIER 0x06
#define USB_DT_INTERFACE_ASSOCIATION 0x0B
#define USB_DT_BOS              0x0F
#define USB_DT_HID              0x21
#define USB_DT_HUB              0x29
#define USB_DT_SS_HUB           0x2A
#define USB_DT_SS_ENDPOINT_COMP 0x30

#define USB_DT_DEVICE_SIZE      18
#define USB_DT_CONFIG_SIZE      9
#define USB_DT_INTERFACE_SIZE   9
#define USB_DT_ENDPOINT_SIZE    7
#define USB_DT_SS_EP_COMP_SIZE  6

#define USB_CLASS_PER_INTERFACE 0x00
#define USB_CLASS_AUDIO         0x01
#define USB_CLASS_COMM          0x02
#define USB_CLASS_HID           0x03
#define USB_CLASS_PRINTER       0x07
#define USB_CLASS_MASS_STORAGE  0x08
#define USB_CLASS_HUB           0x09
#define USB_CLASS_CDC_DATA      0x0A
#define USB_CLASS_VIDEO         0x0E
#define USB_CLASS_VENDOR_SPEC   0xFF

struct usb_ctrlrequest {
    u8 bRequestType;
    u8 bRequest;
    u16 wValue;
    u16 wIndex;
    u16 wLength;
} __attribute__((packed));

struct usb_descriptor_header {
    u8 bLength;
    u8 bDescriptorType;
} __attribute__((packed));

struct usb_device_descriptor {
    u8 bLength;
    u8 bDescriptorType;
    u16 bcdUSB;
    u8 bDeviceClass;
    u8 bDeviceSubClass;
    u8 bDeviceProtocol;
    u8 bMaxPacketSize0;             // as a power of two from USB 3 on
    u16 idVendor;
    u16 idProduct;
    u16 bcdDevice;
    u8 iManufacturer;
    u8 iProduct;
    u8 iSerialNumber;
    u8 bNumConfigurations;
} __attribute__((packed));

struct usb_config_descriptor {
    u8 bLength;
    u8 bDescriptorType;
    u16 wTotalLength;
    u8 bNumInterfaces;
    u8 bConfigurationValue;
    u8 iConfiguration;
    u8 bmAttributes;
    u8 bMaxPower;                   // in 2 mA, or 8 mA from USB 3 on
} __attribute__((packed));

#define USB_CONFIG_ATT_ONE       0x80
#define USB_CONFIG_ATT_SELFPOWER 0x40

struct usb_interface_descriptor {
    u8 bLength;
    u8 bDescriptorType;
    u8 bInterfaceNumber;
    u8 bAlternateSetting;
    u8 bNumEndpoints;
    u8 bInterfaceClass;
    u8 bInterfaceSubClass;
    u8 bInterfaceProtocol;
    u8 iInterface;
} __attribute__((packed));

struct usb_endpoint_descriptor {
    u8 bLength;
    u8 bDescriptorType;
    u8 bEndpointAddress;
    u8 bmAttributes;
    u16 wMaxPacketSize;
    u8 bInterval;
    u8 bRefresh;                    // only for audio
    u8 bSynchAddress;
} __attribute__((packed));

#define USB_ENDPOINT_NUMBER_MASK   0x0F
#define USB_ENDPOINT_DIR_MASK      0x80
#define USB_ENDPOINT_XFERTYPE_MASK 0x03
#define USB_ENDPOINT_XFER_CONTROL  0
#define USB_ENDPOINT_XFER_ISOC     1
#define USB_ENDPOINT_XFER_BULK     2
#define USB_ENDPOINT_XFER_INT      3

// Follows each endpoint of a device with USB 3
struct usb_ss_ep_comp_descriptor {
    u8 bLength;
    u8 bDescriptorType;
    u8 bMaxBurst;
    u8 bmAttributes;
    u16 wBytesPerInterval;
} __attribute__((packed));

enum usb_device_speed {
    USB_SPEED_UNKNOWN,
    USB_SPEED_LOW,                  // 1.5 Mbit/s
    USB_SPEED_FULL,                 // 12
    USB_SPEED_HIGH,                 // 480, USB 2
    USB_SPEED_WIRELESS,
    USB_SPEED_SUPER,                // 5000, USB 3
    USB_SPEED_SUPER_PLUS,           // 10000 and more
};

enum usb_device_state {
    USB_STATE_NOTATTACHED,          // gone, or not there yet
    USB_STATE_ATTACHED,
    USB_STATE_POWERED,
    USB_STATE_DEFAULT,              // was reset, and has address 0
    USB_STATE_ADDRESS,
    USB_STATE_CONFIGURED,           // its interfaces can be used
};

static inline int usb_endpoint_num(const struct usb_endpoint_descriptor* desc) {
    return desc->bEndpointAddress & USB_ENDPOINT_NUMBER_MASK;
}

static inline int usb_endpoint_type(const struct usb_endpoint_descriptor* desc) {
    return desc->bmAttributes & USB_ENDPOINT_XFERTYPE_MASK;
}

static inline bool usb_endpoint_dir_in(const struct usb_endpoint_descriptor* desc) {
    return desc->bEndpointAddress & USB_DIR_IN;
}

static inline bool usb_endpoint_xfer_control(const struct usb_endpoint_descriptor* desc) {
    return usb_endpoint_type(desc) == USB_ENDPOINT_XFER_CONTROL;
}

static inline bool usb_endpoint_xfer_isoc(const struct usb_endpoint_descriptor* desc) {
    return usb_endpoint_type(desc) == USB_ENDPOINT_XFER_ISOC;
}

static inline bool usb_endpoint_xfer_bulk(const struct usb_endpoint_descriptor* desc) {
    return usb_endpoint_type(desc) == USB_ENDPOINT_XFER_BULK;
}

static inline bool usb_endpoint_xfer_int(const struct usb_endpoint_descriptor* desc) {
    return usb_endpoint_type(desc) == USB_ENDPOINT_XFER_INT;
}

static inline bool usb_endpoint_is_int_in(const struct usb_endpoint_descriptor* desc) {
    return usb_endpoint_xfer_int(desc) && usb_endpoint_dir_in(desc);
}

static inline bool usb_endpoint_is_bulk_in(const struct usb_endpoint_descriptor* desc) {
    return usb_endpoint_xfer_bulk(desc) && usb_endpoint_dir_in(desc);
}

static inline bool usb_endpoint_is_bulk_out(const struct usb_endpoint_descriptor* desc) {
    return usb_endpoint_xfer_bulk(desc) && !usb_endpoint_dir_in(desc);
}

// Bytes in a packet, and with high speed the packets in a microframe
static inline int usb_endpoint_maxp(const struct usb_endpoint_descriptor* desc) {
    return desc->wMaxPacketSize & 0x7FF;
}

static inline int usb_endpoint_maxp_mult(const struct usb_endpoint_descriptor* desc) {
    return (desc->wMaxPacketSize >> 11 & 3) + 1;
}

cstr usb_speed_string(enum usb_device_speed speed);

#endif // _USB_CH9_H

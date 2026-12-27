#include <nucleus/mem/pmm.h>
#include <nucleus/mem/slab.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include "internal.h"

// Files in /sys/bus/usb/devices, with the names and formats of Linux

#define USB_ATTR(file, format, ...)                                                       \
    static ssize_t file##_show(struct device* dev, const struct device_attribute* attr, char* buf) { \
        struct usb_device* udev = to_usb_device(dev);                                           \
        (void)attr;                                                                             \
        return sysfs_emit(buf, format "\n", __VA_ARGS__);                                       \
    }                                                                                           \
    static const struct device_attribute dev_attr_##file = __ATTR_RO(file)

#define DESCRIPTOR_ATTR(field, format) USB_ATTR(field, format, udev->descriptor.field)

DESCRIPTOR_ATTR(idVendor, "%04x");
DESCRIPTOR_ATTR(idProduct, "%04x");
DESCRIPTOR_ATTR(bcdDevice, "%04x");
DESCRIPTOR_ATTR(bDeviceClass, "%02x");
DESCRIPTOR_ATTR(bDeviceSubClass, "%02x");
DESCRIPTOR_ATTR(bDeviceProtocol, "%02x");
DESCRIPTOR_ATTR(bNumConfigurations, "%d");
DESCRIPTOR_ATTR(bMaxPacketSize0, "%d");
USB_ATTR(busnum, "%d", udev->bus->busnum);
USB_ATTR(devnum, "%d", udev->devnum);
USB_ATTR(devpath, "%s", udev->devpath);
USB_ATTR(version, "%2x.%02x", udev->descriptor.bcdUSB >> 8, udev->descriptor.bcdUSB & 0xFF);
USB_ATTR(maxchild, "%d", udev->maxchild);
USB_ATTR(urbnum, "%u", udev->urbnum);
USB_ATTR(product, "%s", udev->product);
USB_ATTR(manufacturer, "%s", udev->manufacturer);
USB_ATTR(serial, "%s", udev->serial);
USB_ATTR(quirks, "0x%x", 0 * udev->devnum);
USB_ATTR(authorized, "%d", udev->devnum > 0);
USB_ATTR(rx_lanes, "%d", udev->devnum ? 1 : 0);
USB_ATTR(tx_lanes, "%d", udev->devnum ? 1 : 0);

static ssize_t speed_show(struct device* dev, const struct device_attribute* attr, char* buf) {
    static const cstr speeds[] = { "unknown", "1.5", "12", "480", "480", "5000", "10000" };

    (void)attr;

    return sysfs_emit(buf, "%s\n", speeds[to_usb_device(dev)->speed]);
}

DEVICE_ATTR_RO(speed);

// About the active configuration; empty if there is none
#define CONFIG_ATTR(file, format, ...)                                                          \
    static ssize_t file##_show(struct device* dev, const struct device_attribute* attr, char* buf) { \
        struct usb_host_config* config = __atomic_load_n(&to_usb_device(dev)->actconfig, __ATOMIC_ACQUIRE); \
        (void)attr;                                                                             \
        return config ? sysfs_emit(buf, format "\n", __VA_ARGS__) : 0;                          \
    }

CONFIG_ATTR(bNumInterfaces, "%2d", config->desc.bNumInterfaces)
CONFIG_ATTR(bmAttributes, "%2x", config->desc.bmAttributes)
CONFIG_ATTR(bMaxPower, "%dmA", config->desc.bMaxPower * (to_usb_device(dev)->speed >= USB_SPEED_SUPER ? 8 : 2))
CONFIG_ATTR(configuration, "%s", config->string ? config->string : "")
CONFIG_ATTR(bConfigurationValue, "%u", config->desc.bConfigurationValue)

static ssize_t bConfigurationValue_store(struct device* dev, const struct device_attribute* attr, const char* buf,
                                         usize count) {
    u32 value;
    int error = kstrtou32(buf, 10, &value);

    (void)attr;

    if (!error)
        error = value > 255 ? -EINVAL : usb_change_configuration(to_usb_device(dev), value);

    return error < 0 ? error : (ssize_t)count;
}

DEVICE_ATTR_RO(bNumInterfaces);
DEVICE_ATTR_RO(bmAttributes);
DEVICE_ATTR_RO(bMaxPower);
DEVICE_ATTR_RO(configuration);
DEVICE_ATTR_RW(bConfigurationValue);

static const struct attribute* const device_attrs[] = {
    // The first three only if the device has such a text
    &dev_attr_product.attr, &dev_attr_manufacturer.attr, &dev_attr_serial.attr,
    &dev_attr_idVendor.attr, &dev_attr_idProduct.attr, &dev_attr_bcdDevice.attr, &dev_attr_bDeviceClass.attr,
    &dev_attr_bDeviceSubClass.attr, &dev_attr_bDeviceProtocol.attr, &dev_attr_bNumConfigurations.attr,
    &dev_attr_bMaxPacketSize0.attr, &dev_attr_busnum.attr, &dev_attr_devnum.attr, &dev_attr_devpath.attr,
    &dev_attr_version.attr, &dev_attr_maxchild.attr, &dev_attr_urbnum.attr, &dev_attr_quirks.attr,
    &dev_attr_authorized.attr, &dev_attr_rx_lanes.attr, &dev_attr_tx_lanes.attr, &dev_attr_speed.attr,
    &dev_attr_bNumInterfaces.attr, &dev_attr_bmAttributes.attr, &dev_attr_bMaxPower.attr,
    &dev_attr_configuration.attr, &dev_attr_bConfigurationValue.attr, NULL
};

static mode_t device_attr_visible(struct kobject* kobj, const struct attribute* attr, int index) {
    struct usb_device* dev = to_usb_device(kobj_to_dev(kobj));
    const char* const texts[3] = { dev->product, dev->manufacturer, dev->serial };

    return index < 3 && attr->mode == 0444 && !texts[index] ? 0 : attr->mode;
}

// The device descriptor, and then all of the configurations
ssize_t usb_read_descriptors(struct usb_device* dev, char* buf, off_t offset, usize count) {
    usize done = 0;
    off_t start = 0;

    for (int i = -1; i < dev->descriptor.bNumConfigurations && done < count; i++) {
        const u8* data = i < 0 ? (const u8*)&dev->descriptor : dev->rawdescriptors[i];
        if (!data) break;

        off_t size = i < 0 ? sizeof(dev->descriptor) : ((const struct usb_config_descriptor*)data)->wTotalLength;
        off_t from = offset + (off_t)done - start;

        if (from >= 0 && from < size) {
            usize part = size - from < (off_t)(count - done) ? (usize)(size - from) : count - done;

            memcpy(buf + done, data + from, part);
            done += part;
        }

        start += size;
    }

    return done;
}

static ssize_t descriptors_read(struct file* file, struct kobject* kobj, const struct bin_attribute* attr, char* buf,
                                off_t offset, usize count) {
    (void)file;
    (void)attr;

    return usb_read_descriptors(to_usb_device(kobj_to_dev(kobj)), buf, offset, count);
}

static const struct bin_attribute descriptors_attr = {
    .attr = { "descriptors", 0444 }, .size = 18 + 65535, .read = descriptors_read,
};
static const struct bin_attribute* const device_bin_attrs[] = { &descriptors_attr, NULL };
static const struct attribute_group device_group = {
    .is_visible = device_attr_visible, .attrs = device_attrs, .bin_attrs = device_bin_attrs,
};
const struct attribute_group* const usb_device_groups[] = { &device_group, NULL };

// Interfaces -------------------------------------------------------------------------------

#define INTERFACE_ATTR(field, format)                                                           \
    static ssize_t field##_show(struct device* dev, const struct device_attribute* attr, char* buf) { \
        (void)attr;                                                                             \
        return sysfs_emit(buf, format "\n", to_usb_interface(dev)->cur_altsetting->desc.field); \
    }                                                                                           \
    DEVICE_ATTR_RO(field)

INTERFACE_ATTR(bInterfaceNumber, "%02x");
INTERFACE_ATTR(bAlternateSetting, "%2d");
INTERFACE_ATTR(bNumEndpoints, "%02x");
INTERFACE_ATTR(bInterfaceClass, "%02x");
INTERFACE_ATTR(bInterfaceSubClass, "%02x");
INTERFACE_ATTR(bInterfaceProtocol, "%02x");

int usb_print_modalias(struct usb_interface* intf, char* buf, usize size) {
    const struct usb_device_descriptor* dev = &interface_to_usbdev(intf)->descriptor;
    const struct usb_interface_descriptor* desc = &intf->cur_altsetting->desc;

    return snprintf(buf, size, "usb:v%04Xp%04Xd%04Xdc%02Xdsc%02Xdp%02Xic%02Xisc%02Xip%02Xin%02X", dev->idVendor,
                    dev->idProduct, dev->bcdDevice, dev->bDeviceClass, dev->bDeviceSubClass, dev->bDeviceProtocol,
                    desc->bInterfaceClass, desc->bInterfaceSubClass, desc->bInterfaceProtocol, desc->bInterfaceNumber);
}

static ssize_t modalias_show(struct device* dev, const struct device_attribute* attr, char* buf) {
    char text[80];

    (void)attr;
    usb_print_modalias(to_usb_interface(dev), text, sizeof(text));

    return sysfs_emit(buf, "%s\n", text);
}

static ssize_t interface_show(struct device* dev, const struct device_attribute* attr, char* buf) {
    (void)attr;

    return sysfs_emit(buf, "%s\n", to_usb_interface(dev)->cur_altsetting->string);
}

DEVICE_ATTR_RO(modalias);
DEVICE_ATTR_RO(interface);

static const struct attribute* const interface_attrs[] = {
    &dev_attr_interface.attr, &dev_attr_bInterfaceNumber.attr, &dev_attr_bAlternateSetting.attr,
    &dev_attr_bNumEndpoints.attr, &dev_attr_bInterfaceClass.attr, &dev_attr_bInterfaceSubClass.attr,
    &dev_attr_bInterfaceProtocol.attr, &dev_attr_modalias.attr, NULL
};

static mode_t interface_attr_visible(struct kobject* kobj, const struct attribute* attr, int index) {
    return !index && !to_usb_interface(kobj_to_dev(kobj))->cur_altsetting->string ? 0 : attr->mode;
}

static const struct attribute_group interface_group = {
    .is_visible = interface_attr_visible, .attrs = interface_attrs,
};
const struct attribute_group* const usb_interface_groups[] = { &interface_group, NULL };

// Endpoints ----------------------------------------------------------------------------------

#define ENDPOINT_ATTR(field, format, value)                                                     \
    static ssize_t field##_show(struct device* dev, const struct device_attribute* attr, char* buf) { \
        const struct usb_endpoint_descriptor* desc = dev_get_drvdata(dev);                      \
        (void)attr;                                                                             \
        return sysfs_emit(buf, format "\n", value);                                             \
    }                                                                                           \
    DEVICE_ATTR_RO(field)

static cstr type_name(const struct usb_endpoint_descriptor* desc) {
    static const cstr names[] = { "Control", "Isoc", "Bulk", "Interrupt" };

    return names[usb_endpoint_type(desc)];
}

ENDPOINT_ATTR(bLength, "%02x", desc->bLength);
ENDPOINT_ATTR(bEndpointAddress, "%02x", desc->bEndpointAddress);
ENDPOINT_ATTR(bmAttributes_ep, "%02x", desc->bmAttributes);
ENDPOINT_ATTR(bInterval, "%02x", desc->bInterval);
ENDPOINT_ATTR(wMaxPacketSize, "%04x", desc->wMaxPacketSize);
ENDPOINT_ATTR(type, "%s", type_name(desc));
ENDPOINT_ATTR(direction, "%s", usb_endpoint_xfer_control(desc) ? "both" : usb_endpoint_dir_in(desc) ? "in" : "out");

// Of a transfer, as the speed decides what bInterval means
static ssize_t interval_show(struct device* dev, const struct device_attribute* attr, char* buf) {
    const struct usb_endpoint_descriptor* desc = dev_get_drvdata(dev);
    struct device* parent = dev->parent;
    struct usb_device* udev = is_usb_device(parent) ? to_usb_device(parent)
                                                    : interface_to_usbdev(to_usb_interface(parent));
    bool periodic = usb_endpoint_xfer_int(desc) || usb_endpoint_xfer_isoc(desc);
    u32 us = 0;

    (void)attr;

    if (periodic && desc->bInterval) {
        if (udev->speed >= USB_SPEED_HIGH)
            us = 125U << ((desc->bInterval & 31) - 1);
        else if (usb_endpoint_xfer_isoc(desc))
            us = 1000U << ((desc->bInterval & 31) - 1);
        else
            us = desc->bInterval * 1000;
    }

    return us % 1000 ? sysfs_emit(buf, "%uus\n", us) : sysfs_emit(buf, "%ums\n", us / 1000);
}

DEVICE_ATTR_RO(interval);

static const struct device_attribute ep_attributes = {
    .attr = { "bmAttributes", 0444 }, .show = bmAttributes_ep_show,
};
static const struct attribute* const ep_attrs[] = {
    &dev_attr_bLength.attr, &dev_attr_bEndpointAddress.attr, &ep_attributes.attr, &dev_attr_bInterval.attr,
    &dev_attr_wMaxPacketSize.attr, &dev_attr_type.attr, &dev_attr_direction.attr,
    &dev_attr_interval.attr, NULL
};
ATTRIBUTE_GROUPS(ep);

static void release_ep(struct device* dev) {
    kfree(dev);
}

void usb_create_ep_dev(struct device* parent, struct usb_host_endpoint* ep) {
    struct device* dev = kzalloc(sizeof(*dev));
    if (!dev) return;

    snprintf(dev->name, sizeof(dev->name), "ep_%02x", ep->desc.bEndpointAddress);
    dev->parent = parent;
    dev->groups = ep_groups;
    dev->driver_data = &ep->desc;
    dev->release = release_ep;

    if (device_register(dev))
        put_device(dev);
    else
        ep->ep_dev = dev;
}

void usb_remove_ep_dev(struct usb_host_endpoint* ep) {
    device_unregister(ep->ep_dev);
    ep->ep_dev = NULL;
}

void usb_create_ep_devs(struct device* parent, struct usb_host_interface* alt) {
    for (int i = 0; i < alt->desc.bNumEndpoints; i++)
        usb_create_ep_dev(parent, &alt->endpoint[i]);
}

void usb_remove_ep_devs(struct usb_host_interface* alt) {
    for (int i = 0; i < alt->desc.bNumEndpoints; i++)
        usb_remove_ep_dev(&alt->endpoint[i]);
}

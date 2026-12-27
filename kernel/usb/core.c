#include <nucleus/fs/vfs.h>
#include <nucleus/init.h>
#include <nucleus/mem/slab.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include "internal.h"

// Devices, drivers, and how they find each other

static mutex_t devnum_lock = MUTEX_INIT;

static void release_device(struct device* d) {
    struct usb_device* dev = to_usb_device(d);

    usb_destroy_configurations(dev);
    kfree(dev->product);
    kfree(dev->manufacturer);
    kfree(dev->serial);
    usb_put_hcd(bus_to_hcd(dev->bus));
    kfree(dev);
}

bool is_usb_device(struct device* dev) {
    return dev->release == release_device;
}

struct usb_device* usb_get_dev(struct usb_device* dev) {
    get_device(&dev->dev);
    return dev;
}

void usb_put_dev(struct usb_device* dev) {
    if (dev)
        put_device(&dev->dev);
}

struct usb_device* usb_alloc_dev(struct usb_device* parent, struct usb_bus* bus, int port) {
    struct usb_device* dev = kzalloc(sizeof(*dev));
    if (!dev) return NULL;

    usb_get_hcd(bus_to_hcd(bus));
    dev->bus = bus;
    dev->parent = parent;
    dev->portnum = port;
    dev->state = USB_STATE_ATTACHED;
    INIT_LIST_HEAD(&dev->ep0.urb_list);
    dev->ep0.desc.bLength = USB_DT_ENDPOINT_SIZE;
    dev->ep0.desc.bDescriptorType = USB_DT_ENDPOINT;
    dev->ep0.enabled = true;
    dev->ep_in[0] = dev->ep_out[0] = &dev->ep0;

    if (!parent) {
        snprintf(dev->devpath, sizeof(dev->devpath), "0");
        snprintf(dev->dev.name, sizeof(dev->dev.name), "usb%d", bus->busnum);
    } else {
        dev->level = parent->level + 1;

        if (parent->level) {
            snprintf(dev->devpath, sizeof(dev->devpath), "%s.%d", parent->devpath, port);
            dev->route = parent->route | (port < 15 ? port : 15) << (parent->level - 1) * 4;
        } else {
            snprintf(dev->devpath, sizeof(dev->devpath), "%d", port);
        }

        snprintf(dev->dev.name, sizeof(dev->dev.name), "%d-%s", bus->busnum, dev->devpath);
    }

    dev->dev.bus = &usb_bus_type;
    dev->dev.groups = usb_device_groups;
    dev->dev.release = release_device;
    dev->dev.mode = 0664;
    device_initialize(&dev->dev);

    return dev;
}

// Numbers are used in turn, so that programs do not take a new device for the old one
int usb_choose_devnum(struct usb_device* dev) {
    struct usb_bus* bus = dev->bus;
    int found = 0;

    mutex_lock(&devnum_lock);

    for (int i = 0; !found && i < USB_DEVICES_PER_BUS; i++) {
        int number = (bus->devnum_next + i) % USB_DEVICES_PER_BUS;

        if (number && !(bus->devmap[number / 64] >> number % 64 & 1))
            found = number;
    }

    if (found) {
        bus->devmap[found / 64] |= 1ULL << found % 64;
        bus->devnum_next = found + 1;
        dev->devnum = found;
    }

    mutex_unlock(&devnum_lock);

    return found ? 0 : -ENOSPC;
}

void usb_release_devnum(struct usb_device* dev) {
    if (dev->devnum <= 0) return;

    mutex_lock(&devnum_lock);
    dev->bus->devmap[dev->devnum / 64] &= ~(1ULL << dev->devnum % 64);
    mutex_unlock(&devnum_lock);
}

int usb_make_path(struct usb_device* dev, char* buf, usize size) {
    return snprintf(buf, size, "usb-%s-%s", dev->bus->controller->name, dev->devpath);
}

// Finding things ------------------------------------------------------------------------

struct usb_interface* usb_ifnum_to_if(struct usb_device* dev, u32 number) {
    struct usb_host_config* config = dev->actconfig;

    for (int i = 0; config && i < config->desc.bNumInterfaces; i++) {
        struct usb_interface* intf = config->interface[i];

        if (intf && intf->altsetting[0].desc.bInterfaceNumber == number) return intf;
    }

    return NULL;
}

struct usb_host_interface* usb_altnum_to_altsetting(struct usb_interface* intf, u32 number) {
    for (u32 i = 0; i < intf->num_altsetting; i++) {
        if (intf->altsetting[i].desc.bAlternateSetting == number) return &intf->altsetting[i];
    }

    return NULL;
}

int usb_find_common_endpoints(struct usb_host_interface* alt, struct usb_endpoint_descriptor** bulk_in,
                              struct usb_endpoint_descriptor** bulk_out, struct usb_endpoint_descriptor** int_in,
                              struct usb_endpoint_descriptor** int_out) {
    struct usb_endpoint_descriptor** wanted[4] = { bulk_out, bulk_in, int_out, int_in };

    for (int i = 0; i < 4; i++) {
        if (wanted[i])
            *wanted[i] = NULL;
    }

    for (int i = 0; i < alt->desc.bNumEndpoints; i++) {
        struct usb_endpoint_descriptor* desc = &alt->endpoint[i].desc;
        bool interrupt = usb_endpoint_xfer_int(desc);

        if (!interrupt && !usb_endpoint_xfer_bulk(desc)) continue;

        struct usb_endpoint_descriptor** out = wanted[interrupt * 2 + usb_endpoint_dir_in(desc)];

        if (out && !*out)
            *out = desc;
    }

    for (int i = 0; i < 4; i++) {
        if (wanted[i] && !*wanted[i]) return -ENXIO;
    }

    return 0;
}

// Drivers -----------------------------------------------------------------------------------

static bool match_one(struct usb_interface* intf, const struct usb_device_id* id) {
    const struct usb_device_descriptor* dev = &interface_to_usbdev(intf)->descriptor;
    const struct usb_interface_descriptor* desc = &intf->cur_altsetting->desc;
    u32 flags = id->match_flags;

    // The classes of a vendor mean something else for each vendor
    if (dev->bDeviceClass == USB_CLASS_VENDOR_SPEC && !(flags & USB_DEVICE_ID_MATCH_VENDOR) &&
        (flags & USB_DEVICE_ID_MATCH_INT_INFO))
        return false;

    return (!(flags & USB_DEVICE_ID_MATCH_VENDOR) || id->idVendor == dev->idVendor) &&
           (!(flags & USB_DEVICE_ID_MATCH_PRODUCT) || id->idProduct == dev->idProduct) &&
           (!(flags & USB_DEVICE_ID_MATCH_DEV_LO) || id->bcdDevice_lo <= dev->bcdDevice) &&
           (!(flags & USB_DEVICE_ID_MATCH_DEV_HI) || id->bcdDevice_hi >= dev->bcdDevice) &&
           (!(flags & USB_DEVICE_ID_MATCH_DEV_CLASS) || id->bDeviceClass == dev->bDeviceClass) &&
           (!(flags & USB_DEVICE_ID_MATCH_DEV_SUBCLASS) || id->bDeviceSubClass == dev->bDeviceSubClass) &&
           (!(flags & USB_DEVICE_ID_MATCH_DEV_PROTOCOL) || id->bDeviceProtocol == dev->bDeviceProtocol) &&
           (!(flags & USB_DEVICE_ID_MATCH_INT_CLASS) || id->bInterfaceClass == desc->bInterfaceClass) &&
           (!(flags & USB_DEVICE_ID_MATCH_INT_SUBCLASS) || id->bInterfaceSubClass == desc->bInterfaceSubClass) &&
           (!(flags & USB_DEVICE_ID_MATCH_INT_PROTOCOL) || id->bInterfaceProtocol == desc->bInterfaceProtocol) &&
           (!(flags & USB_DEVICE_ID_MATCH_INT_NUMBER) || id->bInterfaceNumber == desc->bInterfaceNumber);
}

const struct usb_device_id* usb_match_id(struct usb_interface* intf, const struct usb_device_id* id) {
    for (; id && id->match_flags; id++) {
        if (match_one(intf, id)) return id;
    }

    return NULL;
}

// Devices have a driver of their own, which only chooses the configuration. That makes
// the interfaces, for the drivers that others write.
static int generic_probe(struct device* dev) {
    struct usb_device* udev = to_usb_device(dev);
    int value = usb_choose_configuration(udev);
    int result = value < 0 ? value : usb_set_configuration(udev, value);

    if (result < 0 && result != -ENODEV)
        pr_err("usb %s: cannot set configuration %d (%d)\n", dev->name, value, result);

    // The device is there anyway
    return 0;
}

static struct device_driver generic_driver = { .name = "usb", .bus = &usb_bus_type, .probe = generic_probe };

static bool usb_match(struct device* dev, struct device_driver* drv) {
    if (is_usb_device(dev)) return drv == &generic_driver;
    if (drv == &generic_driver) return false;

    return usb_match_id(to_usb_interface(dev), container_of(drv, struct usb_driver, driver)->id_table);
}

static int probe_interface(struct device* dev) {
    struct usb_interface* intf = to_usb_interface(dev);
    struct usb_driver* driver = container_of(dev->driver, struct usb_driver, driver);

    if (interface_to_usbdev(intf)->state == USB_STATE_NOTATTACHED || intf->unregistering) return -ENODEV;

    int result = driver->probe(intf, usb_match_id(intf, driver->id_table));

    if (result)
        usb_set_intfdata(intf, NULL);

    intf->bound = !result;

    return result;
}

static void remove_interface(struct device* dev) {
    struct usb_interface* intf = to_usb_interface(dev);
    struct usb_device* udev = interface_to_usbdev(intf);
    struct usb_driver* driver = container_of(dev->driver, struct usb_driver, driver);

    usb_disable_interface(udev, intf, false);

    if (driver->disconnect)
        driver->disconnect(intf);

    usb_set_intfdata(intf, NULL);
    intf->bound = false;

    if (intf->unregistering || udev->state != USB_STATE_CONFIGURED) return;

    // As it was, for the next driver
    usb_enable_interface(udev, intf, false);

    if (intf->cur_altsetting->desc.bAlternateSetting)
        usb_set_interface(udev, intf->cur_altsetting->desc.bInterfaceNumber, 0);
}

int usb_register(struct usb_driver* driver) {
    driver->driver = (struct device_driver) {
        .name = driver->name, .bus = &usb_bus_type, .probe = probe_interface, .remove = remove_interface,
    };

    return driver_register(&driver->driver);
}

void usb_deregister(struct usb_driver* driver) {
    driver_unregister(&driver->driver);
}

int usb_driver_claim_interface(struct usb_driver* driver, struct usb_interface* intf, void* data) {
    int result = device_claim(&intf->dev, &driver->driver);

    if (!result) {
        usb_set_intfdata(intf, data);
        intf->bound = true;
    }

    return result;
}

void usb_driver_release_interface(struct usb_driver* driver, struct usb_interface* intf) {
    // Not if it is being removed right now, as a consequence of disconnect() of another
    if (intf->bound)
        device_release_driver(&intf->dev, &driver->driver);
}

// Messages about devices ------------------------------------------------------------------------

static usize usb_uevent(struct device* dev, char* buf, usize size) {
    bool whole = is_usb_device(dev);
    struct usb_device* udev = whole ? to_usb_device(dev) : interface_to_usbdev(to_usb_interface(dev));
    const struct usb_device_descriptor* desc = &udev->descriptor;
    usize pos = uevent_add(buf, 0, size, "DEVTYPE=%s", whole ? "usb_device" : "usb_interface");

    pos = uevent_add(buf, pos, size, "PRODUCT=%x/%x/%x", desc->idVendor, desc->idProduct, desc->bcdDevice);
    pos = uevent_add(buf, pos, size, "TYPE=%d/%d/%d", desc->bDeviceClass, desc->bDeviceSubClass,
                     desc->bDeviceProtocol);

    if (whole) {
        pos = uevent_add(buf, pos, size, "BUSNUM=%03d", udev->bus->busnum);
        return uevent_add(buf, pos, size, "DEVNUM=%03d", udev->devnum);
    }

    struct usb_interface* intf = to_usb_interface(dev);
    const struct usb_interface_descriptor* alt = &intf->cur_altsetting->desc;
    char modalias[80];

    usb_print_modalias(intf, modalias, sizeof(modalias));
    pos = uevent_add(buf, pos, size, "INTERFACE=%d/%d/%d", alt->bInterfaceClass, alt->bInterfaceSubClass,
                     alt->bInterfaceProtocol);

    return uevent_add(buf, pos, size, "MODALIAS=%s", modalias);
}

struct bus_type usb_bus_type = { .name = "usb", .match = usb_match, .uevent = usb_uevent };

// /dev/bus/usb: only the descriptors, as in the file of that name in /sys ---------------------------

static int find_device(struct device* dev, void* arg) {
    return is_usb_device(dev) && dev->devt == *(dev_t*)arg;
}

static int node_open(struct inode* inode, struct file* file) {
    struct device* dev = bus_find_device(&usb_bus_type, find_device, &inode->rdev);

    if (!dev) return -ENODEV;

    file->private_data = to_usb_device(dev);

    return 0;
}

static void node_release(struct inode* inode, struct file* file) {
    (void)inode;
    usb_put_dev(file->private_data);
}

static ssize_t node_read(struct file* file, void* buf, usize count, off_t* pos) {
    struct usb_device* dev = file->private_data;

    if (dev->state == USB_STATE_NOTATTACHED) return -ENODEV;

    ssize_t done = usb_read_descriptors(dev, buf, *pos, count);

    if (done > 0)
        *pos += done;

    return done;
}

static const struct file_operations node_fops = { .open = node_open, .release = node_release, .read = node_read };

static struct cdev usb_cdev = {
    .name = "usb_device", .devt = MKDEV(USB_MAJOR, 0), .count = 64 * USB_DEVICES_PER_BUS, .fops = &node_fops,
};

static int usb_init(void) {
    int result = bus_register(&usb_bus_type);

    if (!result)
        result = cdev_add(&usb_cdev);
    if (!result)
        result = driver_register(&generic_driver);
    if (!result)
        result = hub_init();

    return result;
}

subsys_initcall(usb_init);

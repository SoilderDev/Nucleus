#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/util/workqueue.h>
#include "internal.h"

// The driver for hubs. It finds devices on their ports and sets them up. The ports of
// a controller are a hub as well, see hcd.c, so all devices come and go here.
//
// Each bus has a thread for this. Only that thread adds, resets and removes devices,
// so it needs no locks against itself. Others ask it with run_on_bus().

#define PORT_RESET_TRIES  5
#define SET_ADDRESS_TRIES 2
#define GET_DESCRIPTOR_TRIES 2
#define SET_CONFIG_TRIES  4         // attempts for a new device
#define NEW_SCHEME_TRIES  2         // of which these begin like Windows

#define HUB_ROOT_RESET_TIME  60     // ms
#define HUB_SHORT_RESET_TIME 10
#define HUB_BH_RESET_TIME    50
#define HUB_LONG_RESET_TIME  200
#define HUB_RESET_TIMEOUT    800

#define DEBOUNCE_TIMEOUT 2000
#define DEBOUNCE_STEP    25
#define DEBOUNCE_STABLE  100

#define ADDRESS_RECOVERY 10
#define RESET_RECOVERY   50         // more than required, as some devices are slow
#define HUB_ERROR_LIMIT  10
#define REQUEST_TIMEOUT  1000

struct hub_port {
    struct usb_device* child;
    bool over_current;
};

struct usb_hub {
    struct usb_interface* intf;
    struct usb_device* hdev;
    struct urb* urb;                // waits for changes
    u8* buffer;
    struct usb_hub_descriptor descriptor;
    struct hub_port* ports;         // from 1 on
    struct usb_tt tt;
    struct list_head event_node;    // of bus->hub_events
    u32 event_bits;                 // ports with news, and bit 0 for the hub itself
    u32 change_bits;                // ports to look at in any case
    int errors;
    int error;                      // the URB has stopped
    bool disconnected;
};

struct bus_request {
    struct list_head node;
    struct usb_device* dev;
    int (*func)(struct usb_device* dev, int arg);
    int arg;
    int result;
    struct completion done;
};

static LIST_HEAD(requests);         // for all buses
static spinlock_t request_lock = SPINLOCK_INIT;

static bool is_superspeed(struct usb_device* hdev) {
    return hdev->descriptor.bDeviceProtocol == USB_HUB_PR_SS;
}

cstr usb_speed_string(enum usb_device_speed speed) {
    static const cstr names[] = {
        "unknown", "low-speed", "full-speed", "high-speed", "wireless", "super-speed", "super-speed-plus",
    };

    return names[speed];
}

// State ---------------------------------------------------------------------------------

void usb_set_device_state(struct usb_device* dev, enum usb_device_state state) {
    // What is gone does not come back
    if (dev->state == USB_STATE_NOTATTACHED) return;

    __atomic_store_n(&dev->state, state, __ATOMIC_RELEASE);

    if (state != USB_STATE_NOTATTACHED || !dev->hub) return;

    for (int port = 1; port <= dev->maxchild; port++) {
        if (dev->hub->ports[port].child)
            usb_set_device_state(dev->hub->ports[port].child, state);
    }
}

static void kick_hub(struct usb_hub* hub) {
    struct usb_bus* bus = hub->hdev->bus;
    u64 flags = lock_acquire_irqsave(&bus->hub_lock);

    if (!hub->disconnected && list_empty(&hub->event_node))
        list_add_tail(&hub->event_node, &bus->hub_events);

    lock_release_irqrestore(&bus->hub_lock, flags);
    wake_up_all(&bus->hub_wait);
}

// Requests to hubs -------------------------------------------------------------------------

static int hub_request(struct usb_hub* hub, u16 type, u16 value, u16 index, void* data, u16 length) {
    struct usb_device* hdev = hub->hdev;

    return usb_control_msg(hdev, type >> 8 & USB_DIR_IN ? usb_rcvctrlpipe(hdev, 0) : usb_sndctrlpipe(hdev, 0), type,
                           type >> 8, value, index, data, length, REQUEST_TIMEOUT);
}

static int set_port_feature(struct usb_hub* hub, int port, int feature) {
    return hub_request(hub, SetPortFeature, feature, port, NULL, 0);
}

static int clear_port_feature(struct usb_hub* hub, int port, int feature) {
    return hub_request(hub, ClearPortFeature, feature, port, NULL, 0);
}

static int port_status(struct usb_hub* hub, int port, u16* status, u16* change) {
    struct usb_port_status data;
    int result = hub_request(hub, GetPortStatus, 0, port, &data, sizeof(data));

    if (result < (int)sizeof(data)) return result < 0 ? result : -EIO;

    *status = data.wPortStatus;
    *change = data.wPortChange;

    return 0;
}

static void power_ports(struct usb_hub* hub) {
    for (int port = 1; port <= hub->hdev->maxchild; port++)
        set_port_feature(hub, port, USB_PORT_FEAT_POWER);

    // The ports need a moment, and also the devices on them
    u32 delay = hub->descriptor.bPwrOn2PwrGood * 2;

    timer_sleep_ms(delay > 100 ? delay : 100);
}

static void disable_port(struct usb_hub* hub, int port) {
    // Ports with USB 3 have to stay on, or they would not see new devices
    if (!is_superspeed(hub->hdev))
        clear_port_feature(hub, port, USB_PORT_FEAT_ENABLE);
}

// The URB for changes. Runs in an interrupt.
static void hub_changed(struct urb* urb) {
    struct usb_hub* hub = urb->context;
    u32 bits = 0;

    switch (urb->status) {
    case 0:
        for (u32 i = 0; i < urb->actual_length && i < sizeof(bits); i++)
            bits |= (u32)hub->buffer[i] << i * 8;

        __atomic_or_fetch(&hub->event_bits, bits, __ATOMIC_RELEASE);
        hub->errors = 0;
        break;
    case -ENOENT:
    case -ECONNRESET:
    case -ESHUTDOWN:
    case -ENODEV:
        return;
    default:
        // Perhaps the hub has been pulled out. Its own hub tells soon.
        if (++hub->errors >= HUB_ERROR_LIMIT || urb->status == -EPIPE) {
            __atomic_store_n(&hub->error, urb->status, __ATOMIC_RELEASE);
            kick_hub(hub);
            return;
        }
    }

    if (bits)
        kick_hub(hub);

    int result = usb_submit_urb(urb);

    if (result && result != -ENODEV && result != -EPERM && result != -ENOENT && result != -ESHUTDOWN)
        pr_warn("hub %s: cannot wait for changes (%d)\n", hub->intf->dev.name, result);
}

// Transaction translators ---------------------------------------------------------------------

struct tt_clear {
    struct work_struct work;
    struct usb_device* hub;
    struct usb_hcd* hcd;
    struct usb_host_endpoint* ep;
    struct usb_device* dev;
    u16 info;
    u16 port;
};

static void clear_tt(struct work_struct* work) {
    struct tt_clear* clear = container_of(work, struct tt_clear, work);

    usb_control_msg(clear->hub, usb_sndctrlpipe(clear->hub, 0), HUB_CLEAR_TT_BUFFER, USB_TYPE_CLASS | USB_RECIP_OTHER,
                    clear->info, clear->port, NULL, 0, REQUEST_TIMEOUT);

    if (clear->hcd->driver->clear_tt_buffer_complete)
        clear->hcd->driver->clear_tt_buffer_complete(clear->hcd, clear->ep);

    usb_put_dev(clear->hub);
    usb_put_dev(clear->dev);
    kfree(clear);
}

int usb_hub_clear_tt_buffer(struct urb* urb) {
    struct usb_device* dev = urb->dev;
    struct tt_clear* clear = dev->tt ? kzalloc(sizeof(*clear)) : NULL;

    if (!clear) return dev->tt ? -ENOMEM : -EINVAL;

    init_work(&clear->work, clear_tt);
    clear->hub = usb_get_dev(dev->tt->hub);
    clear->dev = usb_get_dev(dev);
    clear->hcd = bus_to_hcd(dev->bus);
    clear->ep = urb->ep;
    clear->port = dev->tt->multi ? dev->ttport : 1;
    clear->info = usb_pipeendpoint(urb->pipe) | dev->devnum << 4 |
                  (usb_pipecontrol(urb->pipe) ? USB_ENDPOINT_XFER_CONTROL : USB_ENDPOINT_XFER_BULK) << 11 |
                  (usb_pipein(urb->pipe) ? 1 << 15 : 0);
    schedule_work(&clear->work);

    return 0;
}

// Setting up a hub -----------------------------------------------------------------------------

static int get_hub_descriptor(struct usb_hub* hub) {
    struct usb_hub_descriptor* desc = &hub->descriptor;
    bool super = is_superspeed(hub->hdev);

    for (int i = 0; i < 3; i++) {
        int size = super ? USB_DT_SS_HUB_SIZE : (int)sizeof(*desc);
        int result = hub_request(hub, GetHubDescriptor, (super ? USB_DT_SS_HUB : USB_DT_HUB) << 8, 0, desc, size);

        if (result >= (super ? USB_DT_SS_HUB_SIZE : USB_DT_HUB_NONVAR_SIZE + 2)) return 0;
        if (result == -ENODEV) break;
    }

    return -EINVAL;
}

static void setup_tt(struct usb_hub* hub) {
    struct usb_device* hdev = hub->hdev;

    if (hdev->speed != USB_SPEED_HIGH) return;

    switch (hdev->descriptor.bDeviceProtocol) {
    case USB_HUB_PR_HS_SINGLE_TT:
        hub->tt.hub = hdev;
        break;
    case USB_HUB_PR_HS_MULTI_TT:
        hub->tt.hub = hdev;
        hub->tt.multi = !usb_set_interface(hdev, 0, 1);
        break;
    }

    // In steps of 8 bit times at full speed
    hub->tt.think_time = ((hub->descriptor.wHubCharacteristics & HUB_CHAR_TTTT) / 0x20 + 1) * 666;
}

static int configure_hub(struct usb_hub* hub, struct usb_endpoint_descriptor* endpoint) {
    struct usb_device* hdev = hub->hdev;
    struct usb_hcd* hcd = bus_to_hcd(hdev->bus);
    int result = get_hub_descriptor(hub);

    if (result < 0) return result;

    int ports = hub->descriptor.bNbrPorts;

    if (!ports || ports > USB_MAXCHILDREN) {
        pr_err("hub %s: %d ports are not supported\n", hub->intf->dev.name, ports);
        return -ENODEV;
    }

    hub->ports = kcalloc(ports + 1, sizeof(*hub->ports));
    if (!hub->ports) return -ENOMEM;

    setup_tt(hub);

    if (hcd->driver->update_hub_device && hdev->parent) {
        // The controller wants to know how many ports there are
        hdev->maxchild = ports;
        result = hcd->driver->update_hub_device(hcd, hdev, &hub->tt);
        hdev->maxchild = 0;
        if (result < 0) return result;
    }

    if (is_superspeed(hdev) && hdev->parent) {
        result = hub_request(hub, SetHubDepth, hdev->level - 1, 0, NULL, 0);
        if (result < 0) return result;
    }

    u32 pipe = usb_rcvintpipe(hdev, usb_endpoint_num(endpoint));
    int size = usb_maxpacket(hdev, pipe);

    hub->buffer = kmalloc(size);
    hub->urb = usb_alloc_urb(0);
    if (!hub->buffer || !hub->urb) return -ENOMEM;

    usb_fill_int_urb(hub->urb, hdev, pipe, hub->buffer, size, hub_changed, hub, endpoint->bInterval);
    hdev->hub = hub;
    hdev->maxchild = ports;
    pr_info("hub %s: %d port%s\n", hub->intf->dev.name, ports, ports == 1 ? "" : "s");

    return 0;
}

static void activate_hub(struct usb_hub* hub) {
    power_ports(hub);

    // What is already there might not count as a change
    for (int port = 1; port <= hub->hdev->maxchild; port++) {
        u16 status, change;

        if (port_status(hub, port, &status, &change)) continue;

        if (change & USB_PORT_STAT_C_CONNECTION)
            clear_port_feature(hub, port, USB_PORT_FEAT_C_CONNECTION);
        if (change & USB_PORT_STAT_C_ENABLE)
            clear_port_feature(hub, port, USB_PORT_FEAT_C_ENABLE);
        if (status & USB_PORT_STAT_CONNECTION)
            hub->change_bits |= 1U << port;
    }

    int result = usb_submit_urb(hub->urb);

    if (result)
        pr_warn("hub %s: cannot wait for changes (%d)\n", hub->intf->dev.name, result);

    kick_hub(hub);
}

static void hub_disconnect(struct usb_interface* intf) {
    struct usb_hub* hub = usb_get_intfdata(intf);
    struct usb_device* hdev = hub->hdev;
    u64 flags = lock_acquire_irqsave(&hdev->bus->hub_lock);

    hub->disconnected = true;

    if (!list_empty(&hub->event_node))
        list_del(&hub->event_node);

    lock_release_irqrestore(&hdev->bus->hub_lock, flags);
    usb_kill_urb(hub->urb);

    for (int port = 1; port <= hdev->maxchild; port++) {
        struct usb_device* child = hub->ports[port].child;

        if (child) {
            usb_disconnect(child);
            hub->ports[port].child = NULL;
        }
    }

    hdev->maxchild = 0;
    hdev->hub = NULL;
    usb_free_urb(hub->urb);
    kfree(hub->buffer);
    kfree(hub->ports);
    kfree(hub);
}

static int hub_probe(struct usb_interface* intf, const struct usb_device_id* id) {
    struct usb_device* hdev = interface_to_usbdev(intf);
    struct usb_endpoint_descriptor* endpoint;

    (void)id;

    if (hdev->level >= USB_MAX_LEVELS) {
        pr_err("hub %s: too many hubs behind each other\n", intf->dev.name);
        return -E2BIG;
    }

    if (usb_find_common_endpoints(intf->cur_altsetting, NULL, NULL, &endpoint, NULL)) return -ENODEV;

    struct usb_hub* hub = kzalloc(sizeof(*hub));
    if (!hub) return -ENOMEM;

    hub->intf = intf;
    hub->hdev = hdev;
    INIT_LIST_HEAD(&hub->event_node);
    usb_set_intfdata(intf, hub);

    int result = configure_hub(hub, endpoint);

    if (result < 0) {
        usb_free_urb(hub->urb);
        kfree(hub->buffer);
        kfree(hub->ports);
        kfree(hub);
        return result;
    }

    activate_hub(hub);

    return 0;
}

// Reset ------------------------------------------------------------------------------------------

static bool needs_warm_reset(struct usb_hub* hub, u16 status) {
    u16 link = status & USB_PORT_STAT_LINK_STATE;

    return is_superspeed(hub->hdev) && (link == USB_SS_PORT_LS_SS_INACTIVE || link == USB_SS_PORT_LS_COMP_MOD);
}

static int wait_for_reset(struct usb_hub* hub, int port, struct usb_device* dev, u32 delay, bool warm) {
    u16 status = 0, change = 0;

    for (u32 waited = 0; waited < HUB_RESET_TIMEOUT; waited += delay) {
        timer_sleep_ms(delay);

        int result = port_status(hub, port, &status, &change);
        if (result < 0) return result;

        if (!(status & USB_PORT_STAT_RESET) && (status & (USB_PORT_STAT_CONNECTION | USB_PORT_STAT_ENABLE))) break;

        // It takes longer than usual
        if (waited >= 2 * HUB_SHORT_RESET_TIME)
            delay = HUB_LONG_RESET_TIME;
    }

    if (status & USB_PORT_STAT_RESET) return -EBUSY;
    if (needs_warm_reset(hub, status)) return -ENOTCONN;

    // Gone, or given to a companion controller
    if (!(status & USB_PORT_STAT_CONNECTION)) return -ENOTCONN;

    // Something else might be there now
    if (!is_superspeed(hub->hdev) && (change & USB_PORT_STAT_C_CONNECTION)) return -ENODEV;
    if (!(status & USB_PORT_STAT_ENABLE)) return -EBUSY;
    if (!dev || warm) return 0;

    if (is_superspeed(hub->hdev))
        dev->speed = dev->speed >= USB_SPEED_SUPER ? dev->speed : USB_SPEED_SUPER;
    else
        dev->speed = status & USB_PORT_STAT_HIGH_SPEED ? USB_SPEED_HIGH
                   : status & USB_PORT_STAT_LOW_SPEED ? USB_SPEED_LOW : USB_SPEED_FULL;

    return 0;
}

// A warm reset is stronger, and only exists for USB 3
static int reset_port(struct usb_hub* hub, int port, struct usb_device* dev, bool warm) {
    bool super = is_superspeed(hub->hdev);
    u32 delay = warm ? HUB_BH_RESET_TIME : hub->hdev->parent ? HUB_SHORT_RESET_TIME : HUB_ROOT_RESET_TIME;
    int result = -EIO;

    for (int i = 0; i < PORT_RESET_TRIES; i++) {
        u16 status, change;

        result = set_port_feature(hub, port, warm ? USB_PORT_FEAT_BH_PORT_RESET : USB_PORT_FEAT_RESET);
        if (result < 0) return result;

        result = wait_for_reset(hub, port, dev, delay, warm);
        clear_port_feature(hub, port, USB_PORT_FEAT_C_RESET);

        if (super) {
            clear_port_feature(hub, port, USB_PORT_FEAT_C_BH_PORT_RESET);
            clear_port_feature(hub, port, USB_PORT_FEAT_C_PORT_LINK_STATE);
            clear_port_feature(hub, port, USB_PORT_FEAT_C_CONNECTION);
        }

        if (!result) {
            timer_sleep_ms(RESET_RECOVERY);

            struct usb_hcd* hcd = bus_to_hcd(hub->hdev->bus);

            if (!dev) return 0;

            // The device has forgotten everything, and so has to do the controller
            if (hcd->driver->reset_device)
                hcd->driver->reset_device(hcd, dev);

            usb_set_device_state(dev, USB_STATE_DEFAULT);

            return 0;
        }

        if (result == -ENODEV) return result;

        if (result == -ENOTCONN) {
            // Links with USB 3 can get stuck
            if (!super || warm || port_status(hub, port, &status, &change) || !needs_warm_reset(hub, status))
                return result;

            warm = true;
            delay = HUB_BH_RESET_TIME;
            continue;
        }

        delay = HUB_LONG_RESET_TIME;
    }

    pr_err("hub %s: port %d cannot be reset (%d)\n", hub->intf->dev.name, port, result);

    return result;
}

// New devices ---------------------------------------------------------------------------------------

// The controller has to notice that address or packet size have changed
static void renew_ep0(struct usb_device* dev) {
    usb_disable_endpoint(dev, 0, true);
    usb_enable_endpoint(dev, &dev->ep0, true);
}

static int set_address(struct usb_device* dev) {
    struct usb_hcd* hcd = bus_to_hcd(dev->bus);
    int result = hcd->driver->address_device
               ? hcd->driver->address_device(hcd, dev)
               : usb_control_msg(dev, usb_make_pipe(dev, PIPE_CONTROL, 0, USB_DIR_OUT) & ~(0x7FU << 8),
                                 USB_REQ_SET_ADDRESS, 0, dev->devnum, 0, NULL, 0, USB_CTRL_SET_TIMEOUT);

    if (result >= 0) {
        usb_set_device_state(dev, USB_STATE_ADDRESS);
        renew_ep0(dev);
        timer_sleep_ms(ADDRESS_RECOVERY);
    }

    return result;
}

// Reads the beginning of the device descriptor, which has the packet size of endpoint 0.
// Returns that, or an error.
static int read_packet_size(struct usb_device* dev, u32 pipe, int size) {
    struct usb_device_descriptor* desc = kzalloc(64);
    int result = -ENOMEM;

    for (int i = 0; desc && i < 3; i++) {
        result = usb_control_msg(dev, pipe, USB_REQ_GET_DESCRIPTOR, USB_DIR_IN, USB_DT_DEVICE << 8, 0, desc, size,
                                 USB_CTRL_GET_TIMEOUT);

        if (result >= 8 && desc->bDescriptorType == USB_DT_DEVICE && desc->bMaxPacketSize0) {
            result = desc->bMaxPacketSize0;
            break;
        }

        // With a larger packet than expected, the start is still good
        if (result >= 0)
            result = -EPROTO;
        if (result == -ENODEV || result == -ETIMEDOUT) break;
    }

    kfree(desc);

    return result;
}

static bool valid_packet_size(enum usb_device_speed speed, int size) {
    switch (speed) {
    case USB_SPEED_LOW:
        return size == 8;
    case USB_SPEED_FULL:
        return size == 8 || size == 16 || size == 32 || size == 64;
    case USB_SPEED_HIGH:
        return size == 64;
    default:
        return size == 512;
    }
}

static void find_tt(struct usb_hub* hub, struct usb_device* dev, int port) {
    struct usb_device* hdev = hub->hdev;

    dev->tt = NULL;
    dev->ttport = 0;

    if (dev->speed >= USB_SPEED_HIGH) return;

    if (hdev->tt) {
        dev->tt = hdev->tt;
        dev->ttport = hdev->ttport;
    } else if (hdev->speed == USB_SPEED_HIGH && hub->tt.hub) {
        dev->tt = &hub->tt;
        dev->ttport = port;
    }
}

// Resets a device, gives it its address and reads its descriptor. It has a number, but
// may not know it yet. The first attempts ask for the descriptor before that, because
// Windows does so, and some devices know nothing else.
static int init_port(struct usb_hub* hub, struct usb_device* dev, int port, int attempt) {
    static const u16 packet_sizes[] = { 64, 8, 64, 64, 64, 512, 512 };
    struct usb_hcd* hcd = bus_to_hcd(dev->bus);
    enum usb_device_speed old_speed = dev->speed;
    int size = -EIO;
    int result = reset_port(hub, port, dev, false);

    if (result < 0) return result;

    if (old_speed != USB_SPEED_UNKNOWN && dev->speed != old_speed) {
        dev->speed = old_speed;
        return -ENODEV;
    }

    dev->ep0.desc.wMaxPacketSize = packet_sizes[dev->speed];
    find_tt(hub, dev, port);
    renew_ep0(dev);

    bool new_scheme = dev->speed < USB_SPEED_SUPER && attempt < NEW_SCHEME_TRIES;

    if (new_scheme) {
        result = hcd->driver->enable_device ? hcd->driver->enable_device(hcd, dev) : 0;
        if (result < 0) return result;

        size = read_packet_size(dev, usb_rcvctrlpipe(dev, 0) & ~(0x7FU << 8), 64);

        if (size < 0) {
            if (size != -ENODEV)
                pr_warn("usb %s: no answer (%d)\n", dev->dev.name, size);

            return size;
        }

        result = reset_port(hub, port, dev, false);
        if (result < 0) return result;
        if (dev->speed != old_speed && old_speed != USB_SPEED_UNKNOWN) return -ENODEV;

        if (valid_packet_size(dev->speed, size))
            dev->ep0.desc.wMaxPacketSize = size;

        renew_ep0(dev);
    }

    for (int i = 0; i < SET_ADDRESS_TRIES; i++) {
        result = set_address(dev);
        if (result >= 0 || result == -ENODEV) break;

        timer_sleep_ms(200);
    }

    if (result < 0) {
        if (result != -ENODEV)
            pr_warn("usb %s: does not take address %d (%d)\n", dev->dev.name, dev->devnum, result);

        return result;
    }

    if (!new_scheme) {
        size = read_packet_size(dev, usb_rcvctrlpipe(dev, 0), 8);
        if (size < 0) return size;
    }

    if (dev->speed >= USB_SPEED_SUPER)
        size = size < 16 ? 1 << size : 0;

    if (!valid_packet_size(dev->speed, size)) {
        pr_err("usb %s: bad packet size %d\n", dev->dev.name, size);
        return -EMSGSIZE;
    }

    if (usb_endpoint_maxp(&dev->ep0.desc) != size) {
        dev->ep0.desc.wMaxPacketSize = size;
        renew_ep0(dev);
    }

    return 0;
}

// Reads what the device is, and makes it known. The drivers start here.
int usb_new_device(struct usb_device* dev) {
    int result = usb_get_configurations(dev);

    if (result < 0) return result;

    struct usb_device_descriptor* desc = &dev->descriptor;

    dev->product = usb_cache_string(dev, desc->iProduct);
    dev->manufacturer = usb_cache_string(dev, desc->iManufacturer);
    dev->serial = usb_cache_string(dev, desc->iSerialNumber);
    dev->dev.devt = MKDEV(USB_MAJOR, (dev->bus->busnum - 1) * USB_DEVICES_PER_BUS + dev->devnum - 1);
    snprintf(dev->node, sizeof(dev->node), "bus/usb/%03d/%03d", dev->bus->busnum, dev->devnum);
    dev->dev.devnode = dev->node;

    if (dev->parent)
        pr_info("usb %s: %s device %d is %04x:%04x, %s\n", dev->dev.name, usb_speed_string(dev->speed), dev->devnum,
                desc->idVendor, desc->idProduct, dev->product ? dev->product : "without a name");

    // Only now, because device_add() takes the reference to it
    dev->dev.parent = dev->parent ? &dev->parent->dev : dev->bus->controller;
    result = device_add(&dev->dev);

    if (result)
        dev->dev.parent = NULL;
    else
        usb_create_ep_dev(&dev->dev, &dev->ep0);

    return result;
}

static int debounce(struct usb_hub* hub, int port, u16* status) {
    u32 stable = 0;
    int connection = -1;

    for (u32 waited = 0; waited < DEBOUNCE_TIMEOUT; waited += DEBOUNCE_STEP) {
        u16 change;
        int result = port_status(hub, port, status, &change);

        if (result < 0) return result;

        if (!(change & USB_PORT_STAT_C_CONNECTION) && (*status & USB_PORT_STAT_CONNECTION) == connection) {
            stable += DEBOUNCE_STEP;
            if (stable >= DEBOUNCE_STABLE) return 0;
        } else {
            stable = 0;
            connection = *status & USB_PORT_STAT_CONNECTION;
        }

        if (change & USB_PORT_STAT_C_CONNECTION)
            clear_port_feature(hub, port, USB_PORT_FEAT_C_CONNECTION);

        timer_sleep_ms(DEBOUNCE_STEP);
    }

    return -ETIMEDOUT;
}

static void free_new_device(struct usb_device* dev) {
    struct usb_hcd* hcd = bus_to_hcd(dev->bus);

    usb_set_device_state(dev, USB_STATE_NOTATTACHED);
    usb_disable_endpoint(dev, 0, true);

    if (hcd->driver->free_dev)
        hcd->driver->free_dev(hcd, dev);

    usb_release_devnum(dev);
    usb_put_dev(dev);
}

static void connect_port(struct usb_hub* hub, int port) {
    struct usb_device* hdev = hub->hdev;
    struct usb_hcd* hcd = bus_to_hcd(hdev->bus);
    u16 status = 0;

    if (hub->ports[port].child) {
        usb_disconnect(hub->ports[port].child);
        hub->ports[port].child = NULL;
    }

    int result = debounce(hub, port, &status);

    if (result < 0 || !(status & USB_PORT_STAT_CONNECTION)) {
        // After too much current, the power may be off
        if (!result && !(status & (is_superspeed(hdev) ? USB_SS_PORT_STAT_POWER : USB_PORT_STAT_POWER)))
            set_port_feature(hub, port, USB_PORT_FEAT_POWER);

        return;
    }

    for (int i = 0; i < SET_CONFIG_TRIES; i++) {
        struct usb_device* dev = usb_alloc_dev(hdev, hdev->bus, port);
        if (!dev) return;

        dev->speed = is_superspeed(hdev) ? hdev->speed : USB_SPEED_UNKNOWN;
        usb_set_device_state(dev, USB_STATE_POWERED);
        result = usb_choose_devnum(dev);

        if (!result && hcd->driver->alloc_dev && !hcd->driver->alloc_dev(hcd, dev)) {
            pr_err("usb %s: the controller has no room for it\n", dev->dev.name);
            free_new_device(dev);
            return;
        }

        if (!result)
            result = init_port(hub, dev, port, i);

        if (!result) {
            int length = usb_get_device_descriptor(dev, &dev->descriptor);
            result = length < 0 ? length : 0;
        }

        if (!result) {
            hub->ports[port].child = dev;
            result = usb_new_device(dev);

            if (!result) return;

            hub->ports[port].child = NULL;
        }

        free_new_device(dev);

        if (result == -ENOTCONN || result == -ENODEV || result == -ESHUTDOWN) break;

        // Perhaps it helps to switch it off and on
        if (i == SET_CONFIG_TRIES / 2 - 1) {
            clear_port_feature(hub, port, USB_PORT_FEAT_POWER);
            timer_sleep_ms(2 * hub->descriptor.bPwrOn2PwrGood + 100);
            set_port_feature(hub, port, USB_PORT_FEAT_POWER);
            timer_sleep_ms(2 * hub->descriptor.bPwrOn2PwrGood + 100);
        }
    }

    bool handed_over = !hdev->parent && hcd->driver->port_handed_over && hcd->driver->port_handed_over(hcd, port);

    if (!handed_over && result != -ENOTCONN && result != -ENODEV && result != -ESHUTDOWN)
        pr_err("hub %s: the device on port %d does not work (%d)\n", hub->intf->dev.name, port, result);

    disable_port(hub, port);

    // Another controller may understand it
    if (!hdev->parent && hcd->driver->relinquish_port && result != -ENOTCONN && result != -ENODEV)
        hcd->driver->relinquish_port(hcd, port);
}

// Removing ---------------------------------------------------------------------------------------------

// Answers all requests about a device, or about any of a bus if `dev` is NULL
static void cancel_requests(struct usb_bus* bus, struct usb_device* dev) {
    struct bus_request* request;
    struct bus_request* next;
    u64 flags = lock_acquire_irqsave(&request_lock);

    list_for_each_entry_safe(request, next, &requests, node) {
        if (request->dev->bus != bus || (dev && request->dev != dev)) continue;

        list_del(&request->node);
        request->result = -ENODEV;
        complete(&request->done);
    }

    lock_release_irqrestore(&request_lock, flags);
}

void usb_disconnect(struct usb_device* dev) {
    struct usb_hcd* hcd = bus_to_hcd(dev->bus);

    // From now on, all new transfers fail, also those of devices behind it
    usb_set_device_state(dev, USB_STATE_NOTATTACHED);

    if (dev->parent)
        pr_info("usb %s: device %d is gone\n", dev->dev.name, dev->devnum);

    // Drivers may wait for them, and we for the drivers
    cancel_requests(dev->bus, dev);
    usb_get_dev(dev);
    mutex_lock(&dev->dev.lock);
    usb_disable_device(dev, true);
    mutex_unlock(&dev->dev.lock);
    usb_remove_ep_dev(&dev->ep0);
    device_unregister(&dev->dev);

    if (dev->parent && hcd->driver->free_dev)
        hcd->driver->free_dev(hcd, dev);

    usb_release_devnum(dev);
    usb_put_dev(dev);
}

// Resetting a working device ------------------------------------------------------------------------------

static int restore_device(struct usb_device* dev, struct usb_hub* hub) {
    struct usb_host_config* config = dev->actconfig;
    struct usb_device_descriptor desc;
    int result = -EIO;

    for (int i = 0; config && i < config->desc.bNumInterfaces; i++) {
        if (config->interface[i])
            usb_disable_interface(dev, config->interface[i], true);
    }

    for (int i = 0; i < SET_CONFIG_TRIES; i++) {
        result = init_port(hub, dev, dev->portnum, i);
        if (result >= 0 || result == -ENOTCONN || result == -ENODEV) break;
    }

    if (result >= 0)
        result = usb_get_device_descriptor(dev, &desc);
    if (result < 0) return result;

    // It might have new firmware now, or be another device
    if (memcmp(&desc, &dev->descriptor, sizeof(desc))) return -ENODEV;
    if (!config) return 0;

    result = usb_hcd_alloc_bandwidth(dev, config, NULL, NULL);

    if (result >= 0)
        result = usb_control_msg(dev, usb_sndctrlpipe(dev, 0), USB_REQ_SET_CONFIGURATION, 0,
                                 config->desc.bConfigurationValue, 0, NULL, 0, USB_CTRL_SET_TIMEOUT);
    if (result < 0) return result;

    usb_set_device_state(dev, USB_STATE_CONFIGURED);

    for (int i = 0; i < config->desc.bNumInterfaces; i++) {
        struct usb_interface* intf = config->interface[i];

        if (!intf) continue;

        struct usb_host_interface* alt = intf->cur_altsetting;

        if (alt->desc.bAlternateSetting) {
            result = usb_hcd_alloc_bandwidth(dev, NULL, usb_altnum_to_altsetting(intf, 0), alt);

            if (result >= 0)
                result = usb_control_msg(dev, usb_sndctrlpipe(dev, 0), USB_REQ_SET_INTERFACE, USB_RECIP_INTERFACE,
                                         alt->desc.bAlternateSetting, alt->desc.bInterfaceNumber, NULL, 0,
                                         USB_CTRL_SET_TIMEOUT);
            if (result < 0) return result;
        }

        usb_enable_interface(dev, intf, true);
    }

    return 0;
}

static struct usb_driver* bound_driver(struct usb_interface* intf) {
    return intf && intf->bound ? container_of(intf->dev.driver, struct usb_driver, driver) : NULL;
}

static int do_reset_device(struct usb_device* dev, int arg) {
    struct usb_hub* hub = dev->parent ? dev->parent->hub : NULL;
    struct usb_host_config* config = dev->actconfig;
    u32 released = 0;

    (void)arg;

    if (dev->state < USB_STATE_ADDRESS || !hub) return -EINVAL;

    for (int i = 0; config && i < config->desc.bNumInterfaces; i++) {
        struct usb_driver* driver = bound_driver(config->interface[i]);

        if (!driver) continue;

        if (driver->pre_reset && driver->post_reset) {
            driver->pre_reset(config->interface[i]);
        } else {
            released |= 1U << i;
            device_release_driver(&config->interface[i]->dev, &driver->driver);
        }
    }

    int result = restore_device(dev, hub);

    if (result < 0) {
        pr_warn("usb %s: lost while it was reset (%d)\n", dev->dev.name, result);

        // Find out later what is there
        hub->change_bits |= 1U << dev->portnum;
        usb_set_device_state(dev, USB_STATE_NOTATTACHED);
        kick_hub(hub);
    }

    for (int i = 0; config && i < config->desc.bNumInterfaces; i++) {
        struct usb_interface* intf = config->interface[i];
        struct usb_driver* driver = bound_driver(intf);

        if (driver && driver->post_reset)
            driver->post_reset(intf);
        else if (intf && (released >> i & 1) && result >= 0)
            device_attach(&intf->dev);
    }

    return result < 0 ? -ENODEV : 0;
}

// Runs a function in the thread of the bus, and waits for it
static int run_on_bus(struct usb_device* dev, int (*func)(struct usb_device*, int), int arg) {
    if (dev->bus->thread == current) return func(dev, arg);

    struct bus_request request = { .dev = dev, .func = func, .arg = arg };

    init_completion(&request.done);

    u64 flags = lock_acquire_irqsave(&request_lock);
    bool possible = dev->state != USB_STATE_NOTATTACHED && !dev->configuring && !dev->bus->stopping;

    if (possible)
        list_add_tail(&request.node, &requests);

    lock_release_irqrestore(&request_lock, flags);

    if (!possible) return -ENODEV;

    wake_up_all(&dev->bus->hub_wait);
    wait_for_completion(&request.done);

    return request.result;
}

int usb_reset_device(struct usb_device* dev) {
    return run_on_bus(dev, do_reset_device, 0);
}

static int do_set_configuration(struct usb_device* dev, int value) {
    // The drivers have to go, and might wait for a request that only we can fulfil
    __atomic_store_n(&dev->configuring, true, __ATOMIC_SEQ_CST);
    cancel_requests(dev->bus, dev);

    mutex_lock(&dev->dev.lock);
    int result = usb_set_configuration(dev, value);
    mutex_unlock(&dev->dev.lock);
    __atomic_store_n(&dev->configuring, false, __ATOMIC_SEQ_CST);

    return result;
}

int usb_change_configuration(struct usb_device* dev, int value) {
    return run_on_bus(dev, do_set_configuration, value);
}

// The thread ------------------------------------------------------------------------------------------------

static void port_event(struct usb_hub* hub, int port) {
    struct hub_port* p = &hub->ports[port];
    bool super = is_superspeed(hub->hdev);
    bool look = __atomic_fetch_and(&hub->change_bits, ~(1U << port), __ATOMIC_ACQ_REL) >> port & 1;
    u16 status, change;

    if (port_status(hub, port, &status, &change)) return;

    if (change & USB_PORT_STAT_C_CONNECTION) {
        clear_port_feature(hub, port, USB_PORT_FEAT_C_CONNECTION);
        look = true;
    }

    if (change & USB_PORT_STAT_C_ENABLE) {
        clear_port_feature(hub, port, USB_PORT_FEAT_C_ENABLE);

        // Hubs do that after errors
        if (!look && !(status & USB_PORT_STAT_ENABLE) && p->child) {
            pr_warn("hub %s: port %d was switched off, trying again\n", hub->intf->dev.name, port);
            look = true;
        }
    }

    if (change & USB_PORT_STAT_C_OVERCURRENT) {
        clear_port_feature(hub, port, USB_PORT_FEAT_C_OVER_CURRENT);
        p->over_current = status & USB_PORT_STAT_OVERCURRENT;

        if (p->over_current) {
            pr_err("hub %s: the device on port %d needs too much current\n", hub->intf->dev.name, port);
        } else {
            timer_sleep_ms(100);
            set_port_feature(hub, port, USB_PORT_FEAT_POWER);
        }
    }

    if (change & USB_PORT_STAT_C_RESET)
        clear_port_feature(hub, port, USB_PORT_FEAT_C_RESET);

    if (super) {
        if (change & USB_PORT_STAT_C_BH_RESET)
            clear_port_feature(hub, port, USB_PORT_FEAT_C_BH_PORT_RESET);
        if (change & USB_PORT_STAT_C_LINK_STATE)
            clear_port_feature(hub, port, USB_PORT_FEAT_C_PORT_LINK_STATE);
        if (change & USB_PORT_STAT_C_CONFIG_ERROR)
            clear_port_feature(hub, port, USB_PORT_FEAT_C_PORT_CONFIG_ERROR);

        if (needs_warm_reset(hub, status)) {
            reset_port(hub, port, NULL, true);
            look = true;
        }
    } else if (change & USB_PORT_STAT_C_SUSPEND) {
        clear_port_feature(hub, port, USB_PORT_FEAT_C_SUSPEND);
    }

    if (look)
        connect_port(hub, port);
}

static void hub_event(struct usb_hub* hub) {
    if (hub->hdev->state != USB_STATE_CONFIGURED) return;

    if (__atomic_load_n(&hub->error, __ATOMIC_ACQUIRE)) {
        pr_warn("hub %s: does not report changes (%d), trying again\n", hub->intf->dev.name, hub->error);
        timer_sleep_ms(100);
        usb_clear_halt(hub->hdev, hub->urb->pipe);
        hub->errors = 0;
        hub->error = 0;

        // Changes might have been missed
        __atomic_or_fetch(&hub->event_bits, ~0U, __ATOMIC_RELEASE);
        usb_submit_urb(hub->urb);
    }

    u32 events = __atomic_exchange_n(&hub->event_bits, 0, __ATOMIC_ACQ_REL);

    for (int port = 1; port <= hub->hdev->maxchild; port++) {
        if ((events | __atomic_load_n(&hub->change_bits, __ATOMIC_ACQUIRE)) >> port & 1)
            port_event(hub, port);
    }

    if (events & 1) {
        struct usb_hub_status status;

        if (hub_request(hub, GetHubStatus, 0, 0, &status, sizeof(status)) != sizeof(status)) return;

        if (status.wHubChange & HUB_CHANGE_LOCAL_POWER)
            hub_request(hub, ClearHubFeature, C_HUB_LOCAL_POWER, 0, NULL, 0);

        if (status.wHubChange & HUB_CHANGE_OVERCURRENT) {
            hub_request(hub, ClearHubFeature, C_HUB_OVER_CURRENT, 0, NULL, 0);
            timer_sleep_ms(500);
            power_ports(hub);
        }
    }
}

static struct bus_request* next_request(struct usb_bus* bus) {
    struct bus_request* request;
    struct bus_request* found = NULL;
    u64 flags = lock_acquire_irqsave(&request_lock);

    list_for_each_entry(request, &requests, node) {
        if (request->dev->bus == bus) {
            found = request;
            list_del(&request->node);
            break;
        }
    }

    lock_release_irqrestore(&request_lock, flags);

    return found;
}

static struct usb_hub* next_hub(struct usb_bus* bus) {
    struct usb_hub* hub = NULL;
    u64 flags = lock_acquire_irqsave(&bus->hub_lock);

    if (!list_empty(&bus->hub_events)) {
        hub = list_entry(bus->hub_events.next, struct usb_hub, event_node);
        list_del(&hub->event_node);
    }

    lock_release_irqrestore(&bus->hub_lock, flags);

    return hub;
}

// Whether the thread has something to do
static bool has_work(struct usb_bus* bus, bool dead) {
    if (__atomic_load_n(&bus->stopping, __ATOMIC_ACQUIRE)) return true;
    if (!dead && bus_to_hcd(bus)->state == HC_STATE_DEAD) return true;

    u64 flags = lock_acquire_irqsave(&bus->hub_lock);
    bool result = !list_empty(&bus->hub_events);

    lock_release_irqrestore(&bus->hub_lock, flags);

    struct bus_request* request;

    flags = lock_acquire_irqsave(&request_lock);

    list_for_each_entry(request, &requests, node)
        result |= request->dev->bus == bus;

    lock_release_irqrestore(&request_lock, flags);

    return result;
}

// Without its controller, no device works
static void remove_all(struct usb_bus* bus) {
    struct usb_hub* hub = bus->root_hub ? bus->root_hub->hub : NULL;

    for (int port = 1; hub && port <= hub->hdev->maxchild; port++) {
        if (hub->ports[port].child) {
            usb_disconnect(hub->ports[port].child);
            hub->ports[port].child = NULL;
        }
    }
}

int usb_hub_thread(void* arg) {
    struct usb_bus* bus = arg;
    bool dead = false;

    __atomic_store_n(&bus->thread, current, __ATOMIC_RELEASE);
    wake_up_all(&bus->hub_wait);

    for (;;) {
        wait_event(bus->hub_wait, has_work(bus, dead));

        if (__atomic_load_n(&bus->stopping, __ATOMIC_ACQUIRE)) break;

        if (!dead && bus_to_hcd(bus)->state == HC_STATE_DEAD) {
            dead = true;
            remove_all(bus);
        }

        struct bus_request* request = next_request(bus);

        if (request) {
            request->result = request->func(request->dev, request->arg);
            complete(&request->done);
        }

        struct usb_hub* hub = next_hub(bus);

        if (hub && !dead)
            hub_event(hub);
    }

    cancel_requests(bus, NULL);
    complete(&bus->thread_done);

    return 0;
}

static const struct usb_device_id hub_ids[] = {
    { .match_flags = USB_DEVICE_ID_MATCH_INT_CLASS, .bInterfaceClass = USB_CLASS_HUB },
    { 0 },
};

static struct usb_driver hub_driver = {
    .name = "hub",
    .probe = hub_probe,
    .disconnect = hub_disconnect,
    .id_table = hub_ids,
};

int hub_init(void) {
    return usb_register(&hub_driver);
}

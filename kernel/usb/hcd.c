#include <nucleus/irq/irq.h>
#include <nucleus/mem/dma.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include "internal.h"

// Between the core and the drivers of controllers

#define ROOT_HUB_POLL 250           // ms between looks at the ports
#define POLL_INTERVAL 4             // ms, if there are no interrupts
#define MISSED_LIMIT  3

static mutex_t bus_lock = MUTEX_INIT;
static u64 busses = 1;              // numbers in use; there is no bus 0
static spinlock_t urb_list_lock = SPINLOCK_INIT;

// The root hub ------------------------------------------------------------------------

// Vendor and product are those of Linux
#define ROOT_VENDOR 0x1D6B

static void root_device_descriptor(struct usb_hcd* hcd, struct usb_device_descriptor* desc) {
    bool super = hcd->speed >= USB_SPEED_SUPER, high = hcd->speed == USB_SPEED_HIGH;

    *desc = (struct usb_device_descriptor) {
        .bLength = USB_DT_DEVICE_SIZE, .bDescriptorType = USB_DT_DEVICE,
        .bcdUSB = super ? 0x0300 : high ? 0x0200 : 0x0110, .bDeviceClass = USB_CLASS_HUB,
        .bDeviceProtocol = super ? USB_HUB_PR_SS : high && hcd->tt_in_root ? USB_HUB_PR_HS_SINGLE_TT : 0,
        .bMaxPacketSize0 = super ? 9 : 64, .idVendor = ROOT_VENDOR, .idProduct = super ? 3 : high ? 2 : 1,
        .bcdDevice = 0x0606, .iManufacturer = 3, .iProduct = 2, .iSerialNumber = 1, .bNumConfigurations = 1,
    };
}

static int root_config_descriptor(struct usb_hcd* hcd, u8* buf) {
    bool super = hcd->speed >= USB_SPEED_SUPER;
    int length = USB_DT_CONFIG_SIZE + USB_DT_INTERFACE_SIZE + USB_DT_ENDPOINT_SIZE +
                 (super ? USB_DT_SS_EP_COMP_SIZE : 0);
    u8 desc[] = {
        9, USB_DT_CONFIG, length, 0, 1, 1, 0, USB_CONFIG_ATT_ONE | USB_CONFIG_ATT_SELFPOWER, 0,
        9, USB_DT_INTERFACE, 0, 0, 1, USB_CLASS_HUB, 0, 0, 0,
        7, USB_DT_ENDPOINT, USB_DIR_IN | 1, USB_ENDPOINT_XFER_INT, 4, 0, hcd->speed >= USB_SPEED_HIGH ? 12 : 255,
        6, USB_DT_SS_ENDPOINT_COMP, 0, 0, 2, 0,
    };

    memcpy(buf, desc, length);

    return length;
}

static int root_string(struct usb_hcd* hcd, u8 index, u8* buf) {
    static const u8 languages[4] = { 4, USB_DT_STRING, 0x09, 0x04 };
    char text[100];

    switch (index) {
    case 0:
        memcpy(buf, languages, sizeof(languages));
        return sizeof(languages);
    case 1:
        snprintf(text, sizeof(text), "%s", hcd->controller->name);
        break;
    case 2:
        snprintf(text, sizeof(text), "%s", hcd->product_desc);
        break;
    case 3:
        snprintf(text, sizeof(text), "Nucleus %s", hcd->driver->description);
        break;
    default:
        return -EPIPE;
    }

    int length = strlen(text);

    buf[0] = 2 + length * 2;
    buf[1] = USB_DT_STRING;

    for (int i = 0; i < length; i++) {
        buf[2 + i * 2] = text[i];
        buf[3 + i * 2] = 0;
    }

    return buf[0];
}

// Answers a control request to a root hub. Returns the length of the answer.
static int root_control(struct usb_hcd* hcd, struct usb_ctrlrequest* setup, u8* buf) {
    u16 type = setup->bRequestType << 8 | setup->bRequest;
    u16 value = setup->wValue, index = setup->wIndex, length = setup->wLength;

    switch (type) {
    case (USB_DIR_IN | USB_RECIP_DEVICE) << 8 | USB_REQ_GET_STATUS:
        buf[0] = 1 << USB_DEVICE_SELF_POWERED;
        buf[1] = 0;
        return 2;
    case (USB_DIR_IN | USB_RECIP_INTERFACE) << 8 | USB_REQ_GET_STATUS:
    case (USB_DIR_IN | USB_RECIP_ENDPOINT) << 8 | USB_REQ_GET_STATUS:
        buf[0] = buf[1] = 0;
        return 2;
    case (USB_DIR_IN | USB_RECIP_DEVICE) << 8 | USB_REQ_GET_CONFIGURATION:
        buf[0] = 1;
        return 1;
    case (USB_DIR_IN | USB_RECIP_INTERFACE) << 8 | USB_REQ_GET_INTERFACE:
        buf[0] = 0;
        return 1;
    case USB_REQ_SET_CONFIGURATION:
    case USB_REQ_SET_ADDRESS:
    case USB_REQ_CLEAR_FEATURE:
    case USB_REQ_SET_FEATURE:
    case USB_RECIP_ENDPOINT << 8 | USB_REQ_CLEAR_FEATURE:
    case USB_RECIP_INTERFACE << 8 | USB_REQ_SET_INTERFACE:
        return 0;
    case (USB_DIR_IN | USB_RECIP_DEVICE) << 8 | USB_REQ_GET_DESCRIPTOR:
        switch (value >> 8) {
        case USB_DT_DEVICE:
            root_device_descriptor(hcd, (struct usb_device_descriptor*)buf);
            return USB_DT_DEVICE_SIZE;
        case USB_DT_CONFIG:
            return root_config_descriptor(hcd, buf);
        case USB_DT_STRING:
            return root_string(hcd, value, buf);
        default:
            return -EPIPE;
        }
    case GetHubStatus:
    case GetPortStatus: {
        int error = hcd->driver->hub_control(hcd, type, value, index, buf, length);
        return error < 0 ? error : 4;
    }
    case GetHubDescriptor: {
        int error = hcd->driver->hub_control(hcd, type, value, index, buf, length);
        return error < 0 ? error : buf[0];
    }
    case ClearHubFeature:
    case ClearPortFeature:
    case SetHubFeature:
    case SetPortFeature:
    case SetHubDepth: {
        int error = hcd->driver->hub_control(hcd, type, value, index, buf, length);
        return error < 0 ? error : 0;
    }
    default:
        return -EPIPE;
    }
}

#define ROOT_BUFFER 256             // no answer is longer

static int root_enqueue_control(struct usb_hcd* hcd, struct urb* urb) {
    u64 flags = lock_acquire_irqsave(&hcd->rh_lock);
    int result = usb_hcd_link_urb_to_ep(hcd, urb);

    lock_release_irqrestore(&hcd->rh_lock, flags);
    if (result) return result;

    u8* buf = kzalloc(ROOT_BUFFER);
    int length = buf ? root_control(hcd, (struct usb_ctrlrequest*)urb->setup_packet, buf) : -ENOMEM;

    if (length > 0) {
        urb->actual_length = (u32)length < urb->transfer_buffer_length ? (u32)length : urb->transfer_buffer_length;
        memcpy(urb->transfer_buffer, buf, urb->actual_length);
    }

    kfree(buf);
    flags = lock_acquire_irqsave(&hcd->rh_lock);
    usb_hcd_unlink_urb_from_ep(hcd, urb);
    lock_release_irqrestore(&hcd->rh_lock, flags);
    usb_hcd_giveback_urb(hcd, urb, length < 0 ? length : 0);

    return 0;
}

static int root_enqueue_status(struct usb_hcd* hcd, struct urb* urb) {
    u64 flags = lock_acquire_irqsave(&hcd->rh_lock);
    int result = hcd->status_urb ? -EBUSY : usb_hcd_link_urb_to_ep(hcd, urb);

    if (!result) {
        hcd->status_urb = urb;
        urb->hcpriv = hcd;
    }

    lock_release_irqrestore(&hcd->rh_lock, flags);

    return result;
}

static int root_dequeue(struct usb_hcd* hcd, struct urb* urb, int status) {
    u64 flags = lock_acquire_irqsave(&hcd->rh_lock);
    int result = usb_hcd_check_unlink_urb(hcd, urb, status);
    // Control requests are over before anybody can stop them
    bool stopped = !result && urb == hcd->status_urb;

    if (stopped) {
        hcd->status_urb = NULL;
        usb_hcd_unlink_urb_from_ep(hcd, urb);
    }

    lock_release_irqrestore(&hcd->rh_lock, flags);

    if (stopped)
        usb_hcd_giveback_urb(hcd, urb, status);

    return result;
}

void usb_hcd_poll_rh_status(struct usb_hcd* hcd) {
    u8 changes[8] = { 0 };

    if (hcd->state != HC_STATE_RUNNING || !hcd->registered) return;

    int length = hcd->driver->hub_status_data(hcd, changes);
    if (length <= 0) return;

    u64 flags = lock_acquire_irqsave(&hcd->rh_lock);
    struct urb* urb = hcd->status_urb;

    if (urb) {
        hcd->status_urb = NULL;
        urb->actual_length = (u32)length < urb->transfer_buffer_length ? (u32)length : urb->transfer_buffer_length;
        memcpy(urb->transfer_buffer, changes, urb->actual_length);
        usb_hcd_unlink_urb_from_ep(hcd, urb);
    }

    lock_release_irqrestore(&hcd->rh_lock, flags);

    // Without a URB, the bits are still there next time
    if (urb)
        usb_hcd_giveback_urb(hcd, urb, 0);
}

// Interrupts can get lost if the firmware tells us the wrong line. If there was work
// but no interrupt several times in a row, do without them.
static void check_interrupts(struct usb_hcd* hcd) {
    u32 irqs = __atomic_load_n(&hcd->irqs, __ATOMIC_RELAXED);
    bool found = hcd->driver->irq && hcd->driver->irq(hcd);

    if (hcd->polling) return;

    if (irqs != hcd->irqs_seen)
        hcd->irqs_missed = 0;
    else if (found && ++hcd->irqs_missed >= MISSED_LIMIT) {
        pr_warn("%s %s: interrupt %u does not arrive, looking for work every %d ms\n", hcd->driver->description,
                hcd->controller->name, hcd->irq, POLL_INTERVAL);
        hcd->polling = true;
    }

    hcd->irqs_seen = irqs;
}

static void root_timer(struct timer_list* timer) {
    struct usb_hcd* hcd = container_of(timer, struct usb_hcd, rh_timer);

    if (hcd->state != HC_STATE_RUNNING) return;

    // Drivers with own interrupts have to care themselves
    if (usb_hcd_is_primary(hcd) && (hcd->irq || hcd->polling))
        check_interrupts(hcd);

    usb_hcd_poll_rh_status(hcd);

    if (hcd->state == HC_STATE_RUNNING)
        mod_timer(timer, timer_ticks() + (hcd->polling ? POLL_INTERVAL : ROOT_HUB_POLL));
}

// URBs -----------------------------------------------------------------------------------

int usb_hcd_link_urb_to_ep(struct usb_hcd* hcd, struct urb* urb) {
    int result = 0;

    lock_acquire(&urb_list_lock);

    if (__atomic_load_n(&urb->reject, __ATOMIC_SEQ_CST))
        result = -EPERM;
    else if (!urb->ep->enabled)
        result = -ENOENT;
    else if (urb->dev->state == USB_STATE_NOTATTACHED)
        result = -ENODEV;
    else if (hcd->state != HC_STATE_RUNNING)
        result = -ESHUTDOWN;

    if (!result) {
        urb->unlinked = 0;
        list_add_tail(&urb->urb_list, &urb->ep->urb_list);
    }

    lock_release(&urb_list_lock);

    return result;
}

int usb_hcd_check_unlink_urb(struct usb_hcd* hcd, struct urb* urb, int status) {
    struct urb* other;
    int result = -EIDRM;

    (void)hcd;
    lock_acquire(&urb_list_lock);

    list_for_each_entry(other, &urb->ep->urb_list, urb_list) {
        if (other == urb) {
            result = urb->unlinked ? -EBUSY : 0;
            break;
        }
    }

    if (!result)
        urb->unlinked = status;

    lock_release(&urb_list_lock);

    return result;
}

void usb_hcd_unlink_urb_from_ep(struct usb_hcd* hcd, struct urb* urb) {
    (void)hcd;
    lock_acquire(&urb_list_lock);
    list_del(&urb->urb_list);
    lock_release(&urb_list_lock);
}

// Makes a copy of a buffer that the controller cannot reach
static int map_buffer(struct usb_hcd* hcd, void* data, usize size, bool in, u64* dma, void** bounce) {
    if (!size || dma_map(data, size, hcd->dma_mask, dma)) return 0;

    *bounce = dma_alloc_coherent(size, hcd->dma_mask, dma);
    if (!*bounce) return -ENOMEM;

    if (!in)
        memcpy(*bounce, data, size);

    return 0;
}

static void unmap_urb(struct urb* urb) {
    if (urb->bounce) {
        // Isochronous data can have holes, so the whole buffer counts
        if (urb->transfer_flags & URB_DIR_IN)
            memcpy(urb->transfer_buffer, urb->bounce,
                   usb_pipeisoc(urb->pipe) ? urb->transfer_buffer_length : urb->actual_length);

        dma_free_coherent(urb->bounce, urb->transfer_buffer_length);
    }

    dma_free_coherent(urb->setup_bounce, sizeof(struct usb_ctrlrequest));
    urb->bounce = urb->setup_bounce = NULL;
}

static int map_urb(struct usb_hcd* hcd, struct urb* urb) {
    if (hcd->driver->flags & HCD_PIO) return 0;

    int error = usb_pipecontrol(urb->pipe) ? map_buffer(hcd, urb->setup_packet, sizeof(struct usb_ctrlrequest), false,
                                                        &urb->setup_dma, &urb->setup_bounce) : 0;

    if (!error)
        error = map_buffer(hcd, urb->transfer_buffer, urb->transfer_buffer_length, urb->transfer_flags & URB_DIR_IN,
                           &urb->transfer_dma, &urb->bounce);

    return error;
}

int usb_hcd_submit_urb(struct urb* urb) {
    struct usb_hcd* hcd = bus_to_hcd(urb->dev->bus);
    int result;

    usb_get_urb(urb);
    __atomic_add_fetch(&urb->use_count, 1, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&urb->dev->urbnum, 1, __ATOMIC_RELAXED);

    if (!urb->dev->parent) {
        result = usb_pipecontrol(urb->pipe) ? root_enqueue_control(hcd, urb)
               : usb_pipeint(urb->pipe) ? root_enqueue_status(hcd, urb) : -EINVAL;
    } else {
        result = map_urb(hcd, urb);

        if (!result)
            result = hcd->driver->urb_enqueue(hcd, urb);

        if (result) {
            urb->actual_length = 0;
            unmap_urb(urb);
        }
    }

    if (result) {
        urb->hcpriv = NULL;
        urb->status = result;
        usb_urb_done(urb);
    }

    return result;
}

int usb_hcd_unlink_urb(struct urb* urb, int status) {
    struct usb_device* dev = usb_get_dev(urb->dev);
    struct usb_hcd* hcd = bus_to_hcd(dev->bus);
    int result = -EIDRM;

    if (__atomic_load_n(&urb->use_count, __ATOMIC_SEQ_CST))
        result = dev->parent ? hcd->driver->urb_dequeue(hcd, urb, status) : root_dequeue(hcd, urb, status);

    usb_put_dev(dev);

    return result ? result : -EINPROGRESS;
}

void usb_hcd_giveback_urb(struct usb_hcd* hcd, struct urb* urb, int status) {
    (void)hcd;
    urb->hcpriv = NULL;

    if (urb->unlinked)
        status = urb->unlinked;
    else if (!status && (urb->transfer_flags & URB_SHORT_NOT_OK) && urb->actual_length < urb->transfer_buffer_length)
        status = -EREMOTEIO;

    unmap_urb(urb);
    urb->status = status;
    urb->complete(urb);
    usb_urb_done(urb);
}

// Endpoints --------------------------------------------------------------------------------

// Stops all URBs of an endpoint, and waits until the controller has returned them. The
// endpoint has been disabled, so there are no new ones.
void usb_hcd_flush_endpoint(struct usb_device* dev, struct usb_host_endpoint* ep) {
    struct usb_hcd* hcd = bus_to_hcd(dev->bus);

    for (;;) {
        struct urb* found = NULL;
        struct urb* urb;
        u64 flags = lock_acquire_irqsave(&urb_list_lock);
        bool empty = list_empty(&ep->urb_list);

        list_for_each_entry(urb, &ep->urb_list, urb_list) {
            if (!urb->unlinked) {
                found = usb_get_urb(urb);
                break;
            }
        }

        lock_release_irqrestore(&urb_list_lock, flags);

        if (empty) return;

        if (found) {
            if (dev->parent)
                hcd->driver->urb_dequeue(hcd, found, -ESHUTDOWN);
            else
                root_dequeue(hcd, found, -ESHUTDOWN);

            usb_free_urb(found);
        } else {
            timer_sleep_ms(1);
        }
    }
}

void usb_hcd_disable_endpoint(struct usb_device* dev, struct usb_host_endpoint* ep) {
    struct usb_hcd* hcd = bus_to_hcd(dev->bus);

    if (dev->parent && hcd->driver->endpoint_disable)
        hcd->driver->endpoint_disable(hcd, ep);
}

void usb_hcd_reset_endpoint(struct usb_device* dev, struct usb_host_endpoint* ep) {
    struct usb_hcd* hcd = bus_to_hcd(dev->bus);

    if (dev->parent && hcd->driver->endpoint_reset) {
        hcd->driver->endpoint_reset(hcd, ep);
        return;
    }

    usb_settoggle(dev, usb_endpoint_num(&ep->desc), !usb_endpoint_dir_in(&ep->desc), 0);

    if (usb_endpoint_xfer_control(&ep->desc))
        usb_settoggle(dev, usb_endpoint_num(&ep->desc), true, 0);
}

static int change_endpoints(struct usb_hcd* hcd, struct usb_device* dev, struct usb_host_interface* alt, bool add) {
    int result = 0;

    for (int i = 0; !result && alt && i < alt->desc.bNumEndpoints; i++)
        result = add ? hcd->driver->add_endpoint(hcd, dev, &alt->endpoint[i])
                     : hcd->driver->drop_endpoint(hcd, dev, &alt->endpoint[i]);

    return result;
}

static int change_configuration(struct usb_hcd* hcd, struct usb_device* dev, struct usb_host_config* config, bool add) {
    int result = 0;

    for (int i = 0; !result && i < config->desc.bNumInterfaces; i++) {
        struct usb_interface_cache* cache = &config->intf_cache[i];
        struct usb_host_interface* first = cache->altsetting;

        for (u32 j = 0; j < cache->num_altsetting; j++) {
            if (!cache->altsetting[j].desc.bAlternateSetting)
                first = &cache->altsetting[j];
        }

        result = change_endpoints(hcd, dev, first, add);
    }

    return result;
}

// Takes back usb_hcd_alloc_bandwidth(), if the device refused the configuration
void usb_hcd_drop_configuration(struct usb_device* dev, struct usb_host_config* config) {
    struct usb_hcd* hcd = bus_to_hcd(dev->bus);

    if (!config || !dev->parent || !hcd->driver->check_bandwidth) return;

    if (change_configuration(hcd, dev, config, false) || hcd->driver->check_bandwidth(hcd, dev))
        hcd->driver->reset_bandwidth(hcd, dev);
}

// Tells a controller that wants to know which endpoints a new configuration has (none
// if it is NULL), or the new setting of an interface if there is one
int usb_hcd_alloc_bandwidth(struct usb_device* dev, struct usb_host_config* config,
                            struct usb_host_interface* old, struct usb_host_interface* new) {
    struct usb_hcd* hcd = bus_to_hcd(dev->bus);
    int result = 0;

    if (!dev->parent || !hcd->driver->check_bandwidth) return 0;

    if (new) {
        result = change_endpoints(hcd, dev, old, false);

        if (!result)
            result = change_endpoints(hcd, dev, new, true);
    } else {
        for (int i = 1; !result && i < 16; i++) {
            if (dev->ep_in[i])
                result = hcd->driver->drop_endpoint(hcd, dev, dev->ep_in[i]);
            if (!result && dev->ep_out[i])
                result = hcd->driver->drop_endpoint(hcd, dev, dev->ep_out[i]);
        }

        if (!result && config)
            result = change_configuration(hcd, dev, config, true);
    }

    if (!result)
        result = hcd->driver->check_bandwidth(hcd, dev);
    if (result < 0)
        hcd->driver->reset_bandwidth(hcd, dev);

    return result;
}

// From chapter 5 of the USB 2 specification
i64 usb_calc_bus_time(enum usb_device_speed speed, bool input, bool isoc, int bytes) {
    i64 bits = 7LL * 8 * bytes / 6;         // with the worst bit stuffing

    switch (speed) {
    case USB_SPEED_LOW:
        return input ? 64060 + 2 * 333 + 1000 + 67667 * (31 + 10 * bits) / 1000
                     : 64107 + 2 * 333 + 1000 + 66700 * (31 + 10 * bits) / 1000;
    case USB_SPEED_FULL:
        return (isoc ? input ? 7268 : 6265 : 9107) + 1000 + 8354 * (31 + 10 * bits) / 1000;
    default:
        return ((isoc ? 38 : 55) * 8 * 2083 + 2083 * (3 + bits)) / 1000 + 5;
    }
}

// Registration --------------------------------------------------------------------------------

static struct usb_hcd* create_hcd(const struct hc_driver* driver, struct device* controller, struct usb_hcd* primary) {
    struct usb_hcd* hcd = kzalloc(sizeof(*hcd) + driver->hcd_priv_size);
    if (!hcd) return NULL;

    hcd->count = 1;
    hcd->driver = driver;
    hcd->controller = get_device(controller);
    hcd->self.controller = controller;
    hcd->product_desc = driver->product_desc;
    hcd->dma_mask = DMA_BIT_MASK(32);
    hcd->primary_hcd = primary ? primary : hcd;
    hcd->speed = driver->flags & HCD_USB3 ? USB_SPEED_SUPER
               : driver->flags & HCD_USB2 ? USB_SPEED_HIGH : USB_SPEED_FULL;
    lock_init(&hcd->rh_lock);
    timer_setup(&hcd->rh_timer, root_timer);
    lock_init(&hcd->self.hub_lock);
    INIT_LIST_HEAD(&hcd->self.hub_events);
    init_waitqueue_head(&hcd->self.hub_wait);
    init_completion(&hcd->self.thread_done);

    return hcd;
}

struct usb_hcd* usb_create_hcd(const struct hc_driver* driver, struct device* controller) {
    return create_hcd(driver, controller, NULL);
}

struct usb_hcd* usb_create_shared_hcd(const struct hc_driver* driver, struct device* controller,
                                      struct usb_hcd* primary) {
    struct usb_hcd* hcd = create_hcd(driver, controller, primary);

    if (hcd) {
        hcd->shared_hcd = primary;
        hcd->dma_mask = primary->dma_mask;
        primary->shared_hcd = hcd;
        usb_get_hcd(primary);
    }

    return hcd;
}

struct usb_hcd* usb_get_hcd(struct usb_hcd* hcd) {
    __atomic_add_fetch(&hcd->count, 1, __ATOMIC_RELAXED);
    return hcd;
}

void usb_put_hcd(struct usb_hcd* hcd) {
    if (!hcd || __atomic_sub_fetch(&hcd->count, 1, __ATOMIC_ACQ_REL)) return;

    if (!usb_hcd_is_primary(hcd)) {
        hcd->primary_hcd->shared_hcd = NULL;
        usb_put_hcd(hcd->primary_hcd);
    }

    put_device(hcd->controller);
    kfree(hcd);
}

static void hcd_interrupt(interrupt_frame_t* frame, void* ctx) {
    struct usb_hcd* hcd = ctx;

    (void)frame;

    // In every state, as nobody else can make the controller release the line
    if (hcd->driver->irq(hcd))
        __atomic_add_fetch(&hcd->irqs, 1, __ATOMIC_RELAXED);
}

static int register_root_hub(struct usb_hcd* hcd) {
    struct usb_device* root = usb_alloc_dev(NULL, &hcd->self, 0);
    if (!root) return -ENOMEM;

    root->speed = hcd->speed;
    root->devnum = 1;
    hcd->self.devmap[0] |= 2;
    hcd->self.devnum_next = 2;
    hcd->self.root_hub = root;
    root->ep0.desc.wMaxPacketSize = hcd->speed >= USB_SPEED_SUPER ? 512 : 64;
    usb_set_device_state(root, USB_STATE_ADDRESS);

    int result = usb_get_device_descriptor(root, &root->descriptor);

    if (result >= 0)
        result = usb_new_device(root);

    if (result < 0) {
        hcd->self.root_hub = NULL;
        usb_set_device_state(root, USB_STATE_NOTATTACHED);
        usb_put_dev(root);
        return result;
    }

    hcd->registered = true;

    return 0;
}

static void stop_polling(struct usb_hcd* hcd) {
    hcd->state = HC_STATE_HALT;

    // Twice, as it may just have started itself again
    del_timer_sync(&hcd->rh_timer);
    del_timer_sync(&hcd->rh_timer);
}

static void stop_hcd(struct usb_hcd* hcd) {
    hcd->registered = false;

    // First the thread, so that it finds no new devices
    if (hcd->self.thread) {
        __atomic_store_n(&hcd->self.stopping, true, __ATOMIC_RELEASE);
        wake_up_all(&hcd->self.hub_wait);
        wait_for_completion(&hcd->self.thread_done);
        hcd->self.thread = NULL;
    }

    if (hcd->self.root_hub) {
        usb_disconnect(hcd->self.root_hub);
        hcd->self.root_hub = NULL;
    }

    stop_polling(hcd);
    hcd->driver->stop(hcd);

    if (hcd->irq && usb_hcd_is_primary(hcd))
        irq_unregister(hcd->irq, hcd_interrupt, hcd);

    mutex_lock(&bus_lock);
    busses &= ~(1ULL << hcd->self.busnum);
    mutex_unlock(&bus_lock);
}

int usb_add_hcd(struct usb_hcd* hcd, u32 irq) {
    const struct hc_driver* driver = hcd->driver;

    mutex_lock(&bus_lock);
    hcd->self.busnum = ~busses ? __builtin_ctzll(~busses) : 0;
    busses |= 1ULL << hcd->self.busnum;
    mutex_unlock(&bus_lock);

    if (!hcd->self.busnum) return -E2BIG;

    int result = driver->reset ? driver->reset(hcd) : 0;

    // The driver knows by now whether interrupts can be used
    if (!result && usb_hcd_is_primary(hcd) && irq) {
        snprintf(hcd->irq_name, sizeof(hcd->irq_name), "%s:usb%d", driver->description, hcd->self.busnum);

        if (irq_register(irq, hcd_interrupt, hcd, hcd->irq_name))
            hcd->irq = irq;
    }

    if (usb_hcd_is_primary(hcd) && !hcd->irq && driver->irq)
        hcd->polling = true;

    if (!result)
        result = driver->start(hcd);

    if (result < 0) {
        if (hcd->irq)
            irq_unregister(hcd->irq, hcd_interrupt, hcd);

        mutex_lock(&bus_lock);
        busses &= ~(1ULL << hcd->self.busnum);
        mutex_unlock(&bus_lock);
        pr_err("%s %s: cannot start (%d)\n", driver->description, hcd->controller->name, result);

        return result;
    }

    hcd->state = HC_STATE_RUNNING;
    mod_timer(&hcd->rh_timer, timer_ticks() + ROOT_HUB_POLL);
    pr_info("%s %s: %s, bus %d, irq %u\n", driver->description, hcd->controller->name, hcd->product_desc,
            hcd->self.busnum, hcd->primary_hcd->irq);

    // Set by the thread itself, which nobody asks before there is a root hub
    char name[TASK_COMM_LEN];

    snprintf(name, sizeof(name), "usb-hub/%d", hcd->self.busnum);

    if (kernel_thread(usb_hub_thread, &hcd->self, name, -1) < 0) {
        result = -ENOMEM;
    } else {
        wait_event(hcd->self.hub_wait, __atomic_load_n(&hcd->self.thread, __ATOMIC_ACQUIRE));
        result = register_root_hub(hcd);
    }

    if (result < 0)
        stop_hcd(hcd);

    return result;
}

void usb_hcd_shutdown(struct usb_hcd* hcd) {
    if (hcd->shared_hcd)
        stop_polling(hcd->shared_hcd);

    stop_polling(hcd);
    hcd->driver->shutdown(hcd);
    pr_info("%s %s: stopped\n", hcd->driver->description, hcd->controller->name);
}

void usb_remove_hcd(struct usb_hcd* hcd) {
    pr_info("%s %s: removing bus %d\n", hcd->driver->description, hcd->controller->name, hcd->self.busnum);
    stop_hcd(hcd);
}

void usb_hc_died(struct usb_hcd* hcd) {
    pr_crit("%s %s: the controller does not work any more\n", hcd->driver->description, hcd->controller->name);
    hcd->state = HC_STATE_DEAD;

    if (hcd->shared_hcd)
        hcd->shared_hcd->state = HC_STATE_DEAD;

    // The thread takes the devices away
    wake_up_all(&hcd->self.hub_wait);

    if (hcd->shared_hcd)
        wake_up_all(&hcd->shared_hcd->self.hub_wait);
}

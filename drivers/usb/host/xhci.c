#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/mem/dma.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include "xhci.h"

#define COMMAND_SEGMENTS  2
#define EVENT_SEGMENTS    4
#define TRANSFER_SEGMENTS 2         // but one for control transfers

#define MODERATION 160              // at least 40 µs between interrupts
#define MAX_USB3_PORTS 15           // more do not fit into the descriptor of a hub

#define PCI_VENDOR_INTEL 0x8086
#define INTEL_USB2_ROUTE 0xD0       // which ports belong to this controller, and
#define INTEL_USB2_MASK  0xD4       // which can
#define INTEL_USB3_ROUTE 0xD8
#define INTEL_USB3_MASK  0xDC

// Endpoints -----------------------------------------------------------------------------

static int log2_floor(u32 value) {
    return 31 - __builtin_clz(value | 1);
}

static int clamp(int value, int low, int high) {
    return value < low ? low : value > high ? high : value;
}

// Time between transfers, as a power of two of microframes [6.2.3.6]
static u32 get_interval(struct usb_device* udev, struct usb_endpoint_descriptor* desc) {
    if (!usb_endpoint_xfer_int(desc) && !usb_endpoint_xfer_isoc(desc)) return 0;
    if (udev->speed >= USB_SPEED_HIGH) return clamp(desc->bInterval, 1, 16) - 1;
    if (usb_endpoint_xfer_isoc(desc)) return clamp(desc->bInterval, 1, 16) - 1 + 3;

    return clamp(log2_floor(desc->bInterval * 8), 3, 10);
}

static void init_context(struct xhci_ep* ep) {
    struct usb_device* udev = ep->dev->udev;
    struct usb_endpoint_descriptor* desc = &ep->host->desc;
    struct usb_ss_ep_comp_descriptor* comp = &ep->host->ss_ep_comp;
    bool super = udev->speed >= USB_SPEED_SUPER;
    bool control = usb_endpoint_xfer_control(desc), isoc = usb_endpoint_xfer_isoc(desc);
    bool periodic = isoc || usb_endpoint_xfer_int(desc);
    u32 type = control ? XHCI_EP_CONTROL : usb_endpoint_type(desc) + (usb_endpoint_dir_in(desc) ? 4 : 0);
    u32 mult = super && isoc ? comp->bmAttributes & 3 : 0;

    ep->max_packet = usb_endpoint_maxp(desc);
    ep->burst = control ? 1 : super ? comp->bMaxBurst + 1 : periodic ? usb_endpoint_maxp_mult(desc) : 1;

    // The most data in one interval
    u32 payload = !periodic ? 0 : super && comp->wBytesPerInterval ? comp->wBytesPerInterval
                : ep->max_packet * ep->burst * (mult + 1);
    // Usual size of a transfer, for planning
    u32 average = control ? 8 : periodic ? payload : 3072;

    ep->context[0] = payload >> 16 << 24 | get_interval(udev, desc) << 16 | mult << 8;
    ep->context[1] = ep->max_packet << 16 | (ep->burst - 1) << 8 | type << 3 | XHCI_EP_ERRORS(isoc ? 0 : 3);
    ep->context[4] = (payload & 0xFFFF) << 16 | average;
}

// The endpoint starts where its ring is now
static void put_context(struct xhci_device* dev, struct xhci_ep* ep) {
    u64 position = xhci_ring_position(&ep->ring);
    u32* context = xhci_input(dev, ep->dci);

    memcpy(context, ep->context, sizeof(ep->context));
    context[2] = position;
    context[3] = position >> 32;
}

static void free_ep(struct xhci_ep* ep) {
    if (!ep) return;

    if (ep->host->hcpriv == ep)
        ep->host->hcpriv = NULL;

    xhci_free_ring(&ep->ring);
    kfree(ep);
}

static struct xhci_ep* alloc_ep(struct xhci_device* dev, struct usb_host_endpoint* host) {
    struct xhci_ep* ep = kzalloc(sizeof(*ep));
    int number = usb_endpoint_num(&host->desc);

    if (!ep) return NULL;

    ep->dev = dev;
    ep->host = host;
    ep->dci = number ? number * 2 + usb_endpoint_dir_in(&host->desc) : 1;
    ep->clean = true;
    INIT_LIST_HEAD(&ep->tds);
    INIT_LIST_HEAD(&ep->waiting);
    INIT_LIST_HEAD(&ep->retired);
    init_context(ep);

    if (!xhci_alloc_ring(dev->xhci, &ep->ring, ep->dci == 1 ? 1 : TRANSFER_SEGMENTS)) {
        kfree(ep);
        return NULL;
    }

    return ep;
}

// Devices ----------------------------------------------------------------------------------

static struct xhci_device* find_device(struct usb_hcd* hcd, struct usb_device* udev) {
    return to_xhci(hcd)->devices[udev->slot_id];
}

static u32 slot_state(struct xhci_device* dev) {
    return XHCI_SLOT_STATE(__atomic_load_n(&xhci_output(dev, 0)[3], __ATOMIC_ACQUIRE));
}

static int command_error(struct xhci_device* dev, cstr what, int code) {
    if (code == XHCI_SUCCESS) return 0;
    if (code < 0) return code;

    if (dev->udev->state != USB_STATE_NOTATTACHED)
        pr_warn("usb %s: the controller cannot %s (%d)\n", dev->udev->dev.name, what, code);

    switch (code) {
    case XHCI_RESOURCE_ERROR:
        return -ENOMEM;
    case XHCI_BANDWIDTH_ERROR:
    case XHCI_SECONDARY_BANDWIDTH:
        return -ENOSPC;
    case XHCI_INCOMPATIBLE:
        return -ENODEV;
    case XHCI_TRANSACTION_ERROR:
        return -EPROTO;
    case XHCI_COMMAND_ABORTED:
        return -ETIMEDOUT;
    default:
        return -EINVAL;
    }
}

// Runs a command with the input contexts. `drop` and `add` say which of them count.
static int run_with_input(struct xhci_device* dev, u32 type, u32 flags, u32 drop, u32 add) {
    u32* control = xhci_input(dev, -1);

    control[0] = drop;
    control[1] = add;

    return xhci_command(dev->xhci, dev->input_dma, XHCI_TRB_TYPE(type) | flags | XHCI_TRB_SLOT(dev->slot), NULL);
}

// What the controller already knows about the device, without the fields that are its own
static void copy_slot(struct xhci_device* dev) {
    u32* slot = xhci_input(dev, 0);

    memset(dev->input, 0, PAGE_SIZE);
    memcpy(slot, xhci_output(dev, 0), 3 * sizeof(u32));
}

static void free_device(struct xhci* xhci, struct xhci_device* dev) {
    u64 flags = lock_acquire_irqsave(&xhci->lock);

    xhci->devices[dev->slot] = NULL;
    xhci->contexts[dev->slot] = 0;
    xhci_unlock(xhci, flags);

    for (int i = 0; i < XHCI_CONTEXTS; i++) {
        free_ep(dev->eps[i]);
        free_ep(dev->new_eps[i]);
    }

    dma_free_coherent(dev->input, PAGE_SIZE);
    dma_free_coherent(dev->output, PAGE_SIZE);
    kfree(dev);
}

static void xhci_free_dev(struct usb_hcd* hcd, struct usb_device* udev) {
    struct xhci* xhci = to_xhci(hcd);
    struct xhci_device* dev = find_device(hcd, udev);

    if (!dev) return;

    // Until this is done, the controller can use the contexts
    xhci_command(xhci, 0, XHCI_TRB_TYPE(XHCI_TRB_DISABLE_SLOT) | XHCI_TRB_SLOT(dev->slot), NULL);
    udev->slot_id = 0;
    free_device(xhci, dev);
}

static bool xhci_alloc_dev(struct usb_hcd* hcd, struct usb_device* udev) {
    struct xhci* xhci = to_xhci(hcd);
    int slot;
    int code = xhci_command(xhci, 0, XHCI_TRB_TYPE(XHCI_TRB_ENABLE_SLOT) | xhci_get_hub(hcd)->slot_type << 16, &slot);

    if (code != XHCI_SUCCESS || !slot || slot > xhci->max_slots) return false;

    struct xhci_device* dev = kzalloc(sizeof(*dev));

    if (dev) {
        dev->xhci = xhci;
        dev->udev = udev;
        dev->slot = slot;
        mutex_init(&dev->lock);
        dev->input = dma_alloc_coherent(PAGE_SIZE, hcd->dma_mask, &dev->input_dma);
        dev->output = dma_alloc_coherent(PAGE_SIZE, hcd->dma_mask, &dev->output_dma);
        dev->eps[1] = alloc_ep(dev, &udev->ep0);
    }

    if (!dev || !dev->input || !dev->output || !dev->eps[1]) {
        xhci_command(xhci, 0, XHCI_TRB_TYPE(XHCI_TRB_DISABLE_SLOT) | XHCI_TRB_SLOT(slot), NULL);
        if (dev)
            free_device(xhci, dev);
        return false;
    }

    udev->ep0.hcpriv = dev->eps[1];
    udev->slot_id = slot;

    u64 flags = lock_acquire_irqsave(&xhci->lock);
    xhci->devices[slot] = dev;
    xhci->contexts[slot] = dev->output_dma;
    xhci_unlock(xhci, flags);

    return true;
}

// Which port of the controller it is behind, however many hubs are in between
static int root_port(struct usb_hcd* hcd, struct usb_device* udev) {
    while (udev->parent->parent)
        udev = udev->parent;

    return xhci_get_hub(hcd)->ports[udev->portnum - 1];
}

static u32 speed_number(struct usb_hcd* hcd, struct usb_device* udev) {
    static const u8 numbers[] = { 0, 2, 1, 3, 0, 4, 5 };

    // Ports know better, as there can be more than one speed for USB 3
    if (!udev->parent->parent) {
        u32 speed = XHCI_PORT_SPEED(xhci_read(to_xhci(hcd)->op, XHCI_PORTSC(root_port(hcd, udev))));
        if (speed) return speed;
    }

    return numbers[udev->speed];
}

static int setup_device(struct usb_hcd* hcd, struct usb_device* udev, u32 flags) {
    struct xhci_device* dev = find_device(hcd, udev);

    if (!dev) return -ENODEV;

    mutex_lock(&dev->lock);

    struct xhci_ep* ep0 = dev->eps[1];
    u32* slot = xhci_input(dev, 0);

    memset(dev->input, 0, PAGE_SIZE);
    slot[0] = udev->route | XHCI_SLOT_SPEED(speed_number(hcd, udev)) | XHCI_SLOT_ENTRIES(1);
    slot[1] = (root_port(hcd, udev) + 1) << 16;

    if (udev->tt) {
        slot[0] |= udev->tt->multi ? XHCI_SLOT_MULTI_TT : 0;
        slot[2] = udev->tt->hub->slot_id | udev->ttport << 8;
    }

    init_context(ep0);
    put_context(dev, ep0);

    int code = run_with_input(dev, XHCI_TRB_ADDRESS_DEVICE, flags, 0, 3);

    mutex_unlock(&dev->lock);

    return command_error(dev, "give it an address", code);
}

static int xhci_enable_device(struct usb_hcd* hcd, struct usb_device* udev) {
    struct xhci_device* dev = find_device(hcd, udev);

    if (!dev) return -ENODEV;

    // After a reset, it is still ready for this
    return slot_state(dev) == XHCI_SLOT_DEFAULT ? 0 : setup_device(hcd, udev, XHCI_ADDRESS_BLOCK_SET_ADDRESS);
}

static int xhci_address_device(struct usb_hcd* hcd, struct usb_device* udev) {
    return setup_device(hcd, udev, 0);
}

static int xhci_reset_device(struct usb_hcd* hcd, struct usb_device* udev) {
    struct xhci* xhci = to_xhci(hcd);
    struct xhci_device* dev = find_device(hcd, udev);

    if (!dev) return -ENODEV;

    mutex_lock(&dev->lock);

    if (slot_state(dev) >= XHCI_SLOT_ADDRESSED) {
        int code = xhci_command(xhci, 0, XHCI_TRB_TYPE(XHCI_TRB_RESET_DEVICE) | XHCI_TRB_SLOT(dev->slot), NULL);

        command_error(dev, "reset it", code);
    }

    for (int i = 2; i < XHCI_CONTEXTS; i++) {
        u64 flags = lock_acquire_irqsave(&xhci->lock);
        struct xhci_ep* ep = dev->eps[i];

        dev->eps[i] = NULL;
        xhci_unlock(xhci, flags);
        free_ep(ep);
    }

    mutex_unlock(&dev->lock);

    return 0;
}

static int xhci_update_hub_device(struct usb_hcd* hcd, struct usb_device* udev, struct usb_tt* tt) {
    struct xhci_device* dev = find_device(hcd, udev);

    if (!dev) return -ENODEV;

    mutex_lock(&dev->lock);
    copy_slot(dev);

    u32* slot = xhci_input(dev, 0);

    slot[0] |= XHCI_SLOT_HUB;
    slot[1] = (slot[1] & 0xFFFFFF) | (u32)udev->maxchild << 24;

    if (udev->speed == USB_SPEED_HIGH) {
        slot[0] = (slot[0] & ~XHCI_SLOT_MULTI_TT) | (tt->multi ? XHCI_SLOT_MULTI_TT : 0);
        slot[2] |= (tt->think_time ? tt->think_time / 666 - 1 : 0) << 16;
    }

    int code = run_with_input(dev, dev->xhci->version > 0x95 ? XHCI_TRB_CONFIGURE_ENDPOINT : XHCI_TRB_EVALUATE_CONTEXT,
                              0, 0, 1);

    mutex_unlock(&dev->lock);

    return command_error(dev, "use it as a hub", code);
}

// Changing endpoints: first collected in new_eps, add and drop --------------------------------

static int endpoint_number(struct usb_host_endpoint* host) {
    return usb_endpoint_num(&host->desc) * 2 + usb_endpoint_dir_in(&host->desc);
}

static int xhci_drop_endpoint(struct usb_hcd* hcd, struct usb_device* udev, struct usb_host_endpoint* host) {
    struct xhci_device* dev = find_device(hcd, udev);
    int dci = endpoint_number(host);

    if (!dev) return -ENODEV;

    mutex_lock(&dev->lock);

    // After a reset, it is already gone
    if (dci > 1 && dev->eps[dci])
        dev->drop |= 1U << dci;

    mutex_unlock(&dev->lock);

    return 0;
}

static int xhci_add_endpoint(struct usb_hcd* hcd, struct usb_device* udev, struct usb_host_endpoint* host) {
    struct xhci_device* dev = find_device(hcd, udev);
    int dci = endpoint_number(host);
    int result = 0;

    if (!dev) return -ENODEV;
    if (dci < 2) return -EINVAL;

    mutex_lock(&dev->lock);

    if (dev->new_eps[dci]) {
        result = -EINVAL;
    } else {
        // It is still there if going back to an old setting failed
        if (dev->eps[dci])
            dev->drop |= 1U << dci;

        dev->new_eps[dci] = alloc_ep(dev, host);

        if (dev->new_eps[dci])
            dev->add |= 1U << dci;
        else
            result = -ENOMEM;
    }

    mutex_unlock(&dev->lock);

    return result;
}

static int xhci_check_bandwidth(struct usb_hcd* hcd, struct usb_device* udev) {
    struct xhci* xhci = to_xhci(hcd);
    struct xhci_device* dev = find_device(hcd, udev);

    if (!dev) return -ENODEV;

    mutex_lock(&dev->lock);

    if (!dev->add && !dev->drop) {
        mutex_unlock(&dev->lock);
        return 0;
    }

    int highest = 1;

    copy_slot(dev);

    for (int i = 2; i < XHCI_CONTEXTS; i++) {
        if (dev->new_eps[i])
            put_context(dev, dev->new_eps[i]);
        if (dev->new_eps[i] || (dev->eps[i] && !(dev->drop >> i & 1)))
            highest = i;
    }

    u32* slot = xhci_input(dev, 0);

    slot[0] = (slot[0] & ~XHCI_SLOT_ENTRIES(31)) | XHCI_SLOT_ENTRIES(highest);

    int code = run_with_input(dev, XHCI_TRB_CONFIGURE_ENDPOINT, 0, dev->drop, dev->add | 1);

    for (int i = 2; code == XHCI_SUCCESS && i < XHCI_CONTEXTS; i++) {
        if (!((dev->add | dev->drop) >> i & 1)) continue;

        u64 flags = lock_acquire_irqsave(&xhci->lock);
        struct xhci_ep* old = dev->eps[i];

        dev->eps[i] = dev->new_eps[i];
        dev->new_eps[i] = NULL;
        xhci_unlock(xhci, flags);
        free_ep(old);

        if (dev->eps[i])
            dev->eps[i]->host->hcpriv = dev->eps[i];
    }

    if (code == XHCI_SUCCESS)
        dev->add = dev->drop = 0;

    mutex_unlock(&dev->lock);

    return command_error(dev, "set up its endpoints", code);
}

static void xhci_reset_bandwidth(struct usb_hcd* hcd, struct usb_device* udev) {
    struct xhci_device* dev = find_device(hcd, udev);

    if (!dev) return;

    mutex_lock(&dev->lock);

    for (int i = 2; i < XHCI_CONTEXTS; i++) {
        free_ep(dev->new_eps[i]);
        dev->new_eps[i] = NULL;
    }

    dev->add = dev->drop = 0;
    mutex_unlock(&dev->lock);
}

// Endpoint 0 has no toggle, but its packet size may have turned out to be another one
static void update_packet_size(struct xhci_device* dev, struct xhci_ep* ep) {
    u32 size = usb_endpoint_maxp(&ep->host->desc);

    if (slot_state(dev) == XHCI_SLOT_ENABLED || size == xhci_output(dev, 1)[1] >> 16) return;

    init_context(ep);
    memset(dev->input, 0, PAGE_SIZE);
    memcpy(xhci_input(dev, 1), ep->context, sizeof(ep->context));
    command_error(dev, "change its packet size", run_with_input(dev, XHCI_TRB_EVALUATE_CONTEXT, 0, 0, 2));
}

// The only way to reset a toggle without an error is to set up the endpoint again [4.6.8]
static void reset_toggle(struct xhci_device* dev, struct xhci_ep* ep) {
    struct xhci* xhci = dev->xhci;
    u64 flags = lock_acquire_irqsave(&xhci->lock);
    bool possible = !ep->clean && list_empty(&ep->tds) && list_empty(&ep->waiting) && list_empty(&ep->retired);

    if (possible)
        xhci_hold(ep, true);

    xhci_unlock(xhci, flags);
    if (!possible) return;

    // It has to stand still. If it does already, this fails, which is as good.
    xhci_command(xhci, 0, XHCI_TRB_TYPE(XHCI_TRB_STOP_ENDPOINT) | XHCI_TRB_ENDPOINT(ep->dci) | XHCI_TRB_SLOT(dev->slot),
                 NULL);
    copy_slot(dev);

    // Transfers may already come in, but they are behind this position
    flags = lock_acquire_irqsave(&xhci->lock);
    put_context(dev, ep);
    ep->clean = true;
    xhci_unlock(xhci, flags);

    int code = run_with_input(dev, XHCI_TRB_CONFIGURE_ENDPOINT, 0, 1U << ep->dci, 1U << ep->dci | 1);

    command_error(dev, "reset an endpoint", code);
    flags = lock_acquire_irqsave(&xhci->lock);
    xhci_hold(ep, false);
    xhci_unlock(xhci, flags);
}

static void xhci_endpoint_reset(struct usb_hcd* hcd, struct usb_host_endpoint* host) {
    struct xhci_ep* ep = host->hcpriv;

    (void)hcd;
    if (!ep) return;

    struct xhci_device* dev = ep->dev;

    mutex_lock(&dev->lock);

    if (ep->dci == 1)
        update_packet_size(dev, ep);
    else
        reset_toggle(dev, ep);

    mutex_unlock(&dev->lock);
}

// Starting and stopping the controller --------------------------------------------------------------

static bool wait_for(volatile u8* base, u32 offset, u32 mask, u32 value, u32 ms) {
    for (u32 i = 0; i <= ms; i++) {
        u32 now = xhci_read(base, offset);

        if (now == ~0U) return false;
        if ((now & mask) == value) return true;

        timer_sleep_ms(1);
    }

    return false;
}

static bool halt(struct xhci* xhci) {
    u32 command = xhci_read(xhci->op, XHCI_USBCMD);

    xhci_write(xhci->op, XHCI_USBCMD, command & ~(XHCI_CMD_RUN | XHCI_CMD_INTE | XHCI_CMD_HSEE));

    return wait_for(xhci->op, XHCI_USBSTS, XHCI_STS_HALTED, XHCI_STS_HALTED, 100);
}

static bool reset_controller(struct xhci* xhci) {
    xhci_write(xhci->op, XHCI_USBCMD, XHCI_CMD_RESET);

    // Some do not answer at all at first
    timer_sleep_ms(1);

    return wait_for(xhci->op, XHCI_USBCMD, XHCI_CMD_RESET, 0, 10000) &&
           wait_for(xhci->op, XHCI_USBSTS, XHCI_STS_NOT_READY, 0, 10000);
}

// Until now, the firmware may have used it for its keyboard [4.22.1]
static void take_from_firmware(struct xhci* xhci, u32 cap) {
    xhci_write(xhci->regs, cap, xhci_read(xhci->regs, cap) | XHCI_LEGACY_OS);

    if (!wait_for(xhci->regs, cap, XHCI_LEGACY_BIOS, 0, 1000)) {
        pr_warn("xhci_hcd %s: the firmware does not let go\n", xhci->hcd->controller->name);
        xhci_write(xhci->regs, cap, (xhci_read(xhci->regs, cap) & ~XHCI_LEGACY_BIOS) | XHCI_LEGACY_OS);
    }

    // It must not interfere any more
    u32 control = xhci_read(xhci->regs, cap + 4);

    xhci_write(xhci->regs, cap + 4, (control & ~XHCI_LEGACY_SMI_ENABLES) | XHCI_LEGACY_SMI_EVENTS);
}

static void add_ports(struct xhci* xhci, u32 cap) {
    u32 major = xhci_read(xhci->regs, cap) >> 24;
    u32 ports = xhci_read(xhci->regs, cap + 8);
    u32 first = ports & 0xFF, count = ports >> 8 & 0xFF;

    if (major != 2 && major != 3) return;

    struct xhci_hub* hub = &xhci->hubs[major == 3];
    int limit = major == 3 ? MAX_USB3_PORTS : USB_MAXCHILDREN;

    hub->slot_type = xhci_read(xhci->regs, cap + 12) & 0x1F;

    for (u32 port = first; port && port < first + count && port <= (u32)xhci->port_count; port++) {
        if (hub->count < limit)
            hub->ports[hub->count++] = port - 1;
    }
}

static void read_extended_capabilities(struct xhci* xhci, usize size) {
    u32 cap = XHCI_HCC_CAPS(xhci->hcc);

    for (int i = 0; i < 256 && cap && cap + 16 <= size; i++) {
        u32 header = xhci_read(xhci->regs, cap);
        u32 next = header >> 8 & 0xFF;

        if ((header & 0xFF) == XHCI_CAP_LEGACY)
            take_from_firmware(xhci, cap);
        else if ((header & 0xFF) == XHCI_CAP_PROTOCOL)
            add_ports(xhci, cap);

        cap = next ? cap + next * 4 : 0;
    }
}

static void free_memory(struct xhci* xhci) {
    for (int i = 0; xhci->scratchpad_pages && i < xhci->scratchpad_count; i++)
        dma_free_coherent(xhci->scratchpad_pages[i], PAGE_SIZE);

    kfree(xhci->scratchpad_pages);
    dma_free_coherent(xhci->scratchpad, xhci->scratchpad_count * sizeof(u64));
    dma_free_coherent(xhci->contexts, PAGE_SIZE);
    dma_free_coherent(xhci->event_table, PAGE_SIZE);
    xhci_free_ring(&xhci->commands);
    xhci_free_ring(&xhci->events);
    iounmap((void*)xhci->regs);
    xhci->regs = NULL;
}

// Memory that the controller wants for itself
static bool alloc_scratchpad(struct xhci* xhci) {
    if (!xhci->scratchpad_count) return true;

    xhci->scratchpad = dma_alloc_coherent(xhci->scratchpad_count * sizeof(u64), xhci->hcd->dma_mask,
                                          &xhci->scratchpad_dma);
    xhci->scratchpad_pages = kcalloc(xhci->scratchpad_count, sizeof(void*));
    if (!xhci->scratchpad || !xhci->scratchpad_pages) return false;

    for (int i = 0; i < xhci->scratchpad_count; i++) {
        xhci->scratchpad_pages[i] = dma_alloc_coherent(PAGE_SIZE, xhci->hcd->dma_mask, &xhci->scratchpad[i]);
        if (!xhci->scratchpad_pages[i]) return false;
    }

    xhci->contexts[0] = xhci->scratchpad_dma;

    return true;
}

static bool alloc_memory(struct xhci* xhci, u32 params2) {
    int events = 1 << XHCI_ERST_MAX(params2);

    if (events > EVENT_SEGMENTS)
        events = EVENT_SEGMENTS;

    xhci->contexts = dma_alloc_coherent(PAGE_SIZE, xhci->hcd->dma_mask, &xhci->contexts_dma);
    xhci->event_table = dma_alloc_coherent(PAGE_SIZE, xhci->hcd->dma_mask, &xhci->event_table_dma);

    if (!xhci->contexts || !xhci->event_table || !xhci_alloc_ring(xhci, &xhci->commands, COMMAND_SEGMENTS) ||
        !xhci_alloc_ring(xhci, &xhci->events, events) || !alloc_scratchpad(xhci))
        return false;

    for (int i = 0; i < events; i++) {
        xhci->event_table[i * 2] = xhci->events.segments[i].dma;
        xhci->event_table[i * 2 + 1] = XHCI_SEGMENT_TRBS;
    }

    return true;
}

static int xhci_reset(struct usb_hcd* hcd) {
    struct xhci* xhci = to_xhci(hcd);

    if (!usb_hcd_is_primary(hcd)) {
        hcd->speed = USB_SPEED_SUPER;
        return 0;
    }

    struct pci_area* area = &xhci->pdev->areas[0];
    usize size = area->end - area->start + 1;

    if (!(area->flags & IORESOURCE_MEM)) return -ENODEV;

    xhci->regs = ioremap(area->start, size);
    if (!xhci->regs) return -ENOMEM;

    u32 caps = xhci_read(xhci->regs, XHCI_CAPLENGTH);
    u32 params1 = xhci_read(xhci->regs, XHCI_HCSPARAMS1);
    u32 params2 = xhci_read(xhci->regs, XHCI_HCSPARAMS2);

    xhci->version = caps >> 16;
    xhci->hcc = xhci_read(xhci->regs, XHCI_HCCPARAMS1);
    xhci->context_size = xhci->hcc & XHCI_HCC_CONTEXT64 ? 64 : 32;
    xhci->max_slots = XHCI_MAX_SLOTS(params1);
    xhci->port_count = XHCI_MAX_PORTS(params1);
    xhci->scratchpad_count = XHCI_SCRATCHPADS(params2);
    xhci->op = xhci->regs + (caps & 0xFF);
    xhci->doorbells = (volatile u32*)(xhci->regs + (xhci_read(xhci->regs, XHCI_DBOFF) & ~3U));
    xhci->runtime = xhci->regs + (xhci_read(xhci->regs, XHCI_RTSOFF) & ~31U);
    hcd->dma_mask = xhci->hcc & XHCI_HCC_64BIT ? DMA_BIT_MASK(64) : DMA_BIT_MASK(32);

    int result = -ENODEV;

    if (caps == ~0U) goto error;

    read_extended_capabilities(xhci, size);

    if (!halt(xhci) || !reset_controller(xhci)) {
        pr_err("xhci_hcd %s: does not react\n", hcd->controller->name);
        goto error;
    }

    if ((!xhci->hubs[0].count && !xhci->hubs[1].count) || !(xhci_read(xhci->op, XHCI_PAGESIZE) & 1)) {
        pr_err("xhci_hcd %s: not supported\n", hcd->controller->name);
        goto error;
    }

    result = -ENOMEM;
    if (!alloc_memory(xhci, params2)) goto error;

    // With only one kind of ports, there is only this hub
    hcd->speed = xhci->hubs[0].count ? USB_SPEED_HIGH : USB_SPEED_SUPER;
    xhci_get_hub(hcd)->hcd = hcd;

    return 0;

error:
    free_memory(xhci);

    return result;
}

static int xhci_start(struct usb_hcd* hcd) {
    struct xhci* xhci = to_xhci(hcd);

    if (!usb_hcd_is_primary(hcd)) return 0;

    // The ring sizes and all positions first, as writing the table address starts it
    xhci_write(xhci->op, XHCI_CONFIG, xhci->max_slots);
    xhci_write64(xhci->op, XHCI_DCBAAP, xhci->contexts_dma);
    xhci_write64(xhci->op, XHCI_CRCR, xhci_ring_position(&xhci->commands));
    xhci_write(xhci->runtime, XHCI_ERSTSZ, xhci->events.count);
    xhci_write64(xhci->runtime, XHCI_ERDP, xhci->events.segments[0].dma | XHCI_ERDP_BUSY);
    xhci_write64(xhci->runtime, XHCI_ERSTBA, xhci->event_table_dma);
    xhci_write(xhci->runtime, XHCI_IMOD, MODERATION);
    xhci_write(xhci->runtime, XHCI_IMAN, XHCI_IMAN_PENDING | XHCI_IMAN_ENABLE);
    xhci_write(xhci->op, XHCI_USBCMD, XHCI_CMD_RUN | XHCI_CMD_INTE | XHCI_CMD_HSEE);

    if (!wait_for(xhci->op, XHCI_USBSTS, XHCI_STS_HALTED, 0, 100)) {
        pr_err("xhci_hcd %s: does not start\n", hcd->controller->name);
        halt(xhci);
        free_memory(xhci);
        return -EIO;
    }

    return 0;
}

static void xhci_shutdown(struct usb_hcd* hcd) {
    struct xhci* xhci = to_xhci(hcd);

    u64 flags = lock_acquire_irqsave(&xhci->lock);
    xhci->dead = true;
    lock_release_irqrestore(&xhci->lock, flags);

    del_timer_sync(&xhci->watchdog);
    halt(xhci);
}

static void xhci_stop(struct usb_hcd* hcd) {
    struct xhci* xhci = to_xhci(hcd);

    if (!usb_hcd_is_primary(hcd)) return;

    xhci_shutdown(hcd);
    reset_controller(xhci);
    free_memory(xhci);
}

static int xhci_get_frame_number(struct usb_hcd* hcd) {
    return xhci_read(to_xhci(hcd)->runtime, XHCI_MFINDEX) >> 3 & 0x7FF;
}

static const struct hc_driver xhci_driver = {
    .description = "xhci_hcd",
    .product_desc = "xHCI Host Controller",
    .hcd_priv_size = sizeof(struct xhci),
    .flags = HCD_USB3,
    .irq = xhci_irq,
    .reset = xhci_reset,
    .start = xhci_start,
    .stop = xhci_stop,
    .shutdown = xhci_shutdown,
    .get_frame_number = xhci_get_frame_number,
    .urb_enqueue = xhci_urb_enqueue,
    .urb_dequeue = xhci_urb_dequeue,
    .endpoint_reset = xhci_endpoint_reset,
    .hub_status_data = xhci_hub_status_data,
    .hub_control = xhci_hub_control,
    .alloc_dev = xhci_alloc_dev,
    .free_dev = xhci_free_dev,
    .enable_device = xhci_enable_device,
    .address_device = xhci_address_device,
    .update_hub_device = xhci_update_hub_device,
    .reset_device = xhci_reset_device,
    .add_endpoint = xhci_add_endpoint,
    .drop_endpoint = xhci_drop_endpoint,
    .check_bandwidth = xhci_check_bandwidth,
    .reset_bandwidth = xhci_reset_bandwidth,
};

// On boards from 2012 to 2014, the ports belong to an EHCI controller until they are given
// to this one
static void take_intel_ports(struct pci_dev* pdev) {
    static const u16 devices[] = { 0x1E31, 0x8C31, 0x9C31, 0x8CB1, 0x9CB1 };
    bool found = false;

    for (usize i = 0; i < sizeof(devices) / sizeof(devices[0]); i++)
        found |= pdev->vendor == PCI_VENDOR_INTEL && pdev->device == devices[i];

    if (!found) return;

    pci_write32(pdev->address, INTEL_USB3_ROUTE, pci_read32(pdev->address, INTEL_USB3_MASK));
    pci_write32(pdev->address, INTEL_USB2_ROUTE, pci_read32(pdev->address, INTEL_USB2_MASK));
}

static int xhci_probe(struct pci_dev* pdev) {
    struct usb_hcd* hcd = usb_create_hcd(&xhci_driver, &pdev->dev);
    if (!hcd) return -ENOMEM;

    struct xhci* xhci = to_xhci(hcd);

    xhci->hcd = hcd;
    xhci->pdev = pdev;
    lock_init(&xhci->lock);
    INIT_LIST_HEAD(&xhci->pending);
    INIT_LIST_HEAD(&xhci->done);
    timer_setup(&xhci->watchdog, xhci_watchdog);
    pci_enable_device(pdev);
    pci_set_master(pdev);
    take_intel_ports(pdev);

    int vectors = pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_ALL_TYPES);
    int result = usb_add_hcd(hcd, vectors > 0 ? pci_irq_vector(pdev, 0) : 0);

    if (result < 0) {
        pci_free_irq_vectors(pdev);
        usb_put_hcd(hcd);
        return result;
    }

    dev_set_drvdata(&pdev->dev, hcd);
    if (hcd->speed >= USB_SPEED_SUPER || !xhci->hubs[1].count) return 0;

    // Without it, slower devices still work
    struct usb_hcd* shared = usb_create_shared_hcd(&xhci_driver, &pdev->dev, hcd);
    if (!shared) return 0;

    xhci->hubs[1].hcd = shared;

    if (usb_add_hcd(shared, 0) < 0) {
        xhci->hubs[1].hcd = NULL;
        usb_put_hcd(shared);
    }

    return 0;
}

static void xhci_remove(struct pci_dev* pdev) {
    struct usb_hcd* hcd = dev_get_drvdata(&pdev->dev);
    struct xhci* xhci = to_xhci(hcd);
    struct usb_hcd* shared = hcd->shared_hcd;

    if (shared) {
        u64 flags = lock_acquire_irqsave(&xhci->lock);
        xhci->hubs[1].hcd = NULL;
        lock_release_irqrestore(&xhci->lock, flags);

        usb_remove_hcd(shared);
        usb_put_hcd(shared);
    }

    usb_remove_hcd(hcd);
    pci_free_irq_vectors(pdev);
    usb_put_hcd(hcd);
}

static void xhci_pci_shutdown(struct pci_dev* pdev) {
    struct usb_hcd* hcd = dev_get_drvdata(&pdev->dev);

    if (hcd)
        usb_hcd_shutdown(hcd);
}

static const struct pci_device_id xhci_ids[] = {
    { PCI_ANY_ID, PCI_ANY_ID, 0x0C0330, 0xFFFFFF },
    { 0 },
};

static struct pci_driver xhci_pci_driver = {
    .name = "xhci_hcd", .id_table = xhci_ids, .probe = xhci_probe, .remove = xhci_remove,
    .shutdown = xhci_pci_shutdown,
};

static int xhci_init(void) {
    return pci_register_driver(&xhci_pci_driver);
}

device_initcall(xhci_init);

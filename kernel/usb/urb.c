#include <nucleus/mem/slab.h>
#include "internal.h"

static DECLARE_WAIT_QUEUE_HEAD(kill_queue);

struct urb* usb_alloc_urb(int iso_packets) {
    struct urb* urb = kzalloc(sizeof(*urb) + iso_packets * sizeof(urb->iso_frame_desc[0]));

    if (urb) {
        urb->count = 1;
        INIT_LIST_HEAD(&urb->urb_list);
    }

    return urb;
}

struct urb* usb_get_urb(struct urb* urb) {
    __atomic_add_fetch(&urb->count, 1, __ATOMIC_RELAXED);
    return urb;
}

void usb_free_urb(struct urb* urb) {
    if (!urb || __atomic_sub_fetch(&urb->count, 1, __ATOMIC_ACQ_REL)) return;

    if (urb->transfer_flags & URB_FREE_BUFFER)
        kfree(urb->transfer_buffer);

    kfree(urb);
}

// Rounds an interval down to a power of two, which all controllers can do
static int round_interval(int interval, int limit) {
    int result = 1;

    while (result * 2 <= interval && result * 2 <= limit)
        result *= 2;

    return result;
}

static int check_periodic(struct urb* urb, int max) {
    struct usb_device* dev = urb->dev;
    int limit;

    if (urb->interval <= 0) return -EINVAL;

    switch (dev->speed) {
    case USB_SPEED_LOW:
        if (usb_pipeisoc(urb->pipe)) return -EINVAL;
        // Fall through
    case USB_SPEED_FULL:
        limit = usb_pipeisoc(urb->pipe) ? 1024 : 128;           // frames
        break;
    case USB_SPEED_HIGH:
        limit = 1024 * 8;                                       // microframes
        break;
    default:
        limit = 1 << 15;
        break;
    }

    urb->interval = round_interval(urb->interval, limit);

    if (!usb_pipeisoc(urb->pipe)) return 0;
    if (urb->number_of_packets <= 0) return -EINVAL;

    // What fits into one interval
    if (dev->speed == USB_SPEED_HIGH)
        max *= usb_endpoint_maxp_mult(&urb->ep->desc);
    else if (dev->speed >= USB_SPEED_SUPER)
        max *= (urb->ep->ss_ep_comp.bMaxBurst + 1) * ((urb->ep->ss_ep_comp.bmAttributes & 3) + 1);

    for (int i = 0; i < urb->number_of_packets; i++) {
        struct usb_iso_packet_descriptor* packet = &urb->iso_frame_desc[i];

        if (packet->length > (u32)max || (u64)packet->offset + packet->length > urb->transfer_buffer_length)
            return -EMSGSIZE;

        packet->status = -EXDEV;
        packet->actual_length = 0;
    }

    return 0;
}

int usb_submit_urb(struct urb* urb) {
    static const u8 pipe_types[4] = { PIPE_CONTROL, PIPE_ISOCHRONOUS, PIPE_BULK, PIPE_INTERRUPT };

    if (!urb || !urb->complete) return -EINVAL;
    if (urb->hcpriv || __atomic_load_n(&urb->use_count, __ATOMIC_ACQUIRE) > 1) return -EBUSY;

    struct usb_device* dev = urb->dev;
    if (!dev || dev->state < USB_STATE_DEFAULT) return -ENODEV;

    struct usb_host_endpoint* ep = usb_pipe_endpoint(dev, urb->pipe);
    if (!ep) return -ENOENT;

    int type = pipe_types[usb_endpoint_type(&ep->desc)];
    int max = usb_endpoint_maxp(&ep->desc);
    bool in = usb_pipein(urb->pipe);

    if (type != (int)usb_pipetype(urb->pipe)) return -EINVAL;
    if (type != PIPE_CONTROL && dev->state < USB_STATE_CONFIGURED) return -ENODEV;
    if (!max || urb->transfer_buffer_length > KMALLOC_MAX_SIZE) return -EMSGSIZE;
    if (urb->transfer_buffer_length && !urb->transfer_buffer) return -EINVAL;

    if (type == PIPE_CONTROL) {
        struct usb_ctrlrequest* setup = (struct usb_ctrlrequest*)urb->setup_packet;

        if (!setup) return -ENOEXEC;

        in = (setup->bRequestType & USB_DIR_IN) && setup->wLength;
        if (urb->transfer_buffer_length > setup->wLength) return -EINVAL;
    }

    urb->ep = ep;
    urb->status = -EINPROGRESS;
    urb->actual_length = 0;
    urb->transfer_flags = (urb->transfer_flags & ~URB_PRIVATE) | (in ? URB_DIR_IN : 0);

    if (type == PIPE_ISOCHRONOUS || type == PIPE_INTERRUPT) {
        int error = check_periodic(urb, max);
        if (error) return error;
    }

    return usb_hcd_submit_urb(urb);
}

int usb_unlink_urb(struct urb* urb) {
    if (!urb) return -EINVAL;
    if (!urb->dev) return -ENODEV;
    if (!urb->ep) return -EIDRM;

    return usb_hcd_unlink_urb(urb, -ECONNRESET);
}

// The core calls this when a URB is completely done
void usb_urb_done(struct urb* urb) {
    if (!__atomic_sub_fetch(&urb->use_count, 1, __ATOMIC_SEQ_CST) && __atomic_load_n(&urb->reject, __ATOMIC_SEQ_CST))
        wake_up_all(&kill_queue);

    usb_free_urb(urb);
}

void usb_kill_urb(struct urb* urb) {
    if (!urb || !urb->dev || !urb->ep) return;

    __atomic_add_fetch(&urb->reject, 1, __ATOMIC_SEQ_CST);
    usb_hcd_unlink_urb(urb, -ENOENT);
    wait_event(kill_queue, !__atomic_load_n(&urb->use_count, __ATOMIC_SEQ_CST));
    __atomic_sub_fetch(&urb->reject, 1, __ATOMIC_SEQ_CST);
}

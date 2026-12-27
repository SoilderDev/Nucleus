#include <nucleus/errno.h>
#include <nucleus/mem/dma.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/mem/slab.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include "xhci.h"

// The controller and the driver talk through rings of TRBs [4.9]: one for commands, one
// for each endpoint, and one on which the controller reports. A ring is made of
// segments, with a link at the end of each to the next.
//
// Nobody has to say how far they are: a TRB is valid if its cycle bit has the current
// value, which changes with every round.
//
// A transfer descriptor (TD) is always within one segment. If it does not fit behind
// the last one, the link comes earlier. That avoids strict rules for where a transfer
// may be divided. TDs without room wait in a list, so there is no limit for drivers.

#define LINK_INDEX (XHCI_SEGMENT_TRBS - 1)

#define COMMAND_TIMEOUT 5000        // ms
#define ABORT_TIMEOUT   2000
#define COMMAND_LIMIT   500         // on the ring at the same time
#define EVENTS_PER_UPDATE 64        // until the controller hears that there is room again
#define SOFT_RETRIES    3
#define STOP_TRIES      10

static void barrier(void) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

// Rings -------------------------------------------------------------------------------

static void clear_ring(struct xhci_ring* ring) {
    for (int i = 0; i < ring->count; i++)
        memset(ring->segments[i].trbs, 0, PAGE_SIZE);

    ring->segment = 0;
    ring->index = 0;
    ring->cycle = XHCI_TRB_CYCLE;
}

bool xhci_alloc_ring(struct xhci* xhci, struct xhci_ring* ring, int segments) {
    *ring = (struct xhci_ring) { 0 };

    for (; ring->count < segments; ring->count++) {
        ring->segments[ring->count].trbs = dma_alloc_coherent(PAGE_SIZE, xhci->hcd->dma_mask,
                                                              &ring->segments[ring->count].dma);
        if (!ring->segments[ring->count].trbs) {
            xhci_free_ring(ring);
            return false;
        }
    }

    clear_ring(ring);

    return true;
}

void xhci_free_ring(struct xhci_ring* ring) {
    for (int i = 0; i < ring->count; i++)
        dma_free_coherent(ring->segments[i].trbs, PAGE_SIZE);

    ring->count = 0;
}

// The next entry with its cycle bit, as commands and contexts want it
u64 xhci_ring_position(struct xhci_ring* ring) {
    return (ring->segments[ring->segment].dma + ring->index * sizeof(struct xhci_trb)) | ring->cycle;
}

static void put_link(struct xhci_ring* ring) {
    struct xhci_trb* trbs = ring->segments[ring->segment].trbs;
    int next = (ring->segment + 1) % ring->count;

    // The rest is not used in this round. Without this, it would look valid in the next.
    for (u32 i = ring->index + 1; i < XHCI_SEGMENT_TRBS; i++)
        trbs[i] = (struct xhci_trb) { .control = ring->cycle };

    trbs[ring->index].parameter = ring->segments[next].dma;
    trbs[ring->index].status = 0;
    barrier();
    __atomic_store_n(&trbs[ring->index].control, XHCI_TRB_TYPE(XHCI_TRB_LINK) | (next ? 0 : XHCI_TRB_TOGGLE) |
                     ring->cycle, __ATOMIC_RELEASE);

    if (!next)
        ring->cycle ^= XHCI_TRB_CYCLE;

    ring->segment = next;
    ring->index = 0;
}

// Adds an entry. The first one of several is `closed`, so that the controller does not
// begin before all are there. Never needs a link, see fits().
static struct xhci_trb* put_trb(struct xhci_ring* ring, u64 parameter, u32 status, u32 control, bool closed) {
    struct xhci_trb* trb = &ring->segments[ring->segment].trbs[ring->index++];

    trb->parameter = parameter;
    trb->status = status;
    barrier();
    __atomic_store_n(&trb->control, control | (closed ? ring->cycle ^ XHCI_TRB_CYCLE : ring->cycle), __ATOMIC_RELEASE);

    return trb;
}

static void open_trb(struct xhci_trb* trb) {
    barrier();
    __atomic_store_n(&trb->control, trb->control ^ XHCI_TRB_CYCLE, __ATOMIC_RELEASE);
}

// The end of the controller ----------------------------------------------------------------

static void finish_command(struct xhci* xhci, struct xhci_command* command, int code) {
    list_del(&command->node);
    xhci->pending_count--;
    command->code = code;

    if (command->ep)
        command->ep->state = EP_READY;
    else
        complete(&command->done);
}

static void finish_td(struct xhci_ep* ep, struct xhci_td* td, int status, u32 actual);

// The commands that these were waiting for will not come any more, and nobody takes an URB back twice
static void finish_cancelled(struct xhci* xhci) {
    for (int slot = 1; slot < 256; slot++) {
        struct xhci_device* dev = xhci->devices[slot];

        for (int i = 1; dev && i < XHCI_CONTEXTS; i++) {
            struct xhci_ep* ep = dev->eps[i];
            struct xhci_td* td;
            struct xhci_td* next;

            if (!ep) continue;

            list_for_each_entry_safe(td, next, &ep->tds, node)
                if (td->cancelled)
                    finish_td(ep, td, td->status, td->actual);

            list_for_each_entry_safe(td, next, &ep->retired, node)
                finish_td(ep, td, td->status, td->actual);
        }
    }
}

// Other URBs stay until somebody takes them back, which happens when the core removes the devices
void xhci_die(struct xhci* xhci) {
    if (xhci->dead) return;

    xhci->dead = true;
    xhci->died = true;
    xhci_write(xhci->op, XHCI_USBCMD, xhci_read(xhci->op, XHCI_USBCMD) & ~(XHCI_CMD_RUN | XHCI_CMD_INTE));

    while (!list_empty(&xhci->pending))
        finish_command(xhci, list_entry(xhci->pending.next, struct xhci_command, node), -ESHUTDOWN);
}

void xhci_unlock(struct xhci* xhci, u64 flags) {
    if (xhci->died)
        finish_cancelled(xhci);

    // One at a time, so that URBs come back in order. Whoever is at it takes ours, too.
    if (!xhci->giving) {
        xhci->giving = true;

        while (!list_empty(&xhci->done)) {
            struct xhci_urb* owner = list_entry(xhci->done.next, struct xhci_urb, node);
            struct urb* urb = owner->urb;
            int status = owner->status;

            list_del(&owner->node);
            lock_release_irqrestore(&xhci->lock, flags);
            kfree(owner);
            usb_hcd_giveback_urb(xhci->hcd, urb, status);
            flags = lock_acquire_irqsave(&xhci->lock);
        }

        xhci->giving = false;
    }

    struct usb_hcd* changed[2] = { NULL, NULL };
    bool died = xhci->died;

    xhci->died = false;

    for (int i = 0; i < 2; i++) {
        if (xhci->hubs[i].changed && xhci->hubs[i].hcd)
            changed[i] = usb_get_hcd(xhci->hubs[i].hcd);

        xhci->hubs[i].changed = false;
    }

    lock_release_irqrestore(&xhci->lock, flags);

    for (int i = 0; i < 2; i++) {
        if (!changed[i]) continue;

        usb_hcd_poll_rh_status(changed[i]);
        usb_put_hcd(changed[i]);
    }

    if (died)
        usb_hc_died(xhci->hcd);
}

// Commands [4.6] ----------------------------------------------------------------------------

static bool queue_command(struct xhci* xhci, struct xhci_command* command, u64 parameter, u32 control) {
    struct xhci_ring* ring = &xhci->commands;

    if (xhci->dead) return false;

    if (xhci->pending_count >= COMMAND_LIMIT) {
        xhci_die(xhci);
        return false;
    }

    if (ring->index == LINK_INDEX)
        put_link(ring);

    command->dma = xhci_ring_position(ring) & ~15ULL;
    put_trb(ring, parameter, 0, control, false);

    if (list_empty(&xhci->pending)) {
        xhci->deadline = timer_ticks() + COMMAND_TIMEOUT;
        mod_timer(&xhci->watchdog, xhci->deadline);
    }

    list_add_tail(&command->node, &xhci->pending);
    xhci->pending_count++;
    barrier();
    xhci->doorbells[0] = 0;

    return true;
}

int xhci_command(struct xhci* xhci, u64 parameter, u32 control, int* slot) {
    struct xhci_command command = { .code = -ESHUTDOWN };

    init_completion(&command.done);

    u64 flags = lock_acquire_irqsave(&xhci->lock);
    bool queued = queue_command(xhci, &command, parameter, control);

    xhci_unlock(xhci, flags);
    if (!queued) return -ESHUTDOWN;

    // The watchdog makes sure that this ends
    wait_for_completion(&command.done);

    if (slot)
        *slot = command.slot;

    return command.code;
}

void xhci_watchdog(struct timer_list* timer) {
    struct xhci* xhci = container_of(timer, struct xhci, watchdog);
    u64 flags = lock_acquire_irqsave(&xhci->lock);

    if (list_empty(&xhci->pending) || xhci->dead) {
        // Nothing to do
    } else if (timer_ticks() < xhci->deadline) {
        mod_timer(timer, xhci->deadline);
    } else if (xhci->aborting || list_entry(xhci->pending.next, struct xhci_command, node)->ep) {
        // Those for endpoints do not depend on the device, so they have to work
        pr_err("xhci_hcd %s: a command does not end\n", xhci->hcd->controller->name);
        xhci_die(xhci);
    } else {
        pr_warn("xhci_hcd %s: stopping a command that takes too long\n", xhci->hcd->controller->name);
        xhci->aborting = true;
        xhci->deadline = timer_ticks() + ABORT_TIMEOUT;
        mod_timer(timer, xhci->deadline);
        // The address only counts if the ring has stopped by itself just now
        xhci_write64(xhci->op, XHCI_CRCR, xhci_ring_position(&xhci->commands) | XHCI_CRCR_ABORT);
    }

    xhci_unlock(xhci, flags);
}

// Putting transfers on a ring ------------------------------------------------------------------

static u32 chunk_length(u64 address, u32 rest) {
    u32 room = XHCI_TRB_MAX_LENGTH - (address & (XHCI_TRB_MAX_LENGTH - 1));

    return rest < room ? rest : room;
}

static u32 count_trbs(struct xhci_td* td) {
    struct urb* urb = td->owner->urb;
    bool control = usb_pipecontrol(urb->pipe);
    u32 count = control ? 2 : td->length ? 0 : 1;

    for (u32 at = 0; at < td->length; count++)
        at += chunk_length(urb->transfer_dma + td->offset + at, td->length - at);

    return count;
}

// Whether a TD can be added without reaching the oldest one that is there. The first
// TRB of that stays separated by at least one from the last new one.
static bool fits(struct xhci_ep* ep, u32 count) {
    struct xhci_ring* ring = &ep->ring;
    int segment = ring->segment;
    u32 index = ring->index;

    if (!list_empty(&ep->tds)) {
        struct xhci_td* oldest = list_entry(ep->tds.next, struct xhci_td, node);

        segment = oldest->segment;
        index = oldest->first;
    }

    if (segment == ring->segment && index > ring->index) return ring->index + count < index;
    if (ring->index + count <= LINK_INDEX) return true;

    return (ring->segment + 1) % ring->count != segment || count < index;
}

// How many packets follow after this TRB [4.11.2.4]
static u32 packets_left(struct xhci_ep* ep, u32 total, u32 before, u32 length) {
    u32 left;

    if (before + length == total) return 0;

    if (ep->dev->xhci->version < 0x100)
        left = (total - before) >> 10;
    else
        left = (total + ep->max_packet - 1) / ep->max_packet - (before + length) / ep->max_packet;

    return (left < 31 ? left : 31) << 17;
}

// For isochronous packets: how many bursts there are, and packets in the last one [4.11.2.3]
static u32 burst_counts(struct xhci_ep* ep, u32 length) {
    u32 packets = length ? (length + ep->max_packet - 1) / ep->max_packet : 1;
    u32 last = packets % ep->burst ? packets % ep->burst : ep->burst;

    return ((packets + ep->burst - 1) / ep->burst - 1) << 7 | (last - 1) << 16;
}

static void put_td(struct xhci_ep* ep, struct xhci_td* td) {
    struct xhci_ring* ring = &ep->ring;
    struct urb* urb = td->owner->urb;
    bool in = urb->transfer_flags & URB_DIR_IN;
    bool control = usb_pipecontrol(urb->pipe);
    u64 address = urb->transfer_dma + td->offset;
    struct xhci_trb* first = NULL;

    td->count = count_trbs(td);

    if (ring->index + td->count > LINK_INDEX)
        put_link(ring);

    td->segment = ring->segment;
    td->first = ring->index;

    if (control) {
        u32 kind = !td->length ? 0 : in ? 3U << 16 : 2U << 16;
        u64 setup;

        memcpy(&setup, urb->setup_packet, sizeof(setup));
        first = put_trb(ring, setup, sizeof(setup), XHCI_TRB_TYPE(XHCI_TRB_SETUP) | XHCI_TRB_IMMEDIATE | kind, true);
    }

    for (u32 at = 0; at < td->length || !(first || control);) {
        u32 length = chunk_length(address + at, td->length - at);
        bool last = at + length == td->length;
        u32 flags = XHCI_TRB_TYPE(XHCI_TRB_NORMAL);

        if (!at && control)
            flags = XHCI_TRB_TYPE(XHCI_TRB_DATA) | (in ? XHCI_TRB_IN : 0);
        else if (!at && usb_pipeisoc(urb->pipe))
            flags = XHCI_TRB_TYPE(XHCI_TRB_ISOCH) | XHCI_TRB_ASAP | burst_counts(ep, td->length);

        if (in)
            flags |= XHCI_TRB_SHORT;
        if (!last)
            flags |= XHCI_TRB_CHAIN;
        else if (!control)
            flags |= XHCI_TRB_INTERRUPT;

        struct xhci_trb* trb = put_trb(ring, td->length ? address + at : 0,
                                       length | packets_left(ep, td->length, at, length), flags, !first);
        if (!first)
            first = trb;

        at += length;
    }

    // The status goes against the direction of the data
    if (control)
        put_trb(ring, 0, 0, XHCI_TRB_TYPE(XHCI_TRB_STATUS) | XHCI_TRB_INTERRUPT | (td->length && in ? 0 : XHCI_TRB_IN),
                false);

    open_trb(first);
}

static void start(struct xhci_ep* ep) {
    if (ep->state != EP_READY || ep->held || list_empty(&ep->tds)) return;

    barrier();
    ep->dev->xhci->doorbells[ep->dev->slot] = ep->dci;
}

// Puts as many TDs on the ring as fit
static void fill(struct xhci_ep* ep) {
    bool added = false;

    while (!list_empty(&ep->waiting)) {
        struct xhci_td* td = list_entry(ep->waiting.next, struct xhci_td, node);

        if (!fits(ep, count_trbs(td))) break;

        list_del(&td->node);
        put_td(ep, td);
        list_add_tail(&td->node, &ep->tds);
        td->place = TD_ON_RING;
        ep->clean = false;
        added = true;
    }

    if (added)
        start(ep);
}

// Stops an endpoint from starting on its own, for changes to it
void xhci_hold(struct xhci_ep* ep, bool hold) {
    ep->held = hold;

    if (!hold)
        start(ep);
}

// The end of a TD --------------------------------------------------------------------------------

static void finish_td(struct xhci_ep* ep, struct xhci_td* td, int status, u32 actual) {
    struct xhci* xhci = ep->dev->xhci;
    struct xhci_urb* owner = td->owner;
    struct urb* urb = owner->urb;

    list_del(&td->node);
    td->place = TD_FINISHED;
    urb->actual_length += actual;

    if (usb_pipeisoc(urb->pipe)) {
        struct usb_iso_packet_descriptor* packet = &urb->iso_frame_desc[td - owner->tds];

        packet->status = status;
        packet->actual_length = actual;
        urb->error_count += status != 0;
    } else if (status && !owner->status) {
        owner->status = status;
    }

    if (--owner->left) return;

    usb_hcd_unlink_urb_from_ep(xhci->hcd, urb);
    list_add_tail(&owner->node, &xhci->done);
}

static void send_ep_command(struct xhci_ep* ep, enum xhci_ep_state state, u32 type, u64 parameter, u32 flags) {
    ep->state = state;
    ep->command.ep = ep;

    if (!queue_command(ep->dev->xhci, &ep->command, parameter, XHCI_TRB_TYPE(type) | flags |
                       XHCI_TRB_ENDPOINT(ep->dci) | XHCI_TRB_SLOT(ep->dev->slot)))
        ep->state = EP_READY;
}

// Makes the endpoint stand still. stopped() goes on from there.
static void stop(struct xhci_ep* ep) {
    if (ep->state != EP_READY) return;

    if (ep->halted)
        send_ep_command(ep, EP_RESETTING, XHCI_TRB_RESET_ENDPOINT, 0, ep->soft ? XHCI_RESET_KEEP_TOGGLE : 0);
    else
        send_ep_command(ep, EP_STOPPING, XHCI_TRB_STOP_ENDPOINT, 0, 0);
}

// The number of a TRB in a TD, or -1 if it is somewhere else
static int find_trb(struct xhci_ep* ep, struct xhci_td* td, u64 dma) {
    u64 start = ep->ring.segments[td->segment].dma + td->first * sizeof(struct xhci_trb);

    return dma >= start && dma < start + td->count * sizeof(struct xhci_trb)
         ? (int)((dma - start) / sizeof(struct xhci_trb)) : -1;
}

static void skip_td(struct xhci_ep* ep, struct xhci_td* td) {
    struct xhci_trb* trbs = &ep->ring.segments[td->segment].trbs[td->first];

    for (u32 i = 0; i < td->count; i++) {
        trbs[i].parameter = 0;
        trbs[i].status = 0;
        barrier();
        trbs[i].control = XHCI_TRB_TYPE(XHCI_TRB_NOOP) | (trbs[i].control & XHCI_TRB_CYCLE);
    }
}

// The controller does not touch the ring now. Takes away what was cancelled, and lets the
// rest continue. After `moved`, the ring is new, whatever the context says.
static void stopped(struct xhci_ep* ep, bool moved) {
    struct xhci_td* td;
    struct xhci_td* next;
    u32* context = xhci_output(ep->dev, ep->dci);
    u64 position = (context[2] | (u64)context[3] << 32) & ~15ULL;
    bool cancelled = false;

    if (list_empty(&ep->tds)) {
        fill(ep);
        return;
    }

    list_for_each_entry(td, &ep->tds, node)
        cancelled |= td->cancelled;

    struct xhci_td* oldest = list_entry(ep->tds.next, struct xhci_td, node);
    int reached = moved ? 0 : find_trb(ep, oldest, position);

    if (reached >= 0 && !cancelled) {
        start(ep);
        return;
    }

    if (reached > 0 && !oldest->cancelled) {
        // It is in the middle of one that has to be finished
        list_for_each_entry_safe(td, next, &ep->tds, node) {
            if (!td->cancelled) continue;

            skip_td(ep, td);
            finish_td(ep, td, td->status, td->actual);
        }

        fill(ep);
        start(ep);
        return;
    }

    // Otherwise begin with a new ring, as nothing on it has been started. QEMU is also a
    // reason: it forgets transfers when it stops, and is then too far.
    while (!list_empty(&ep->tds)) {
        td = list_entry(ep->tds.prev, struct xhci_td, node);
        list_del(&td->node);

        if (td->cancelled) {
            td->place = TD_RETIRED;
            list_add(&td->node, &ep->retired);
        } else {
            td->place = TD_WAITING;
            td->actual = 0;
            td->got_length = false;
            list_add(&td->node, &ep->waiting);
        }
    }

    clear_ring(&ep->ring);
    send_ep_command(ep, EP_MOVING, XHCI_TRB_SET_DEQUEUE, xhci_ring_position(&ep->ring), 0);
    fill(ep);
}

static void ep_command_done(struct xhci_ep* ep, enum xhci_ep_state state, int code) {
    u32 hardware = XHCI_EP_STATE(xhci_output(ep->dev, ep->dci)[0]);

    switch (state) {
    case EP_STOPPING:
        if (code == XHCI_CONTEXT_STATE && hardware == XHCI_EP_HALTED)
            ep->halted = true;

        // There was an error just before
        if (ep->halted) {
            stop(ep);
            return;
        }

        // Some controllers refuse while they are starting it
        if (code == XHCI_CONTEXT_STATE && hardware == XHCI_EP_RUNNING && ++ep->stop_tries < STOP_TRIES) {
            stop(ep);
            return;
        }

        ep->stop_tries = 0;
        break;
    case EP_RESETTING:
        if (!ep->soft)
            ep->clean = true;

        ep->halted = ep->soft = false;
        break;
    case EP_MOVING:
        if (code != XHCI_SUCCESS && ep->dev->udev->state != USB_STATE_NOTATTACHED)
            pr_debug("usb %s: endpoint %d cannot be moved (%d)\n", ep->dev->udev->dev.name, ep->dci, code);

        while (!list_empty(&ep->retired)) {
            struct xhci_td* td = list_entry(ep->retired.next, struct xhci_td, node);

            finish_td(ep, td, td->status, td->actual);
        }

        break;
    default:
        return;
    }

    stopped(ep, state == EP_MOVING);
}

// What the controller reports --------------------------------------------------------------------------

static int transfer_status(int code) {
    switch (code) {
    case XHCI_STALL:
        return -EPIPE;
    case XHCI_BABBLE:
        return -EOVERFLOW;
    case XHCI_TRB_ERROR:
        return -EILSEQ;
    case XHCI_DATA_BUFFER_ERROR:
        return -ENOSR;
    case XHCI_BANDWIDTH_OVERRUN:
        return -ECOMM;
    case XHCI_MISSED_SERVICE:
        return -EXDEV;
    default:
        return -EPROTO;
    }
}

static bool is_halting(int code) {
    return code == XHCI_STALL || code == XHCI_TRANSACTION_ERROR || code == XHCI_BABBLE || code == XHCI_SPLIT_ERROR;
}

// Bytes up to a TRB, of which `rest` have not been transferred
static u32 bytes_done(struct xhci_ep* ep, struct xhci_td* td, u32 index, u32 rest) {
    struct xhci_trb* trbs = &ep->ring.segments[td->segment].trbs[td->first];
    u32 sum = 0;

    for (u32 i = 0; i <= index; i++) {
        u32 type = XHCI_TRB_GET_TYPE(trbs[i].control);

        if (type == XHCI_TRB_SETUP || type == XHCI_TRB_STATUS) continue;

        sum += XHCI_TRB_LENGTH(trbs[i].status);
        if (i == index)
            sum -= rest < sum ? rest : sum;
    }

    return sum;
}

static void transfer_failed(struct xhci_ep* ep, struct xhci_td* td, int code, u32 actual) {
    struct xhci_urb* owner = td->owner;

    ep->halted = is_halting(code);

    // The device may just have missed something. Behind a translator, that has its own ideas.
    if (code == XHCI_TRANSACTION_ERROR && ep->dci > 1 && !ep->dev->udev->tt && !td->cancelled &&
        ep->retries < SOFT_RETRIES) {
        ep->retries++;
        ep->soft = true;
        stop(ep);
        return;
    }

    ep->retries = 0;
    td->actual = actual;

    // The end of a transfer makes no sense without its beginning
    for (int i = 0; i < owner->count; i++) {
        struct xhci_td* other = &owner->tds[i];

        if (other->place == TD_WAITING)
            finish_td(ep, other, 0, 0);
        else if (other->place == TD_ON_RING)
            other->cancelled = true;
    }

    td->status = transfer_status(code);
    stop(ep);
}

static void transfer_event(struct xhci* xhci, struct xhci_trb* event) {
    struct xhci_device* dev = xhci->devices[XHCI_TRB_GET_SLOT(event->control)];
    struct xhci_ep* ep = dev ? dev->eps[XHCI_TRB_GET_ENDPOINT(event->control)] : NULL;
    int code = event->status >> 24;
    u32 rest = event->status & 0xFFFFFF;
    struct xhci_td* td;
    struct xhci_td* found = NULL;
    int index = -1;

    // The last two only say that there is nothing to do
    if (!ep || code == XHCI_RING_UNDERRUN || code == XHCI_RING_OVERRUN) return;

    list_for_each_entry(td, &ep->tds, node) {
        index = find_trb(ep, td, event->parameter);

        if (index >= 0) {
            found = td;
            break;
        }
    }

    if (!found) {
        // Normal after a short transfer, whose end is reported as well
        if (is_halting(code) && !usb_endpoint_xfer_isoc(&ep->host->desc)) {
            ep->halted = true;
            stop(ep);
        }

        return;
    }

    td = found;

    bool isoc = usb_pipeisoc(td->owner->urb->pipe), control = usb_pipecontrol(td->owner->urb->pipe);
    bool last = index == (int)td->count - 1;
    u32 actual = td->got_length ? td->actual : bytes_done(ep, td, index, rest);

    switch (code) {
    case XHCI_STOPPED:
        td->actual = actual;
        return;
    case XHCI_STOPPED_NO_LENGTH:
        td->actual = td->got_length || !index ? td->actual : bytes_done(ep, td, index - 1, 0);
        return;
    case XHCI_STOPPED_SHORT:
        td->actual = rest;
        return;
    }

    // Isochronous packets that were left out are only noticed later
    if (isoc) {
        while (ep->tds.next != &td->node)
            finish_td(ep, list_entry(ep->tds.next, struct xhci_td, node), -EXDEV, 0);

        finish_td(ep, td, code == XHCI_SUCCESS || code == XHCI_SHORT_PACKET ? 0 : transfer_status(code),
                  code == XHCI_MISSED_SERVICE ? 0 : actual);
        fill(ep);
        return;
    }

    if (code != XHCI_SUCCESS && code != XHCI_SHORT_PACKET) {
        transfer_failed(ep, td, code, actual);
        return;
    }

    ep->retries = 0;

    // The status is still to come
    if (control && !last) {
        td->actual = actual;
        td->got_length = true;
        return;
    }

    finish_td(ep, td, 0, actual);
    fill(ep);
}

static void command_event(struct xhci* xhci, struct xhci_trb* event) {
    struct xhci_command* command;
    int code = event->status >> 24;

    if (code == XHCI_COMMAND_STOPPED) {
        xhci->aborting = false;
        if (!list_empty(&xhci->pending))
            xhci->doorbells[0] = 0;
        return;
    }

    list_for_each_entry(command, &xhci->pending, node) {
        if (command->dma != event->parameter) continue;

        struct xhci_ep* ep = command->ep;
        enum xhci_ep_state state = ep ? ep->state : EP_READY;

        command->slot = XHCI_TRB_GET_SLOT(event->control);
        xhci->deadline = timer_ticks() + COMMAND_TIMEOUT;
        finish_command(xhci, command, code);

        if (ep)
            ep_command_done(ep, state, code);

        return;
    }
}

static void port_event(struct xhci* xhci, struct xhci_trb* event) {
    u32 port = (event->parameter >> 24 & 0xFF) - 1;

    for (int i = 0; i < 2; i++) {
        for (int j = 0; j < xhci->hubs[i].count; j++) {
            if (xhci->hubs[i].ports[j] == port)
                xhci->hubs[i].changed = true;
        }
    }
}

static void update_event_position(struct xhci* xhci) {
    struct xhci_ring* ring = &xhci->events;
    u64 position = xhci_ring_position(ring) & ~15ULL;

    // Also which segment it is
    xhci_write64(xhci->runtime, XHCI_ERDP, position | ring->segment | XHCI_ERDP_BUSY);
}

static bool process_events(struct xhci* xhci) {
    struct xhci_ring* ring = &xhci->events;
    int count = 0;

    while (!xhci->dead) {
        struct xhci_trb* trb = &ring->segments[ring->segment].trbs[ring->index];
        u32 control = __atomic_load_n(&trb->control, __ATOMIC_ACQUIRE);

        if ((control & XHCI_TRB_CYCLE) != ring->cycle) break;

        struct xhci_trb event = { trb->parameter, trb->status, control };

        // There are no links here
        if (++ring->index == XHCI_SEGMENT_TRBS) {
            ring->index = 0;
            ring->segment = (ring->segment + 1) % ring->count;
            if (!ring->segment)
                ring->cycle ^= XHCI_TRB_CYCLE;
        }

        switch (XHCI_TRB_GET_TYPE(control)) {
        case XHCI_TRB_TRANSFER_EVENT:
            transfer_event(xhci, &event);
            break;
        case XHCI_TRB_COMMAND_EVENT:
            command_event(xhci, &event);
            break;
        case XHCI_TRB_PORT_EVENT:
            port_event(xhci, &event);
            break;
        case XHCI_TRB_HOST_EVENT:
            pr_err("xhci_hcd %s: error %d\n", xhci->hcd->controller->name, event.status >> 24);
            break;
        }

        if (++count % EVENTS_PER_UPDATE == 0)
            update_event_position(xhci);
    }

    return count;
}

bool xhci_irq(struct usb_hcd* hcd) {
    struct xhci* xhci = to_xhci(hcd);
    u64 flags = lock_acquire_irqsave(&xhci->lock);
    bool found = false;

    if (!xhci->dead) {
        u32 status = xhci_read(xhci->op, XHCI_USBSTS);

        // All ones: it does not answer any more
        if (status == ~0U || (status & (XHCI_STS_FATAL | XHCI_STS_ERROR))) {
            pr_err("xhci_hcd %s: failed with status 0x%x\n", hcd->controller->name, status);
            xhci_die(xhci);
            found = true;
        } else {
            // First acknowledge, so that news from now on cause another interrupt
            if (status & XHCI_STS_EINT) {
                xhci_write(xhci->op, XHCI_USBSTS, XHCI_STS_EINT);
                xhci_write(xhci->runtime, XHCI_IMAN, XHCI_IMAN_PENDING | XHCI_IMAN_ENABLE);
            }

            found = process_events(xhci) || (status & XHCI_STS_EINT);

            // Also without events, as this acknowledges the interrupt, too
            if (found && !xhci->dead)
                update_event_position(xhci);
        }
    }

    xhci_unlock(xhci, flags);

    return found;
}

// URBs ----------------------------------------------------------------------------------------------------

static struct xhci_urb* make_tds(struct xhci_ep* ep, struct urb* urb) {
    bool isoc = usb_pipeisoc(urb->pipe);
    u32 length = urb->transfer_buffer_length;
    // An empty packet at the end is a TD of its own
    bool zero = (urb->transfer_flags & (URB_ZERO_PACKET | URB_DIR_IN)) == URB_ZERO_PACKET && usb_pipebulk(urb->pipe) &&
                length && length % ep->max_packet == 0;
    int count = isoc ? urb->number_of_packets : zero ? 2 : 1;
    struct xhci_urb* owner = kzalloc(sizeof(*owner) + count * sizeof(owner->tds[0]));

    if (!owner) return NULL;

    owner->urb = urb;
    owner->count = owner->left = count;

    for (int i = 0; i < count; i++) {
        struct xhci_td* td = &owner->tds[i];

        td->owner = owner;
        td->offset = isoc ? urb->iso_frame_desc[i].offset : 0;
        td->length = isoc ? urb->iso_frame_desc[i].length : i ? 0 : length;
    }

    return owner;
}

static struct xhci_ep* find_ep(struct xhci* xhci, struct urb* urb) {
    struct xhci_device* dev = xhci->devices[urb->dev->slot_id];
    int number = usb_pipeendpoint(urb->pipe);

    return dev ? dev->eps[number ? number * 2 + !!usb_pipein(urb->pipe) : 1] : NULL;
}

int xhci_urb_enqueue(struct usb_hcd* hcd, struct urb* urb) {
    struct xhci* xhci = to_xhci(hcd);
    u64 flags = lock_acquire_irqsave(&xhci->lock);
    struct xhci_ep* ep = find_ep(xhci, urb);
    struct xhci_urb* owner = NULL;
    int result = xhci->dead ? -ESHUTDOWN : !ep ? -ENOENT : 0;

    if (!result) {
        owner = make_tds(ep, urb);
        result = owner ? usb_hcd_link_urb_to_ep(hcd, urb) : -ENOMEM;
    }

    if (result) {
        kfree(owner);
        xhci_unlock(xhci, flags);
        return result;
    }

    urb->hcpriv = owner;

    if (usb_pipeisoc(urb->pipe))
        urb->start_frame = xhci_read(xhci->runtime, XHCI_MFINDEX) >> 3 & 0x7FF;

    for (int i = 0; i < owner->count; i++) {
        owner->tds[i].place = TD_WAITING;
        list_add_tail(&owner->tds[i].node, &ep->waiting);
    }

    fill(ep);
    xhci_unlock(xhci, flags);

    return 0;
}

int xhci_urb_dequeue(struct usb_hcd* hcd, struct urb* urb, int status) {
    struct xhci* xhci = to_xhci(hcd);
    u64 flags = lock_acquire_irqsave(&xhci->lock);
    int result = usb_hcd_check_unlink_urb(hcd, urb, status);
    struct xhci_ep* ep = result ? NULL : find_ep(xhci, urb);

    if (ep) {
        struct xhci_urb* owner = urb->hcpriv;
        bool on_ring = false;

        for (int i = 0; i < owner->count; i++) {
            struct xhci_td* td = &owner->tds[i];

            if (td->place == TD_WAITING || (xhci->dead && td->place != TD_FINISHED)) {
                finish_td(ep, td, status, 0);
            } else if (td->place == TD_ON_RING) {
                td->cancelled = true;
                td->status = status;
                on_ring = true;
            }
        }

        // If it is already standing still for something else, that takes care of it
        if (on_ring)
            stop(ep);
    }

    xhci_unlock(xhci, flags);

    return result;
}

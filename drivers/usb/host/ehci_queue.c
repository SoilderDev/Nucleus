#include <nucleus/errno.h>
#include <nucleus/mem/slab.h>
#include <nucleus/stdio.h>
#include "ehci.h"

// Transfers of an EHCI controller [4.8 - 4.12]. An endpoint has a queue head (QH), and
// its data is described by a chain of transfer descriptors (TDs), of up to 16 KiB each.
//
//  - QHs for control and bulk transfers are in a ring, which the hardware goes around in
//    the time that is left (the asynchronous schedule).
//  - QHs for interrupt transfers are in lists, one for each of 1024 frames (the periodic
//    schedule). A QH for every 8th frame is in 128 of them. The lists are sorted by
//    period, so they share their ends.
//
// A QH has the packets of only one URB at a time. At the end of each chain is an inactive
// TD, the dummy, where the hardware waits. The next URB is put into this one, with a new
// dummy at its own end, and begins when the dummy becomes active. So nothing of the QH
// has to be written while the hardware may use it.
//
// After an error or when a URB is taken back, the QH does have to be written. For that it
// is taken out of the schedule first, and the hardware is asked to say when it has let go
// of it (the "doorbell").

#define TD_BYTES        0x4000      // that fit in any case
#define TD_PAGE         4096
#define ASYNC_IDLE      20          // ms until its schedule is switched off
#define PERIODIC_LETGO  3           // ms until a frame list is not in use any more
#define DOORBELL_TIME   10          // ms, some controllers forget to answer
#define MAX_ATTEMPTS    32          // each of them three times by the hardware
#define MAX_LOAD        100         // µs of a microframe for interrupts, 80% of it
#define MAX_TT_LOAD     125         // µs of the slow bus in a microframe

// Descriptors ----------------------------------------------------------------------------

static struct ehci_td* alloc_td(struct ehci* ehci) {
    u64 dma;
    struct ehci_td* td = dma_pool_zalloc(ehci->tds, &dma);

    if (!td) return NULL;

    td->dma = dma;
    td->next = LINK_TERM;
    td->alternate = LINK_TERM;
    td->token = TD_HALTED;

    return td;
}

static void free_tds(struct ehci* ehci, struct ehci_td* td) {
    while (td) {
        struct ehci_td* following = td->following;

        dma_pool_free(ehci->tds, td);
        td = following;
    }
}

static struct ehci_qh* alloc_qh(struct ehci* ehci) {
    u64 dma;
    struct ehci_qh* qh = dma_pool_zalloc(ehci->qhs, &dma);

    if (!qh) return NULL;

    qh->dma = dma;
    qh->link = qh->next = qh->alternate = LINK_TERM;
    INIT_LIST_HEAD(&qh->node);
    INIT_LIST_HEAD(&qh->all_node);
    INIT_LIST_HEAD(&qh->urbs);

    return qh;
}

struct td_list {
    struct ehci* ehci;
    struct ehci_td* first;
    struct ehci_td* last;
    bool failed;
};

// Adds a TD for as much of the buffer as possible, and returns how much that is
static u32 add_td(struct td_list* list, u32 token, u64 buffer, u32 length, u32 max) {
    struct ehci_td* td = list->failed ? NULL : alloc_td(list->ehci);

    if (!td) {
        list->failed = true;
        return length;
    }

    u32 room = TD_PAGES * TD_PAGE - buffer % TD_PAGE;

    // Only the last TD may end with a part of a packet
    if (length > room)
        length = room - room % max;

    if (length) {
        td->buffer[0] = buffer;

        for (int i = 1; i < TD_PAGES; i++)
            td->buffer[i] = (buffer & ~(u64)(TD_PAGE - 1)) + i * TD_PAGE;
    }

    td->length = length;
    td->token = token | TD_ERRORS | length << 16;

    if (list->last) {
        list->last->next = td->dma;
        list->last->following = td;
    } else {
        list->first = td;
    }

    list->last = td;

    return length;
}

static bool make_tds(struct ehci* ehci, struct ehci_urb* eurb) {
    struct urb* urb = eurb->urb;
    struct td_list list = { .ehci = ehci };
    bool in = urb->transfer_flags & URB_DIR_IN, control = usb_pipecontrol(urb->pipe);
    u32 max = usb_endpoint_maxp(&urb->ep->desc);
    u32 length = urb->transfer_buffer_length, done = 0;
    u32 pid = in ? TD_IN : TD_OUT;
    u32 toggle = 0;

    if (control) {
        add_td(&list, TD_SETUP, urb->setup_dma, sizeof(struct usb_ctrlrequest), 8);
        toggle = TD_TOGGLE;
    }

    // An empty transfer is one packet, but not as a part of a control transfer
    while (done < length || (!control && !list.first && !list.failed)) {
        u32 part = add_td(&list, pid | toggle, urb->transfer_dma + done, length - done, max);

        // The toggle of other endpoints is in the QH
        if (control && ((part + max - 1) / max & 1))
            toggle ^= TD_TOGGLE;

        done += part;

        if (!part) break;
    }

    if (!control && !in && (urb->transfer_flags & URB_ZERO_PACKET) && length && !(length % max))
        add_td(&list, pid, 0, 0, max);

    if (control) {
        // The other direction says that all was understood. Also after a short answer.
        struct ehci_td* data = list.first ? list.first->following : NULL;

        add_td(&list, (in ? TD_OUT : TD_IN) | TD_TOGGLE, 0, 0, max);
        eurb->status_td = list.last;

        for (; !list.failed && data && data != list.last; data = data->following)
            data->alternate = list.last->dma;
    }

    if (list.failed) {
        free_tds(ehci, list.first);
        return false;
    }

    list.last->token |= TD_IOC;
    eurb->first = list.first;

    return true;
}

// The schedules. All with the lock. -----------------------------------------------------------

static void link_async(struct ehci* ehci, struct ehci_qh* qh) {
    struct ehci_qh* previous = list_entry(ehci->async->node.prev, struct ehci_qh, node);

    qh->link = previous->link;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    previous->link = qh->dma | LINK_QH;
    list_add_tail(&qh->node, &ehci->async->node);
}

static void link_periodic(struct ehci* ehci, struct ehci_qh* qh) {
    for (int i = qh->phase; i < EHCI_FRAMES; i += qh->period) {
        struct ehci_qh** at = &ehci->first[i];
        volatile u32* link = &ehci->frames[i];

        while (*at && *at != qh && (*at)->period >= qh->period) {
            link = &(*at)->link;
            at = &(*at)->following;
        }

        // Another frame may have led here already
        if (*at == qh) continue;

        qh->following = *at;
        qh->link = *link;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        *at = qh;
        *link = qh->dma | LINK_QH;
    }

    ehci->nr_periodic++;
}

static void unlink_periodic(struct ehci* ehci, struct ehci_qh* qh) {
    for (int i = qh->phase; i < EHCI_FRAMES; i += qh->period) {
        struct ehci_qh** at = &ehci->first[i];
        volatile u32* link = &ehci->frames[i];

        while (*at && *at != qh) {
            link = &(*at)->link;
            at = &(*at)->following;
        }

        if (*at) {
            *at = qh->following;
            *link = qh->link;
        }
    }

    ehci->nr_periodic--;
}

static void link_qh(struct ehci* ehci, struct ehci_qh* qh) {
    if (qh->periodic)
        link_periodic(ehci, qh);
    else
        link_async(ehci, qh);

    qh->state = QH_LINKED;
}

// The hardware may still be there, so the link of the QH stays
static void unlink_qh(struct ehci* ehci, struct ehci_qh* qh) {
    if (qh->periodic) {
        unlink_periodic(ehci, qh);
        qh->state = QH_UNLINKING;
    } else {
        list_entry(qh->node.prev, struct ehci_qh, node)->link = qh->link;
        list_del(&qh->node);
        qh->state = QH_UNLINK_WAIT;
    }

    qh->since = timer_ticks();
}

static bool async_wanted(struct ehci* ehci) {
    struct ehci_qh* qh;

    list_for_each_entry(qh, &ehci->all, all_node) {
        if (!qh->periodic && (qh->active || qh->state == QH_UNLINK_WAIT || qh->state == QH_UNLINKING)) return true;
    }

    return false;
}

// Switches the schedules on and off. The hardware needs a moment for that, and must not
// get another order meanwhile. Returns whether to look again soon.
static bool set_schedules(struct ehci* ehci) {
    u64 now = timer_ticks();
    u32 command = ehci_read(ehci, EHCI_USBCMD), status = ehci_read(ehci, EHCI_USBSTS);
    u32 wanted = command & ~(CMD_ASE | CMD_PSE | CMD_IAAD);
    bool again = false;

    if (async_wanted(ehci))
        ehci->async_until = now + ASYNC_IDLE;

    if (now < ehci->async_until) {
        wanted |= CMD_ASE;
        again = true;
    }

    if (ehci->nr_periodic)
        wanted |= CMD_PSE;

    if (!(command & CMD_ASE) != !(status & STS_ASS)) {
        wanted = (wanted & ~CMD_ASE) | (command & CMD_ASE);
        again = true;
    }

    if (!(command & CMD_PSE) != !(status & STS_PSS)) {
        wanted = (wanted & ~CMD_PSE) | (command & CMD_PSE);
        again = true;
    }

    if (wanted != (command & ~CMD_IAAD)) {
        ehci_write(ehci, EHCI_USBCMD, wanted);
        again = true;
    }

    return again;
}

// Finds out which asynchronous QHs the hardware has let go of
static void check_doorbell(struct ehci* ehci) {
    struct ehci_qh* qh;
    u64 now = timer_ticks();
    u32 command = ehci->dead ? 0 : ehci_read(ehci, EHCI_USBCMD);
    u32 status = ehci->dead ? 0 : ehci_read(ehci, EHCI_USBSTS);
    bool off = !(command & CMD_ASE) && !(status & STS_ASS);

    if (ehci->doorbell && (ehci->doorbell_answered || off || now - ehci->doorbell_since > DOORBELL_TIME)) {
        ehci->doorbell = false;

        list_for_each_entry(qh, &ehci->all, all_node) {
            if (!qh->periodic && qh->state == QH_UNLINKING)
                qh->state = QH_IDLE;
        }
    }

    bool ring = false;

    if (ehci->doorbell) return;

    list_for_each_entry(qh, &ehci->all, all_node) {
        if (qh->state != QH_UNLINK_WAIT) continue;

        if (off) {
            qh->state = QH_IDLE;
        } else if ((command & CMD_ASE) && (status & STS_ASS)) {
            qh->state = QH_UNLINKING;
            ring = true;
        }
    }

    if (ring) {
        ehci->doorbell = true;
        ehci->doorbell_answered = false;
        ehci->doorbell_since = now;
        ehci_write(ehci, EHCI_USBSTS, STS_IAA);
        ehci_write(ehci, EHCI_USBCMD, command | CMD_IAAD);
    }
}

// Queues. All with the lock. ----------------------------------------------------------------------

static bool behind_tt(const struct usb_device* dev) {
    return dev->tt && dev->tt->hub->parent;
}

static u32 make_info1(struct urb* urb) {
    enum usb_device_speed speed = urb->dev->speed;
    bool control = usb_pipecontrol(urb->pipe);
    u32 info = usb_pipedevice(urb->pipe) | usb_pipeendpoint(urb->pipe) << 8 |
               (u32)usb_endpoint_maxp(&urb->ep->desc) << 16;

    info |= speed == USB_SPEED_HIGH ? QH_HIGH : speed == USB_SPEED_LOW ? QH_LOW : QH_FULL;

    if (control)
        info |= QH_DTC | (speed == USB_SPEED_HIGH ? 0 : QH_CONTROL);
    if (speed == USB_SPEED_HIGH && !usb_pipeint(urb->pipe))
        info |= QH_RELOAD;

    return info;
}

static u32 make_info2(struct ehci_qh* qh, struct urb* urb) {
    struct usb_device* dev = urb->dev;
    u32 info = qh->start_mask | (u32)qh->complete_mask << 8;

    if (dev->speed != USB_SPEED_HIGH)
        info |= (u32)dev->ttport << 23 | (behind_tt(dev) ? (u32)dev->tt->hub->devnum << 16 : 0);

    return info | (qh->periodic ? (u32)usb_endpoint_maxp_mult(&urb->ep->desc) : 1U) << 30;
}

// Writes the QH, which the hardware does not use at the moment
static void set_up_qh(struct ehci_qh* qh, u32 info1, u32 info2) {
    qh->info1 = info1;
    qh->info2 = info2;
    qh->current = 0;
    qh->next = qh->dummy->dma;
    qh->alternate = LINK_TERM;
    qh->token = qh->clear_toggle ? 0 : qh->token & (TD_TOGGLE | TD_PING);
    qh->stopped = false;
    qh->clear_toggle = false;
}

static void start_next(struct ehci* ehci, struct ehci_qh* qh) {
    if (ehci->dead || qh->active || qh->held || qh->clearing_tt || list_empty(&qh->urbs)) return;
    if (qh->state != QH_IDLE && qh->state != QH_LINKED) return;

    struct ehci_urb* eurb = list_entry(qh->urbs.next, struct ehci_urb, node);
    u32 info1 = make_info1(eurb->urb), info2 = make_info2(qh, eurb->urb);

    // A device gets its address only after the first transfers
    if (qh->stopped || qh->info1 != info1 || qh->info2 != info2) {
        qh->stopped = true;

        if (qh->state == QH_LINKED) {
            unlink_qh(ehci, qh);
            return;
        }

        set_up_qh(qh, info1, info2);
    }

    // The first TD moves into the dummy, and its memory becomes the next dummy
    struct ehci_td* first = eurb->first;
    struct ehci_td* begin = qh->dummy;
    u32 token = first->token;
    u64 dma = first->dma, begin_dma = begin->dma;

    *begin = *first;
    begin->token = TD_HALTED;
    begin->dma = begin_dma;
    *first = (struct ehci_td) { .next = LINK_TERM, .alternate = LINK_TERM, .token = TD_HALTED, .dma = dma };

    if (eurb->status_td == first)
        eurb->status_td = begin;

    qh->dummy = first;
    eurb->first = eurb->current = begin;

    for (struct ehci_td* td = begin; td; td = td->following) {
        // After less data than expected, the hardware goes to the end
        if (!eurb->status_td)
            td->alternate = dma;
        if (!td->following)
            td->next = dma;
        if (td != begin)
            td->token |= TD_ACTIVE;
    }

    qh->active = eurb;
    qh->errors = 0;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    begin->token = token | TD_ACTIVE;

    if (qh->state == QH_IDLE)
        link_qh(ehci, qh);
}

static void move_to_done(struct ehci* ehci, struct ehci_urb* eurb, int status) {
    usb_hcd_unlink_urb_from_ep(ehci->hcd, eurb->urb);
    list_del(&eurb->node);
    eurb->status = status;
    list_add_tail(&eurb->node, &ehci->done);
}

static int map_error(u32 token) {
    if (token & TD_BABBLE) return -EOVERFLOW;
    // With attempts left, the device itself has refused
    if (token & TD_ERRORS) return -EPIPE;
    if (token & TD_MISSED) return -EPROTO;
    if (token & TD_DBUFERR) return token & TD_IN ? -ENOSR : -ECOMM;

    return -EPROTO;
}

// Looks at what the hardware has done. Returns -EINPROGRESS if that is not all, or the
// result of the transfer.
static int check_tds(struct ehci_qh* qh, struct ehci_urb* eurb) {
    struct urb* urb = eurb->urb;

    while (eurb->current) {
        struct ehci_td* td = eurb->current;
        u32 token = td->token;
        u32 left = TD_LENGTH(token);
        bool data = !eurb->status_td || (td != eurb->first && td != eurb->status_td);

        if (token & TD_ACTIVE) return -EINPROGRESS;

        // Interference on the cable. The hardware does not touch a QH that is halted, so
        // this is the exception where it can be written: to go on at the same place.
        if ((token & TD_HALTED) && (token & (TD_XACT | TD_BABBLE | TD_ERRORS)) == TD_XACT &&
            qh->state == QH_LINKED && !urb->unlinked && ++qh->errors < MAX_ATTEMPTS) {
            token = (token & ~TD_STATUS) | TD_ACTIVE | TD_ERRORS;
            td->token = token;
            __atomic_thread_fence(__ATOMIC_RELEASE);
            qh->token = token;
            return -EINPROGRESS;
        }

        if (data && left <= td->length)
            urb->actual_length += td->length - left;

        if (token & TD_HALTED) return map_error(token);

        eurb->current = td->following;

        if (left && data && (token & TD_IN)) {
            if (!eurb->status_td) return 0;

            eurb->current = eurb->status_td;
        }
    }

    return 0;
}

static void finish_active(struct ehci* ehci, struct ehci_qh* qh, int status) {
    struct ehci_urb* eurb = qh->active;

    qh->active = NULL;

    // The driver may want to take back what follows a failed transfer
    qh->held = status != 0;
    eurb->qh = status ? qh : NULL;
    move_to_done(ehci, eurb, status);
}

// The translator in a hub may still have a part of a transfer that has failed
static void clear_tt(struct ehci_qh* qh, struct urb* urb) {
    if (urb->dev->speed != USB_SPEED_HIGH && !qh->periodic && !qh->clearing_tt && behind_tt(urb->dev))
        qh->clearing_tt = !usb_hub_clear_tt_buffer(urb);
}

// After taking the QH out in the middle of a URB
static int finish_unlinked(struct ehci_qh* qh, struct ehci_urb* eurb) {
    int status = check_tds(qh, eurb);

    if (status != -EINPROGRESS) return status;

    struct ehci_td* td = eurb->current;
    u32 left = TD_LENGTH(qh->token);
    bool data = !eurb->status_td || (td != eurb->first && td != eurb->status_td);

    // How far it is with this one is only in the QH
    if (data && (qh->current & ~0x1FU) == (u32)td->dma && left <= td->length)
        eurb->urb->actual_length += td->length - left;

    clear_tt(qh, eurb->urb);

    return 0;
}

static void check_qh(struct ehci* ehci, struct ehci_qh* qh) {
    if (qh->periodic && qh->state == QH_UNLINKING && (ehci->dead || timer_ticks() - qh->since >= PERIODIC_LETGO))
        qh->state = QH_IDLE;

    if (qh->active && qh->state == QH_IDLE) {
        qh->stopped = true;
        finish_active(ehci, qh, finish_unlinked(qh, qh->active));
    } else if (qh->active && qh->state == QH_LINKED) {
        struct urb* urb = qh->active->urb;
        int status = check_tds(qh, qh->active);

        if (status == -EINPROGRESS) return;

        if (status) {
            qh->stopped = true;

            if (status != -EPIPE)
                clear_tt(qh, urb);
        }

        finish_active(ehci, qh, status);
    }

    start_next(ehci, qh);
}

static void set_timer(struct ehci* ehci) {
    struct ehci_qh* qh;
    bool soon = ehci->dead ? false : set_schedules(ehci) || ehci->doorbell;

    list_for_each_entry(qh, &ehci->all, all_node)
        soon |= qh->state == QH_UNLINKING || qh->state == QH_UNLINK_WAIT;

    if (soon)
        mod_timer(&ehci->timer, timer_ticks() + 1);
}

// Tells the drivers what is finished. Only one CPU does this at a time, so that URBs come
// back in order. The others leave a note.
void ehci_scan(struct ehci* ehci) {
    struct ehci_qh* qh;
    u64 flags = lock_acquire_irqsave(&ehci->lock);

    ehci->scan_again = true;

    if (ehci->scanning) {
        lock_release_irqrestore(&ehci->lock, flags);
        return;
    }

    ehci->scanning = true;

    while (ehci->scan_again) {
        ehci->scan_again = false;
        check_doorbell(ehci);

        list_for_each_entry(qh, &ehci->all, all_node)
            check_qh(ehci, qh);

        while (!list_empty(&ehci->done)) {
            struct ehci_urb* eurb = list_entry(ehci->done.next, struct ehci_urb, node);
            struct urb* urb = eurb->urb;
            int status = eurb->status;

            list_del(&eurb->node);
            qh = eurb->qh;
            urb->hcpriv = NULL;
            lock_release_irqrestore(&ehci->lock, flags);

            free_tds(ehci, eurb->first);
            kfree(eurb);
            usb_hcd_giveback_urb(ehci->hcd, urb, status);

            flags = lock_acquire_irqsave(&ehci->lock);

            // It is still there, as nobody frees it while it is held
            if (qh) {
                qh->held = false;
                start_next(ehci, qh);
            }
        }
    }

    check_doorbell(ehci);
    set_timer(ehci);
    ehci->scanning = false;
    lock_release_irqrestore(&ehci->lock, flags);
}

void ehci_timer(struct timer_list* timer) {
    ehci_scan(container_of(timer, struct ehci, timer));
}

// Time on the bus for interrupt transfers [4.12] -----------------------------------------------

static struct ehci_tt* find_tt(struct ehci* ehci, struct usb_device* dev) {
    int port = dev->tt && dev->tt->multi ? dev->ttport : 0;
    struct ehci_tt* tt;

    list_for_each_entry(tt, &ehci->tts, node) {
        if (tt->tt == dev->tt && tt->port == port) return tt;
    }

    tt = kzalloc(sizeof(*tt));

    if (tt) {
        tt->tt = dev->tt;
        tt->port = port;
        list_add_tail(&tt->node, &ehci->tts);
    }

    return tt;
}

// How full the fullest microframe would be with this QH, or -1 if it does not fit
static int try_slot(struct ehci* ehci, struct ehci_qh* qh, int phase, int start) {
    u8 used = qh->start_mask | qh->complete_mask;
    int most = 0;

    for (int frame = phase; frame < EHCI_HORIZON; frame += qh->period) {
        for (int i = 0; i < 8; i++) {
            if (!(used >> i & 1)) continue;

            int load = ehci->load[frame][i] + qh->load;

            if (load > MAX_LOAD) return -1;
            if (load > most)
                most = load;
        }

        if (!qh->tt) continue;

        // The translator sends it in the microframe after `start`. What is too long for
        // one needs the next one, too.
        const u8* slow = qh->tt->load[frame];
        int load = slow[start] + qh->tt_load;

        if (load > MAX_TT_LOAD && (slow[start] || slow[start + 1] || load > 2 * MAX_TT_LOAD)) return -1;
        if (load > most)
            most = load;
    }

    return most;
}

static void change_load(struct ehci* ehci, struct ehci_qh* qh, int sign) {
    u8 used = qh->start_mask | qh->complete_mask;
    int start = __builtin_ctz(qh->start_mask);
    int total = 0;

    for (int frame = qh->phase; frame < EHCI_HORIZON; frame += qh->period) {
        for (int i = 0; i < 8; i++) {
            if (!(used >> i & 1)) continue;

            ehci->load[frame][i] += sign * qh->load;
            total += sign * qh->load;
        }

        if (qh->tt) {
            int first = qh->tt_load < MAX_TT_LOAD ? qh->tt_load : MAX_TT_LOAD;

            qh->tt->load[frame][start] += sign * first;
            qh->tt->load[frame][start + 1] += sign * (qh->tt_load - first);
        }
    }

    ehci->hcd->self.bandwidth_allocated += total / (EHCI_HORIZON / qh->period) / qh->period;
}

static void set_masks(struct ehci_qh* qh, int start, int step) {
    qh->start_mask = qh->complete_mask = 0;

    if (qh->tt) {
        // The answer can be ready in one of three microframes
        qh->start_mask = 1 << start;
        qh->complete_mask = 0x1C << start;
        return;
    }

    for (int i = start; i < 8; i += step)
        qh->start_mask |= 1 << i;
}

static void put_tt(struct ehci_tt* tt) {
    if (tt && !tt->users) {
        list_del(&tt->node);
        kfree(tt);
    }
}

// Finds the emptiest place in the schedule. More often than asked for is fine.
static int reserve_time(struct ehci* ehci, struct ehci_qh* qh, struct urb* urb) {
    bool high = urb->dev->speed == USB_SPEED_HIGH, in = usb_pipein(urb->pipe);
    int bytes = usb_endpoint_maxp(&urb->ep->desc);
    int interval = urb->interval < 1 ? 1 : urb->interval;
    int step = 8, starts = 8;       // microframes
    int best = -1, best_phase = 0, best_start = 0;

    if (high) {
        bytes *= usb_endpoint_maxp_mult(&urb->ep->desc);
        step = interval < 8 ? 1 << (31 - __builtin_clz(interval)) : 8;
        starts = step;
        interval = interval < 8 ? 1 : interval / 8;
    } else {
        qh->tt = find_tt(ehci, urb->dev);
        if (!qh->tt) return -ENOMEM;

        qh->tt_load = usb_calc_bus_time(urb->dev->speed, in, false, bytes) / 1000 + 1;
        starts = 4;                 // so that the answer comes in the same frame
    }

    qh->load = usb_calc_bus_time(USB_SPEED_HIGH, in, false, bytes) / 1000 + 1;
    qh->period = interval < EHCI_HORIZON ? 1 << (31 - __builtin_clz(interval)) : EHCI_HORIZON;

    for (int phase = 0; phase < qh->period; phase++) {
        for (int start = 0; start < starts; start++) {
            set_masks(qh, start, step);

            int most = try_slot(ehci, qh, phase, start);

            if (most >= 0 && (best < 0 || most < best)) {
                best = most;
                best_phase = phase;
                best_start = start;
            }
        }
    }

    if (best < 0) {
        put_tt(qh->tt);
        return -ENOSPC;
    }

    set_masks(qh, best_start, step);
    qh->phase = best_phase;

    if (qh->tt)
        qh->tt->users++;

    change_load(ehci, qh, 1);

    return 0;
}

static void release_time(struct ehci* ehci, struct ehci_qh* qh) {
    change_load(ehci, qh, -1);

    if (qh->tt) {
        qh->tt->users--;
        put_tt(qh->tt);
    }
}

// URBs -----------------------------------------------------------------------------------------

static struct ehci_qh* make_qh(struct ehci* ehci, struct urb* urb, int* error) {
    struct ehci_qh* qh = alloc_qh(ehci);

    *error = -ENOMEM;

    if (qh)
        qh->dummy = alloc_td(ehci);

    if (qh && qh->dummy) {
        qh->ep = urb->ep;
        qh->periodic = usb_pipeint(urb->pipe);
        qh->stopped = true;
        *error = qh->periodic ? reserve_time(ehci, qh, urb) : 0;
    }

    if (*error) {
        if (qh)
            dma_pool_free(ehci->tds, qh->dummy);

        dma_pool_free(ehci->qhs, qh);
        return NULL;
    }

    list_add_tail(&qh->all_node, &ehci->all);
    urb->ep->hcpriv = qh;

    return qh;
}

int ehci_urb_enqueue(struct usb_hcd* hcd, struct urb* urb) {
    struct ehci* ehci = to_ehci(hcd);

    if (usb_pipeisoc(urb->pipe)) return -EOPNOTSUPP;

    struct ehci_urb* eurb = kzalloc(sizeof(*eurb));

    if (!eurb) return -ENOMEM;

    eurb->urb = urb;

    if (!make_tds(ehci, eurb)) {
        kfree(eurb);
        return -ENOMEM;
    }

    u64 flags = lock_acquire_irqsave(&ehci->lock);
    int result = usb_hcd_link_urb_to_ep(hcd, urb);

    if (!result) {
        struct ehci_qh* qh = urb->ep->hcpriv;

        if (!qh)
            qh = make_qh(ehci, urb, &result);

        if (qh) {
            urb->hcpriv = eurb;
            eurb->qh = qh;
            list_add_tail(&eurb->node, &qh->urbs);
            start_next(ehci, qh);
            set_timer(ehci);
        } else {
            usb_hcd_unlink_urb_from_ep(hcd, urb);
        }
    }

    lock_release_irqrestore(&ehci->lock, flags);

    if (result) {
        free_tds(ehci, eurb->first);
        kfree(eurb);
    }

    return result;
}

int ehci_urb_dequeue(struct usb_hcd* hcd, struct urb* urb, int status) {
    struct ehci* ehci = to_ehci(hcd);
    u64 flags = lock_acquire_irqsave(&ehci->lock);
    int result = usb_hcd_check_unlink_urb(hcd, urb, status);

    if (!result) {
        struct ehci_urb* eurb = urb->hcpriv;
        struct ehci_qh* qh = eurb->qh;

        if (qh->active != eurb) {
            // The hardware does not know it yet
            eurb->qh = NULL;
            move_to_done(ehci, eurb, status);
        } else if (qh->state == QH_LINKED) {
            unlink_qh(ehci, qh);
        }
    }

    lock_release_irqrestore(&ehci->lock, flags);

    if (!result)
        ehci_scan(ehci);

    return result;
}

void ehci_endpoint_disable(struct usb_hcd* hcd, struct usb_host_endpoint* ep) {
    struct ehci* ehci = to_ehci(hcd);

    for (;;) {
        u64 flags = lock_acquire_irqsave(&ehci->lock);
        struct ehci_qh* qh = ep->hcpriv;

        if (qh && qh->state == QH_LINKED && !qh->active)
            unlink_qh(ehci, qh);

        bool ready = qh && qh->state == QH_IDLE && !qh->active && !qh->held && !qh->clearing_tt &&
                     list_empty(&qh->urbs);

        if (ready) {
            list_del(&qh->all_node);
            ep->hcpriv = NULL;

            if (qh->periodic)
                release_time(ehci, qh);

            dma_pool_free(ehci->tds, qh->dummy);
            dma_pool_free(ehci->qhs, qh);
        }

        lock_release_irqrestore(&ehci->lock, flags);

        if (!qh || ready) return;

        ehci_scan(ehci);
        timer_sleep_ms(1);
    }
}

// The next data packet has the number 0 again
void ehci_endpoint_reset(struct usb_hcd* hcd, struct usb_host_endpoint* ep) {
    struct ehci* ehci = to_ehci(hcd);
    u64 flags = lock_acquire_irqsave(&ehci->lock);
    struct ehci_qh* qh = ep->hcpriv;

    if (qh)
        qh->stopped = qh->clear_toggle = true;

    lock_release_irqrestore(&ehci->lock, flags);
}

void ehci_clear_tt_buffer_complete(struct usb_hcd* hcd, struct usb_host_endpoint* ep) {
    struct ehci* ehci = to_ehci(hcd);
    u64 flags = lock_acquire_irqsave(&ehci->lock);
    struct ehci_qh* qh = ep->hcpriv;

    if (qh)
        qh->clearing_tt = false;

    lock_release_irqrestore(&ehci->lock, flags);
    ehci_scan(ehci);
}

// Memory -------------------------------------------------------------------------------------------

bool ehci_make_lists(struct ehci* ehci) {
    u64 mask = ehci->hcd->dma_mask;

    ehci->frames = dma_alloc_coherent(EHCI_FRAMES * sizeof(u32), mask, &ehci->frames_dma);
    // Neither may cross a page
    ehci->tds = dma_pool_create(sizeof(struct ehci_td), 32, mask);
    ehci->qhs = dma_pool_create(sizeof(struct ehci_qh), 32, mask);
    if (!ehci->frames || !ehci->tds || !ehci->qhs) return false;

    for (int i = 0; i < EHCI_FRAMES; i++)
        ehci->frames[i] = LINK_TERM;

    // The hardware recognises by this one that it has gone around the ring
    ehci->async = alloc_qh(ehci);
    if (!ehci->async) return false;

    ehci->async->link = ehci->async->dma | LINK_QH;
    ehci->async->info1 = QH_HEAD | QH_HIGH;
    ehci->async->info2 = 1U << 30;
    ehci->async->token = TD_HALTED;

    return true;
}

void ehci_free_lists(struct ehci* ehci) {
    dma_free_coherent(ehci->frames, EHCI_FRAMES * sizeof(u32));
    dma_pool_destroy(ehci->tds);
    dma_pool_destroy(ehci->qhs);
    ehci->frames = NULL;
    ehci->tds = ehci->qhs = NULL;
}

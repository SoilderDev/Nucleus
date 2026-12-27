#include <nucleus/arch/io.h>
#include <nucleus/errno.h>
#include <nucleus/dev/pci.h>
#include <nucleus/init.h>
#include <nucleus/mem/dma.h>
#include <nucleus/mem/slab.h>
#include <nucleus/stdio.h>
#include <nucleus/usb/hcd.h>

// UHCI: the controllers for USB 1.1 by Intel and VIA. The hardware does little. Each
// millisecond, it takes the next entry of a list of 1024 frames, and follows the links
// from there. They lead to queue heads (QHs), which have a chain of transfer
// descriptors (TDs), one for each packet. When a packet is done, the QH moves to the
// next one. An error, or less data than expected, stops the queue.
//
// Every frame leads to the same queues in the end, and to interrupt queues before:
//
//   frame -> interrupt, each 2nd to 128th frame -> interrupt, each frame ->
//   control with low speed -> control with full speed -> bulk -> end
//
// While there is much to do, the end leads back to control with full speed, so that
// the time that is left in a frame is used.
//
// An endpoint has one QH, with the packets of only one URB at a time. The next one is
// started when that is finished.

// Registers, all but one with 16 bits
#define USBCMD    0
#define USBSTS    2
#define USBINTR   4
#define USBFRNUM  6
#define USBFLBASE 8                 // 32 bits
#define USBSOF    12
#define USBPORTSC 16                // one for each port

#define CMD_RS      0x0001          // run
#define CMD_HCRESET 0x0002
#define CMD_CF      0x0040          // configured; only for the firmware
#define CMD_MAXP    0x0080          // packets of 64 bytes at the end of a frame

#define STS_USBINT 0x0001
#define STS_ERROR  0x0002
#define STS_RD     0x0004           // resume
#define STS_HSE    0x0008           // error on the PCI bus
#define STS_HCPE   0x0010           // error in our lists
#define STS_HCH    0x0020           // halted
#define STS_ALL    0x001F

#define INTR_ALL 0x000F             // errors, resume, end of a TD, short packets

#define PORT_CCS  0x0001            // connected
#define PORT_CSC  0x0002            // and that has changed
#define PORT_PE   0x0004            // enabled
#define PORT_PEC  0x0008
#define PORT_ONE  0x0080            // always 1
#define PORT_LSDA 0x0100            // low speed
#define PORT_PR   0x0200            // reset
#define PORT_OC   0x0400            // too much current
#define PORT_OCC  0x0800
#define PORT_CHANGES (PORT_CSC | PORT_PEC | PORT_OCC)

#define MAX_PORTS  7
#define RESET_TIME 50               // ms

// In the configuration space
#define LEGSUP          0xC0        // emulation of a PS/2 keyboard by the firmware
#define LEGSUP_CLEAR    0x8F00
#define LEGSUP_PIRQ     0x2000      // our interrupt instead

#define LINK_TERM 1
#define LINK_QH   2

#define TD_ACTLEN    0x7FF
#define TD_BITSTUFF  (1U << 17)
#define TD_CRC       (1U << 18)     // or no answer
#define TD_BABBLE    (1U << 20)
#define TD_DBUFERR   (1U << 21)     // memory was too slow
#define TD_STALLED   (1U << 22)
#define TD_ACTIVE    (1U << 23)
#define TD_IOC       (1U << 24)     // interrupt when done
#define TD_LS        (1U << 26)
#define TD_ERRORS    (3U << 27)     // attempts
#define TD_SPD       (1U << 29)     // stop at a short packet
#define TD_ANY_ERROR (TD_BITSTUFF | TD_CRC | TD_BABBLE | TD_DBUFERR | TD_STALLED)

#define TD_TOGGLE (1U << 19)
#define PID_SETUP 0x2D
#define PID_IN    0x69
#define PID_OUT   0xE1

#define FRAMES       1024
#define FRAME_MASK   0x7FF          // of USBFRNUM
#define INT_LEVELS   8              // 1 to 128 ms
#define MAX_PERIODIC 900            // µs per frame

#define LOOP_TIME    10             // ms that the loop stays without progress
#define ADVANCE_TIME 5              // ms that a QH may take to notice the end
#define FRAME_TIMEOUT 1000          // ms without a new frame

struct uhci_td {
    volatile u32 link;
    volatile u32 status;
    volatile u32 token;
    volatile u32 buffer;

    // The hardware does not read the rest
    u64 dma;
    struct uhci_td* next;
} __attribute__((aligned(16)));

enum qh_state { QH_IDLE, QH_LINKED, QH_UNLINKING };

struct uhci_qh {
    volatile u32 link;
    volatile u32 element;

    u64 dma;
    struct list_head node;          // the queues of the same kind
    struct list_head all_node;
    struct list_head urbs;          // struct uhci_urb
    struct uhci_urb* active;        // the one with packets in the queue
    struct uhci_qh* skeleton;
    enum qh_state state;
    u32 unlink_frame;
    u64 since;                      // when that began, or when the last packet was done
    bool lagging;
    bool held;                      // after an error, until the driver knows of it
    u32 last_element;
    int level;                      // of an interrupt queue
    int load;                       // µs
} __attribute__((aligned(16)));

struct uhci_urb {
    struct urb* urb;
    struct uhci_qh* qh;
    struct list_head node;
    struct uhci_td* first;
    struct uhci_td* current;        // the first that is not known to be done
    int status;
};

struct uhci {
    struct usb_hcd* hcd;
    struct pci_address address;
    u16 io;
    int ports;
    spinlock_t lock;
    u32* frames;
    u64 frames_dma;
    struct dma_pool* tds;
    struct dma_pool* qhs;
    struct uhci_qh* interrupt[INT_LEVELS];
    struct uhci_qh* low_control;
    struct uhci_qh* full_control;
    struct uhci_qh* bulk;
    struct uhci_qh* end;
    struct uhci_td* end_td;
    int load[INT_LEVELS];

    struct list_head all;           // QHs of endpoints
    struct list_head done;          // URBs to give back
    bool scanning, scan_again;
    bool dead;
    struct timer_list timer;
    bool looping;
    u64 loop_until;

    u32 reset_done;                 // ports with news about their reset
    u32 resetting;
    u64 reset_end[MAX_PORTS];
};

static struct uhci* to_uhci(struct usb_hcd* hcd) {
    return (struct uhci*)hcd->hcd_priv;
}

static u32 frame_number(struct uhci* uhci) {
    return inw(uhci->io + USBFRNUM) & FRAME_MASK;
}

// Descriptors ----------------------------------------------------------------------------

static struct uhci_qh* alloc_qh(struct uhci* uhci) {
    u64 dma;
    struct uhci_qh* qh = dma_pool_zalloc(uhci->qhs, &dma);

    if (!qh) return NULL;

    qh->dma = dma;
    qh->link = LINK_TERM;
    qh->element = LINK_TERM;
    INIT_LIST_HEAD(&qh->node);
    INIT_LIST_HEAD(&qh->all_node);
    INIT_LIST_HEAD(&qh->urbs);

    return qh;
}

static void free_tds(struct uhci* uhci, struct uhci_td* td) {
    while (td) {
        struct uhci_td* next = td->next;

        dma_pool_free(uhci->tds, td);
        td = next;
    }
}

struct td_list {
    struct uhci* uhci;
    struct uhci_td* first;
    struct uhci_td* last;
    u32 status;                     // for all of them
    u32 target;                     // device and endpoint, as in the token
    bool failed;
};

static struct uhci_td* add_td(struct td_list* list, u8 pid, u64 buffer, u32 length, u32 flags) {
    u64 dma;
    struct uhci_td* td = list->failed ? NULL : dma_pool_zalloc(list->uhci->tds, &dma);

    if (!td) {
        list->failed = true;
        return NULL;
    }

    td->dma = dma;
    td->link = LINK_TERM;
    td->status = list->status | flags;
    td->token = ((length - 1) & 0x7FF) << 21 | list->target | pid;
    td->buffer = buffer;

    if (list->last) {
        list->last->link = dma;
        list->last->next = td;
    } else {
        list->first = td;
    }

    list->last = td;

    return td;
}

static void add_data(struct td_list* list, struct urb* urb, bool control) {
    u32 max = usb_endpoint_maxp(&urb->ep->desc);
    bool in = urb->transfer_flags & URB_DIR_IN;
    u32 length = urb->transfer_buffer_length;
    u32 done = 0;

    // An empty transfer is one packet, but not as a part of a control transfer
    if (!length && control) return;

    do {
        u32 part = length - done < max ? length - done : max;

        // After the last packet, the queue is at its end anyway. A control transfer
        // always goes on.
        add_td(list, in ? PID_IN : PID_OUT, urb->transfer_dma + done, part,
               in && (control || done + part < length) ? TD_SPD : 0);
        done += part;
    } while (done < length && !list->failed);

    if (!control && !in && (urb->transfer_flags & URB_ZERO_PACKET) && length && !(length % max))
        add_td(list, PID_OUT, 0, 0, 0);
}

static struct uhci_td* make_tds(struct uhci* uhci, struct urb* urb) {
    struct td_list list = {
        .uhci = uhci,
        .status = TD_ACTIVE | TD_ERRORS | (urb->dev->speed == USB_SPEED_LOW ? TD_LS : 0),
        .target = usb_pipeendpoint(urb->pipe) << 15 | usb_pipedevice(urb->pipe) << 8,
    };

    if (usb_pipecontrol(urb->pipe)) {
        add_td(&list, PID_SETUP, urb->setup_dma, sizeof(struct usb_ctrlrequest), 0);
        add_data(&list, urb, true);
        // The other direction says that all was understood
        add_td(&list, urb->transfer_flags & URB_DIR_IN ? PID_OUT : PID_IN, 0, 0, 0);
    } else {
        add_data(&list, urb, false);
    }

    if (list.failed) {
        free_tds(uhci, list.first);
        return NULL;
    }

    list.last->status |= TD_IOC;

    return list.first;
}

// Queues. All with the lock. ---------------------------------------------------------------------

static bool is_async(struct uhci* uhci, struct uhci_qh* qh) {
    return qh->skeleton == uhci->full_control || qh->skeleton == uhci->bulk;
}

static void link_qh(struct uhci_qh* qh) {
    struct uhci_qh* previous = list_entry(qh->skeleton->node.prev, struct uhci_qh, node);

    qh->link = previous->link;
    previous->link = qh->dma | LINK_QH;
    list_add_tail(&qh->node, &qh->skeleton->node);
    qh->state = QH_LINKED;
}

// The hardware may be in the queue until the next frame begins, so `link` stays
static void unlink_qh(struct uhci* uhci, struct uhci_qh* qh) {
    struct uhci_qh* previous = list_entry(qh->node.prev, struct uhci_qh, node);

    previous->link = qh->link;
    list_del(&qh->node);
    qh->state = QH_UNLINKING;
    qh->unlink_frame = frame_number(uhci);
    qh->since = timer_ticks();
}

static void set_loop(struct uhci* uhci, bool on) {
    uhci->looping = on;
    uhci->end->link = on ? uhci->full_control->dma | LINK_QH : LINK_TERM;
}

static void start_next(struct uhci* uhci, struct uhci_qh* qh) {
    if (qh->active || qh->held || qh->state == QH_UNLINKING || list_empty(&qh->urbs)) return;

    struct uhci_urb* uurb = list_entry(qh->urbs.next, struct uhci_urb, node);
    struct urb* urb = uurb->urb;
    bool control = usb_pipecontrol(urb->pipe), out = usb_pipeout(urb->pipe);
    int number = usb_pipeendpoint(urb->pipe);
    // The setup packet has 0, and the first data 1
    bool toggle = control ? false : usb_gettoggle(urb->dev, number, out);

    for (struct uhci_td* td = uurb->first; td; td = td->next) {
        // The end of a control transfer always has 1
        if (toggle || (control && !td->next))
            td->token |= TD_TOGGLE;

        toggle = !toggle;
    }

    qh->active = uurb;
    uurb->current = uurb->first;

    if (qh->state == QH_IDLE)
        link_qh(qh);

    qh->element = uurb->first->dma;

    if (is_async(uhci, qh)) {
        uhci->loop_until = timer_ticks() + LOOP_TIME;

        if (!uhci->looping)
            set_loop(uhci, true);
    }
}

static void save_toggle(struct uhci_urb* uurb, bool next) {
    struct urb* urb = uurb->urb;

    if (!usb_pipecontrol(urb->pipe))
        usb_settoggle(urb->dev, usb_pipeendpoint(urb->pipe), usb_pipeout(urb->pipe), next);
}

static void move_to_done(struct uhci* uhci, struct uhci_urb* uurb, int status) {
    usb_hcd_unlink_urb_from_ep(uhci->hcd, uurb->urb);
    list_del(&uurb->node);
    uurb->status = status;
    list_add_tail(&uurb->node, &uhci->done);
}

static int map_error(u32 status, bool in) {
    if (status & TD_BITSTUFF) return -EPROTO;
    if (status & TD_CRC) return in ? -EILSEQ : -EPROTO;
    if (status & TD_BABBLE) return -EOVERFLOW;
    if (status & TD_DBUFERR) return -ENOSR;

    return -EPIPE;
}

// Looks at what the hardware has done. Returns -EINPROGRESS if that is not all, or the
// result of the transfer.
static int check_packets(struct uhci_urb* uurb) {
    struct urb* urb = uurb->urb;
    bool control = usb_pipecontrol(urb->pipe);

    while (uurb->current) {
        struct uhci_td* td = uurb->current;
        u32 status = td->status, token = td->token;
        u32 length = (status + 1) & TD_ACTLEN, expected = ((token >> 21) + 1) & 0x7FF;

        if (status & TD_ACTIVE) return -EINPROGRESS;

        if (status & TD_ANY_ERROR) {
            save_toggle(uurb, token & TD_TOGGLE);
            return map_error(status, (token & 0xFF) == PID_IN);
        }

        if (!control || (td != uurb->first && td->next))
            urb->actual_length += length;

        uurb->current = td->next;
        save_toggle(uurb, !(token & TD_TOGGLE));

        if ((status & TD_SPD) && length < expected) {
            if (!control) return 0;

            // The queue has stopped. Go on with the end of the transfer.
            while (uurb->current->next)
                uurb->current = uurb->current->next;

            uurb->qh->element = uurb->current->dma;
        }
    }

    return 0;
}

static void finish_active(struct uhci* uhci, struct uhci_qh* qh, int status) {
    struct uhci_urb* uurb = qh->active;

    qh->element = LINK_TERM;
    qh->active = NULL;
    qh->lagging = false;

    // The driver may want to take back what follows a failed transfer
    if (status) {
        qh->held = true;
        uurb->qh = qh;
    } else {
        uurb->qh = NULL;
    }

    move_to_done(uhci, uurb, status);
}

static bool frame_passed(struct uhci* uhci, struct uhci_qh* qh) {
    if (uhci->dead || (inw(uhci->io + USBSTS) & STS_HCH)) return true;

    return ((frame_number(uhci) - qh->unlink_frame) & FRAME_MASK) >= 2;
}

static void check_qh(struct uhci* uhci, struct uhci_qh* qh) {
    if (qh->state == QH_UNLINKING) {
        if (!frame_passed(uhci, qh)) return;

        qh->state = QH_IDLE;

        if (qh->active) {
            int status = check_packets(qh->active);

            // The packets that are left were not sent, so the first has the next toggle
            if (status == -EINPROGRESS) {
                save_toggle(qh->active, qh->active->current->token & TD_TOGGLE);
                status = 0;
            }

            finish_active(uhci, qh, status);
        }
    } else if (qh->active) {
        int status = check_packets(qh->active);

        if (status == -EINPROGRESS) return;

        // The hardware marks the packet as done, and then writes to the QH. The next
        // transfer must not come between that.
        if (!status && !qh->active->current && !(qh->element & LINK_TERM)) {
            if (!qh->lagging) {
                qh->lagging = true;
                qh->since = timer_ticks();
            }

            if (!uhci->dead && timer_ticks() - qh->since < ADVANCE_TIME) return;
        }

        finish_active(uhci, qh, status);
    }

    start_next(uhci, qh);
}

// The loop keeps the hardware busy all the time, so it ends soon after the last packet
static void check_loop(struct uhci* uhci) {
    struct uhci_qh* qh;
    u64 now = timer_ticks();

    if (!uhci->looping || now < uhci->loop_until) return;

    list_for_each_entry(qh, &uhci->all, all_node) {
        if (qh->active && is_async(uhci, qh) && qh->element != qh->last_element) {
            qh->last_element = qh->element;
            uhci->loop_until = now + LOOP_TIME;
        }
    }

    if (now >= uhci->loop_until)
        set_loop(uhci, false);
}

static void die(struct uhci* uhci) {
    if (uhci->dead) return;

    uhci->dead = true;
    outw(uhci->io + USBINTR, 0);
    outw(uhci->io + USBCMD, 0);
    usb_hc_died(uhci->hcd);
}

static void set_timer(struct uhci* uhci) {
    struct uhci_qh* qh;
    u64 now = timer_ticks();
    bool soon = false;

    list_for_each_entry(qh, &uhci->all, all_node) {
        if (qh->state == QH_UNLINKING && now - qh->since > FRAME_TIMEOUT)
            die(uhci);

        soon |= qh->state == QH_UNLINKING || (qh->active && qh->lagging);
    }

    if (soon)
        mod_timer(&uhci->timer, now + 1);
    else if (uhci->looping)
        mod_timer(&uhci->timer, uhci->loop_until > now ? uhci->loop_until : now + 1);
}

// Finds out what is finished, and tells the drivers. Only one CPU does this at a time,
// so that URBs come back in order. The others leave a note.
static void scan(struct uhci* uhci) {
    struct uhci_qh* qh;
    u64 flags = lock_acquire_irqsave(&uhci->lock);

    uhci->scan_again = true;

    if (uhci->scanning) {
        lock_release_irqrestore(&uhci->lock, flags);
        return;
    }

    uhci->scanning = true;

    while (uhci->scan_again) {
        uhci->scan_again = false;

        list_for_each_entry(qh, &uhci->all, all_node)
            check_qh(uhci, qh);

        while (!list_empty(&uhci->done)) {
            struct uhci_urb* uurb = list_entry(uhci->done.next, struct uhci_urb, node);
            struct urb* urb = uurb->urb;
            int status = uurb->status;

            list_del(&uurb->node);
            qh = uurb->qh;
            urb->hcpriv = NULL;
            lock_release_irqrestore(&uhci->lock, flags);

            free_tds(uhci, uurb->first);
            kfree(uurb);
            usb_hcd_giveback_urb(uhci->hcd, urb, status);

            flags = lock_acquire_irqsave(&uhci->lock);

            // It is still there, as nobody frees it while it is held
            if (qh) {
                qh->held = false;
                start_next(uhci, qh);
            }
        }
    }

    check_loop(uhci);
    set_timer(uhci);
    uhci->scanning = false;
    lock_release_irqrestore(&uhci->lock, flags);
}

static void uhci_timer(struct timer_list* timer) {
    scan(container_of(timer, struct uhci, timer));
}

static bool uhci_irq(struct usb_hcd* hcd) {
    struct uhci* uhci = to_uhci(hcd);
    u16 status = inw(uhci->io + USBSTS);

    // All ones if the controller has been taken away
    if (status == 0xFFFF) {
        if (hcd->state == HC_STATE_RUNNING)
            die(uhci);

        return false;
    }

    if (!(status & STS_ALL)) return false;

    outw(uhci->io + USBSTS, status & STS_ALL);

    if ((status & (STS_HSE | STS_HCPE)) && hcd->state == HC_STATE_RUNNING) {
        pr_err("uhci_hcd %s: %s\n", hcd->controller->name,
               status & STS_HSE ? "error on the PCI bus" : "the controller found an error in its lists");
        die(uhci);
    }

    scan(uhci);

    return true;
}

// URBs -----------------------------------------------------------------------------------------

// Finds a level with enough time left for an interrupt queue. More often than asked
// for is fine.
static bool reserve_time(struct uhci* uhci, struct uhci_qh* qh, struct urb* urb) {
    int wanted = urb->interval > 1 ? __builtin_ctz(urb->interval) : 0;

    qh->load = usb_calc_bus_time(urb->dev->speed, usb_pipein(urb->pipe), false,
                                 usb_endpoint_maxp(&urb->ep->desc)) / 1000 + 1;

    if (wanted >= INT_LEVELS)
        wanted = INT_LEVELS - 1;

    for (int level = wanted; level >= 0; level--) {
        int most = 0;

        // Level 0 comes in addition to one of the others
        for (int i = 1; i < INT_LEVELS; i++) {
            if ((!level || i == level) && uhci->load[i] > most)
                most = uhci->load[i];
        }

        if (most + uhci->load[0] + qh->load > MAX_PERIODIC) continue;

        qh->level = level;
        qh->skeleton = uhci->interrupt[level];
        uhci->load[level] += qh->load;
        uhci->hcd->self.bandwidth_allocated += qh->load >> level;

        return true;
    }

    return false;
}

static struct uhci_qh* make_qh(struct uhci* uhci, struct urb* urb, int* error) {
    struct uhci_qh* qh = alloc_qh(uhci);

    if (!qh) {
        *error = -ENOMEM;
        return NULL;
    }

    if (usb_pipecontrol(urb->pipe)) {
        qh->skeleton = urb->dev->speed == USB_SPEED_LOW ? uhci->low_control : uhci->full_control;
    } else if (usb_pipebulk(urb->pipe)) {
        qh->skeleton = uhci->bulk;
    } else if (!reserve_time(uhci, qh, urb)) {
        dma_pool_free(uhci->qhs, qh);
        *error = -ENOSPC;
        return NULL;
    }

    list_add_tail(&qh->all_node, &uhci->all);
    urb->ep->hcpriv = qh;

    return qh;
}

static int uhci_urb_enqueue(struct usb_hcd* hcd, struct urb* urb) {
    struct uhci* uhci = to_uhci(hcd);

    if (usb_pipeisoc(urb->pipe)) return -EOPNOTSUPP;

    struct uhci_urb* uurb = kzalloc(sizeof(*uurb));

    if (uurb)
        uurb->first = make_tds(uhci, urb);

    if (!uurb || !uurb->first) {
        kfree(uurb);
        return -ENOMEM;
    }

    uurb->urb = urb;

    u64 flags = lock_acquire_irqsave(&uhci->lock);
    int result = usb_hcd_link_urb_to_ep(hcd, urb);

    if (!result) {
        struct uhci_qh* qh = urb->ep->hcpriv;

        if (!qh)
            qh = make_qh(uhci, urb, &result);

        if (qh) {
            urb->hcpriv = uurb;
            uurb->qh = qh;
            list_add_tail(&uurb->node, &qh->urbs);
            start_next(uhci, qh);
            set_timer(uhci);
        } else {
            usb_hcd_unlink_urb_from_ep(hcd, urb);
        }
    }

    lock_release_irqrestore(&uhci->lock, flags);

    if (result) {
        free_tds(uhci, uurb->first);
        kfree(uurb);
    }

    return result;
}

static int uhci_urb_dequeue(struct usb_hcd* hcd, struct urb* urb, int status) {
    struct uhci* uhci = to_uhci(hcd);
    u64 flags = lock_acquire_irqsave(&uhci->lock);
    int result = usb_hcd_check_unlink_urb(hcd, urb, status);

    if (!result) {
        struct uhci_urb* uurb = urb->hcpriv;
        struct uhci_qh* qh = uurb->qh;

        if (qh->active != uurb) {
            // The hardware does not know it yet
            uurb->qh = NULL;
            move_to_done(uhci, uurb, status);
        } else if (qh->state == QH_LINKED) {
            unlink_qh(uhci, qh);
        }
    }

    lock_release_irqrestore(&uhci->lock, flags);

    if (!result)
        scan(uhci);

    return result;
}

static void uhci_endpoint_disable(struct usb_hcd* hcd, struct usb_host_endpoint* ep) {
    struct uhci* uhci = to_uhci(hcd);

    for (;;) {
        u64 flags = lock_acquire_irqsave(&uhci->lock);
        struct uhci_qh* qh = ep->hcpriv;

        if (qh && qh->state == QH_LINKED && !qh->active)
            unlink_qh(uhci, qh);

        bool ready = qh && qh->state == QH_IDLE && !qh->held && list_empty(&qh->urbs);

        if (ready) {
            list_del(&qh->all_node);
            ep->hcpriv = NULL;

            if (qh->load) {
                uhci->load[qh->level] -= qh->load;
                hcd->self.bandwidth_allocated -= qh->load >> qh->level;
            }

            dma_pool_free(uhci->qhs, qh);
        }

        lock_release_irqrestore(&uhci->lock, flags);

        if (!qh || ready) return;

        timer_sleep_ms(1);
        scan(uhci);
    }
}

static int uhci_get_frame_number(struct usb_hcd* hcd) {
    return frame_number(to_uhci(hcd));
}

// Ports ------------------------------------------------------------------------------------------

static u16 port_register(struct uhci* uhci, int port) {
    return uhci->io + USBPORTSC + port * 2;
}

// Bits for changes are cleared by writing 1, so they must be 0 unless that is wanted
static void change_port(struct uhci* uhci, int port, u16 clear, u16 set) {
    u16 at = port_register(uhci, port);

    outw(at, (inw(at) & ~(PORT_CHANGES | clear)) | set);
}

static void finish_reset(struct uhci* uhci, int port) {
    uhci->resetting &= ~(1U << port);
    uhci->reset_done |= 1U << port;
    change_port(uhci, port, PORT_PR, 0);

    // The port takes a moment before it can be enabled, and the reset itself may look
    // like a change
    for (int i = 0; i < 10; i++) {
        udelay(10);

        u16 status = inw(port_register(uhci, port));

        if (!(status & PORT_CCS)) break;

        if (status & (PORT_CSC | PORT_PEC))
            change_port(uhci, port, 0, PORT_CSC | PORT_PEC);
        else if (status & PORT_PE)
            break;
        else
            change_port(uhci, port, 0, PORT_PE);
    }
}

static int uhci_hub_status_data(struct usb_hcd* hcd, u8* buf) {
    struct uhci* uhci = to_uhci(hcd);
    u64 flags = lock_acquire_irqsave(&uhci->lock);

    buf[0] = 0;

    for (int port = 0; !uhci->dead && port < uhci->ports; port++) {
        if ((uhci->resetting >> port & 1) && timer_ticks() >= uhci->reset_end[port])
            finish_reset(uhci, port);

        if ((inw(port_register(uhci, port)) & PORT_CHANGES) || (uhci->reset_done >> port & 1))
            buf[0] |= 2 << port;
    }

    lock_release_irqrestore(&uhci->lock, flags);

    return buf[0] ? 1 : 0;
}

static void get_port_status(struct uhci* uhci, int port, struct usb_port_status* out) {
    if ((uhci->resetting >> port & 1) && timer_ticks() >= uhci->reset_end[port])
        finish_reset(uhci, port);

    u16 status = inw(port_register(uhci, port));

    out->wPortStatus = USB_PORT_STAT_POWER | (status & PORT_CCS ? USB_PORT_STAT_CONNECTION : 0) |
                       (status & PORT_PE ? USB_PORT_STAT_ENABLE : 0) | (status & PORT_PR ? USB_PORT_STAT_RESET : 0) |
                       (status & PORT_OC ? USB_PORT_STAT_OVERCURRENT : 0) |
                       (status & PORT_LSDA ? USB_PORT_STAT_LOW_SPEED : 0);
    out->wPortChange = (status & PORT_CSC ? USB_PORT_STAT_C_CONNECTION : 0) |
                       (status & PORT_PEC ? USB_PORT_STAT_C_ENABLE : 0) |
                       (status & PORT_OCC ? USB_PORT_STAT_C_OVERCURRENT : 0) |
                       (uhci->reset_done >> port & 1 ? USB_PORT_STAT_C_RESET : 0);
}

static int set_port_feature(struct uhci* uhci, int port, u16 feature) {
    switch (feature) {
    case USB_PORT_FEAT_RESET:
        change_port(uhci, port, PORT_PE, PORT_PR);
        uhci->resetting |= 1U << port;
        uhci->reset_end[port] = timer_ticks() + RESET_TIME;
        return 0;
    case USB_PORT_FEAT_POWER:       // is always on
        return 0;
    default:
        return -EPIPE;
    }
}

static int clear_port_feature(struct uhci* uhci, int port, u16 feature) {
    switch (feature) {
    case USB_PORT_FEAT_ENABLE:
        change_port(uhci, port, PORT_PE, 0);
        return 0;
    case USB_PORT_FEAT_C_CONNECTION:
        change_port(uhci, port, 0, PORT_CSC);
        return 0;
    case USB_PORT_FEAT_C_ENABLE:
        change_port(uhci, port, 0, PORT_PEC);
        return 0;
    case USB_PORT_FEAT_C_OVER_CURRENT:
        change_port(uhci, port, 0, PORT_OCC);
        return 0;
    case USB_PORT_FEAT_C_RESET:
        uhci->reset_done &= ~(1U << port);
        return 0;
    case USB_PORT_FEAT_POWER:
    case USB_PORT_FEAT_SUSPEND:
    case USB_PORT_FEAT_C_SUSPEND:
        return 0;
    default:
        return -EPIPE;
    }
}

static int uhci_hub_control(struct usb_hcd* hcd, u16 type, u16 value, u16 index, u8* buf, u16 length) {
    struct uhci* uhci = to_uhci(hcd);
    bool for_port = type == GetPortStatus || type == SetPortFeature || type == ClearPortFeature;
    int port = (index & 0xFF) - 1;
    int result = 0;

    (void)length;

    if (for_port && (port < 0 || port >= uhci->ports)) return -EPIPE;

    u64 flags = lock_acquire_irqsave(&uhci->lock);

    if (uhci->dead) {
        lock_release_irqrestore(&uhci->lock, flags);
        return -ESHUTDOWN;
    }

    switch (type) {
    case GetHubStatus:
        *(struct usb_hub_status*)buf = (struct usb_hub_status) { 0 };
        break;
    case GetPortStatus:
        get_port_status(uhci, port, (struct usb_port_status*)buf);
        break;
    case SetPortFeature:
        result = set_port_feature(uhci, port, value);
        break;
    case ClearPortFeature:
        result = clear_port_feature(uhci, port, value);
        break;
    case SetHubFeature:
    case ClearHubFeature:
        break;
    case GetHubDescriptor: {
        struct usb_hub_descriptor* desc = (struct usb_hub_descriptor*)buf;

        desc->bDescLength = USB_DT_HUB_NONVAR_SIZE + 2;
        desc->bDescriptorType = USB_DT_HUB;
        desc->bNbrPorts = uhci->ports;
        desc->wHubCharacteristics = HUB_CHAR_NO_LPSM | HUB_CHAR_INDV_PORT_OCPM;
        desc->bPwrOn2PwrGood = 1;
        desc->bHubContrCurrent = 0;
        desc->u.hs.DeviceRemovable[0] = 0;
        desc->u.hs.DeviceRemovable[1] = 0xFF;
        break;
    }
    default:
        result = -EPIPE;
    }

    lock_release_irqrestore(&uhci->lock, flags);

    return result;
}

// Start and stop ------------------------------------------------------------------------------------

static void free_memory(struct uhci* uhci) {
    dma_free_coherent(uhci->frames, FRAMES * sizeof(u32));
    dma_pool_destroy(uhci->tds);
    dma_pool_destroy(uhci->qhs);
    uhci->frames = NULL;
    uhci->tds = uhci->qhs = NULL;
}

static bool make_lists(struct uhci* uhci) {
    u64 mask = uhci->hcd->dma_mask;
    u64 dma;

    uhci->frames = dma_alloc_coherent(FRAMES * sizeof(u32), mask, &uhci->frames_dma);
    uhci->tds = dma_pool_create(sizeof(struct uhci_td), 16, mask);
    uhci->qhs = dma_pool_create(sizeof(struct uhci_qh), 16, mask);
    if (!uhci->frames || !uhci->tds || !uhci->qhs) return false;

    struct uhci_qh** all[] = { &uhci->low_control, &uhci->full_control, &uhci->bulk, &uhci->end };
    struct uhci_qh* previous = NULL;

    for (int i = 0; i < INT_LEVELS + 4; i++) {
        struct uhci_qh* qh = alloc_qh(uhci);
        if (!qh) return false;

        if (i < INT_LEVELS)
            uhci->interrupt[i] = qh;
        else
            *all[i - INT_LEVELS] = qh;

        // The levels do not lead to each other, but all to level 0
        if (i >= INT_LEVELS)
            previous->link = qh->dma | LINK_QH;
        else if (i)
            qh->link = uhci->interrupt[0]->dma | LINK_QH;

        previous = i < INT_LEVELS ? uhci->interrupt[0] : qh;
    }

    // Some controllers hang in a loop of queues without any packet, even if it has
    // nothing to do
    uhci->end_td = dma_pool_zalloc(uhci->tds, &dma);
    if (!uhci->end_td) return false;

    uhci->end_td->link = LINK_TERM;
    uhci->end_td->token = 0x7FFU << 21 | 0x7F << 8 | PID_IN;
    uhci->end->element = dma;

    // Each frame has one level besides 0: every second has 1, every fourth 2, and so on
    for (int i = 0; i < FRAMES; i++) {
        int level = i % 128 ? __builtin_ctz(i) + 1 : 0;

        uhci->frames[i] = uhci->interrupt[level]->dma | LINK_QH;
    }

    return true;
}

static void halt(struct uhci* uhci) {
    outw(uhci->io + USBCMD, CMD_HCRESET);
    udelay(10);

    for (int i = 0; i < 100 && (inw(uhci->io + USBCMD) & CMD_HCRESET); i++)
        udelay(10);

    outw(uhci->io + USBINTR, 0);
    outw(uhci->io + USBCMD, 0);
}

static void set_legacy(struct uhci* uhci, u16 value) {
    u32 other = pci_read32(uhci->address, LEGSUP) & 0xFFFF0000;

    pci_write32(uhci->address, LEGSUP, other | value);
}

static int uhci_reset(struct usb_hcd* hcd) {
    struct uhci* uhci = to_uhci(hcd);

    // The firmware may have used it until now
    set_legacy(uhci, LEGSUP_CLEAR);
    halt(uhci);

    while (uhci->ports < MAX_PORTS) {
        u16 status = inw(port_register(uhci, uhci->ports));

        if (status == 0xFFFF || !(status & PORT_ONE)) break;

        uhci->ports++;
    }

    if (!uhci->ports || uhci->ports == MAX_PORTS)
        uhci->ports = 2;

    if (!make_lists(uhci)) {
        free_memory(uhci);
        return -ENOMEM;
    }

    return 0;
}

static int uhci_start(struct usb_hcd* hcd) {
    struct uhci* uhci = to_uhci(hcd);

    outl(uhci->io + USBFLBASE, uhci->frames_dma);
    outw(uhci->io + USBFRNUM, 0);
    outb(uhci->io + USBSOF, 64);
    outw(uhci->io + USBSTS, STS_ALL);
    set_legacy(uhci, LEGSUP_PIRQ);
    outw(uhci->io + USBINTR, INTR_ALL);
    outw(uhci->io + USBCMD, CMD_RS | CMD_CF | CMD_MAXP);

    return 0;
}

static void uhci_shutdown(struct usb_hcd* hcd) {
    struct uhci* uhci = to_uhci(hcd);

    u64 flags = lock_acquire_irqsave(&uhci->lock);
    uhci->dead = true;
    uhci->looping = false;
    lock_release_irqrestore(&uhci->lock, flags);

    del_timer_sync(&uhci->timer);
    halt(uhci);
}

static void uhci_stop(struct usb_hcd* hcd) {
    struct uhci* uhci = to_uhci(hcd);

    uhci_shutdown(hcd);
    free_memory(uhci);
}

static const struct hc_driver uhci_driver = {
    .description = "uhci_hcd",
    .product_desc = "UHCI Host Controller",
    .hcd_priv_size = sizeof(struct uhci),
    .flags = HCD_USB11,
    .irq = uhci_irq,
    .reset = uhci_reset,
    .start = uhci_start,
    .stop = uhci_stop,
    .shutdown = uhci_shutdown,
    .get_frame_number = uhci_get_frame_number,
    .urb_enqueue = uhci_urb_enqueue,
    .urb_dequeue = uhci_urb_dequeue,
    .endpoint_disable = uhci_endpoint_disable,
    .hub_status_data = uhci_hub_status_data,
    .hub_control = uhci_hub_control,
};

static int uhci_probe(struct pci_dev* pdev) {
    u16 io = pci_io_bar(pdev->address, 4);
    if (!io) return -ENODEV;

    struct usb_hcd* hcd = usb_create_hcd(&uhci_driver, &pdev->dev);
    if (!hcd) return -ENOMEM;

    struct uhci* uhci = to_uhci(hcd);

    uhci->hcd = hcd;
    uhci->address = pdev->address;
    uhci->io = io;
    lock_init(&uhci->lock);
    INIT_LIST_HEAD(&uhci->all);
    INIT_LIST_HEAD(&uhci->done);
    timer_setup(&uhci->timer, uhci_timer);

    // The upper half has bits that are cleared by writing 1
    u32 command = pci_read32(pdev->address, PCI_COMMAND) & 0xFFFF;

    pci_write32(pdev->address, PCI_COMMAND, command | PCI_COMMAND_IO | PCI_COMMAND_MASTER);

    int result = usb_add_hcd(hcd, pdev->irq);

    if (result < 0) {
        usb_put_hcd(hcd);
        return result;
    }

    dev_set_drvdata(&pdev->dev, hcd);

    return 0;
}

static void uhci_remove(struct pci_dev* pdev) {
    struct usb_hcd* hcd = dev_get_drvdata(&pdev->dev);

    usb_remove_hcd(hcd);
    usb_put_hcd(hcd);
}

static void uhci_pci_shutdown(struct pci_dev* pdev) {
    struct usb_hcd* hcd = dev_get_drvdata(&pdev->dev);

    if (hcd)
        usb_hcd_shutdown(hcd);
}

static const struct pci_device_id uhci_ids[] = {
    { PCI_ANY_ID, PCI_ANY_ID, 0x0C0300, 0xFFFFFF },
    { 0 },
};

static struct pci_driver uhci_pci_driver = {
    .name = "uhci_hcd", .id_table = uhci_ids, .probe = uhci_probe, .remove = uhci_remove,
    .shutdown = uhci_pci_shutdown,
};

static int uhci_init(void) {
    return pci_register_driver(&uhci_pci_driver);
}

device_initcall(uhci_init);

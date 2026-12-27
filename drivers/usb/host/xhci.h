#ifndef _XHCI_H
#define _XHCI_H

#include <nucleus/dev/pci.h>
#include <nucleus/time/timer.h>
#include <nucleus/usb/hcd.h>
#include <nucleus/util/mutex.h>

// Controllers for USB 3, which also handle all older devices themselves. Numbers in
// brackets are chapters of the xHCI specification.
//
//   xhci.c       starting the controller, devices and their endpoints
//   xhci_ring.c  commands, transfers and what the controller reports about them
//   xhci_hub.c   the ports

// Registers ---------------------------------------------------------------------------

// Capabilities [5.3]
#define XHCI_CAPLENGTH  0x00        // and the version in the upper half
#define XHCI_HCSPARAMS1 0x04
#define XHCI_HCSPARAMS2 0x08
#define XHCI_HCCPARAMS1 0x10
#define XHCI_DBOFF      0x14
#define XHCI_RTSOFF     0x18

#define XHCI_MAX_SLOTS(p) ((p) & 0xFF)
#define XHCI_MAX_PORTS(p) ((p) >> 24)
#define XHCI_ERST_MAX(p)  ((p) >> 4 & 0xF)                              // as a power of two
#define XHCI_SCRATCHPADS(p) (((p) >> 21 & 0x1F) << 5 | (p) >> 27)

#define XHCI_HCC_64BIT     (1U << 0)
#define XHCI_HCC_CONTEXT64 (1U << 2)
#define XHCI_HCC_POWER     (1U << 3)        // each port can be switched off
#define XHCI_HCC_CAPS(p)   ((p) >> 16 << 2) // offset of the extended capabilities

// Operation [5.4], behind the capabilities
#define XHCI_USBCMD   0x00
#define XHCI_USBSTS   0x04
#define XHCI_PAGESIZE 0x08
#define XHCI_CRCR     0x18
#define XHCI_DCBAAP   0x30
#define XHCI_CONFIG   0x38
#define XHCI_PORTSC(port) (0x400 + (port) * 0x10)

#define XHCI_CMD_RUN   (1U << 0)
#define XHCI_CMD_RESET (1U << 1)
#define XHCI_CMD_INTE  (1U << 2)
#define XHCI_CMD_HSEE  (1U << 3)

#define XHCI_STS_HALTED    (1U << 0)
#define XHCI_STS_FATAL     (1U << 2)
#define XHCI_STS_EINT      (1U << 3)
#define XHCI_STS_NOT_READY (1U << 11)
#define XHCI_STS_ERROR     (1U << 12)

#define XHCI_CRCR_CYCLE (1U << 0)
#define XHCI_CRCR_ABORT (1U << 2)

// Ports [5.4.8]. Those marked with * are cleared by writing 1.
#define XHCI_PORT_CCS   (1U << 0)           // something is connected
#define XHCI_PORT_PED   (1U << 1)           // * works; writing 1 switches it off
#define XHCI_PORT_OCA   (1U << 3)
#define XHCI_PORT_PR    (1U << 4)
#define XHCI_PORT_PLS   (0xFU << 5)         // state of the link
#define XHCI_PORT_PP    (1U << 9)
#define XHCI_PORT_SPEED(p) ((p) >> 10 & 0xF)
#define XHCI_PORT_PIC   (3U << 14)
#define XHCI_PORT_LWS   (1U << 16)          // PLS is written, too
#define XHCI_PORT_CSC   (1U << 17)          // *
#define XHCI_PORT_PEC   (1U << 18)          // *
#define XHCI_PORT_WRC   (1U << 19)          // *
#define XHCI_PORT_OCC   (1U << 20)          // *
#define XHCI_PORT_PRC   (1U << 21)          // *
#define XHCI_PORT_PLC   (1U << 22)          // *
#define XHCI_PORT_CEC   (1U << 23)          // *
#define XHCI_PORT_CAS   (1U << 24)          // needs a warm reset
#define XHCI_PORT_WAKE  (7U << 25)
#define XHCI_PORT_WPR   (1U << 31)
#define XHCI_PORT_CHANGES (0x7FU << 17)

#define XHCI_PLS_U3 (3U << 5)

// Interrupts [5.5]. Only the first of the interrupters is used.
#define XHCI_MFINDEX 0x00                   // time in microframes
#define XHCI_IMAN    0x20
#define XHCI_IMOD    0x24
#define XHCI_ERSTSZ  0x28
#define XHCI_ERSTBA  0x30
#define XHCI_ERDP    0x38

#define XHCI_IMAN_PENDING (1U << 0)
#define XHCI_IMAN_ENABLE  (1U << 1)
#define XHCI_ERDP_BUSY    (1U << 3)

// Extended capabilities [7]
#define XHCI_CAP_LEGACY   1
#define XHCI_CAP_PROTOCOL 2

#define XHCI_LEGACY_BIOS (1U << 16)
#define XHCI_LEGACY_OS   (1U << 24)
#define XHCI_LEGACY_SMI_ENABLES 0x0000E011U // in the second register
#define XHCI_LEGACY_SMI_EVENTS  0xE0000000U // * cleared by writing 1

// Transfer request blocks: the entries of all rings [6.4] ------------------------------------

struct xhci_trb {
    u64 parameter;
    u32 status;
    u32 control;
};

#define XHCI_TRB_CYCLE      (1U << 0)       // whose it is, see xhci_ring.c
#define XHCI_TRB_TOGGLE     (1U << 1)       // of a link: the cycle bit changes here
#define XHCI_TRB_SHORT      (1U << 2)       // report if there is less data
#define XHCI_TRB_CHAIN      (1U << 4)       // the transfer goes on in the next one
#define XHCI_TRB_INTERRUPT  (1U << 5)       // report the end
#define XHCI_TRB_IMMEDIATE  (1U << 6)       // the parameter is the data
#define XHCI_TRB_IN         (1U << 16)
#define XHCI_TRB_ASAP       (1U << 31)      // isochronous: in the next free frame

#define XHCI_TRB_TYPE(type)     ((u32)(type) << 10)
#define XHCI_TRB_GET_TYPE(c)    ((c) >> 10 & 0x3F)
#define XHCI_TRB_SLOT(slot)     ((u32)(slot) << 24)
#define XHCI_TRB_GET_SLOT(c)    ((c) >> 24)
#define XHCI_TRB_ENDPOINT(dci)  ((u32)(dci) << 16)
#define XHCI_TRB_GET_ENDPOINT(c) ((c) >> 16 & 0x1F)
#define XHCI_TRB_LENGTH(s)      ((s) & 0x1FFFF)
#define XHCI_TRB_MAX_LENGTH     0x10000     // and it must not cross a border of 64 KiB

#define XHCI_TRB_NORMAL 1
#define XHCI_TRB_SETUP  2
#define XHCI_TRB_DATA   3
#define XHCI_TRB_STATUS 4
#define XHCI_TRB_ISOCH  5
#define XHCI_TRB_LINK   6
#define XHCI_TRB_NOOP   8

#define XHCI_TRB_ENABLE_SLOT        9
#define XHCI_TRB_DISABLE_SLOT       10
#define XHCI_TRB_ADDRESS_DEVICE     11
#define XHCI_TRB_CONFIGURE_ENDPOINT 12
#define XHCI_TRB_EVALUATE_CONTEXT   13
#define XHCI_TRB_RESET_ENDPOINT     14
#define XHCI_TRB_STOP_ENDPOINT      15
#define XHCI_TRB_SET_DEQUEUE        16
#define XHCI_TRB_RESET_DEVICE       17

#define XHCI_TRB_TRANSFER_EVENT 32
#define XHCI_TRB_COMMAND_EVENT  33
#define XHCI_TRB_PORT_EVENT     34
#define XHCI_TRB_HOST_EVENT     37

#define XHCI_ADDRESS_BLOCK_SET_ADDRESS (1U << 9)    // the device keeps address 0
#define XHCI_RESET_KEEP_TOGGLE         (1U << 9)

// What events say [6.4.5]
#define XHCI_SUCCESS            1
#define XHCI_DATA_BUFFER_ERROR  2
#define XHCI_BABBLE             3
#define XHCI_TRANSACTION_ERROR  4
#define XHCI_TRB_ERROR          5
#define XHCI_STALL              6
#define XHCI_RESOURCE_ERROR     7
#define XHCI_BANDWIDTH_ERROR    8
#define XHCI_NO_SLOTS           9
#define XHCI_SHORT_PACKET       13
#define XHCI_RING_UNDERRUN      14
#define XHCI_RING_OVERRUN       15
#define XHCI_BANDWIDTH_OVERRUN  18
#define XHCI_CONTEXT_STATE      19
#define XHCI_INCOMPATIBLE       22
#define XHCI_MISSED_SERVICE     23
#define XHCI_COMMAND_STOPPED    24
#define XHCI_COMMAND_ABORTED    25
#define XHCI_STOPPED            26
#define XHCI_STOPPED_NO_LENGTH  27
#define XHCI_STOPPED_SHORT      28
#define XHCI_SECONDARY_BANDWIDTH 35
#define XHCI_SPLIT_ERROR        36

// Contexts: what the controller knows about a device [6.2] -------------------------------------

#define XHCI_CONTEXTS 32                    // the slot, and 31 endpoints by their number

#define XHCI_SLOT_SPEED(s)   ((u32)(s) << 20)
#define XHCI_SLOT_MULTI_TT   (1U << 25)
#define XHCI_SLOT_HUB        (1U << 26)
#define XHCI_SLOT_ENTRIES(n) ((u32)(n) << 27)
#define XHCI_SLOT_STATE(dw3) ((dw3) >> 27)

#define XHCI_SLOT_ENABLED    0
#define XHCI_SLOT_DEFAULT    1
#define XHCI_SLOT_ADDRESSED  2

#define XHCI_EP_STATE(dw0)   ((dw0) & 7)
#define XHCI_EP_RUNNING      1
#define XHCI_EP_HALTED       2

#define XHCI_EP_CONTROL 4                   // types; others are the USB type, + 4 for IN
#define XHCI_EP_ERRORS(n) ((u32)(n) << 1)   // attempts for each packet

// The driver --------------------------------------------------------------------------------------

#define XHCI_SEGMENT_TRBS 256               // fills a page
#define XHCI_MAX_SEGMENTS 4

struct xhci_ring {
    struct {
        struct xhci_trb* trbs;
        u64 dma;
    } segments[XHCI_MAX_SEGMENTS];
    int count;
    int segment;                            // where the next entry goes
    u32 index;
    u32 cycle;
};

enum xhci_td_place { TD_FINISHED, TD_WAITING, TD_ON_RING, TD_RETIRED };

// What is executed as one: a transfer, or a packet of an isochronous one
struct xhci_td {
    struct list_head node;
    struct xhci_urb* owner;
    enum xhci_td_place place;
    int segment;                            // where it is, always in one segment
    u32 first, count;
    u32 offset, length;                     // its part of the buffer
    u32 actual;
    int status;
    bool cancelled;
    bool got_length;                        // `actual` is final, only the end is missing
};

struct xhci_urb {
    struct list_head node;                  // of xhci->done
    struct urb* urb;
    int status;
    int count, left;
    struct xhci_td tds[];
};

struct xhci_command {
    struct list_head node;
    u64 dma;
    struct xhci_ep* ep;                     // or, if somebody waits for it:
    struct completion done;
    int code;                               // XHCI_*, or an error
    u32 slot;
};

// What the endpoint waits for before it can go on
enum xhci_ep_state { EP_READY, EP_STOPPING, EP_RESETTING, EP_MOVING };

struct xhci_ep {
    struct xhci_device* dev;
    struct usb_host_endpoint* host;
    int dci;                                // number in the contexts: 2 * endpoint + 1 for IN
    u32 context[5];
    u32 max_packet, burst;                  // packets in a burst
    struct xhci_ring ring;
    struct list_head tds;                   // on the ring
    struct list_head waiting;               // there was no room
    struct list_head retired;               // the controller may still know them
    enum xhci_ep_state state;
    struct xhci_command command;
    bool halted;                            // the controller stopped after an error
    bool soft;                              // and shall try again
    bool held;                              // must not start
    bool clean;                             // the data toggle is at its start
    int retries;
    int stop_tries;
};

struct xhci_device {
    struct xhci* xhci;
    struct usb_device* udev;
    int slot;
    mutex_t lock;                           // for what follows
    u32* input;                             // contexts for commands, after one with flags
    u32* output;                            // kept by the controller
    u64 input_dma, output_dma;
    u32 add, drop;                          // endpoints that will change
    struct xhci_ep* new_eps[XHCI_CONTEXTS];
    struct xhci_ep* eps[XHCI_CONTEXTS];     // changes also need xhci->lock
};

// One for USB 2, and one for USB 3
struct xhci_hub {
    struct usb_hcd* hcd;
    int count;
    u32 slot_type;
    u8 ports[USB_MAXCHILDREN];              // numbers in the controller, from 0 on
    bool changed;                           // tell the core
};

struct xhci {
    struct usb_hcd* hcd;
    struct pci_dev* pdev;
    volatile u8* regs;
    volatile u8* op;
    volatile u8* runtime;
    volatile u32* doorbells;
    u32 version;
    u32 hcc;
    u32 context_size;
    int max_slots;
    int port_count;
    struct xhci_hub hubs[2];

    spinlock_t lock;
    bool dead;
    bool died;                              // tell the core
    struct xhci_ring commands;
    struct list_head pending;               // commands, the oldest first
    int pending_count;
    struct timer_list watchdog;
    u64 deadline;
    bool aborting;
    struct xhci_ring events;
    u64* event_table;
    u64 event_table_dma;
    struct list_head done;                  // xhci_urbs
    bool giving;

    u64* contexts;                          // address for each slot, and of the scratchpad
    u64 contexts_dma;
    u64* scratchpad;
    u64 scratchpad_dma;
    void** scratchpad_pages;
    int scratchpad_count;
    struct xhci_device* devices[256];
};

static inline struct xhci* to_xhci(struct usb_hcd* hcd) {
    return (struct xhci*)hcd->primary_hcd->hcd_priv;
}

static inline u32 xhci_read(volatile u8* base, u32 offset) {
    return *(volatile u32*)(base + offset);
}

static inline void xhci_write(volatile u8* base, u32 offset, u32 value) {
    *(volatile u32*)(base + offset) = value;
}

// Not all controllers accept 64 bits at once
static inline void xhci_write64(volatile u8* base, u32 offset, u64 value) {
    xhci_write(base, offset, value);
    xhci_write(base, offset + 4, value >> 32);
}

static inline u32* xhci_output(struct xhci_device* dev, int index) {
    return dev->output + index * (dev->xhci->context_size / sizeof(u32));
}

// Those of the input are one further, after the flags
static inline u32* xhci_input(struct xhci_device* dev, int index) {
    return dev->input + (index + 1) * (dev->xhci->context_size / sizeof(u32));
}

// xhci_ring.c
bool xhci_alloc_ring(struct xhci* xhci, struct xhci_ring* ring, int segments);
void xhci_free_ring(struct xhci_ring* ring);
u64 xhci_ring_position(struct xhci_ring* ring);
// Runs a command and waits. Returns XHCI_*, or an error if the controller is dead.
int xhci_command(struct xhci* xhci, u64 parameter, u32 control, int* slot);
// Releases the lock, and then tells others what has happened meanwhile
void xhci_unlock(struct xhci* xhci, u64 flags);
void xhci_die(struct xhci* xhci);           // with the lock
void xhci_hold(struct xhci_ep* ep, bool hold);
void xhci_watchdog(struct timer_list* timer);
bool xhci_irq(struct usb_hcd* hcd);
int xhci_urb_enqueue(struct usb_hcd* hcd, struct urb* urb);
int xhci_urb_dequeue(struct usb_hcd* hcd, struct urb* urb, int status);

// xhci_hub.c
struct xhci_hub* xhci_get_hub(struct usb_hcd* hcd);
int xhci_hub_status_data(struct usb_hcd* hcd, u8* buf);
int xhci_hub_control(struct usb_hcd* hcd, u16 type, u16 value, u16 index, u8* buf, u16 length);

#endif // _XHCI_H

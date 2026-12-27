#ifndef _EHCI_H
#define _EHCI_H

#include <nucleus/mem/dma.h>
#include <nucleus/time/timer.h>
#include <nucleus/usb/hcd.h>
#include <nucleus/util/list.h>

// EHCI: controllers for USB 2. The numbers in brackets are chapters of the specification.

// Registers [2.2, 2.3]
#define EHCI_HCSPARAMS 0x04         // from the beginning, the others behind CAPLENGTH
#define EHCI_HCCPARAMS 0x08

#define EHCI_USBCMD    0x00
#define EHCI_USBSTS    0x04
#define EHCI_USBINTR   0x08
#define EHCI_FRINDEX   0x0C
#define EHCI_SEGMENT   0x10
#define EHCI_PERIODIC  0x14
#define EHCI_ASYNC     0x18
#define EHCI_CONFIGFLAG 0x40
#define EHCI_PORTSC    0x44         // one for each port

#define HCS_PORTS(p)      ((p) & 0xF)
#define HCS_POWER         0x0010    // ports can be switched off
#define HCS_COMPANIONS(p) ((p) >> 12 & 0xF)
#define HCC_64BIT         0x0001
#define HCC_EECP(p)       ((p) >> 8 & 0xFF)

#define CMD_RUN       0x00000001
#define CMD_RESET     0x00000002
#define CMD_PSE       0x00000010    // periodic schedule
#define CMD_ASE       0x00000020    // asynchronous schedule
#define CMD_IAAD      0x00000040    // interrupt when it has moved on
#define CMD_THRESHOLD 0x00010000    // interrupts at most every microframe

#define STS_INT       0x0001
#define STS_ERROR     0x0002
#define STS_PORT      0x0004
#define STS_FATAL     0x0010
#define STS_IAA       0x0020
#define STS_HALTED    0x1000
#define STS_PSS       0x4000        // the schedules are really on
#define STS_ASS       0x8000
#define STS_WANTED    (STS_INT | STS_ERROR | STS_PORT | STS_FATAL | STS_IAA)

#define PORT_CONNECT  0x00000001
#define PORT_CSC      0x00000002
#define PORT_PE       0x00000004
#define PORT_PEC      0x00000008
#define PORT_OC       0x00000010
#define PORT_OCC      0x00000020
#define PORT_RESUME   0x00000040
#define PORT_SUSPEND  0x00000080
#define PORT_RESET    0x00000100
#define PORT_LINE     0x00000C00
#define PORT_LINE_K   0x00000400    // low speed
#define PORT_POWER    0x00001000
#define PORT_OWNER    0x00002000    // belongs to the companion
#define PORT_CHANGES  (PORT_CSC | PORT_PEC | PORT_OCC)

// In the configuration space [2.1.7]
#define LEGSUP_ID       1
#define LEGSUP_BIOS     0x00010000
#define LEGSUP_OS       0x01000000

// Links between queue heads [3.6]
#define LINK_TERM 1
#define LINK_QH   2

// Transfer descriptors [3.5]
#define TD_PING      0x00000001
#define TD_MISSED    0x00000004     // the end of a split transaction
#define TD_XACT      0x00000008     // damaged, or no answer
#define TD_BABBLE    0x00000010
#define TD_DBUFERR   0x00000020     // memory was too slow
#define TD_HALTED    0x00000040
#define TD_ACTIVE    0x00000080
#define TD_STATUS    0x000000FF
#define TD_OUT       0x00000000
#define TD_IN        0x00000100
#define TD_SETUP     0x00000200
#define TD_ERRORS    0x00000C00     // attempts
#define TD_IOC       0x00008000
#define TD_LENGTH(t) ((t) >> 16 & 0x7FFF)
#define TD_TOGGLE    0x80000000U
#define TD_PAGES     5

// Queue heads [3.6]
#define QH_FULL      0x00000000
#define QH_LOW       0x00001000
#define QH_HIGH      0x00002000
#define QH_DTC       0x00004000     // the toggle comes from the descriptors
#define QH_HEAD      0x00008000
#define QH_CONTROL   0x08000000     // a control endpoint that is not high speed
#define QH_RELOAD    0x40000000     // microframes to wait after 4 NAKs

#define EHCI_MAX_PORTS    15
#define EHCI_FRAMES       1024
#define EHCI_HORIZON      64        // frames after which the use of the bus repeats

struct ehci_td {
    volatile u32 next;
    volatile u32 alternate;         // after less data than expected
    volatile u32 token;
    volatile u32 buffer[TD_PAGES];
    volatile u32 buffer_high[TD_PAGES];

    // The hardware does not read the rest
    u32 length;
    u64 dma;
    struct ehci_td* following;
};

enum qh_state { QH_IDLE, QH_LINKED, QH_UNLINK_WAIT, QH_UNLINKING };

struct ehci_qh {
    volatile u32 link;
    volatile u32 info1, info2;
    volatile u32 current;
    // The descriptor that is being worked on
    volatile u32 next;
    volatile u32 alternate;
    volatile u32 token;
    volatile u32 buffer[TD_PAGES];
    volatile u32 buffer_high[TD_PAGES];

    u64 dma;
    struct list_head node;          // asynchronous queues, in the order of the hardware
    struct ehci_qh* following;      // periodic ones
    struct list_head all_node;
    struct list_head urbs;          // struct ehci_urb
    struct ehci_urb* active;        // the one with descriptors in the queue
    struct ehci_td* dummy;          // the inactive end, where the next URB begins
    struct usb_host_endpoint* ep;
    enum qh_state state;
    u64 since;                      // when it was unlinked
    bool stopped;                   // has to be set up again before the next URB
    bool clear_toggle;
    bool held;                      // after an error, until the driver knows of it
    bool clearing_tt;
    u32 errors;                     // attempts without success

    // Only for interrupt endpoints
    bool periodic;
    int period, phase;              // frames
    u8 start_mask, complete_mask;   // microframes
    int load, tt_load;              // µs
    struct ehci_tt* tt;
};

struct ehci_urb {
    struct urb* urb;
    struct ehci_qh* qh;
    struct list_head node;
    struct ehci_td* first;
    struct ehci_td* current;        // the first that is not known to be done
    struct ehci_td* status_td;      // the end of a control transfer
    int status;
};

// How busy a translator is, in µs of the slow bus behind it
struct ehci_tt {
    struct list_head node;
    struct usb_tt* tt;
    int port;
    int users;
    u8 load[EHCI_HORIZON][8];
};

struct ehci {
    struct usb_hcd* hcd;
    struct pci_dev* pdev;
    volatile u8* regs;
    volatile u8* op;
    int ports;
    int companions;
    bool power_control;
    spinlock_t lock;
    bool dead;

    u32* frames;
    u64 frames_dma;
    struct ehci_qh* first[EHCI_FRAMES];     // the same as pointers
    int nr_periodic;
    u8 load[EHCI_HORIZON][8];
    struct list_head tts;

    struct dma_pool* tds;
    struct dma_pool* qhs;
    struct ehci_qh* async;          // always there
    u64 async_until;                // when the schedule can be switched off
    bool doorbell, doorbell_answered;
    u64 doorbell_since;

    struct list_head all;           // QHs of endpoints
    struct list_head done;          // URBs to give back
    bool scanning, scan_again;
    struct timer_list timer;

    u32 reset_done;                 // ports with news about their reset
    u32 resetting;
    u64 reset_end[EHCI_MAX_PORTS];
};

static inline struct ehci* to_ehci(struct usb_hcd* hcd) {
    return (struct ehci*)hcd->hcd_priv;
}

static inline u32 ehci_read(struct ehci* ehci, u32 at) {
    return *(volatile u32*)(ehci->op + at);
}

static inline void ehci_write(struct ehci* ehci, u32 at, u32 value) {
    *(volatile u32*)(ehci->op + at) = value;
}

// ehci.c
void ehci_die(struct ehci* ehci);           // with the lock

// ehci_queue.c
bool ehci_make_lists(struct ehci* ehci);
void ehci_free_lists(struct ehci* ehci);
void ehci_scan(struct ehci* ehci);          // finds out what is finished
void ehci_timer(struct timer_list* timer);
int ehci_urb_enqueue(struct usb_hcd* hcd, struct urb* urb);
int ehci_urb_dequeue(struct usb_hcd* hcd, struct urb* urb, int status);
void ehci_endpoint_disable(struct usb_hcd* hcd, struct usb_host_endpoint* ep);
void ehci_endpoint_reset(struct usb_hcd* hcd, struct usb_host_endpoint* ep);
void ehci_clear_tt_buffer_complete(struct usb_hcd* hcd, struct usb_host_endpoint* ep);

// ehci_hub.c
int ehci_hub_status_data(struct usb_hcd* hcd, u8* buf);
int ehci_hub_control(struct usb_hcd* hcd, u16 type, u16 value, u16 index, u8* buf, u16 length);
void ehci_relinquish_port(struct usb_hcd* hcd, int port);
bool ehci_port_handed_over(struct usb_hcd* hcd, int port);

#endif // _EHCI_H

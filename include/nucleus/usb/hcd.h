#ifndef _USB_HCD_H
#define _USB_HCD_H

#include <nucleus/dev/device.h>
#include <nucleus/time/timer.h>
#include <nucleus/usb/usb.h>

// For drivers of host controllers. Such a driver moves URBs, and answers the requests
// that the hub driver has for its ports: the ports of the controller look like a hub,
// the root hub, which the core makes up. Everything else, such as finding and
// configuring devices, is not its business.
//
// Life of a URB in a controller driver:
//
//   urb_enqueue()    usb_hcd_link_urb_to_ep(), then give it to the hardware
//   interrupt        usb_hcd_unlink_urb_from_ep(), drop the own lock, and
//                    usb_hcd_giveback_urb()
//   urb_dequeue()    usb_hcd_check_unlink_urb(), then stop the hardware, and finally
//                    the same as in an interrupt

struct hc_driver;

struct usb_bus {
    int busnum;
    struct device* controller;
    struct usb_device* root_hub;
    u64 devmap[2];                  // device numbers in use
    int devnum_next;
    int bandwidth_allocated;        // by periodic transfers: µs per frame, on average

    // The thread that looks after all hubs of this bus
    struct task_struct* thread;
    spinlock_t hub_lock;
    struct list_head hub_events;
    wait_queue_head_t hub_wait;
    bool stopping;
    struct completion thread_done;
};

struct usb_hcd {
    struct usb_bus self;
    const struct hc_driver* driver;
    struct device* controller;
    struct usb_hcd* primary_hcd;    // of a controller with two root hubs, or itself
    struct usb_hcd* shared_hcd;
    u32 count;
    cstr product_desc;
    char irq_name[24];
    u32 irq;                        // 0: the driver has its own, or there is none
    u64 dma_mask;                   // highest address that the controller reaches
    u32 state;                      // HC_STATE_*
    enum usb_device_speed speed;    // of the root hub
    u32 tt_in_root;                 // it has a translator, so there are no companions
    bool registered;

    // The root hub
    spinlock_t rh_lock;
    struct timer_list rh_timer;
    struct urb* status_urb;
    u32 irqs, irqs_seen, irqs_missed;
    bool polling;                   // interrupts do not arrive

    u8 hcd_priv[] __attribute__((aligned(16)));
};

#define HC_STATE_HALT     0
#define HC_STATE_RUNNING  1
#define HC_STATE_DEAD     2         // failed; nothing works until it is set up again

static inline struct usb_hcd* bus_to_hcd(struct usb_bus* bus) {
    return container_of(bus, struct usb_hcd, self);
}

struct hc_driver {
    cstr description;               // "uhci_hcd"
    cstr product_desc;              // "UHCI Host Controller"
    usize hcd_priv_size;            // memory for the driver, in hcd->hcd_priv
    u32 flags;                      // HCD_*

    // Interrupt. Returns whether there was something to do. Possible as soon as reset()
    // is done, also for other devices on the same line, and called now and then without
    // an interrupt in case one got lost. NULL if the driver has its own interrupts.
    bool (*irq)(struct usb_hcd* hcd);

    // If one of the first two fails, it has to clean up itself
    int (*reset)(struct usb_hcd* hcd);      // once, before anything else
    int (*start)(struct usb_hcd* hcd);
    void (*stop)(struct usb_hcd* hcd);
    // The system goes down: the controller must not touch memory any more. Nothing is
    // freed, as devices may still be in use. Only for the primary hcd.
    void (*shutdown)(struct usb_hcd* hcd);
    int (*get_frame_number)(struct usb_hcd* hcd);

    // Transfers. Both can be called in an interrupt.
    int (*urb_enqueue)(struct usb_hcd* hcd, struct urb* urb);
    int (*urb_dequeue)(struct usb_hcd* hcd, struct urb* urb, int status);

    // An endpoint without URBs is not needed any more: free what is in hcpriv. Can
    // sleep, like everything below if there is no other note.
    void (*endpoint_disable)(struct usb_hcd* hcd, struct usb_host_endpoint* ep);
    // The data toggle of an endpoint starts again. Without this, the core resets
    // usb_device.toggle.
    void (*endpoint_reset)(struct usb_hcd* hcd, struct usb_host_endpoint* ep);

    // The root hub. The first one gets a bit for each port that has changed, from bit
    // 1 on, and returns the number of bytes, or 0 if there is no news. The second one
    // answers class requests to a hub, like GetPortStatus. Neither may sleep.
    int (*hub_status_data)(struct usb_hcd* hcd, u8* buf);
    int (*hub_control)(struct usb_hcd* hcd, u16 type, u16 value, u16 index, u8* buf, u16 length);

    // All others are optional.

    // Controllers with companions for slow devices (EHCI): gives a port to them, and
    // whether that was done
    void (*relinquish_port)(struct usb_hcd* hcd, int port);
    bool (*port_handed_over)(struct usb_hcd* hcd, int port);
    // After usb_hub_clear_tt_buffer(). In a thread.
    void (*clear_tt_buffer_complete)(struct usb_hcd* hcd, struct usb_host_endpoint* ep);

    // Controllers that keep track of devices themselves (xHCI). alloc_dev() returns
    // false if there is no room.
    bool (*alloc_dev)(struct usb_hcd* hcd, struct usb_device* dev);
    void (*free_dev)(struct usb_hcd* hcd, struct usb_device* dev);
    int (*enable_device)(struct usb_hcd* hcd, struct usb_device* dev);
    // Instead of SET_ADDRESS from the core. The controller can choose any address, as
    // usb_device.devnum is only a name then.
    int (*address_device)(struct usb_hcd* hcd, struct usb_device* dev);
    int (*update_hub_device)(struct usb_hcd* hcd, struct usb_device* hub, struct usb_tt* tt);
    int (*reset_device)(struct usb_hcd* hcd, struct usb_device* dev);       // it was reset
    // The endpoints for a new configuration or setting, first collected and then all
    // set up by check_bandwidth(), or forgotten by reset_bandwidth()
    int (*add_endpoint)(struct usb_hcd* hcd, struct usb_device* dev, struct usb_host_endpoint* ep);
    int (*drop_endpoint)(struct usb_hcd* hcd, struct usb_device* dev, struct usb_host_endpoint* ep);
    int (*check_bandwidth)(struct usb_hcd* hcd, struct usb_device* dev);
    void (*reset_bandwidth)(struct usb_hcd* hcd, struct usb_device* dev);
};

#define HCD_USB11 0x0010
#define HCD_USB2  0x0020
#define HCD_USB3  0x0040
#define HCD_MASK  0x0070
#define HCD_PIO   0x0100            // the CPU moves the data, so it needs no DMA addresses

// Registration. `controller` is the device it is on, whose name is also that of the bus.
struct usb_hcd* usb_create_hcd(const struct hc_driver* driver, struct device* controller);
// The second root hub of a controller for USB 2 and 3
struct usb_hcd* usb_create_shared_hcd(const struct hc_driver* driver, struct device* controller,
                                      struct usb_hcd* primary);
struct usb_hcd* usb_get_hcd(struct usb_hcd* hcd);
void usb_put_hcd(struct usb_hcd* hcd);
int usb_add_hcd(struct usb_hcd* hcd, u32 irq);
void usb_remove_hcd(struct usb_hcd* hcd);
void usb_hcd_shutdown(struct usb_hcd* hcd);     // the system goes down
// The controller has failed
void usb_hc_died(struct usb_hcd* hcd);

static inline bool usb_hcd_is_primary(struct usb_hcd* hcd) {
    return hcd == hcd->primary_hcd;
}

// URBs. The first three are called with interrupts off, usually with the lock of the
// driver, and the last one without it.
int usb_hcd_link_urb_to_ep(struct usb_hcd* hcd, struct urb* urb);
int usb_hcd_check_unlink_urb(struct usb_hcd* hcd, struct urb* urb, int status);
void usb_hcd_unlink_urb_from_ep(struct usb_hcd* hcd, struct urb* urb);
void usb_hcd_giveback_urb(struct usb_hcd* hcd, struct urb* urb, int status);

// A port has changed. Without this, it is noticed within a quarter of a second.
void usb_hcd_poll_rh_status(struct usb_hcd* hcd);

// A transfer through a translator failed, so that may have old data
int usb_hub_clear_tt_buffer(struct urb* urb);

// How long a transaction takes on the bus, in ns
i64 usb_calc_bus_time(enum usb_device_speed speed, bool input, bool isoc, int bytes);

static inline bool usb_gettoggle(struct usb_device* dev, int ep, bool out) {
    return dev->toggle[out] >> ep & 1;
}

static inline void usb_settoggle(struct usb_device* dev, int ep, bool out, bool bit) {
    dev->toggle[out] = (dev->toggle[out] & ~(1U << ep)) | (u32)bit << ep;
}

// Hubs ---------------------------------------------------------------------------------

struct usb_hub_descriptor {
    u8 bDescLength;
    u8 bDescriptorType;
    u8 bNbrPorts;
    u16 wHubCharacteristics;
    u8 bPwrOn2PwrGood;              // in 2 ms
    u8 bHubContrCurrent;
    union {
        struct {
            u8 DeviceRemovable[(USB_MAXCHILDREN + 1 + 7) / 8];
            u8 PortPwrCtrlMask[(USB_MAXCHILDREN + 1 + 7) / 8];
        } __attribute__((packed)) hs;
        struct {
            u8 bHubHdrDecLat;
            u16 wHubDelay;
            u16 DeviceRemovable;
        } __attribute__((packed)) ss;
    } u;
} __attribute__((packed));

#define USB_DT_HUB_NONVAR_SIZE 7
#define USB_DT_SS_HUB_SIZE     12

#define HUB_CHAR_LPSM            0x0003
#define HUB_CHAR_INDV_PORT_LPSM  0x0001
#define HUB_CHAR_NO_LPSM         0x0002
#define HUB_CHAR_COMPOUND        0x0004
#define HUB_CHAR_INDV_PORT_OCPM  0x0008
#define HUB_CHAR_NO_OCPM         0x0010
#define HUB_CHAR_TTTT            0x0060

#define USB_HUB_PR_FS        0      // bDeviceProtocol
#define USB_HUB_PR_HS_NO_TT  0
#define USB_HUB_PR_HS_SINGLE_TT 1
#define USB_HUB_PR_HS_MULTI_TT  2
#define USB_HUB_PR_SS        3

// Requests, as passed to hub_control()
#define HUB_CLASS_REQ(dir, recip, request) (((dir) | USB_TYPE_CLASS | (recip)) << 8 | (request))
#define ClearHubFeature  HUB_CLASS_REQ(USB_DIR_OUT, USB_RECIP_DEVICE, USB_REQ_CLEAR_FEATURE)
#define ClearPortFeature HUB_CLASS_REQ(USB_DIR_OUT, USB_RECIP_OTHER, USB_REQ_CLEAR_FEATURE)
#define GetHubDescriptor HUB_CLASS_REQ(USB_DIR_IN, USB_RECIP_DEVICE, USB_REQ_GET_DESCRIPTOR)
#define GetHubStatus     HUB_CLASS_REQ(USB_DIR_IN, USB_RECIP_DEVICE, USB_REQ_GET_STATUS)
#define GetPortStatus    HUB_CLASS_REQ(USB_DIR_IN, USB_RECIP_OTHER, USB_REQ_GET_STATUS)
#define SetHubFeature    HUB_CLASS_REQ(USB_DIR_OUT, USB_RECIP_DEVICE, USB_REQ_SET_FEATURE)
#define SetPortFeature   HUB_CLASS_REQ(USB_DIR_OUT, USB_RECIP_OTHER, USB_REQ_SET_FEATURE)
#define SetHubDepth      HUB_CLASS_REQ(USB_DIR_OUT, USB_RECIP_DEVICE, 12)

#define HUB_CLEAR_TT_BUFFER 8
#define HUB_RESET_TT        9
#define HUB_SET_DEPTH       12

#define C_HUB_LOCAL_POWER  0
#define C_HUB_OVER_CURRENT 1

#define USB_PORT_FEAT_CONNECTION     0
#define USB_PORT_FEAT_ENABLE         1
#define USB_PORT_FEAT_SUSPEND        2
#define USB_PORT_FEAT_OVER_CURRENT   3
#define USB_PORT_FEAT_RESET          4
#define USB_PORT_FEAT_LINK_STATE     5
#define USB_PORT_FEAT_POWER          8
#define USB_PORT_FEAT_C_CONNECTION   16
#define USB_PORT_FEAT_C_ENABLE       17
#define USB_PORT_FEAT_C_SUSPEND      18
#define USB_PORT_FEAT_C_OVER_CURRENT 19
#define USB_PORT_FEAT_C_RESET        20
#define USB_PORT_FEAT_TEST           21
#define USB_PORT_FEAT_C_PORT_LINK_STATE   25
#define USB_PORT_FEAT_C_PORT_CONFIG_ERROR 26
#define USB_PORT_FEAT_BH_PORT_RESET       28
#define USB_PORT_FEAT_C_BH_PORT_RESET     29

struct usb_port_status {
    u16 wPortStatus;
    u16 wPortChange;
} __attribute__((packed));

#define USB_PORT_STAT_CONNECTION  0x0001
#define USB_PORT_STAT_ENABLE      0x0002
#define USB_PORT_STAT_SUSPEND     0x0004
#define USB_PORT_STAT_OVERCURRENT 0x0008
#define USB_PORT_STAT_RESET       0x0010
#define USB_PORT_STAT_POWER       0x0100
#define USB_PORT_STAT_LOW_SPEED   0x0200
#define USB_PORT_STAT_HIGH_SPEED  0x0400

// Hubs with USB 3 have other bits from bit 5 on
#define USB_PORT_STAT_LINK_STATE  0x01E0
#define USB_SS_PORT_STAT_POWER    0x0200
#define USB_SS_PORT_LS_U0         0x0000
#define USB_SS_PORT_LS_SS_DISABLED 0x0080
#define USB_SS_PORT_LS_RX_DETECT  0x00A0
#define USB_SS_PORT_LS_SS_INACTIVE 0x00C0
#define USB_SS_PORT_LS_COMP_MOD   0x0140

#define USB_PORT_STAT_C_CONNECTION   0x0001
#define USB_PORT_STAT_C_ENABLE       0x0002
#define USB_PORT_STAT_C_SUSPEND      0x0004
#define USB_PORT_STAT_C_OVERCURRENT  0x0008
#define USB_PORT_STAT_C_RESET        0x0010
#define USB_PORT_STAT_C_BH_RESET     0x0020
#define USB_PORT_STAT_C_LINK_STATE   0x0040
#define USB_PORT_STAT_C_CONFIG_ERROR 0x0080

struct usb_hub_status {
    u16 wHubStatus;
    u16 wHubChange;
} __attribute__((packed));

#define HUB_STATUS_LOCAL_POWER 0x0001
#define HUB_STATUS_OVERCURRENT 0x0002
#define HUB_CHANGE_LOCAL_POWER 0x0001
#define HUB_CHANGE_OVERCURRENT 0x0002

#endif // _USB_HCD_H

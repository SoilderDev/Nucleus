#ifndef _USB_H
#define _USB_H

#include <nucleus/dev/device.h>
#include <nucleus/usb/ch9.h>
#include <nucleus/util/completion.h>

// For drivers of USB devices. They register a usb_driver, get the interfaces that
// they know, and exchange data with URBs. The other side, controllers, is in
// <nucleus/usb/hcd.h>.

#define USB_MAJOR 189

#define USB_MAXCHILDREN   31        // ports of a hub
#define USB_MAXINTERFACES 32
#define USB_MAXCONFIG     8
#define USB_MAXALTSETTING 128
#define USB_MAXENDPOINTS  30
#define USB_MAX_LEVELS    6         // hubs behind each other

#define USB_CTRL_GET_TIMEOUT 5000   // ms
#define USB_CTRL_SET_TIMEOUT 5000

struct usb_device;
struct usb_bus;
struct usb_hub;
struct urb;

struct usb_host_endpoint {
    struct usb_endpoint_descriptor desc;
    struct usb_ss_ep_comp_descriptor ss_ep_comp;
    struct list_head urb_list;      // under way, for the controller
    void* hcpriv;                   // belongs to the controller driver
    struct device* ep_dev;          // the directory in /sys
    const u8* extra;                // descriptors that only the driver understands
    int extralen;
    bool enabled;
};

// One of the settings of an interface
struct usb_host_interface {
    struct usb_interface_descriptor desc;
    struct usb_host_endpoint* endpoint;
    const u8* extra;
    int extralen;
    char* string;                   // its name, or NULL
};

// What a driver works with. A device can have several interfaces for its different
// functions, such as a keyboard with a pointing stick.
struct usb_interface {
    struct usb_host_interface* altsetting;
    struct usb_host_interface* cur_altsetting;
    u32 num_altsetting;
    bool unregistering;
    bool bound;                     // has a driver, whose probe() is finished
    struct device dev;
};

struct usb_interface_cache {
    u32 num_altsetting;
    struct usb_host_interface* altsetting;
};

struct usb_host_config {
    struct usb_config_descriptor desc;
    char* string;
    struct usb_interface* interface[USB_MAXINTERFACES];     // while it is active
    struct usb_interface_cache intf_cache[USB_MAXINTERFACES];
    const u8* extra;
    int extralen;
};

// A hub with high speed translates for slower devices behind it. The controller has
// to know which one does.
struct usb_tt {
    struct usb_device* hub;
    bool multi;                     // one translator for each port
    u32 think_time;                 // ns
    void* hcpriv;
};

struct usb_device {
    int devnum;
    char devpath[16];               // ports on the way, such as "2.1"
    u32 route;                      // the same as numbers of 4 bits, for xHCI
    enum usb_device_state state;
    bool configuring;               // its drivers are being replaced
    enum usb_device_speed speed;
    struct usb_tt* tt;              // NULL if none is needed
    int ttport;
    u32 toggle[2];                  // next data packet of each endpoint, in and out
    struct usb_device* parent;      // the hub, or NULL for a root hub
    struct usb_bus* bus;
    struct usb_host_endpoint ep0;
    struct device dev;
    struct usb_device_descriptor descriptor;
    struct usb_host_config* config;
    struct usb_host_config* actconfig;
    struct usb_host_endpoint* ep_in[16];
    struct usb_host_endpoint* ep_out[16];
    u8** rawdescriptors;
    u8 portnum;
    u8 level;                       // 0 for a root hub
    bool have_langid;
    int string_langid;
    char* product;
    char* manufacturer;
    char* serial;
    int maxchild;                   // ports if it is a hub
    struct usb_hub* hub;
    int slot_id;                    // for xHCI
    void* hcpriv;                   // belongs to the controller driver
    u32 urbnum;
    char node[24];
};

static inline struct usb_device* to_usb_device(struct device* dev) {
    return container_of(dev, struct usb_device, dev);
}

static inline struct usb_interface* to_usb_interface(struct device* dev) {
    return container_of(dev, struct usb_interface, dev);
}

static inline struct usb_device* interface_to_usbdev(struct usb_interface* intf) {
    return to_usb_device(intf->dev.parent);
}

static inline void* usb_get_intfdata(struct usb_interface* intf) {
    return dev_get_drvdata(&intf->dev);
}

static inline void usb_set_intfdata(struct usb_interface* intf, void* data) {
    dev_set_drvdata(&intf->dev, data);
}

struct usb_device* usb_get_dev(struct usb_device* dev);
void usb_put_dev(struct usb_device* dev);

// Drivers ---------------------------------------------------------------------------

#define USB_DEVICE_ID_MATCH_VENDOR       0x0001
#define USB_DEVICE_ID_MATCH_PRODUCT      0x0002
#define USB_DEVICE_ID_MATCH_DEV_LO       0x0004
#define USB_DEVICE_ID_MATCH_DEV_HI       0x0008
#define USB_DEVICE_ID_MATCH_DEV_CLASS    0x0010
#define USB_DEVICE_ID_MATCH_DEV_SUBCLASS 0x0020
#define USB_DEVICE_ID_MATCH_DEV_PROTOCOL 0x0040
#define USB_DEVICE_ID_MATCH_INT_CLASS    0x0080
#define USB_DEVICE_ID_MATCH_INT_SUBCLASS 0x0100
#define USB_DEVICE_ID_MATCH_INT_PROTOCOL 0x0200
#define USB_DEVICE_ID_MATCH_INT_NUMBER   0x0400
#define USB_DEVICE_ID_MATCH_DEVICE   (USB_DEVICE_ID_MATCH_VENDOR | USB_DEVICE_ID_MATCH_PRODUCT)
#define USB_DEVICE_ID_MATCH_INT_INFO (USB_DEVICE_ID_MATCH_INT_CLASS | USB_DEVICE_ID_MATCH_INT_SUBCLASS | \
                                      USB_DEVICE_ID_MATCH_INT_PROTOCOL)

struct usb_device_id {
    u16 match_flags;                // which of the others count
    u16 idVendor, idProduct;
    u16 bcdDevice_lo, bcdDevice_hi;
    u8 bDeviceClass, bDeviceSubClass, bDeviceProtocol;
    u8 bInterfaceClass, bInterfaceSubClass, bInterfaceProtocol, bInterfaceNumber;
    u64 driver_info;                // for the driver
};

#define USB_DEVICE(vendor, product) \
    .match_flags = USB_DEVICE_ID_MATCH_DEVICE, .idVendor = (vendor), .idProduct = (product)
#define USB_INTERFACE_INFO(class, subclass, protocol) \
    .match_flags = USB_DEVICE_ID_MATCH_INT_INFO, .bInterfaceClass = (class), \
    .bInterfaceSubClass = (subclass), .bInterfaceProtocol = (protocol)

struct usb_driver {
    cstr name;
    // Returns 0 to take the interface, or an error; -ENODEV if it is not for this
    // driver after all. Can sleep.
    int (*probe)(struct usb_interface* intf, const struct usb_device_id* id);
    // The device or the driver is going away. All transfers have been stopped, and
    // new ones fail.
    void (*disconnect)(struct usb_interface* intf);
    // Around usb_reset_device(), also if another driver called it. Without them, the
    // driver is taken off the interface, and gets it again afterwards.
    int (*pre_reset)(struct usb_interface* intf);
    int (*post_reset)(struct usb_interface* intf);
    const struct usb_device_id* id_table;   // up to an entry with match_flags of 0
    struct device_driver driver;
};

int usb_register(struct usb_driver* driver);
void usb_deregister(struct usb_driver* driver);
const struct usb_device_id* usb_match_id(struct usb_interface* intf, const struct usb_device_id* id);

// For a function with several interfaces, such as a modem
int usb_driver_claim_interface(struct usb_driver* driver, struct usb_interface* intf, void* data);
void usb_driver_release_interface(struct usb_driver* driver, struct usb_interface* intf);

struct usb_interface* usb_ifnum_to_if(struct usb_device* dev, u32 number);
struct usb_host_interface* usb_altnum_to_altsetting(struct usb_interface* intf, u32 number);
// Finds the first endpoints of each kind. NULL: not needed. -ENXIO if one is missing.
int usb_find_common_endpoints(struct usb_host_interface* alt, struct usb_endpoint_descriptor** bulk_in,
                              struct usb_endpoint_descriptor** bulk_out, struct usb_endpoint_descriptor** int_in,
                              struct usb_endpoint_descriptor** int_out);
// Finds a descriptor in the extra ones
const void* usb_find_descriptor(const u8* buffer, int size, u8 type);

// Pipes: an endpoint of a device with direction and type, as a number ------------------

#define PIPE_ISOCHRONOUS 0
#define PIPE_INTERRUPT   1
#define PIPE_CONTROL     2
#define PIPE_BULK        3

#define usb_pipein(pipe)       ((pipe) & USB_DIR_IN)
#define usb_pipeout(pipe)      (!usb_pipein(pipe))
#define usb_pipedevice(pipe)   ((pipe) >> 8 & 0x7F)
#define usb_pipeendpoint(pipe) ((pipe) >> 15 & 0xF)
#define usb_pipetype(pipe)     ((pipe) >> 30 & 3)
#define usb_pipeisoc(pipe)     (usb_pipetype(pipe) == PIPE_ISOCHRONOUS)
#define usb_pipeint(pipe)      (usb_pipetype(pipe) == PIPE_INTERRUPT)
#define usb_pipecontrol(pipe)  (usb_pipetype(pipe) == PIPE_CONTROL)
#define usb_pipebulk(pipe)     (usb_pipetype(pipe) == PIPE_BULK)

static inline u32 usb_make_pipe(struct usb_device* dev, u32 type, u32 endpoint, u32 dir) {
    return type << 30 | (endpoint & 0xF) << 15 | (u32)dev->devnum << 8 | dir;
}

#define usb_sndctrlpipe(dev, ep) usb_make_pipe(dev, PIPE_CONTROL, ep, USB_DIR_OUT)
#define usb_rcvctrlpipe(dev, ep) usb_make_pipe(dev, PIPE_CONTROL, ep, USB_DIR_IN)
#define usb_sndisocpipe(dev, ep) usb_make_pipe(dev, PIPE_ISOCHRONOUS, ep, USB_DIR_OUT)
#define usb_rcvisocpipe(dev, ep) usb_make_pipe(dev, PIPE_ISOCHRONOUS, ep, USB_DIR_IN)
#define usb_sndbulkpipe(dev, ep) usb_make_pipe(dev, PIPE_BULK, ep, USB_DIR_OUT)
#define usb_rcvbulkpipe(dev, ep) usb_make_pipe(dev, PIPE_BULK, ep, USB_DIR_IN)
#define usb_sndintpipe(dev, ep)  usb_make_pipe(dev, PIPE_INTERRUPT, ep, USB_DIR_OUT)
#define usb_rcvintpipe(dev, ep)  usb_make_pipe(dev, PIPE_INTERRUPT, ep, USB_DIR_IN)

static inline struct usb_host_endpoint* usb_pipe_endpoint(struct usb_device* dev, u32 pipe) {
    return (usb_pipein(pipe) ? dev->ep_in : dev->ep_out)[usb_pipeendpoint(pipe)];
}

// Bytes in a packet, or 0 if there is no such endpoint
static inline int usb_maxpacket(struct usb_device* dev, u32 pipe) {
    struct usb_host_endpoint* ep = usb_pipe_endpoint(dev, pipe);

    return ep ? usb_endpoint_maxp(&ep->desc) : 0;
}

// Transfers ---------------------------------------------------------------------------

// Flags of a URB
#define URB_SHORT_NOT_OK 0x0001     // less data than asked for is an error, -EREMOTEIO
#define URB_ISO_ASAP     0x0002
#define URB_ZERO_PACKET  0x0040     // end with an empty packet if the last one is full
#define URB_NO_INTERRUPT 0x0080     // the end of a later URB is enough
#define URB_FREE_BUFFER  0x0100     // free the buffer together with the URB
#define URB_DIR_IN       0x0200     // set by the core, like the next one
#define URB_PRIVATE      (URB_DIR_IN)

struct usb_iso_packet_descriptor {
    u32 offset;
    u32 length;
    u32 actual_length;
    int status;
};

// A transfer that runs on its own ("USB request block"). When it is over, complete()
// is called, usually in an interrupt, and may submit it again. `status` is then
//
//   0            success
//   -EPIPE       the device refused (stall); see usb_clear_halt()
//   -EPROTO, -EILSEQ, -ETIME    errors on the cable, often because it was pulled out
//   -EOVERFLOW   the device sent more than it should
//   -EREMOTEIO   short data with URB_SHORT_NOT_OK
//   -ENOENT, -ECONNRESET        stopped by usb_kill_urb() or usb_unlink_urb()
//   -ESHUTDOWN, -ENODEV         the device or the controller is gone
//
// After the last three groups, it makes no sense to submit it again.
struct urb {
    // Set by the driver, best with usb_fill_*_urb()
    struct usb_device* dev;
    u32 pipe;
    u32 transfer_flags;
    void* transfer_buffer;          // from kmalloc(), or slower from anywhere else
    u32 transfer_buffer_length;
    u8* setup_packet;               // only for control transfers
    void (*complete)(struct urb* urb);
    void* context;
    int interval;                   // of periodic transfers, in frames or microframes
    int start_frame;
    int number_of_packets;          // only for isochronous transfers

    // Results
    int status;
    u32 actual_length;
    int error_count;

    // For the core and the controller
    struct usb_host_endpoint* ep;
    struct list_head urb_list;
    void* hcpriv;
    u64 transfer_dma, setup_dma;
    void* bounce;                   // a copy that the controller can reach
    void* setup_bounce;
    int unlinked;
    u32 use_count;
    u32 reject;
    u32 count;
    struct usb_iso_packet_descriptor iso_frame_desc[];
};

struct urb* usb_alloc_urb(int iso_packets);
struct urb* usb_get_urb(struct urb* urb);
void usb_free_urb(struct urb* urb);     // when all users are done with it

static inline void usb_fill_control_urb(struct urb* urb, struct usb_device* dev, u32 pipe, u8* setup, void* buffer,
                                        u32 length, void (*complete)(struct urb*), void* context) {
    urb->dev = dev;
    urb->pipe = pipe;
    urb->setup_packet = setup;
    urb->transfer_buffer = buffer;
    urb->transfer_buffer_length = length;
    urb->complete = complete;
    urb->context = context;
}

static inline void usb_fill_bulk_urb(struct urb* urb, struct usb_device* dev, u32 pipe, void* buffer, u32 length,
                                     void (*complete)(struct urb*), void* context) {
    usb_fill_control_urb(urb, dev, pipe, NULL, buffer, length, complete, context);
}

// `interval` is bInterval of the endpoint, whatever the speed
static inline void usb_fill_int_urb(struct urb* urb, struct usb_device* dev, u32 pipe, void* buffer, u32 length,
                                    void (*complete)(struct urb*), void* context, int interval) {
    usb_fill_control_urb(urb, dev, pipe, NULL, buffer, length, complete, context);

    if (dev->speed >= USB_SPEED_HIGH) {
        interval = interval < 1 ? 1 : interval > 16 ? 16 : interval;
        interval = 1 << (interval - 1);
    }

    urb->interval = interval;
    urb->start_frame = -1;
}

int usb_submit_urb(struct urb* urb);    // also in an interrupt
int usb_unlink_urb(struct urb* urb);    // asks to stop it; complete() is called soon
void usb_kill_urb(struct urb* urb);     // stops it and waits; new submits fail meanwhile

// These wait for the end, so they cannot be used in an interrupt. The timeout is in
// ms, 0 for none. They return an error, -ETIMEDOUT among them.
int usb_control_msg(struct usb_device* dev, u32 pipe, u8 request, u8 type, u16 value, u16 index, void* data,
                    u16 size, int timeout);                                 // or the length
int usb_bulk_msg(struct usb_device* dev, u32 pipe, void* data, int length, int* actual, int timeout);
int usb_interrupt_msg(struct usb_device* dev, u32 pipe, void* data, int length, int* actual, int timeout);

int usb_get_descriptor(struct usb_device* dev, u8 type, u8 index, void* buf, int size);
int usb_get_status(struct usb_device* dev, int recipient, int target, u16* status);
int usb_string(struct usb_device* dev, int index, char* buf, usize size);   // as UTF-8
char* usb_cache_string(struct usb_device* dev, int index);                  // free with kfree()

int usb_clear_halt(struct usb_device* dev, u32 pipe);       // after -EPIPE
int usb_set_interface(struct usb_device* dev, int number, int alternate);
int usb_set_configuration(struct usb_device* dev, int value);
int usb_reset_device(struct usb_device* dev);               // it keeps address and settings

// The path of a device for messages and input_dev.phys: "usb-0000:00:1d.0-1.2"
int usb_make_path(struct usb_device* dev, char* buf, usize size);

#endif // _USB_H

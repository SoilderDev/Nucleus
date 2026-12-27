#ifndef _USB_INTERNAL_H
#define _USB_INTERNAL_H

#include <nucleus/usb/hcd.h>

#define USB_DEVICES_PER_BUS 128

extern struct bus_type usb_bus_type;

// core.c
struct usb_device* usb_alloc_dev(struct usb_device* parent, struct usb_bus* bus, int port);
bool is_usb_device(struct device* dev);     // or an interface
int usb_choose_devnum(struct usb_device* dev);
void usb_release_devnum(struct usb_device* dev);

// config.c
int usb_get_device_descriptor(struct usb_device* dev, struct usb_device_descriptor* out);
int usb_get_configurations(struct usb_device* dev);
void usb_destroy_configurations(struct usb_device* dev);
void usb_release_interface(struct device* dev);

// message.c
void usb_enable_endpoint(struct usb_device* dev, struct usb_host_endpoint* ep, bool reset);
void usb_disable_endpoint(struct usb_device* dev, u8 address, bool reset);
void usb_disable_interface(struct usb_device* dev, struct usb_interface* intf, bool reset);
void usb_enable_interface(struct usb_device* dev, struct usb_interface* intf, bool reset);
void usb_disable_device(struct usb_device* dev, bool ep0);
void usb_reset_endpoint(struct usb_device* dev, u8 address);
int usb_choose_configuration(struct usb_device* dev);

// urb.c
void usb_urb_done(struct urb* urb);

// hcd.c
int usb_hcd_submit_urb(struct urb* urb);
int usb_hcd_unlink_urb(struct urb* urb, int status);
void usb_hcd_flush_endpoint(struct usb_device* dev, struct usb_host_endpoint* ep);
void usb_hcd_disable_endpoint(struct usb_device* dev, struct usb_host_endpoint* ep);
void usb_hcd_reset_endpoint(struct usb_device* dev, struct usb_host_endpoint* ep);
void usb_hcd_drop_configuration(struct usb_device* dev, struct usb_host_config* config);
int usb_hcd_alloc_bandwidth(struct usb_device* dev, struct usb_host_config* config,
                            struct usb_host_interface* old, struct usb_host_interface* new);

// hub.c
int hub_init(void);
int usb_hub_thread(void* bus);
int usb_change_configuration(struct usb_device* dev, int value);     // from any thread
int usb_new_device(struct usb_device* dev);
void usb_disconnect(struct usb_device* dev);
void usb_set_device_state(struct usb_device* dev, enum usb_device_state state);

// sysfs.c
extern const struct attribute_group* const usb_device_groups[];
extern const struct attribute_group* const usb_interface_groups[];
void usb_create_ep_dev(struct device* parent, struct usb_host_endpoint* ep);
void usb_remove_ep_dev(struct usb_host_endpoint* ep);
void usb_create_ep_devs(struct device* parent, struct usb_host_interface* alt);
void usb_remove_ep_devs(struct usb_host_interface* alt);
ssize_t usb_read_descriptors(struct usb_device* dev, char* buf, off_t offset, usize count);
int usb_print_modalias(struct usb_interface* intf, char* buf, usize size);

#endif // _USB_INTERNAL_H

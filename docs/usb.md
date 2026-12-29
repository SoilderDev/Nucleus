# USB

`kernel/usb/`, `drivers/usb/`, `<nucleus/usb/usb.h>` for device drivers, `<nucleus/usb/hcd.h>` for controller drivers

The core finds devices, configures them and gives them to drivers. Two kinds of drivers plug into it, with the names and rules of Linux:

| Driver | Registers | Examples | Its job |
|---|---|---|---|
| For devices | `usb_register` | `drivers/usb/usbkbd.c`, `kernel/usb/hub.c` | Use one function of a device, such as a keyboard |
| For controllers | `usb_add_hcd` | `xhci.c`, `ehci.c`, `uhci_hcd.c` in `drivers/usb/host/` | Move data, and look after the ports of the controller |

A device driver works with every controller, and a controller driver knows nothing about devices.

| Option | Effect |
|---|---|
| `USB` | The core, with the driver for hubs |
| `USB_XHCI_HCD` | xHCI controllers: USB 3 and everything older, in all current machines |
| `USB_EHCI_HCD` | EHCI controllers: USB 2, in machines from before about 2012 |
| `USB_UHCI_HCD` | UHCI controllers (USB 1.1) |
| `USB_KBD` | Keyboards |
| `USB_MOUSE` | Mice and tablets |
| `USB_STORAGE` | Sticks, disks, card readers and CD drives, through the [SCSI layer](scsi.md) |

| File in `kernel/usb/` | Contents |
|---|---|
| `core.c` | Matching devices and drivers, `/dev/bus/usb` |
| `hub.c` | Hubs: new and removed devices, reset, addresses |
| `config.c` | Reading descriptors |
| `message.c` | Transfers that wait, standard requests, configurations |
| `urb.c`, `hcd.c` | Transfers, root hubs, registering controllers |
| `sysfs.c` | Files in `/sys/bus/usb` |

## How a device appears

The ports of a controller look like a hub, the *root hub*, whose descriptors `hcd.c` makes up. So the hub driver is the only code that handles ports. It waits for changes with an interrupt transfer. The thread `usb-hub/N` of the bus then resets the port, gives the device an address, reads its descriptors and selects a configuration. Each interface of that becomes a `struct usb_interface`, for which the core looks for a driver.

Only this thread adds, resets and removes devices. `usb_reset_device` and writing to `bConfigurationValue` hand their work to it and wait.

## Writing a device driver

This driver switches on the light of an imaginary lamp, and reports its button:

```c
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/mem/slab.h>
#include <nucleus/stdio.h>
#include <nucleus/usb/usb.h>

struct lamp {
    struct urb* urb;
    u8* data;
};

static void button_pressed(struct urb* urb) {
    if (urb->status) return;            // removed, or an error

    pr_info("lamp: button %d\n", *(u8*)urb->transfer_buffer);
    usb_submit_urb(urb);                // wait for the next time
}

static void lamp_free(struct lamp* lamp) {
    usb_kill_urb(lamp->urb);
    usb_free_urb(lamp->urb);
    kfree(lamp->data);
    kfree(lamp);
}

static int lamp_probe(struct usb_interface* intf, const struct usb_device_id* id) {
    struct usb_device* dev = interface_to_usbdev(intf);
    struct usb_endpoint_descriptor* in;

    (void)id;
    if (usb_find_common_endpoints(intf->cur_altsetting, NULL, NULL, &in, NULL)) return -ENODEV;

    int result = usb_control_msg(dev, usb_sndctrlpipe(dev, 0), 1, USB_TYPE_VENDOR | USB_RECIP_DEVICE, 1, 0, NULL, 0,
                                 USB_CTRL_SET_TIMEOUT);
    if (result < 0) return result;

    struct lamp* lamp = kzalloc(sizeof(*lamp));
    if (!lamp) return -ENOMEM;

    lamp->urb = usb_alloc_urb(0);
    lamp->data = kmalloc(1);

    if (!lamp->urb || !lamp->data) {
        lamp_free(lamp);
        return -ENOMEM;
    }

    usb_fill_int_urb(lamp->urb, dev, usb_rcvintpipe(dev, usb_endpoint_num(in)), lamp->data, 1, button_pressed, lamp,
                     in->bInterval);
    usb_set_intfdata(intf, lamp);

    result = usb_submit_urb(lamp->urb);
    if (result) lamp_free(lamp);

    return result;
}

static void lamp_disconnect(struct usb_interface* intf) {
    lamp_free(usb_get_intfdata(intf));
}

static const struct usb_device_id lamp_ids[] = {
    { USB_DEVICE(0x1234, 0x5678) },
    { 0 },
};

static struct usb_driver lamp_driver = {
    .name = "lamp", .probe = lamp_probe, .disconnect = lamp_disconnect, .id_table = lamp_ids,
};

static int lamp_init(void) {
    return usb_register(&lamp_driver);
}

device_initcall(lamp_init);
```

Match a kind of device instead of a product with `USB_INTERFACE_INFO(class, subclass, protocol)`.

### Transfers

| Function | Use |
|---|---|
| `usb_control_msg`, `usb_bulk_msg`, `usb_interrupt_msg` | One transfer; sleeps until it is finished or a timeout in milliseconds is over |
| `usb_submit_urb` | A transfer (URB) in the background, from any context. Several can be queued for one endpoint |
| `usb_kill_urb` | Stops a URB and waits until it is finished |
| `usb_unlink_urb` | Asks for that without waiting |

- `complete` of a URB runs when it is finished, successful or not. It usually runs in an interrupt, so it must not sleep. Locks that it shares with other code need the `_irqsave` functions there.
- `urb->status` says how it ended. The values are listed at `struct urb`. After `-EPIPE`, the endpoint is stalled until `usb_clear_halt`, which sleeps; use [`schedule_work`](library.md#work-for-later) from `complete`.
- After an error like `-EPROTO`, wait a little before the next attempt. The device may have been pulled out, which takes a moment to be noticed.
- Any memory can be a buffer. If the controller cannot reach it, the core copies the data; memory from `kmalloc` rarely needs that.

`disconnect` is called when the device is gone, but also when only the driver is removed. All URBs have been stopped before, and new ones fail. Still call `usb_kill_urb`, which also waits for `complete`.

`usb_reset_device` keeps address, configuration and settings. Drivers with `pre_reset` and `post_reset` stay bound, others are removed and probed again.

## Writing a controller driver

Fill in a `struct hc_driver`, and register from the probe function of the PCI driver:

```c
struct usb_hcd* hcd = usb_create_hcd(&my_hc_driver, &pdev->dev);   // with hcd_priv_size bytes in hcd->hcd_priv
int result = usb_add_hcd(hcd, pdev->irq);                          // calls reset() and start()
```

and call `usb_remove_hcd` and `usb_put_hcd` to remove it. Every driver needs `start`, `stop`, `urb_enqueue`, `urb_dequeue`, `hub_status_data` and `hub_control`, and normally `reset`, `irq` and `endpoint_disable`.

- **`urb_enqueue`**: take your lock, call `usb_hcd_link_urb_to_ep` and stop if it fails, then pass the URB to the hardware. The addresses for the hardware are in `urb->transfer_dma` and `urb->setup_dma`. Set `hcd->dma_mask` in `reset` if it reaches more or less than 4 GiB.
- **Finished**: call `usb_hcd_unlink_urb_from_ep` with your lock, release it, and call `usb_hcd_giveback_urb`. The driver of the device may submit or stop URBs from there.
- **`urb_dequeue`**: call `usb_hcd_check_unlink_urb` and stop if it fails. Otherwise, take the URB from the hardware and finish it as above, now or later.
- **`endpoint_disable`**: free what you keep in `ep->hcpriv`. The endpoint has no URBs left.
- **Root hub**: `hub_control` answers the class requests of a hub, and `hub_status_data` reports ports that have changed. Call `usb_hcd_poll_rh_status` when an interrupt says so; otherwise the core looks every 250 ms.
- **Interrupts**: `irq` returns whether there was work. If the core repeatedly finds work without an interrupt, it calls `irq` every 4 ms from then on. A driver with its own interrupts leaves `irq` empty and passes 0 to `usb_add_hcd`.
- **Failure**: `usb_hc_died` removes all devices. `urb_dequeue` must still work then.

### What each type needs

UHCI, EHCI and xHCI have a driver. OHCI has what it needs in the framework:

| Controller | `flags` | In addition |
|---|---|---|
| UHCI, OHCI | `HCD_USB11` | Nothing. The data toggle is in `usb_gettoggle` and `usb_settoggle` |
| EHCI | `HCD_USB2` | For slow devices behind a hub: `urb->dev->tt` and `ttport` name the translator, and `usb_hub_clear_tt_buffer` empties it after an error. For those on its own ports: `relinquish_port` and `port_handed_over` give them to the companion controller |
| EHCI with a translator | `HCD_USB2` | `hcd->tt_in_root = 1` instead of a companion |
| xHCI | `HCD_USB2` and `HCD_USB3` | Two root hubs, the second one from `usb_create_shared_hcd`. `alloc_dev`, `free_dev`, `enable_device`, `address_device`, `reset_device` and `update_hub_device` follow the slots; `add_endpoint`, `drop_endpoint`, `check_bandwidth` and `reset_bandwidth` the endpoints. `usb_device.route`, `portnum`, `level` and `ss_ep_comp` of an endpoint fill the contexts |

If there is `address_device`, the core does not send SET_ADDRESS. If there is `check_bandwidth`, it is called before a configuration or setting is selected, after `add_endpoint` and `drop_endpoint` for all endpoints that change. `reset_device` means that all endpoints but 0 are gone.

Hubs for USB 3 are supported, with their own descriptors, depth and warm reset.

## The xHCI driver

| File in `drivers/usb/host/` | Contents |
|---|---|
| `xhci.h` | Registers, rings and contexts, with the chapters of the specification |
| `xhci.c` | Starting the controller, devices, endpoints |
| `xhci_ring.c` | Commands, transfers, events |
| `xhci_hub.c` | Ports |

One controller appears as two buses: one for USB 2, and one for the additional contacts of USB 3. Interrupts are [messages](devices.md#interrupts) if possible.

All communication is in rings of small entries in memory. `xhci_ring.c` begins with their rules. Some decisions that are not obvious:

- **No limit for transfers.** What does not fit on the ring of an endpoint waits in a list.
- **Taking a transfer back** and **errors** need the endpoint to stand still, which takes one to three commands. `ep->state` says which one is under way. `stopped()` then removes what is not wanted, and lets the rest continue. If nothing has been partly done, it writes a new ring instead of repairing the old one.
- **Transmission errors** of bulk and interrupt transfers are tried three more times before the driver hears about them.
- **A command that hangs** is cancelled after 5 seconds. If that does not help either, the controller is given up.

Isochronous transfers start in the next free frame; `start_frame` is not taken into account.

## The EHCI driver

| File in `drivers/usb/host/` | Contents |
|---|---|
| `ehci.h` | Registers and descriptors, with the chapters of the specification |
| `ehci.c` | Starting the controller, interrupts |
| `ehci_queue.c` | Transfers. Begins with a description of its lists |
| `ehci_hub.c` | Ports |

EHCI only knows high speed. Slower devices get to work in one of two ways:

- **On a port of the controller**, the port is handed to the companion, a UHCI or OHCI controller that is connected to the same ports. It returns when the device is pulled out. There is no driver for OHCI, which boards without an Intel or VIA chipset have.
- **Behind a hub for USB 2**, the hub translates. Later Intel boards have such a hub built in, and no companions. A transfer is then split into a start and an end, and `reserve_time()` finds microframes for both.

Loading order matters: EHCI starts before UHCI, because it takes all ports at first.

A queue is only changed after the controller has let go of it, which takes up to a few milliseconds for interrupt transfers. After a transmission error, a transfer is tried up to 32 times.

## The UHCI driver

`drivers/usb/host/uhci_hcd.c` begins with a description of its lists. It takes the controller from the firmware, which ends the emulation of a PS/2 keyboard.

Bulk transfers reach about 1.1 MB/s, close to the limit of the bus.

## The keyboard driver

`drivers/usb/usbkbd.c` uses the boot protocol: up to six keys at a time besides Shift, Ctrl and so on. The keyboard is an [input device](input.md), with its LEDs.

## The mouse driver

`drivers/usb/usbmouse.c` reads the report descriptor, in which a device says what its bits mean. So it knows all buttons, both wheels, movement in more than 8 bits, and tablets that report a position. If that does not work out, it uses the boot protocol. See [Input](input.md#reading-a-mouse) for how programs read it.

## For programs

- `/sys/bus/usb/devices` has devices such as `1-2.4` (bus 1, port 2, then port 4 of a hub), and interfaces such as `1-2.4:1.0`, with the files of Linux. Writing 0 to `bConfigurationValue` switches a device off, and 1 usually on again.
- `/dev/bus/usb/BBB/DDD` contains the descriptors.
- `lsusb` of BusyBox, `lsusb -t` and `usb-devices` work.

## Trying it

`make test` attaches an xHCI controller, or UHCI if that is the only one enabled, with a keyboard for the QEMU window. For other devices:

```sh
make test QEMUFLAGS="-device usb-hub,bus=usb.0,port=2 -device usb-mouse,bus=usb.0,port=2.1"
make test QEMUFLAGS="-device usb-ehci,id=ehci -device usb-mouse,bus=ehci.0"
```

Ctrl-A C switches the terminal to the monitor of QEMU, where `device_add usb-kbd,bus=usb.0,port=2.2,id=k` and `device_del k` plug a device in and out.

`tests/usb.c` checks the files and unbinding, see [System calls](syscalls.md#testing).

## Limitations

- Little testing on real hardware so far.
- No driver for OHCI controllers.
- Split transactions of the EHCI driver are untested, because QEMU has no hub for USB 2.
- No isochronous transfers in the UHCI and EHCI drivers, so [USB sound cards](sound.md#usb) need an xHCI controller.
- No scatter lists and no bulk streams, so disks with UAS are used in their older, slower mode. Floppy drives do not work.
- Devices are never suspended.
- `/dev/bus/usb` has no `ioctl`s, so programs cannot talk to devices. `lsusb` without `-t` and other programs with `libusb` do not start, because `libudev` needs socket filters.
- UHCI uses the interrupt line that the firmware assigned.

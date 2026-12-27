#include <nucleus/errno.h>
#include <nucleus/stdio.h>
#include "ehci.h"

// The ports of an EHCI controller [4.2]. It only talks to devices with high speed. All
// others are given to a companion, another controller on the same ports (UHCI or OHCI).
// Newer boards have a hub on the board instead, which translates.

#define RESET_TIME 50               // ms
#define RESET_END  2000             // µs that a port may take to finish it

static u32 port_register(int port) {
    return EHCI_PORTSC + port * 4;
}

// Bits for changes are cleared by writing 1, so they must be 0 unless that is wanted
static void change_port(struct ehci* ehci, int port, u32 clear, u32 set) {
    u32 at = port_register(port);

    ehci_write(ehci, at, (ehci_read(ehci, at) & ~(PORT_CHANGES | clear)) | set);
}

static void give_to_companion(struct ehci* ehci, int port) {
    if (ehci->companions)
        change_port(ehci, port, 0, PORT_OWNER);
}

static void finish_reset(struct ehci* ehci, int port) {
    ehci->resetting &= ~(1U << port);
    ehci->reset_done |= 1U << port;
    change_port(ehci, port, PORT_RESET, 0);

    for (int waited = 0; waited < RESET_END && (ehci_read(ehci, port_register(port)) & PORT_RESET); waited += 10)
        udelay(10);

    u32 status = ehci_read(ehci, port_register(port));

    // The port is only enabled if the device has answered that it knows high speed
    if ((status & PORT_CONNECT) && !(status & PORT_PE))
        give_to_companion(ehci, port);
}

static void check_reset(struct ehci* ehci, int port) {
    if ((ehci->resetting >> port & 1) && timer_ticks() >= ehci->reset_end[port])
        finish_reset(ehci, port);
}

int ehci_hub_status_data(struct usb_hcd* hcd, u8* buf) {
    struct ehci* ehci = to_ehci(hcd);
    u32 changed = 0;
    u64 flags = lock_acquire_irqsave(&ehci->lock);

    for (int port = 0; !ehci->dead && port < ehci->ports; port++) {
        check_reset(ehci, port);

        if ((ehci_read(ehci, port_register(port)) & PORT_CHANGES) || (ehci->reset_done >> port & 1))
            changed |= 2U << port;
    }

    lock_release_irqrestore(&ehci->lock, flags);

    int bytes = ehci->ports / 8 + 1;

    for (int i = 0; i < bytes; i++)
        buf[i] = changed >> (8 * i);

    return changed ? bytes : 0;
}

static void get_port_status(struct ehci* ehci, int port, struct usb_port_status* out) {
    check_reset(ehci, port);

    u32 status = ehci_read(ehci, port_register(port));
    bool connected = (status & PORT_CONNECT) && !(status & PORT_OWNER);

    out->wPortStatus = (connected ? USB_PORT_STAT_CONNECTION : 0) | (status & PORT_PE ? USB_PORT_STAT_ENABLE : 0) |
                       (connected && (status & PORT_PE) ? USB_PORT_STAT_HIGH_SPEED : 0) |
                       (status & PORT_OC ? USB_PORT_STAT_OVERCURRENT : 0) |
                       (status & PORT_RESET ? USB_PORT_STAT_RESET : 0) |
                       (status & PORT_POWER ? USB_PORT_STAT_POWER : 0);
    out->wPortChange = (status & PORT_CSC ? USB_PORT_STAT_C_CONNECTION : 0) |
                       (status & PORT_PEC ? USB_PORT_STAT_C_ENABLE : 0) |
                       (status & PORT_OCC ? USB_PORT_STAT_C_OVERCURRENT : 0) |
                       (ehci->reset_done >> port & 1 ? USB_PORT_STAT_C_RESET : 0);
}

static int set_port_feature(struct ehci* ehci, int port, u16 feature) {
    u32 status = ehci_read(ehci, port_register(port));

    switch (feature) {
    case USB_PORT_FEAT_RESET:
        if (status & PORT_OWNER) return -EPIPE;

        // A device with low speed shows itself without a reset, which could confuse it
        if ((status & (PORT_CONNECT | PORT_PE)) == PORT_CONNECT && (status & PORT_LINE) == PORT_LINE_K &&
            ehci->companions) {
            give_to_companion(ehci, port);
            ehci->reset_done |= 1U << port;
            return 0;
        }

        change_port(ehci, port, PORT_PE, PORT_RESET);
        ehci->resetting |= 1U << port;
        ehci->reset_end[port] = timer_ticks() + RESET_TIME;
        return 0;
    case USB_PORT_FEAT_POWER:
        if (ehci->power_control)
            change_port(ehci, port, 0, PORT_POWER);
        return 0;
    default:
        return -EPIPE;
    }
}

static int clear_port_feature(struct ehci* ehci, int port, u16 feature) {
    switch (feature) {
    case USB_PORT_FEAT_ENABLE:
        change_port(ehci, port, PORT_PE, 0);
        return 0;
    case USB_PORT_FEAT_POWER:
        if (ehci->power_control)
            change_port(ehci, port, PORT_POWER, 0);
        return 0;
    case USB_PORT_FEAT_C_CONNECTION:
        change_port(ehci, port, 0, PORT_CSC);
        return 0;
    case USB_PORT_FEAT_C_ENABLE:
        change_port(ehci, port, 0, PORT_PEC);
        return 0;
    case USB_PORT_FEAT_C_OVER_CURRENT:
        change_port(ehci, port, 0, PORT_OCC);
        return 0;
    case USB_PORT_FEAT_C_RESET:
        ehci->reset_done &= ~(1U << port);
        return 0;
    case USB_PORT_FEAT_SUSPEND:
    case USB_PORT_FEAT_C_SUSPEND:
        return 0;
    default:
        return -EPIPE;
    }
}

static void get_descriptor(struct ehci* ehci, struct usb_hub_descriptor* desc) {
    int bytes = ehci->ports / 8 + 1;

    desc->bDescLength = USB_DT_HUB_NONVAR_SIZE + 2 * bytes;
    desc->bDescriptorType = USB_DT_HUB;
    desc->bNbrPorts = ehci->ports;
    desc->wHubCharacteristics = HUB_CHAR_INDV_PORT_OCPM |
                                (ehci->power_control ? HUB_CHAR_INDV_PORT_LPSM : HUB_CHAR_NO_LPSM);
    desc->bPwrOn2PwrGood = 10;
    desc->bHubContrCurrent = 0;

    // Nothing is fixed, and behind that only ones
    for (int i = 0; i < bytes; i++) {
        desc->u.hs.DeviceRemovable[i] = 0;
        desc->u.hs.DeviceRemovable[bytes + i] = 0xFF;
    }
}

int ehci_hub_control(struct usb_hcd* hcd, u16 type, u16 value, u16 index, u8* buf, u16 length) {
    struct ehci* ehci = to_ehci(hcd);
    bool for_port = type == GetPortStatus || type == SetPortFeature || type == ClearPortFeature;
    int port = (index & 0xFF) - 1;
    int result = 0;

    (void)length;

    if (for_port && (port < 0 || port >= ehci->ports)) return -EPIPE;

    u64 flags = lock_acquire_irqsave(&ehci->lock);

    if (ehci->dead) {
        lock_release_irqrestore(&ehci->lock, flags);
        return -ESHUTDOWN;
    }

    switch (type) {
    case GetHubStatus:
        *(struct usb_hub_status*)buf = (struct usb_hub_status) { 0 };
        break;
    case GetPortStatus:
        get_port_status(ehci, port, (struct usb_port_status*)buf);
        break;
    case SetPortFeature:
        result = set_port_feature(ehci, port, value);
        break;
    case ClearPortFeature:
        result = clear_port_feature(ehci, port, value);
        break;
    case SetHubFeature:
    case ClearHubFeature:
        break;
    case GetHubDescriptor:
        get_descriptor(ehci, (struct usb_hub_descriptor*)buf);
        break;
    default:
        result = -EPIPE;
    }

    lock_release_irqrestore(&ehci->lock, flags);

    return result;
}

void ehci_relinquish_port(struct usb_hcd* hcd, int port) {
    struct ehci* ehci = to_ehci(hcd);
    u64 flags = lock_acquire_irqsave(&ehci->lock);

    if (!ehci->dead)
        give_to_companion(ehci, port - 1);

    lock_release_irqrestore(&ehci->lock, flags);
}

bool ehci_port_handed_over(struct usb_hcd* hcd, int port) {
    struct ehci* ehci = to_ehci(hcd);

    return !ehci->dead && (ehci_read(ehci, port_register(port - 1)) & PORT_OWNER);
}

#include <nucleus/errno.h>
#include <nucleus/string.h>
#include "xhci.h"

// The ports, as two hubs: a socket for USB 3 has a port for its old contacts, and
// another one for the new ones [4.19]

#define USB3_CHANGES (USB_PORT_STAT_C_CONNECTION | USB_PORT_STAT_C_OVERCURRENT | USB_PORT_STAT_C_RESET | \
                      USB_PORT_STAT_C_BH_RESET | USB_PORT_STAT_C_LINK_STATE | USB_PORT_STAT_C_CONFIG_ERROR)
#define USB2_CHANGES (USB_PORT_STAT_C_CONNECTION | USB_PORT_STAT_C_ENABLE | USB_PORT_STAT_C_OVERCURRENT | \
                      USB_PORT_STAT_C_RESET)

static bool is_super(struct usb_hcd* hcd) {
    return hcd->speed >= USB_SPEED_SUPER;
}

struct xhci_hub* xhci_get_hub(struct usb_hcd* hcd) {
    return &to_xhci(hcd)->hubs[is_super(hcd)];
}

static u32 read_port(struct xhci* xhci, int port) {
    return xhci_read(xhci->op, XHCI_PORTSC(port));
}

// Writes bits without clearing changes or switching the port off by accident
static void write_port(struct xhci* xhci, int port, u32 clear, u32 set) {
    u32 keep = read_port(xhci, port) & (XHCI_PORT_PP | XHCI_PORT_PIC | XHCI_PORT_WAKE);

    xhci_write(xhci->op, XHCI_PORTSC(port), (keep & ~clear) | set);
    read_port(xhci, port);
}

static u16 port_changes(struct usb_hcd* hcd, u32 value) {
    u16 result = 0;

    if (value & XHCI_PORT_CSC) result |= USB_PORT_STAT_C_CONNECTION;
    if (value & XHCI_PORT_PEC) result |= USB_PORT_STAT_C_ENABLE;
    if (value & XHCI_PORT_OCC) result |= USB_PORT_STAT_C_OVERCURRENT;
    if (value & XHCI_PORT_PRC) result |= USB_PORT_STAT_C_RESET;
    if (value & XHCI_PORT_WRC) result |= USB_PORT_STAT_C_BH_RESET;
    if (value & XHCI_PORT_PLC) result |= USB_PORT_STAT_C_LINK_STATE;
    if (value & XHCI_PORT_CEC) result |= USB_PORT_STAT_C_CONFIG_ERROR;

    return result & (is_super(hcd) ? USB3_CHANGES : USB2_CHANGES);
}

// Changes that the hub driver does not know for this kind of port. As long as they are
// there, the controller does not report others.
static void clear_unknown_changes(struct usb_hcd* hcd, int port, u32 value) {
    u32 unknown = value & (is_super(hcd) ? XHCI_PORT_PEC : XHCI_PORT_PLC | XHCI_PORT_WRC | XHCI_PORT_CEC);

    if (unknown)
        write_port(to_xhci(hcd), port, 0, unknown);
}

int xhci_hub_status_data(struct usb_hcd* hcd, u8* buf) {
    struct xhci* xhci = to_xhci(hcd);
    struct xhci_hub* hub = xhci_get_hub(hcd);
    u64 flags = lock_acquire_irqsave(&xhci->lock);
    bool changed = false;

    for (int i = 0; i < hub->count && !xhci->dead; i++) {
        u32 value = read_port(xhci, hub->ports[i]);

        clear_unknown_changes(hcd, hub->ports[i], value);

        if (port_changes(hcd, value)) {
            buf[(i + 1) / 8] |= 1 << (i + 1) % 8;
            changed = true;
        }
    }

    lock_release_irqrestore(&xhci->lock, flags);

    return changed ? hub->count / 8 + 1 : 0;
}

static u16 port_status(struct usb_hcd* hcd, u32 value) {
    u16 result = 0;

    if (value & XHCI_PORT_CCS) result |= USB_PORT_STAT_CONNECTION;
    if (value & XHCI_PORT_PED) result |= USB_PORT_STAT_ENABLE;
    if (value & XHCI_PORT_OCA) result |= USB_PORT_STAT_OVERCURRENT;
    if (value & (XHCI_PORT_PR | XHCI_PORT_WPR)) result |= USB_PORT_STAT_RESET;

    if (is_super(hcd)) {
        if (value & XHCI_PORT_PP) result |= USB_SS_PORT_STAT_POWER;

        // A device that was there before the controller. Like this, it gets the warm
        // reset that it needs.
        if (value & XHCI_PORT_CAS)
            return result | USB_PORT_STAT_CONNECTION | USB_SS_PORT_LS_COMP_MOD;

        return result | (value & XHCI_PORT_PLS);
    }

    if (value & XHCI_PORT_PP) result |= USB_PORT_STAT_POWER;
    if ((value & XHCI_PORT_PLS) == XHCI_PLS_U3) result |= USB_PORT_STAT_SUSPEND;
    if (XHCI_PORT_SPEED(value) == 2) result |= USB_PORT_STAT_LOW_SPEED;
    if (XHCI_PORT_SPEED(value) == 3) result |= USB_PORT_STAT_HIGH_SPEED;

    return result;
}

static void hub_descriptor(struct usb_hcd* hcd, struct usb_hub_descriptor* desc) {
    struct xhci_hub* hub = xhci_get_hub(hcd);
    bool power = to_xhci(hcd)->hcc & XHCI_HCC_POWER;
    int bytes = hub->count / 8 + 1;

    desc->bDescLength = is_super(hcd) ? USB_DT_SS_HUB_SIZE : USB_DT_HUB_NONVAR_SIZE + 2 * bytes;
    desc->bDescriptorType = is_super(hcd) ? USB_DT_SS_HUB : USB_DT_HUB;
    desc->bNbrPorts = hub->count;
    desc->wHubCharacteristics = HUB_CHAR_INDV_PORT_OCPM | (power ? HUB_CHAR_INDV_PORT_LPSM : HUB_CHAR_NO_LPSM);
    desc->bPwrOn2PwrGood = 10;
    desc->bHubContrCurrent = 0;

    if (is_super(hcd)) {
        memset(&desc->u.ss, 0, sizeof(desc->u.ss));
    } else {
        // Nothing is built in, and the second half is always ones
        memset(&desc->u.hs, 0, bytes);
        memset((u8*)&desc->u.hs + bytes, 0xFF, bytes);
    }
}

static int set_feature(struct usb_hcd* hcd, int port, u16 feature, u8 selector) {
    struct xhci* xhci = to_xhci(hcd);

    switch (feature) {
    case USB_PORT_FEAT_POWER:
        write_port(xhci, port, 0, XHCI_PORT_PP);
        return 0;
    case USB_PORT_FEAT_RESET:
        write_port(xhci, port, 0, XHCI_PORT_PR);
        return 0;
    case USB_PORT_FEAT_BH_PORT_RESET:
        if (!is_super(hcd)) return -EPIPE;

        write_port(xhci, port, 0, XHCI_PORT_WPR);
        return 0;
    case USB_PORT_FEAT_LINK_STATE:
        if (!is_super(hcd)) return -EPIPE;

        write_port(xhci, port, 0, XHCI_PORT_LWS | (selector & 0xF) << 5);
        return 0;
    default:
        return -EPIPE;
    }
}

static int clear_feature(struct usb_hcd* hcd, int port, u16 feature) {
    struct xhci* xhci = to_xhci(hcd);
    u32 bit;

    switch (feature) {
    case USB_PORT_FEAT_POWER:
        write_port(xhci, port, XHCI_PORT_PP, 0);
        return 0;
    case USB_PORT_FEAT_ENABLE:
        // A port for USB 3 would not find devices any more
        if (is_super(hcd)) return -EPIPE;

        bit = XHCI_PORT_PED;
        break;
    case USB_PORT_FEAT_C_CONNECTION:
        bit = XHCI_PORT_CSC;
        break;
    case USB_PORT_FEAT_C_ENABLE:
        bit = XHCI_PORT_PEC;
        break;
    case USB_PORT_FEAT_C_OVER_CURRENT:
        bit = XHCI_PORT_OCC;
        break;
    case USB_PORT_FEAT_C_RESET:
        bit = XHCI_PORT_PRC;
        break;
    case USB_PORT_FEAT_C_BH_PORT_RESET:
        bit = XHCI_PORT_WRC;
        break;
    case USB_PORT_FEAT_C_PORT_LINK_STATE:
    case USB_PORT_FEAT_C_SUSPEND:
        bit = XHCI_PORT_PLC;
        break;
    case USB_PORT_FEAT_C_PORT_CONFIG_ERROR:
        bit = XHCI_PORT_CEC;
        break;
    default:
        return -EPIPE;
    }

    write_port(xhci, port, 0, bit);

    return 0;
}

int xhci_hub_control(struct usb_hcd* hcd, u16 type, u16 value, u16 index, u8* buf, u16 length) {
    struct xhci* xhci = to_xhci(hcd);
    struct xhci_hub* hub = xhci_get_hub(hcd);
    u32 number = (index & 0xFF) - 1;
    int result = 0;

    (void)length;

    if (type == GetHubDescriptor) {
        if (value >> 8 != (is_super(hcd) ? USB_DT_SS_HUB : USB_DT_HUB)) return -EPIPE;

        hub_descriptor(hcd, (struct usb_hub_descriptor*)buf);
        return 0;
    }

    if (type == GetHubStatus) {
        memset(buf, 0, sizeof(struct usb_hub_status));
        return 0;
    }

    if (type == SetHubDepth) return 0;
    if ((type != GetPortStatus && type != SetPortFeature && type != ClearPortFeature) || number >= (u32)hub->count)
        return -EPIPE;

    u64 flags = lock_acquire_irqsave(&xhci->lock);
    int port = hub->ports[number];

    if (xhci->dead) {
        result = -ESHUTDOWN;
    } else if (type == GetPortStatus) {
        u32 now = read_port(xhci, port);
        struct usb_port_status status = { port_status(hcd, now), port_changes(hcd, now) };

        memcpy(buf, &status, sizeof(status));
    } else if (type == SetPortFeature) {
        result = set_feature(hcd, port, value, index >> 8);
    } else {
        result = clear_feature(hcd, port, value);
    }

    lock_release_irqrestore(&xhci->lock, flags);

    return result;
}

#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/input/input.h>
#include <nucleus/mem/slab.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/usb/usb.h>
#include <nucleus/util/workqueue.h>
#include "hid.h"

// USB mice, and tablets that report a position. The device describes the layout of its
// reports in a "report descriptor", a small program of items. That is read once, to get a
// list of the values that matter here and where their bits are.

#define USAGE(page, id)     ((u32)(page) << 16 | (id))
#define PAGE_DESKTOP        0x01
#define PAGE_BUTTON         0x09
#define USAGE_POINTER       USAGE(PAGE_DESKTOP, 0x01)
#define USAGE_MOUSE         USAGE(PAGE_DESKTOP, 0x02)
#define USAGE_X             USAGE(PAGE_DESKTOP, 0x30)
#define USAGE_Y             USAGE(PAGE_DESKTOP, 0x31)
#define USAGE_WHEEL         USAGE(PAGE_DESKTOP, 0x38)
#define USAGE_PAN           USAGE(0x0C, 0x238)      // a wheel that can be tilted

// Items of the descriptor: type and tag from the first byte
#define ITEM_LONG           0xFE
#define ITEM_INPUT          0x80
#define ITEM_COLLECTION     0xA0
#define ITEM_END_COLLECTION 0xC0
#define ITEM_USAGE_PAGE     0x04
#define ITEM_LOGICAL_MIN    0x14
#define ITEM_LOGICAL_MAX    0x24
#define ITEM_REPORT_SIZE    0x74
#define ITEM_REPORT_ID      0x84
#define ITEM_REPORT_COUNT   0x94
#define ITEM_PUSH           0xA4
#define ITEM_POP            0xB4
#define ITEM_USAGE          0x08
#define ITEM_USAGE_MIN      0x18
#define ITEM_USAGE_MAX      0x28

#define COLLECTION_APPLICATION 1
#define INPUT_CONSTANT  1           // only fills a gap
#define INPUT_VARIABLE  2           // one value for each usage
#define INPUT_RELATIVE  4

#define MAX_DESCRIPTOR  4096
#define MAX_REPORT      1024        // bytes
#define MAX_FIELDS      32
#define MAX_USAGES      32
#define MAX_BUTTONS     16
#define MAX_PUSHED      4
#define WHEEL_STEP      120         // of the events with high resolution

#define RETRY_TIME 20               // ms after an error

struct field {
    u8 report;                      // number of the report that it is in, or 0
    u8 size;                        // bits
    u16 offset;
    u16 type, code;                 // of the event
    i32 minimum, maximum;
};

struct layout {
    struct field fields[MAX_FIELDS];
    int count;
    bool numbered;                  // reports begin with their number
    u32 bytes;                      // of the longest one
};

struct usb_mouse {
    struct input_dev input;
    struct input_absinfo* absinfo;
    struct usb_device* dev;
    char name[96];
    char phys[64];
    struct layout layout;

    struct urb* irq;                // brings the reports
    u8* report;
    struct work_struct clear_halt;
    struct timer_list retry;
    bool gone;
};

// What every mouse with the boot protocol sends, if its own description is not usable
static const u8 boot_descriptor[] = {
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01,                         // a mouse
    0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01, // three buttons
    0x75, 0x01, 0x95, 0x03, 0x81, 0x02,
    0x75, 0x05, 0x95, 0x01, 0x81, 0x01,                         // to the end of the byte
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7F, // X and Y
    0x75, 0x08, 0x95, 0x02, 0x81, 0x06,
    0xC0,
};

// The descriptor ------------------------------------------------------------------------

struct globals {
    u32 page;
    i32 minimum, maximum;
    u32 maximum_unsigned;
    u32 size, count;
    u8 report;
};

struct parser {
    struct globals now, pushed[MAX_PUSHED];
    int nr_pushed;
    u32 usages[MAX_USAGES];
    u32 nr_usages, usage_min;
    int depth, mouse_depth;         // of collections; the second one is 0 outside of a mouse
    u32 bits[256];                  // of each report until now
    struct layout* layout;
};

static bool usage_to_event(u32 usage, bool relative, struct field* field) {
    u32 button = usage - USAGE(PAGE_BUTTON, 1);

    if (button < MAX_BUTTONS) {
        field->type = EV_KEY;
        field->code = BTN_LEFT + button;
        return true;
    }

    field->type = EV_REL;

    switch (usage) {
    case USAGE_X:
        field->type = relative ? EV_REL : EV_ABS;
        field->code = relative ? REL_X : ABS_X;
        return true;
    case USAGE_Y:
        field->type = relative ? EV_REL : EV_ABS;
        field->code = relative ? REL_Y : ABS_Y;
        return true;
    case USAGE_WHEEL:
        field->code = REL_WHEEL;
        return true;
    case USAGE_PAN:
        field->code = REL_HWHEEL;
        return true;
    default:
        return false;
    }
}

static void add_input(struct parser* p, u32 flags) {
    const struct globals* now = &p->now;
    struct layout* layout = p->layout;
    u32 offset = p->bits[now->report];

    // Nobody has reports that long
    if (now->size > 32 * MAX_REPORT || now->count > 8 * MAX_REPORT ||
        offset + (u64)now->size * now->count > 8 * MAX_REPORT) return;

    p->bits[now->report] += now->size * now->count;

    if (!p->mouse_depth || (flags & INPUT_CONSTANT) || !(flags & INPUT_VARIABLE) || !now->size || now->size > 32)
        return;

    for (u32 i = 0; i < now->count && i < MAX_USAGES && p->nr_usages && layout->count < MAX_FIELDS; i++) {
        struct field* field = &layout->fields[layout->count];
        // The last one stands for all others
        u32 usage = p->usages[i < p->nr_usages ? i : p->nr_usages - 1];

        *field = (struct field) { .report = now->report, .size = now->size, .offset = offset + i * now->size,
                                  .minimum = now->minimum, .maximum = now->maximum };

        // Without a negative minimum, the maximum is not negative either
        if (now->minimum >= 0)
            field->maximum = now->maximum_unsigned;

        if (usage_to_event(usage >> 16 ? usage : USAGE(now->page, usage), flags & INPUT_RELATIVE, field))
            layout->count++;
    }
}

static void add_usage(struct parser* p, u32 usage) {
    if (p->nr_usages < MAX_USAGES)
        p->usages[p->nr_usages++] = usage;
}

static void begin_collection(struct parser* p, u32 kind) {
    u32 usage = p->nr_usages ? p->usages[0] : 0;

    p->depth++;

    if (!(usage >> 16))
        usage |= p->now.page << 16;
    if (kind == COLLECTION_APPLICATION && !p->mouse_depth && (usage == USAGE_MOUSE || usage == USAGE_POINTER))
        p->mouse_depth = p->depth;
}

static void end_collection(struct parser* p) {
    if (p->depth == p->mouse_depth)
        p->mouse_depth = 0;
    if (p->depth)
        p->depth--;
}

static void handle_item(struct parser* p, u8 item, u32 value, i32 signed_value) {
    struct globals* now = &p->now;

    switch (item) {
    case ITEM_USAGE_PAGE:   now->page = value; break;
    case ITEM_LOGICAL_MIN:  now->minimum = signed_value; break;
    case ITEM_LOGICAL_MAX:  now->maximum = signed_value; now->maximum_unsigned = value; break;
    case ITEM_REPORT_SIZE:  now->size = value; break;
    case ITEM_REPORT_COUNT: now->count = value; break;
    case ITEM_REPORT_ID:
        now->report = value;
        p->layout->numbered = true;
        break;
    case ITEM_PUSH:
        if (p->nr_pushed < MAX_PUSHED)
            p->pushed[p->nr_pushed++] = *now;
        break;
    case ITEM_POP:
        if (p->nr_pushed)
            *now = p->pushed[--p->nr_pushed];
        break;
    case ITEM_USAGE:        add_usage(p, value); break;
    case ITEM_USAGE_MIN:    p->usage_min = value; break;
    case ITEM_USAGE_MAX:
        for (u32 usage = p->usage_min; usage <= value && p->nr_usages < MAX_USAGES; usage++)
            add_usage(p, usage);
        break;
    case ITEM_INPUT:          add_input(p, value); break;
    case ITEM_COLLECTION:     begin_collection(p, value); break;
    case ITEM_END_COLLECTION: end_collection(p); break;
    }

    // Usages are only for the next item of the main type, which has zeros there
    if (!(item & 0x0C))
        p->nr_usages = 0;
}

static bool has_event(const struct layout* layout, u16 type, u16 code) {
    for (int i = 0; i < layout->count; i++) {
        if (layout->fields[i].type == type && layout->fields[i].code == code) return true;
    }

    return false;
}

// Returns whether it describes a mouse or something like that
static bool parse_descriptor(struct layout* layout, const u8* data, int size) {
    struct parser* p = kzalloc(sizeof(*p));
    if (!p) return false;

    memset(layout, 0, sizeof(*layout));
    p->layout = layout;

    for (int at = 0; at < size;) {
        u8 item = data[at++];

        if (item == ITEM_LONG) {
            at += at < size ? data[at] + 2 : 0;
            continue;
        }

        int length = (item & 3) == 3 ? 4 : item & 3;
        u32 value = 0;

        if (at + length > size) break;

        for (int i = 0; i < length; i++)
            value |= (u32)data[at + i] << (8 * i);

        i32 signed_value = length == 1 ? (i8)value : length == 2 ? (i16)value : (i32)value;

        at += length;
        handle_item(p, item & ~3, value, signed_value);
    }

    u32 bits = 0;

    for (int i = 0; i < 256; i++) {
        if (p->bits[i] > bits)
            bits = p->bits[i];
    }

    kfree(p);
    layout->bytes = (bits + 7) / 8 + (layout->numbered ? 1 : 0);

    return (has_event(layout, EV_REL, REL_X) && has_event(layout, EV_REL, REL_Y)) ||
           (has_event(layout, EV_ABS, ABS_X) && has_event(layout, EV_ABS, ABS_Y));
}

// Reports ----------------------------------------------------------------------------------

static i32 extract(const u8* data, const struct field* field) {
    u64 value = 0;

    for (int i = 0; i <= (field->offset % 8 + field->size - 1) / 8; i++)
        value |= (u64)data[field->offset / 8 + i] << (8 * i);

    value >>= field->offset % 8;
    value &= (1ULL << field->size) - 1;

    if (field->minimum < 0 && (value >> (field->size - 1) & 1))
        value |= ~0ULL << field->size;

    return value;
}

static void handle_report(struct usb_mouse* mouse, const u8* data, u32 length) {
    struct input_dev* input = &mouse->input;
    u8 number = 0;

    if (mouse->layout.numbered) {
        if (!length) return;

        number = *data++;
        length--;
    }

    for (int i = 0; i < mouse->layout.count; i++) {
        const struct field* field = &mouse->layout.fields[i];

        if (field->report != number || field->offset + field->size > length * 8U) continue;

        i32 value = extract(data, field);

        if (field->type == EV_KEY) {
            input_report_key(input, field->code, value);
        } else if (field->type == EV_REL) {
            input_report_rel(input, field->code, value);

            if (field->code == REL_WHEEL)
                input_report_rel(input, REL_WHEEL_HI_RES, value * WHEEL_STEP);
            else if (field->code == REL_HWHEEL)
                input_report_rel(input, REL_HWHEEL_HI_RES, value * WHEEL_STEP);
        } else if (value >= field->minimum && value <= field->maximum) {
            // Other values mean that there is no position right now
            input_report_abs(input, field->code, value);
        }
    }

    input_sync(input);
}

static void report_arrived(struct urb* urb) {
    struct usb_mouse* mouse = urb->context;

    switch (urb->status) {
    case 0:
        handle_report(mouse, mouse->report, urb->actual_length);
        break;
    case -ENOENT:
    case -ECONNRESET:
    case -ESHUTDOWN:
    case -ENODEV:
        return;
    case -EPIPE:
        if (!__atomic_load_n(&mouse->gone, __ATOMIC_ACQUIRE))
            schedule_work(&mouse->clear_halt);
        return;
    default:
        // Usually it has been pulled out, which the hub notices soon
        if (!__atomic_load_n(&mouse->gone, __ATOMIC_ACQUIRE))
            mod_timer(&mouse->retry, timer_ticks() + RETRY_TIME);
        return;
    }

    usb_submit_urb(urb);
}

static void retry_report(struct timer_list* timer) {
    usb_submit_urb(container_of(timer, struct usb_mouse, retry)->irq);
}

static void clear_halt(struct work_struct* work) {
    struct usb_mouse* mouse = container_of(work, struct usb_mouse, clear_halt);

    if (!usb_clear_halt(mouse->dev, mouse->irq->pipe))
        usb_submit_urb(mouse->irq);
}

// Devices --------------------------------------------------------------------------------------

static void free_mouse(struct usb_mouse* mouse) {
    usb_free_urb(mouse->irq);
    kfree(mouse->report);
    kfree(mouse->absinfo);
    kfree(mouse);
}

// Reads and understands the descriptor of the device
static bool get_layout(struct usb_mouse* mouse, struct usb_host_interface* alt) {
    const u8* hid = usb_find_descriptor(alt->extra, alt->extralen, HID_DT_HID);

    // Old devices have it behind the endpoint
    if (!hid && alt->desc.bNumEndpoints)
        hid = usb_find_descriptor(alt->endpoint[0].extra, alt->endpoint[0].extralen, HID_DT_HID);

    if (!hid || hid[0] < 9 || hid[6] != HID_DT_REPORT) return false;

    int size = hid[7] | hid[8] << 8;
    u8* data = size && size <= MAX_DESCRIPTOR ? kzalloc(size) : NULL;
    bool usable = false;

    if (data) {
        int result = usb_control_msg(mouse->dev, usb_rcvctrlpipe(mouse->dev, 0), USB_REQ_GET_DESCRIPTOR,
                                     USB_DIR_IN | USB_RECIP_INTERFACE, HID_DT_REPORT << 8,
                                     alt->desc.bInterfaceNumber, data, size, USB_CTRL_GET_TIMEOUT);

        usable = result > 0 && parse_descriptor(&mouse->layout, data, result);
    }

    kfree(data);

    return usable;
}

static bool set_events(struct usb_mouse* mouse) {
    struct input_dev* input = &mouse->input;

    for (int i = 0; i < mouse->layout.count; i++) {
        const struct field* field = &mouse->layout.fields[i];

        set_bit(field->type, input->evbit);

        if (field->type == EV_KEY) {
            set_bit(field->code, input->keybit);
        } else if (field->type == EV_REL) {
            set_bit(field->code, input->relbit);

            if (field->code == REL_WHEEL)
                set_bit(REL_WHEEL_HI_RES, input->relbit);
            else if (field->code == REL_HWHEEL)
                set_bit(REL_HWHEEL_HI_RES, input->relbit);
        } else {
            if (!mouse->absinfo)
                mouse->absinfo = kzalloc(ABS_CNT * sizeof(*mouse->absinfo));
            if (!mouse->absinfo) return false;

            input->absinfo = mouse->absinfo;
            input->absinfo[field->code].minimum = field->minimum;
            input->absinfo[field->code].maximum = field->maximum;
            set_bit(field->code, input->absbit);
        }
    }

    return true;
}

static int mouse_probe(struct usb_interface* intf, const struct usb_device_id* id) {
    struct usb_device* dev = interface_to_usbdev(intf);
    struct usb_host_interface* alt = intf->cur_altsetting;
    const struct usb_device_descriptor* desc = &dev->descriptor;
    int number = alt->desc.bInterfaceNumber;
    bool boot = alt->desc.bInterfaceSubClass == HID_SUBCLASS_BOOT;
    struct usb_endpoint_descriptor* endpoint;

    (void)id;

    if (boot && alt->desc.bInterfaceProtocol == HID_PROTOCOL_KEYBOARD) return -ENODEV;
    if (usb_find_common_endpoints(alt, NULL, NULL, &endpoint, NULL)) return -ENODEV;

    struct usb_mouse* mouse = kzalloc(sizeof(*mouse));
    if (!mouse) return -ENOMEM;

    mouse->dev = dev;

    bool described = get_layout(mouse, alt);

    if (!described && !(boot && alt->desc.bInterfaceProtocol == HID_PROTOCOL_MOUSE &&
                        parse_descriptor(&mouse->layout, boot_descriptor, sizeof(boot_descriptor)))) {
        kfree(mouse);
        return -ENODEV;
    }

    // Whole packets, so that a longer report than described is no error
    u32 max = usb_endpoint_maxp(endpoint);
    u32 size = max ? (mouse->layout.bytes + max - 1) / max * max : 0;

    init_work(&mouse->clear_halt, clear_halt);
    timer_setup(&mouse->retry, retry_report);
    mouse->irq = usb_alloc_urb(0);
    mouse->report = kzalloc(size + 8);      // extract() can look behind the end

    if (!size || !mouse->irq || !mouse->report || !set_events(mouse)) {
        free_mouse(mouse);
        return size ? -ENOMEM : -EINVAL;
    }

    // The firmware may have left it with the simple protocol
    if (boot && hid_class_request(dev, HID_SET_PROTOCOL, described ? HID_REPORT_PROTOCOL : HID_BOOT_PROTOCOL,
                                  number) < 0)
        pr_warn("usbmouse %s: cannot set the protocol\n", intf->dev.name);

    hid_class_request(dev, HID_SET_IDLE, 0, number);
    usb_fill_int_urb(mouse->irq, dev, usb_rcvintpipe(dev, usb_endpoint_num(endpoint)), mouse->report, size,
                     report_arrived, mouse, endpoint->bInterval);
    hid_set_phys(dev, number, mouse->phys, sizeof(mouse->phys));
    hid_set_name(dev, "mouse", mouse->name, sizeof(mouse->name));
    mouse->input.name = mouse->name;
    mouse->input.phys = mouse->phys;
    mouse->input.uniq = dev->serial;
    mouse->input.id = (struct input_id) { BUS_USB, desc->idVendor, desc->idProduct, desc->bcdDevice };
    mouse->input.parent = &intf->dev;
    mouse->input.driver_data = mouse;

    int result = input_register_device(&mouse->input);

    if (result) {
        free_mouse(mouse);
        return result;
    }

    usb_set_intfdata(intf, mouse);
    result = usb_submit_urb(mouse->irq);

    if (result)
        pr_warn("usbmouse %s: cannot ask for movement (%d)\n", intf->dev.name, result);

    return 0;
}

static void mouse_disconnect(struct usb_interface* intf) {
    struct usb_mouse* mouse = usb_get_intfdata(intf);

    __atomic_store_n(&mouse->gone, true, __ATOMIC_RELEASE);

    // Its endpoint is off, so nothing starts it again
    usb_kill_urb(mouse->irq);
    del_timer_sync(&mouse->retry);
    cancel_work_sync(&mouse->clear_halt);
    input_unregister_device(&mouse->input);
    free_mouse(mouse);
}

static const struct usb_device_id mouse_ids[] = {
    { USB_INTERFACE_INFO(USB_CLASS_HID, HID_SUBCLASS_BOOT, HID_PROTOCOL_MOUSE) },
    // Tablets, and receivers of wireless mice. The descriptor tells what they are.
    { .match_flags = USB_DEVICE_ID_MATCH_INT_CLASS, .bInterfaceClass = USB_CLASS_HID },
    { 0 },
};

static struct usb_driver mouse_driver = {
    .name = "usbmouse",
    .probe = mouse_probe,
    .disconnect = mouse_disconnect,
    .id_table = mouse_ids,
};

static int usbmouse_init(void) {
    return usb_register(&mouse_driver);
}

device_initcall(usbmouse_init);

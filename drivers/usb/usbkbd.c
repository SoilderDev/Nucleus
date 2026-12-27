#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/input/input.h>
#include <nucleus/mem/slab.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/usb/usb.h>
#include <nucleus/util/workqueue.h>

// USB keyboards, with the simple "boot protocol" that all of them have for the
// firmware: a report of 8 bytes says which keys are down. The first byte has a bit for
// each modifier, the second is unused, and the others are up to six more keys.

#define REPORT_SIZE  8
#define REPORT_KEYS  2              // where they begin
#define FIRST_MODIFIER 0xE0
#define ERROR_ROLLOVER 1            // instead of keys: too many of them

#define HID_SET_REPORT   0x09
#define HID_SET_IDLE     0x0A
#define HID_SET_PROTOCOL 0x0B
#define HID_OUTPUT_REPORT 2
#define HID_BOOT_PROTOCOL 0

#define USAGE_PAGE_KEYBOARD 0x70000 // for MSC_SCAN

#define RETRY_TIME 20               // ms after an error

// From the numbers of the HID specification
static const u8 keys[256] = {
    [0x04] = KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F, KEY_G, KEY_H, KEY_I, KEY_J, KEY_K, KEY_L, KEY_M, KEY_N, KEY_O,
    KEY_P, KEY_Q, KEY_R, KEY_S, KEY_T, KEY_U, KEY_V, KEY_W, KEY_X, KEY_Y, KEY_Z,
    [0x1E] = KEY_1, KEY_2, KEY_3, KEY_4, KEY_5, KEY_6, KEY_7, KEY_8, KEY_9, KEY_0,
    [0x28] = KEY_ENTER, KEY_ESC, KEY_BACKSPACE, KEY_TAB, KEY_SPACE, KEY_MINUS, KEY_EQUAL, KEY_LEFTBRACE,
    KEY_RIGHTBRACE, KEY_BACKSLASH, KEY_BACKSLASH, KEY_SEMICOLON, KEY_APOSTROPHE, KEY_GRAVE, KEY_COMMA, KEY_DOT,
    KEY_SLASH, KEY_CAPSLOCK,
    [0x3A] = KEY_F1, KEY_F2, KEY_F3, KEY_F4, KEY_F5, KEY_F6, KEY_F7, KEY_F8, KEY_F9, KEY_F10, KEY_F11, KEY_F12,
    [0x46] = KEY_SYSRQ, KEY_SCROLLLOCK, KEY_PAUSE, KEY_INSERT, KEY_HOME, KEY_PAGEUP, KEY_DELETE, KEY_END,
    KEY_PAGEDOWN, KEY_RIGHT, KEY_LEFT, KEY_DOWN, KEY_UP,
    [0x53] = KEY_NUMLOCK, KEY_KPSLASH, KEY_KPASTERISK, KEY_KPMINUS, KEY_KPPLUS, KEY_KPENTER, KEY_KP1, KEY_KP2,
    KEY_KP3, KEY_KP4, KEY_KP5, KEY_KP6, KEY_KP7, KEY_KP8, KEY_KP9, KEY_KP0, KEY_KPDOT,
    [0x64] = KEY_102ND, KEY_COMPOSE, KEY_POWER, KEY_KPEQUAL,
    [0x68] = KEY_F13, KEY_F14, KEY_F15, KEY_F16, KEY_F17, KEY_F18, KEY_F19, KEY_F20, KEY_F21, KEY_F22, KEY_F23,
    KEY_F24,
    [0x74] = KEY_OPEN, KEY_HELP, KEY_PROPS, KEY_FRONT, KEY_STOP, KEY_AGAIN, KEY_UNDO, KEY_CUT, KEY_COPY, KEY_PASTE,
    KEY_FIND, KEY_MUTE, KEY_VOLUMEUP, KEY_VOLUMEDOWN,
    [0x85] = KEY_KPCOMMA,
    [0x87] = KEY_RO, KEY_KATAKANAHIRAGANA, KEY_YEN, KEY_HENKAN, KEY_MUHENKAN, KEY_KPJPCOMMA,
    [0x90] = KEY_HANGEUL, KEY_HANJA, KEY_KATAKANA, KEY_HIRAGANA, KEY_ZENKAKUHANKAKU,
    [0xE0] = KEY_LEFTCTRL, KEY_LEFTSHIFT, KEY_LEFTALT, KEY_LEFTMETA, KEY_RIGHTCTRL, KEY_RIGHTSHIFT, KEY_RIGHTALT,
    KEY_RIGHTMETA,
};

struct usb_kbd {
    struct input_dev input;
    struct usb_device* dev;
    char name[96];
    char phys[64];

    struct urb* irq;                // brings the reports
    u8* report;
    u8 old[REPORT_SIZE];
    struct work_struct clear_halt;
    struct timer_list retry;

    // LEDs. One request at a time.
    spinlock_t led_lock;
    struct urb* led;
    struct usb_ctrlrequest* led_request;
    u8* led_data;
    u8 leds;                        // what they should be
    bool led_busy;
    bool gone;
};

// Reports ---------------------------------------------------------------------------------

static void report_key(struct usb_kbd* kbd, u8 usage, bool pressed) {
    input_event(&kbd->input, EV_MSC, MSC_SCAN, USAGE_PAGE_KEYBOARD | usage);

    if (keys[usage])
        input_report_key(&kbd->input, keys[usage], pressed);
}

static bool contains(const u8* report, u8 usage) {
    for (int i = REPORT_KEYS; i < REPORT_SIZE; i++) {
        if (report[i] == usage) return true;
    }

    return false;
}

static void handle_report(struct usb_kbd* kbd) {
    const u8* new = kbd->report;
    u8* old = kbd->old;
    u8 changed = new[0] ^ old[0];

    if (!memcmp(old, new, REPORT_SIZE)) return;

    for (int i = 0; i < 8; i++) {
        if (changed >> i & 1)
            report_key(kbd, FIRST_MODIFIER + i, new[0] >> i & 1);
    }

    old[0] = new[0];

    // Without knowing which keys are down, leave them as they were
    if (!contains(new, ERROR_ROLLOVER)) {
        for (int i = REPORT_KEYS; i < REPORT_SIZE; i++) {
            if (old[i] > 3 && !contains(new, old[i]))
                report_key(kbd, old[i], false);
        }

        for (int i = REPORT_KEYS; i < REPORT_SIZE; i++) {
            if (new[i] > 3 && !contains(old, new[i]))
                report_key(kbd, new[i], true);
        }

        memcpy(old, new, REPORT_SIZE);
    }

    input_sync(&kbd->input);
}

static void report_arrived(struct urb* urb) {
    struct usb_kbd* kbd = urb->context;

    switch (urb->status) {
    case 0:
        if (urb->actual_length == REPORT_SIZE)
            handle_report(kbd);
        break;
    case -ENOENT:
    case -ECONNRESET:
    case -ESHUTDOWN:
    case -ENODEV:
        return;
    case -EPIPE:
        if (!__atomic_load_n(&kbd->gone, __ATOMIC_ACQUIRE))
            schedule_work(&kbd->clear_halt);
        return;
    default:
        // Usually it has been pulled out, which the hub notices soon
        if (!__atomic_load_n(&kbd->gone, __ATOMIC_ACQUIRE))
            mod_timer(&kbd->retry, timer_ticks() + RETRY_TIME);
        return;
    }

    usb_submit_urb(urb);
}

static void retry_report(struct timer_list* timer) {
    usb_submit_urb(container_of(timer, struct usb_kbd, retry)->irq);
}

static void clear_halt(struct work_struct* work) {
    struct usb_kbd* kbd = container_of(work, struct usb_kbd, clear_halt);

    if (!usb_clear_halt(kbd->dev, kbd->irq->pipe))
        usb_submit_urb(kbd->irq);
}

// LEDs --------------------------------------------------------------------------------------

// With led_lock
static void send_leds(struct usb_kbd* kbd) {
    if (kbd->led_busy || kbd->gone || *kbd->led_data == kbd->leds) return;

    *kbd->led_data = kbd->leds;
    kbd->led_busy = !usb_submit_urb(kbd->led);
}

static void leds_sent(struct urb* urb) {
    struct usb_kbd* kbd = urb->context;
    u64 flags = lock_acquire_irqsave(&kbd->led_lock);

    kbd->led_busy = false;

    // They may have changed again in the meantime
    if (!urb->status)
        send_leds(kbd);

    lock_release_irqrestore(&kbd->led_lock, flags);
}

static int kbd_event(struct input_dev* input, u32 type, u32 code, int value) {
    static const u8 bits[] = { [LED_NUML] = 1, [LED_CAPSL] = 2, [LED_SCROLLL] = 4, [LED_COMPOSE] = 8, [LED_KANA] = 16 };
    struct usb_kbd* kbd = input->driver_data;

    if (type != EV_LED || code >= sizeof(bits)) return -EINVAL;

    u64 flags = lock_acquire_irqsave(&kbd->led_lock);

    kbd->leds = value ? kbd->leds | bits[code] : kbd->leds & ~bits[code];
    send_leds(kbd);
    lock_release_irqrestore(&kbd->led_lock, flags);

    return 0;
}

// Devices ---------------------------------------------------------------------------------------

static void free_kbd(struct usb_kbd* kbd) {
    usb_free_urb(kbd->irq);
    usb_free_urb(kbd->led);
    kfree(kbd->report);
    kfree(kbd->led_request);
    kfree(kbd->led_data);
    kfree(kbd);
}

static int class_request(struct usb_device* dev, u8 request, u16 value, int number) {
    return usb_control_msg(dev, usb_sndctrlpipe(dev, 0), request, USB_TYPE_CLASS | USB_RECIP_INTERFACE, value, number,
                           NULL, 0, USB_CTRL_SET_TIMEOUT);
}

static void set_name(struct usb_kbd* kbd) {
    struct usb_device* dev = kbd->dev;

    if (dev->manufacturer && dev->product)
        snprintf(kbd->name, sizeof(kbd->name), "%s %s", dev->manufacturer, dev->product);
    else if (dev->product)
        snprintf(kbd->name, sizeof(kbd->name), "%s", dev->product);
    else
        snprintf(kbd->name, sizeof(kbd->name), "USB keyboard %04x:%04x", dev->descriptor.idVendor,
                 dev->descriptor.idProduct);
}

static void set_input(struct usb_kbd* kbd, struct usb_interface* intf, int number) {
    struct input_dev* input = &kbd->input;
    const struct usb_device_descriptor* desc = &kbd->dev->descriptor;
    int length = usb_make_path(kbd->dev, kbd->phys, sizeof(kbd->phys));

    if (length < (int)sizeof(kbd->phys))
        snprintf(kbd->phys + length, sizeof(kbd->phys) - length, "/input%d", number);

    set_name(kbd);
    input->name = kbd->name;
    input->phys = kbd->phys;
    input->uniq = kbd->dev->serial;
    input->id = (struct input_id) { BUS_USB, desc->idVendor, desc->idProduct, desc->bcdDevice };
    input->parent = &intf->dev;
    input->driver_data = kbd;
    input->event = kbd_event;
    set_bit(EV_KEY, input->evbit);
    set_bit(EV_MSC, input->evbit);
    set_bit(EV_LED, input->evbit);
    set_bit(EV_REP, input->evbit);
    set_bit(MSC_SCAN, input->mscbit);

    for (u32 led = LED_NUML; led <= LED_KANA; led++)
        set_bit(led, input->ledbit);

    for (int i = 0; i < 256; i++) {
        if (keys[i])
            set_bit(keys[i], input->keybit);
    }
}

static int kbd_probe(struct usb_interface* intf, const struct usb_device_id* id) {
    struct usb_device* dev = interface_to_usbdev(intf);
    int number = intf->cur_altsetting->desc.bInterfaceNumber;
    struct usb_endpoint_descriptor* endpoint;

    (void)id;

    if (usb_find_common_endpoints(intf->cur_altsetting, NULL, NULL, &endpoint, NULL)) return -ENODEV;

    int max = usb_endpoint_maxp(endpoint);
    struct usb_kbd* kbd = kzalloc(sizeof(*kbd));
    if (!kbd) return -ENOMEM;

    kbd->dev = dev;
    lock_init(&kbd->led_lock);
    init_work(&kbd->clear_halt, clear_halt);
    timer_setup(&kbd->retry, retry_report);
    kbd->irq = usb_alloc_urb(0);
    kbd->led = usb_alloc_urb(0);
    kbd->report = kzalloc(max > REPORT_SIZE ? max : REPORT_SIZE);
    kbd->led_request = kzalloc(sizeof(*kbd->led_request));
    kbd->led_data = kzalloc(1);

    if (!kbd->irq || !kbd->led || !kbd->report || !kbd->led_request || !kbd->led_data) {
        free_kbd(kbd);
        return -ENOMEM;
    }

    // Simple reports, and only when something changes. Not all keyboards know the
    // second request.
    int result = class_request(dev, HID_SET_PROTOCOL, HID_BOOT_PROTOCOL, number);

    if (result < 0)
        pr_warn("usbkbd %s: cannot set the boot protocol (%d)\n", intf->dev.name, result);

    class_request(dev, HID_SET_IDLE, 0, number);

    usb_fill_int_urb(kbd->irq, dev, usb_rcvintpipe(dev, usb_endpoint_num(endpoint)), kbd->report,
                     max > REPORT_SIZE ? max : REPORT_SIZE, report_arrived, kbd, endpoint->bInterval);
    *kbd->led_request = (struct usb_ctrlrequest) {
        USB_TYPE_CLASS | USB_RECIP_INTERFACE, HID_SET_REPORT, HID_OUTPUT_REPORT << 8, number, 1,
    };
    usb_fill_control_urb(kbd->led, dev, usb_sndctrlpipe(dev, 0), (u8*)kbd->led_request, kbd->led_data, 1, leds_sent,
                         kbd);
    set_input(kbd, intf, number);

    // Unknown until now, so that the first change is sent in any case
    *kbd->led_data = 0xFF;
    result = input_register_device(&kbd->input);

    if (result) {
        free_kbd(kbd);
        return result;
    }

    usb_set_intfdata(intf, kbd);
    result = usb_submit_urb(kbd->irq);

    if (result)
        pr_warn("usbkbd %s: cannot ask for keys (%d)\n", intf->dev.name, result);

    return 0;
}

static void kbd_disconnect(struct usb_interface* intf) {
    struct usb_kbd* kbd = usb_get_intfdata(intf);
    u64 flags = lock_acquire_irqsave(&kbd->led_lock);

    __atomic_store_n(&kbd->gone, true, __ATOMIC_RELEASE);
    lock_release_irqrestore(&kbd->led_lock, flags);

    // Its endpoint is off, so nothing starts it again
    usb_kill_urb(kbd->irq);
    del_timer_sync(&kbd->retry);
    cancel_work_sync(&kbd->clear_halt);
    usb_kill_urb(kbd->led);
    input_unregister_device(&kbd->input);
    free_kbd(kbd);
}

static const struct usb_device_id kbd_ids[] = {
    { USB_INTERFACE_INFO(USB_CLASS_HID, 1, 1) },        // boot interface, keyboard
    { 0 },
};

static struct usb_driver kbd_driver = {
    .name = "usbkbd",
    .probe = kbd_probe,
    .disconnect = kbd_disconnect,
    .id_table = kbd_ids,
};

static int usbkbd_init(void) {
    return usb_register(&kbd_driver);
}

device_initcall(usbkbd_init);

#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/arch/io.h>
#include <nucleus/input/input.h>
#include <nucleus/irq/irq.h>

// A keyboard on the first port of an i8042 controller. The controller translates
// its codes to those of the first PC keyboard ("set 1"), where bit 7 is set when
// a key is released.

#define DATA_PORT   0x60
#define STATUS_PORT 0x64            // command port when written
#define KEYBOARD_IRQ 1

#define STATUS_OUTPUT_FULL 0x01
#define STATUS_INPUT_FULL  0x02
#define STATUS_MOUSE       0x20

#define CTL_READ_CONFIG   0x20
#define CTL_WRITE_CONFIG  0x60
#define CTL_DISABLE_MOUSE 0xA7
#define CTL_DISABLE_KBD   0xAD
#define CTL_ENABLE_KBD    0xAE

#define CONFIG_KBD_IRQ     0x01
#define CONFIG_MOUSE_IRQ   0x02
#define CONFIG_KBD_OFF     0x10
#define CONFIG_TRANSLATE   0x40

#define KBD_SET_LEDS 0xED
#define KBD_ENABLE   0xF4
#define KBD_ACK      0xFA
#define KBD_RESEND   0xFE

#define RELEASED      0x80
#define PREFIX_E0     0xE0
#define PREFIX_E1     0xE1
#define PAUSE_CODES   2             // that follow E1

#define SPINS      50000            // of about a microsecond
#define MAX_RETRY  3

// Codes without a prefix are the numbers of Linux keys up to F12
#define LAST_EQUAL_CODE 0x58

static const u8 other_keys[128] = {
    [0x59] = KEY_KPEQUAL,
    [0x64] = KEY_F13, [0x65] = KEY_F14, [0x66] = KEY_F15, [0x67] = KEY_F16, [0x68] = KEY_F17, [0x69] = KEY_F18,
    [0x6A] = KEY_F19, [0x6B] = KEY_F20, [0x6C] = KEY_F21, [0x6D] = KEY_F22, [0x6E] = KEY_F23, [0x76] = KEY_F24,
    [0x70] = KEY_KATAKANAHIRAGANA,
    [0x73] = KEY_RO,
    [0x79] = KEY_HENKAN,
    [0x7B] = KEY_MUHENKAN,
    [0x7D] = KEY_YEN,
    [0x7E] = KEY_KPCOMMA,
};

// Behind the prefix E0
static const u8 extended_keys[128] = {
    [0x10] = KEY_PREVIOUSSONG,
    [0x19] = KEY_NEXTSONG,
    [0x1C] = KEY_KPENTER,
    [0x1D] = KEY_RIGHTCTRL,
    [0x20] = KEY_MUTE,
    [0x21] = KEY_CALC,
    [0x22] = KEY_PLAYPAUSE,
    [0x24] = KEY_STOPCD,
    [0x2E] = KEY_VOLUMEDOWN,
    [0x30] = KEY_VOLUMEUP,
    [0x32] = KEY_HOMEPAGE,
    [0x35] = KEY_KPSLASH,
    [0x37] = KEY_SYSRQ,
    [0x38] = KEY_RIGHTALT,
    [0x46] = KEY_PAUSE,
    [0x47] = KEY_HOME,
    [0x48] = KEY_UP,
    [0x49] = KEY_PAGEUP,
    [0x4B] = KEY_LEFT,
    [0x4D] = KEY_RIGHT,
    [0x4F] = KEY_END,
    [0x50] = KEY_DOWN,
    [0x51] = KEY_PAGEDOWN,
    [0x52] = KEY_INSERT,
    [0x53] = KEY_DELETE,
    [0x5B] = KEY_LEFTMETA,
    [0x5C] = KEY_RIGHTMETA,
    [0x5D] = KEY_COMPOSE,
    [0x5E] = KEY_POWER,
    [0x5F] = KEY_SLEEP,
    [0x63] = KEY_WAKEUP,
    [0x65] = KEY_SEARCH,
    [0x66] = KEY_BOOKMARKS,
    [0x67] = KEY_REFRESH,
    [0x68] = KEY_STOP,
    [0x69] = KEY_FORWARD,
    [0x6A] = KEY_BACK,
    [0x6B] = KEY_COMPUTER,
    [0x6C] = KEY_MAIL,
    [0x6D] = KEY_MEDIA,
};

static struct input_dev keyboard;
static bool extended = false;
static int pause_left = 0;
static u32 pause_code = 0;

// Commands for the LEDs, sent one byte at a time. The keyboard acknowledges each
// byte in the interrupt handler. Protected by the event_lock of the device.
enum led_state { LED_IDLE, LED_COMMAND_SENT, LED_VALUE_SENT };
static enum led_state led_state = LED_IDLE;
static bool led_changed = false;
static int led_retries = 0;

static bool wait_input_empty(void) {
    for (int i = 0; i < SPINS; i++) {
        if (!(inb(STATUS_PORT) & STATUS_INPUT_FULL)) return true;

        io_iowait();
    }

    return false;
}

static int read_data(void) {
    for (int i = 0; i < SPINS; i++) {
        if (inb(STATUS_PORT) & STATUS_OUTPUT_FULL) return inb(DATA_PORT);

        io_iowait();
    }

    return -1;
}

static void send_command(u8 command) {
    wait_input_empty();
    outb(STATUS_PORT, command);
}

static void send_data(u8 data) {
    wait_input_empty();
    outb(DATA_PORT, data);
}

static u8 led_value(void) {
    return (test_bit(LED_SCROLLL, keyboard.led) ? 1 : 0) | (test_bit(LED_NUML, keyboard.led) ? 2 : 0) |
           (test_bit(LED_CAPSL, keyboard.led) ? 4 : 0);
}

static void send_leds(void) {
    led_changed = false;
    led_state = LED_COMMAND_SENT;
    send_data(KBD_SET_LEDS);
}

static int keyboard_event(struct input_dev* dev, u32 type, u32 code, int value) {
    (void)dev;
    (void)code;
    (void)value;

    if (type != EV_LED) return -EINVAL;

    // Before the change is stored, or while it is on its way: later
    led_changed = true;

    if (led_state == LED_IDLE)
        send_leds();

    return 0;
}

// Returns whether a byte was the answer to a command
static bool handle_answer(u8 data) {
    u64 flags = lock_acquire_irqsave(&keyboard.event_lock);
    bool answer = led_state != LED_IDLE && (data == KBD_ACK || data == KBD_RESEND);

    if (answer && data == KBD_RESEND) {
        led_state = LED_IDLE;

        if (++led_retries <= MAX_RETRY)
            send_leds();
    } else if (answer && led_state == LED_COMMAND_SENT) {
        led_state = LED_VALUE_SENT;
        send_data(led_value());
    } else if (answer) {
        led_state = LED_IDLE;
        led_retries = 0;

        if (led_changed)
            send_leds();
    }

    lock_release_irqrestore(&keyboard.event_lock, flags);

    return answer;
}

static void report(u32 scancode, u32 key, bool pressed) {
    input_event(&keyboard, EV_MSC, MSC_SCAN, scancode);

    if (key)
        input_report_key(&keyboard, key, pressed);

    input_sync(&keyboard);
}

static void handle_code(u8 data) {
    bool pressed = !(data & RELEASED);
    u8 code = data & ~RELEASED;

    // The pause key has a sequence of its own
    if (pause_left) {
        pause_code = pause_code << 8 | code;

        if (!--pause_left)
            report(pause_code, KEY_PAUSE, pressed);
        return;
    }

    if (data == PREFIX_E1) {
        pause_left = PAUSE_CODES;
        pause_code = 0;
        return;
    }

    if (data == PREFIX_E0) {
        extended = true;
        return;
    }

    if (extended) {
        extended = false;

        // Shift keys that nobody pressed, for programs from before these keys
        if (code == KEY_LEFTSHIFT || code == KEY_RIGHTSHIFT) return;

        report(PREFIX_E0 << 8 | code, extended_keys[code], pressed);
        return;
    }

    report(code, code <= LAST_EQUAL_CODE ? code : other_keys[code], pressed);
}

static void keyboard_interrupt(interrupt_frame_t* frame, void* ctx) {
    (void)frame;
    (void)ctx;

    u8 status = inb(STATUS_PORT);

    while (status & STATUS_OUTPUT_FULL) {
        u8 data = inb(DATA_PORT);

        if (!(status & STATUS_MOUSE) && !handle_answer(data))
            handle_code(data);

        status = inb(STATUS_PORT);
    }
}

static void add_keys(const u8* keys) {
    for (int i = 0; i < 128; i++) {
        if (keys[i])
            set_bit(keys[i], keyboard.keybit);
    }
}

// Sets up the controller. Returns whether there is a keyboard.
static bool probe(void) {
    // Without a controller, the ports read as FF
    if (inb(STATUS_PORT) == 0xFF) return false;

    send_command(CTL_DISABLE_KBD);
    send_command(CTL_DISABLE_MOUSE);

    for (int i = 0; i < 32 && (inb(STATUS_PORT) & STATUS_OUTPUT_FULL); i++)
        inb(DATA_PORT);

    send_command(CTL_READ_CONFIG);
    int config = read_data();

    if (config < 0) return false;

    config &= ~(CONFIG_KBD_IRQ | CONFIG_MOUSE_IRQ | CONFIG_KBD_OFF);
    config |= CONFIG_TRANSLATE;
    send_command(CTL_WRITE_CONFIG);
    send_data(config);
    send_command(CTL_ENABLE_KBD);

    // Keys may be pressed right now, so skip what comes before the answer
    send_data(KBD_ENABLE);
    int answer;

    do {
        answer = read_data();
    } while (answer >= 0 && answer != KBD_ACK);

    if (answer < 0) return false;

    send_command(CTL_WRITE_CONFIG);
    send_data(config | CONFIG_KBD_IRQ);

    return true;
}

static int ps2kbd_init(void) {
    if (!probe()) return -ENODEV;

    keyboard.name = "AT Translated Set 2 keyboard";
    keyboard.phys = "isa0060/serio0/input0";
    keyboard.id = (struct input_id) { BUS_I8042, 1, 1, 0xAB41 };
    keyboard.event = keyboard_event;
    set_bit(EV_KEY, keyboard.evbit);
    set_bit(EV_MSC, keyboard.evbit);
    set_bit(EV_LED, keyboard.evbit);
    set_bit(EV_REP, keyboard.evbit);
    set_bit(MSC_SCAN, keyboard.mscbit);
    set_bit(LED_NUML, keyboard.ledbit);
    set_bit(LED_CAPSL, keyboard.ledbit);
    set_bit(LED_SCROLLL, keyboard.ledbit);

    for (u32 key = 1; key <= LAST_EQUAL_CODE; key++)
        set_bit(key, keyboard.keybit);

    add_keys(other_keys);
    add_keys(extended_keys);

    int result = input_register_device(&keyboard);

    if (!result && !irq_register(KEYBOARD_IRQ, keyboard_interrupt, NULL, "i8042")) {
        input_unregister_device(&keyboard);
        result = -EIO;
    }

    return result;
}

device_initcall(ps2kbd_init);

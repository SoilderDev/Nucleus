#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/input/input.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/time/timer.h>
#include <nucleus/util/workqueue.h>
#include "i8042.h"

// A mouse on the second port of the i8042 controller. It sends packets of three bytes:
// buttons and signs, then the movement in both directions. A mouse with a wheel sends a
// fourth byte, but only after a certain sequence of commands, so that it also works with
// systems that expect three.

#define MOUSE_SET_SCALE11    0xE6
#define MOUSE_SET_RESOLUTION 0xE8
#define MOUSE_GET_ID         0xF2
#define MOUSE_SET_RATE       0xF3
#define MOUSE_ENABLE         0xF4
#define MOUSE_DISABLE        0xF5
#define MOUSE_SET_DEFAULTS   0xF6

#define SELF_TEST_PASSED 0xAA       // sent when a mouse is plugged in, then its ID

#define RESOLUTION_8_PER_MM 3
#define RATE 100                    // packets per second

#define FIRST_LEFT   0x01
#define FIRST_RIGHT  0x02
#define FIRST_MIDDLE 0x04
#define FIRST_ALWAYS 0x08           // set in the first byte, to find the start
#define FIRST_X_SIGN 0x10
#define FIRST_Y_SIGN 0x20
#define FOURTH_SIDE  0x10
#define FOURTH_EXTRA 0x20

#define MAX_PACKET   4
#define PACKET_PAUSE 500            // ms within a packet: bytes got lost

enum mouse_type { MOUSE_NONE, MOUSE_PLAIN, MOUSE_WHEEL, MOUSE_EXPLORER };

static struct input_dev mouse;
static enum mouse_type type = MOUSE_NONE;
static bool active = false;         // the interrupt handler may use the above

static u8 packet[MAX_PACKET];
static u32 received = 0;
static u64 last_byte = 0;           // tick
static struct work_struct reconnect_work;

static void handle_packet(void) {
    u8 first = packet[0], fourth = packet[3];

    input_report_key(&mouse, BTN_LEFT, first & FIRST_LEFT);
    input_report_key(&mouse, BTN_RIGHT, first & FIRST_RIGHT);
    input_report_key(&mouse, BTN_MIDDLE, first & FIRST_MIDDLE);

    // Down is positive for the wheel of the mouse, and negative here
    if (type == MOUSE_WHEEL) {
        input_report_rel(&mouse, REL_WHEEL, -(int)(i8)fourth);
    } else if (type == MOUSE_EXPLORER) {
        input_report_rel(&mouse, REL_WHEEL, (fourth & 8) - (fourth & 7));
        input_report_key(&mouse, BTN_SIDE, fourth & FOURTH_SIDE);
        input_report_key(&mouse, BTN_EXTRA, fourth & FOURTH_EXTRA);
    }

    // And for the movement, it is the other way round
    input_report_rel(&mouse, REL_X, packet[1] - (first & FIRST_X_SIGN ? 256 : 0));
    input_report_rel(&mouse, REL_Y, (first & FIRST_Y_SIGN ? 256 : 0) - packet[2]);
    input_sync(&mouse);
}

static void mouse_byte(u8 data, bool damaged) {
    u64 now = timer_ticks();

    if (now - last_byte > PACKET_PAUSE)
        received = 0;

    last_byte = now;

    if (damaged) {
        received = 0;
        return;
    }

    // Another mouse has been plugged in, or this one has lost power for a moment
    if (received == 1 && packet[0] == SELF_TEST_PASSED && !data) {
        received = 0;
        schedule_work(&reconnect_work);
        return;
    }

    if (!received && !(data & FIRST_ALWAYS)) return;

    packet[received++] = data;

    if (received < (type == MOUSE_WHEEL || type == MOUSE_EXPLORER ? 4 : 3) || !active) return;

    received = 0;
    handle_packet();
}

static int command(u8 code) {
    return i8042_command(I8042_AUX, code, NULL, 0, NULL, 0);
}

static int command_with(u8 code, u8 param) {
    return i8042_command(I8042_AUX, code, &param, 1, NULL, 0);
}

static int get_id(void) {
    u8 id;
    int result = i8042_command(I8042_AUX, MOUSE_GET_ID, NULL, 0, &id, 1);

    return result ? result : id;
}

// The sequence that switches the fourth byte on. The mouse then has another ID.
static bool knock(u8 first, u8 second, u8 third, int id) {
    return !command_with(MOUSE_SET_RATE, first) && !command_with(MOUSE_SET_RATE, second) &&
           !command_with(MOUSE_SET_RATE, third) && get_id() == id;
}

// Finds out what is there, and sets it up without starting it
static enum mouse_type detect(void) {
    enum mouse_type found = MOUSE_PLAIN;

    if (command(MOUSE_DISABLE) || get_id() < 0 || command(MOUSE_SET_DEFAULTS)) return MOUSE_NONE;

    if (knock(200, 100, 80, 3)) {
        found = MOUSE_WHEEL;

        if (knock(200, 200, 80, 4))
            found = MOUSE_EXPLORER;
    }

    command_with(MOUSE_SET_RATE, RATE);
    command_with(MOUSE_SET_RESOLUTION, RESOLUTION_8_PER_MM);
    command(MOUSE_SET_SCALE11);

    return found;
}

static int register_mouse(void) {
    // The same as on Linux, since programs may keep settings by name or number
    static const cstr names[] = {
        [MOUSE_PLAIN] = "PS/2 Generic Mouse",
        [MOUSE_WHEEL] = "ImPS/2 Generic Wheel Mouse",
        [MOUSE_EXPLORER] = "ImExPS/2 Generic Explorer Mouse",
    };
    static const u16 products[] = { [MOUSE_PLAIN] = 1, [MOUSE_WHEEL] = 5, [MOUSE_EXPLORER] = 6 };

    memset(&mouse, 0, sizeof(mouse));
    mouse.name = names[type];
    mouse.phys = "isa0060/serio1/input0";
    mouse.id = (struct input_id) { BUS_I8042, 2, products[type], 0 };
    set_bit(EV_KEY, mouse.evbit);
    set_bit(EV_REL, mouse.evbit);
    set_bit(BTN_LEFT, mouse.keybit);
    set_bit(BTN_RIGHT, mouse.keybit);
    set_bit(BTN_MIDDLE, mouse.keybit);
    set_bit(REL_X, mouse.relbit);
    set_bit(REL_Y, mouse.relbit);

    if (type != MOUSE_PLAIN)
        set_bit(REL_WHEEL, mouse.relbit);

    if (type == MOUSE_EXPLORER) {
        set_bit(BTN_SIDE, mouse.keybit);
        set_bit(BTN_EXTRA, mouse.keybit);
    }

    return input_register_device(&mouse);
}

static void reconnect(struct work_struct* work) {
    enum mouse_type found = detect();

    (void)work;

    if (found == MOUSE_NONE) return;

    if (found != type) {
        __atomic_store_n(&active, false, __ATOMIC_RELEASE);
        input_unregister_device(&mouse);
        type = found;

        if (register_mouse()) return;

        __atomic_store_n(&active, true, __ATOMIC_RELEASE);
    }

    command(MOUSE_ENABLE);
}

static int ps2mouse_init(void) {
    if (!i8042_has_port(I8042_AUX)) return -ENODEV;

    init_work(&reconnect_work, reconnect);
    type = detect();

    if (type == MOUSE_NONE) return -ENODEV;

    int result = register_mouse();
    if (result) return result;

    active = true;
    result = i8042_open(I8042_AUX, mouse_byte);

    if (!result)
        result = command(MOUSE_ENABLE);
    if (result)
        input_unregister_device(&mouse);

    return result;
}

device_initcall(ps2mouse_init);

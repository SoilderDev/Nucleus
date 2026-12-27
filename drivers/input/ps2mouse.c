#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/input/input.h>
#include <nucleus/stdio.h>
#include "i8042.h"

// A mouse on the second port of the i8042 controller. It sends packets of three bytes:
// buttons and signs, then the movement in both directions.

#define MOUSE_SET_SCALE11    0xE6
#define MOUSE_SET_RESOLUTION 0xE8
#define MOUSE_GET_ID         0xF2
#define MOUSE_SET_RATE       0xF3
#define MOUSE_ENABLE         0xF4
#define MOUSE_DISABLE        0xF5
#define MOUSE_SET_DEFAULTS   0xF6

#define RESOLUTION_8_PER_MM 3
#define RATE 100                    // packets per second

#define FIRST_LEFT   0x01
#define FIRST_RIGHT  0x02
#define FIRST_MIDDLE 0x04
#define FIRST_ALWAYS 0x08           // set in the first byte, to find the start
#define FIRST_X_SIGN 0x10
#define FIRST_Y_SIGN 0x20

#define PACKET_SIZE 3

static struct input_dev mouse;
static u8 packet[PACKET_SIZE];
static u32 received = 0;

static void handle_packet(void) {
    u8 first = packet[0];

    input_report_key(&mouse, BTN_LEFT, first & FIRST_LEFT);
    input_report_key(&mouse, BTN_RIGHT, first & FIRST_RIGHT);
    input_report_key(&mouse, BTN_MIDDLE, first & FIRST_MIDDLE);

    // Up is positive for the mouse and negative for everybody else
    input_report_rel(&mouse, REL_X, packet[1] - (first & FIRST_X_SIGN ? 256 : 0));
    input_report_rel(&mouse, REL_Y, (first & FIRST_Y_SIGN ? 256 : 0) - packet[2]);
    input_sync(&mouse);
}

static void mouse_byte(u8 data, bool damaged) {
    if (damaged || (!received && !(data & FIRST_ALWAYS))) {
        received = 0;
        return;
    }

    packet[received++] = data;

    if (received == PACKET_SIZE) {
        received = 0;
        handle_packet();
    }
}

static int command(u8 code, u8 param) {
    // Only these have one
    return i8042_command(I8042_AUX, code, &param, code == MOUSE_SET_RATE || code == MOUSE_SET_RESOLUTION, NULL, 0);
}

static bool detect(void) {
    u8 id;

    return !command(MOUSE_DISABLE, 0) && !i8042_command(I8042_AUX, MOUSE_GET_ID, NULL, 0, &id, 1) &&
           !command(MOUSE_SET_DEFAULTS, 0);
}

static int ps2mouse_init(void) {
    if (!i8042_has_port(I8042_AUX) || !detect()) return -ENODEV;

    command(MOUSE_SET_RATE, RATE);
    command(MOUSE_SET_RESOLUTION, RESOLUTION_8_PER_MM);
    command(MOUSE_SET_SCALE11, 0);

    mouse.name = "PS/2 Generic Mouse";
    mouse.phys = "isa0060/serio1/input0";
    mouse.id = (struct input_id) { BUS_I8042, 2, 1, 0 };
    set_bit(EV_KEY, mouse.evbit);
    set_bit(EV_REL, mouse.evbit);
    set_bit(BTN_LEFT, mouse.keybit);
    set_bit(BTN_RIGHT, mouse.keybit);
    set_bit(BTN_MIDDLE, mouse.keybit);
    set_bit(REL_X, mouse.relbit);
    set_bit(REL_Y, mouse.relbit);

    int result = input_register_device(&mouse);
    if (result) return result;

    result = i8042_open(I8042_AUX, mouse_byte);

    if (!result)
        result = command(MOUSE_ENABLE, 0);
    if (result)
        input_unregister_device(&mouse);

    return result;
}

device_initcall(ps2mouse_init);

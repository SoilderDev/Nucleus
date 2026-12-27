# Input devices

`kernel/input/`, `drivers/input/`, `<nucleus/input/input.h>`

Drivers report events; handlers receive the events of all devices. The event types and codes are those of Linux.

| Handler | Purpose |
|---|---|
| `evdev.c` | `/dev/input/eventN` for programs, with the Linux ioctls |
| `mousedev.c` | `/dev/input/mice` and `mouseN`: all mice and tablets, and each one, as a PS/2 mouse. Option `INPUT_MOUSEDEV` |
| `kernel/tty/keyboard.c` | Typing on virtual terminals |

| Driver | Option | Devices |
|---|---|---|
| `drivers/input/ps2kbd.c` | `KEYBOARD_PS2` | A keyboard on an i8042 controller |
| `drivers/input/ps2mouse.c` | `MOUSE_PS2` | A mouse on an i8042 controller, with up to five buttons and a wheel. Touchpads of laptops act as such a mouse |
| `drivers/usb/usbkbd.c` | `USB_KBD` | [USB](usb.md) keyboards |
| `drivers/usb/usbmouse.c` | `USB_MOUSE` | USB mice, receivers of wireless ones, and tablets that report a position |

Drivers for PS/2 devices use the functions in `drivers/input/i8042.h`, because both ports share the registers of the controller.

## Reading a mouse

`/dev/input/eventN` has everything the mouse can do, as events. The simplest way is `/dev/input/mice`, which exists even before there is a mouse. Each `read` returns three bytes: buttons and signs, movement to the right, movement up. Writing the bytes `F3 C8 F3 64 F3 50` adds a fourth one for the wheel.

```sh
od -An -td1 -w3 -v /dev/input/mice
```

Nothing draws a pointer on the screen; that is the job of a program.

## Writing a driver

```c
static struct input_dev button = {
    .name = "Example button",
    .phys = "example/input0",
    .id = { .bustype = BUS_HOST },
};

static int button_init(void) {
    set_bit(EV_KEY, button.evbit);
    set_bit(KEY_POWER, button.keybit);

    return input_register_device(&button);
}

device_initcall(button_init);
```

Declare every event type and code that the device can send; others are dropped. Then report changes from any context, including interrupt handlers, and end each group with `input_sync`:

Mice use `input_report_rel` for movement, and tablets `input_report_abs`, which also needs `absinfo` with the range of values.

```c
input_report_key(&button, KEY_POWER, pressed);
input_sync(&button);
```

The core drops events that change nothing, repeats held keys if `EV_REP` is set, and calls the `event` operation of the device for output such as keyboard LEDs. `event` runs with a spinlock held.

Set `parent` to the `struct device` of the hardware if there is one. When it goes away, stop reporting and call `input_unregister_device`, which releases held keys.

A program that grabs a device with `EVIOCGRAB` gets its events alone, so typing no longer reaches the terminal.

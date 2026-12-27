#ifndef _I8042_H
#define _I8042_H

#include <nucleus/kernel.h>

// The controller for PS/2 keyboards and mice. Its two ports share the registers, so all
// drivers go through these functions.

enum i8042_port_id { I8042_KBD, I8042_AUX };

// Answers of all PS/2 devices
#define PS2_ACK    0xFA
#define PS2_RESEND 0xFE

// Called in an interrupt for each byte from the device. `damaged` means that it was not
// received properly.
typedef void (*i8042_handler)(u8 data, bool damaged);

// Whether there is such a port, not whether a device is on it. Sets up the controller
// the first time.
bool i8042_has_port(enum i8042_port_id id);

// Sends a command with parameters, and waits until each byte has been acknowledged and
// for the answer. Sleeps. The handler gets nothing in the meantime.
int i8042_command(enum i8042_port_id id, u8 command, const u8* params, int nr_params, u8* answer, int nr_answer);

// Lets interrupts begin
int i8042_open(enum i8042_port_id id, i8042_handler handler);

// Sends one byte without waiting for the answer. Can be called anywhere.
void i8042_write(enum i8042_port_id id, u8 data);

#endif // _I8042_H

#ifndef _SERIAL_H
#define _SERIAL_H

#include <nucleus/kernel.h>

void serial_init(void);
void serial_write(cstr buf, usize count);

// Stops the output above, as a driver takes over the port. Returns whether the
// boot log went there.
bool serial_hand_over(void);

#endif // _SERIAL_H

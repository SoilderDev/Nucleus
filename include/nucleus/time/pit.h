#ifndef _PIT_H
#define _PIT_H

#include <nucleus/kernel.h>

#define PIT_FREQUENCY 1193182

void pit_init(u32 hz);
void pit_wait_us(u64 us);

#endif // _PIT_H

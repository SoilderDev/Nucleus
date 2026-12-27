#ifndef _TIME_INTERNAL_H
#define _TIME_INTERNAL_H

#include <nucleus/kernel.h>

// Called by CPU 0 on every tick
void timekeeping_tick(u64 ticks);
void run_timers(void);

#endif // _TIME_INTERNAL_H

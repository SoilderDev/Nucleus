#ifndef _INIT_H
#define _INIT_H

#include <nucleus/kernel.h>

// Functions that run once during boot, after the device core is ready and before
// the first program starts. The levels run in this order, so that a driver finds
// the framework it registers with.
typedef int (*initcall_t)(void);

struct initcall {
    initcall_t fn;
    cstr name;
};

#define __initcall(level, fn)                                               \
    static const struct initcall initcall_##fn                              \
        __attribute__((used, section(".initmods." #level), aligned(8))) = { fn, #fn }

#define subsys_initcall(fn) __initcall(1, fn)   // frameworks
#define fs_initcall(fn)     __initcall(2, fn)   // file systems, protocols
#define device_initcall(fn) __initcall(3, fn)   // drivers
#define late_initcall(fn)   __initcall(4, fn)   // what depends on drivers

void do_initcalls(void);

#endif // _INIT_H

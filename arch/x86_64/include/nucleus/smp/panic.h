#ifndef _PANIC_H
#define _PANIC_H

#include <nucleus/kernel.h>

__attribute__((noreturn)) void kernel_panic(cstr fmt, ...);

#endif // _PANIC_H

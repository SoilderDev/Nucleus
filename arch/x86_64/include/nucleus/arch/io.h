#ifndef _IO_H
#define _IO_H

#include <nucleus/kernel.h>

void outb(u16 port, u8 value);
u8   inb (u16 port);
void outw(u16 port, u16 value);
u16  inw (u16 port);
void outl(u16 port, u32 value);
u32  inl (u16 port);

// Many 16-bit values at once, which is much faster in a virtual machine
static inline void insw(u16 port, void* buf, usize count) {
    __asm__ volatile("rep insw" : "+D"(buf), "+c"(count) : "d"(port) : "memory");
}

static inline void outsw(u16 port, const void* buf, usize count) {
    __asm__ volatile("rep outsw" : "+S"(buf), "+c"(count) : "d"(port) : "memory");
}

void io_hlt_loop();
void io_enable_interrupts();
void io_disable_interrupts();

#define _IO_UNUSED_PORT 0x80
static inline void io_iowait() {
    outb(_IO_UNUSED_PORT, 0);
}

#endif // _IO_H
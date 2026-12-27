#include <nucleus/arch/io.h>
#include <nucleus/kernel.h>

void e9_putc(char c)
{
    outb(0xE9, c);
}

void e9_write(cstr buf, usize count) {
    for (int i = 0; i < (int)count; i++) {
        outb(0xE9, buf[i]);
    }
}

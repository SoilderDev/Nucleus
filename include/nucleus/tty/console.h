#ifndef _CONSOLE_H
#define _CONSOLE_H

#include <nucleus/tty/tty.h>

// Where kernel messages appear, and what /dev/console is. console=NAME on the
// command line chooses, for example ttyS0 or tty0. It can be given several
// times; the last one becomes /dev/console. Without it, the first of these that
// exists is used: tty0 (the screen), ttyS0, and the debug output.
struct console {
    char name[16];
    u32 index;
    struct tty_driver* driver;
    // In any context. Lines end with \n alone.
    void (*write)(struct console* con, cstr text, usize length);
    // The terminal, if it is not simply number `index` of the driver
    struct tty_struct* (*device)(struct console* con);
    // Shows everything at once after a panic
    void (*flush)(struct console* con);
    int priority;                   // the lowest one wins without console=
    u64 first_seq;                  // it has shown the messages before this one already
    bool active;
    struct list_head node;
};

void register_console(struct console* con);
void consoles_show(struct seq_file* m);
int consoles_list(char* buf);       // for /sys/class/tty/console/active

// Shows what is still hidden. For kernel_panic().
void console_flush_on_panic(void);

#endif // _CONSOLE_H

#include <nucleus/kernel.h>
#include <nucleus/stdio.h>
#include <nucleus/arch/arch.h>
#include <nucleus/arch/cpu.h>
#include <nucleus/arch/io.h>
#include <nucleus/smp/smp.h>
#include <nucleus/smp/panic.h>
#include <nucleus/tty/console.h>

static bool panicking = false;
static char panic_buffer[512];

void kernel_panic(cstr fmt, ...) {
    io_disable_interrupts();

    if (__atomic_exchange_n(&panicking, true, __ATOMIC_SEQ_CST))
        cpu_halt_forever();

    smp_stop_others();

    va_list args;
    va_start(args, fmt);
    int length = kvprintf(panic_buffer, sizeof(panic_buffer), fmt, args);
    va_end(args);

    // pr_emerg() messages end with a newline like all others
    if (length > 0 && panic_buffer[length - 1] == '\n')
        panic_buffer[length - 1] = '\0';

    // Not pr_emerg(), which ends up here
    printk(LOG_EMERG, "kernel panic: %s\n", panic_buffer);
    console_flush_on_panic();

    cpu_halt_forever();
}

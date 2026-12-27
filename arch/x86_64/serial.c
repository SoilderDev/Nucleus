#include <nucleus/kernel.h>
#include <nucleus/arch/io.h>
#include <nucleus/arch/serial.h>

#define COM1 0x3F8

#define UART_DATA    0
#define UART_IER     1
#define UART_FCR     2
#define UART_LCR     3
#define UART_MCR     4
#define UART_LSR     5

#define LCR_8N1      0x03
#define LCR_DLAB     0x80
#define MCR_READY    0x0F
#define MCR_LOOPBACK 0x1E
#define LSR_TX_EMPTY 0x20

#define TX_SPINS 100000

static bool present = false;

void serial_init(void) {
    outb(COM1 + UART_IER, 0x00);
    outb(COM1 + UART_LCR, LCR_DLAB);
    outb(COM1 + UART_DATA, 1); // divisor 1: 115200 baud
    outb(COM1 + UART_IER, 0);
    outb(COM1 + UART_LCR, LCR_8N1);
    outb(COM1 + UART_FCR, 0xC7);

    // Check that a byte sent in loopback mode comes back
    outb(COM1 + UART_MCR, MCR_LOOPBACK);
    outb(COM1 + UART_DATA, 0xAE);

    for (int i = 0; i < 1000 && !present; i++) {
        present = inb(COM1 + UART_DATA) == 0xAE;
        io_iowait();
    }

    outb(COM1 + UART_MCR, MCR_READY);
}

static void serial_putc(char c) {
    for (int i = 0; i < TX_SPINS; i++) {
        if (inb(COM1 + UART_LSR) & LSR_TX_EMPTY) {
            outb(COM1 + UART_DATA, c);
            return;
        }
    }
}

bool serial_hand_over(void) {
    bool used = present;

    present = false;

    return used;
}

void serial_write(cstr buf, usize count) {
    if (!present) return;

    for (usize i = 0; i < count; i++) {
        if (buf[i] == '\n')
            serial_putc('\r');

        serial_putc(buf[i]);
    }
}

#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/arch/io.h>
#include <nucleus/arch/serial.h>
#include <nucleus/irq/irq.h>
#include <nucleus/tty/console.h>

// The four serial ports of a PC, which have an 8250 or one of its successors

#define PORTS     4
#define RING_SIZE 4096
#define FIFO_SIZE 16

#define UART_DATA 0
#define UART_IER  1
#define UART_IIR  2                 // FIFO control when written
#define UART_LCR  3
#define UART_MCR  4
#define UART_LSR  5
#define UART_MSR  6

#define IER_RX 0x01
#define IER_TX 0x02
#define IIR_NONE 0x01
#define FCR_ENABLE 0x07
#define LCR_WORD8  0x03
#define LCR_STOP2  0x04
#define LCR_PARITY 0x08
#define LCR_EVEN   0x10
#define LCR_BREAK  0x40
#define LCR_DLAB   0x80
#define MCR_DTR    0x01
#define MCR_RTS    0x02
#define MCR_OUT2   0x08             // lets interrupts through
#define MCR_LOOP   0x10
#define LSR_DATA     0x01
#define LSR_TX_READY 0x20
#define LSR_TX_EMPTY 0x40
#define MSR_CTS 0x10
#define MSR_DSR 0x20
#define MSR_CAR 0x80

#define BASE_BAUD 115200
#define TX_SPINS  100000

struct port {
    u16 base;
    u8 irq;
    bool present;
    spinlock_t lock;
    struct tty_struct* tty;         // while it is open
    u8 ier, lcr, mcr;
    u8 ring[RING_SIZE];
    u32 head, tail;
};

static struct port ports[PORTS] = {
    { .base = 0x3F8, .irq = 4 }, { .base = 0x2F8, .irq = 3 }, { .base = 0x3E8, .irq = 4 }, { .base = 0x2E8, .irq = 3 },
};

static u64 lock_port(struct port* port) {
    if (panic_in_progress)
        lock_release(&port->lock);

    return lock_acquire_irqsave(&port->lock);
}

static void set_ier(struct port* port, u8 value) {
    if (port->ier != value)
        outb(port->base + UART_IER, port->ier = value);
}

// Moves bytes from the ring to the device. The caller holds the lock.
static void transmit(struct port* port) {
    bool stopped = port->tty && port->tty->stopped;

    if (!stopped && (inb(port->base + UART_LSR) & LSR_TX_READY)) {
        for (int i = 0; i < FIFO_SIZE && port->tail != port->head; i++)
            outb(port->base + UART_DATA, port->ring[port->tail++ % RING_SIZE]);
    }

    // The interrupt says when there is room again
    bool more = !stopped && port->tail != port->head;

    set_ier(port, more ? port->ier | IER_TX : port->ier & ~IER_TX);
}

static usize serial_tty_write(struct tty_struct* tty, const u8* buf, usize count) {
    struct port* port = tty->driver_data;
    u64 flags = lock_port(port);
    usize done = 0;

    while (done < count && port->head - port->tail < RING_SIZE)
        port->ring[port->head++ % RING_SIZE] = buf[done++];

    transmit(port);
    lock_release_irqrestore(&port->lock, flags);

    return done;
}

static usize serial_write_room(struct tty_struct* tty) {
    struct port* port = tty->driver_data;

    return RING_SIZE - (__atomic_load_n(&port->head, __ATOMIC_ACQUIRE) - __atomic_load_n(&port->tail, __ATOMIC_ACQUIRE));
}

static usize serial_chars_in_buffer(struct tty_struct* tty) {
    return RING_SIZE - serial_write_room(tty);
}

static void serial_flush_buffer(struct tty_struct* tty) {
    struct port* port = tty->driver_data;
    u64 flags = lock_port(port);

    port->tail = port->head;
    lock_release_irqrestore(&port->lock, flags);
}

static void serial_start(struct tty_struct* tty) {
    struct port* port = tty->driver_data;
    u64 flags = lock_port(port);

    transmit(port);
    lock_release_irqrestore(&port->lock, flags);
}

static void serial_set_termios(struct tty_struct* tty, const struct termios2* old) {
    (void)old;

    struct port* port = tty->driver_data;
    u32 cflag = tty->termios.c_cflag;
    u32 speed = tty->termios.c_ospeed;
    u32 divisor = speed ? BASE_BAUD / speed : 0;
    u8 lcr = (cflag & CSIZE) >> 4;

    if (divisor < 1 || divisor > 0xFFFF)
        divisor = 1;
    if (cflag & CSTOPB)
        lcr |= LCR_STOP2;
    if (cflag & PARENB)
        lcr |= LCR_PARITY | (cflag & PARODD ? 0 : LCR_EVEN);

    u64 flags = lock_port(port);

    port->lcr = lcr;
    outb(port->base + UART_LCR, lcr | LCR_DLAB);
    outb(port->base + UART_DATA, divisor);
    outb(port->base + UART_IER, divisor >> 8);
    outb(port->base + UART_LCR, lcr);

    // A speed of 0 hangs up
    port->mcr = MCR_OUT2 | (speed ? MCR_DTR | MCR_RTS : 0);
    outb(port->base + UART_MCR, port->mcr);
    lock_release_irqrestore(&port->lock, flags);
}

static int serial_tiocmget(struct tty_struct* tty) {
    struct port* port = tty->driver_data;
    u8 status = inb(port->base + UART_MSR);

    return (port->mcr & MCR_DTR ? TIOCM_DTR : 0) | (port->mcr & MCR_RTS ? TIOCM_RTS : 0) |
           (status & MSR_CTS ? TIOCM_CTS : 0) | (status & MSR_DSR ? TIOCM_DSR : 0) |
           (status & MSR_CAR ? TIOCM_CAR : 0);
}

static int serial_tiocmset(struct tty_struct* tty, u32 set, u32 clear) {
    struct port* port = tty->driver_data;
    u8 on = (set & TIOCM_DTR ? MCR_DTR : 0) | (set & TIOCM_RTS ? MCR_RTS : 0);
    u8 off = (clear & TIOCM_DTR ? MCR_DTR : 0) | (clear & TIOCM_RTS ? MCR_RTS : 0);
    u64 flags = lock_port(port);

    port->mcr = (port->mcr & ~off) | on;
    outb(port->base + UART_MCR, port->mcr);
    lock_release_irqrestore(&port->lock, flags);

    return 0;
}

static void serial_send_break(struct tty_struct* tty, bool on) {
    struct port* port = tty->driver_data;
    u64 flags = lock_port(port);

    outb(port->base + UART_LCR, port->lcr | (on ? LCR_BREAK : 0));
    lock_release_irqrestore(&port->lock, flags);
}

static int serial_open(struct tty_struct* tty) {
    struct port* port = &ports[tty->index];

    if (!port->present) return -EIO;
    if (tty->open_count) return 0;

    tty->driver_data = port;
    serial_set_termios(tty, NULL);

    u64 flags = lock_port(port);

    port->tty = tty;
    set_ier(port, port->ier | IER_RX);
    lock_release_irqrestore(&port->lock, flags);

    return 0;
}

static void serial_close(struct tty_struct* tty) {
    struct port* port = tty->driver_data;
    u64 flags = lock_port(port);

    // What is in the ring is still sent
    set_ier(port, port->ier & ~IER_RX);
    port->tty = NULL;
    lock_release_irqrestore(&port->lock, flags);
}

static void serial_interrupt(interrupt_frame_t* frame, void* ctx) {
    (void)frame;

    struct port* port = ctx;
    bool wake = false;

    // Another port may share the line
    while (!(inb(port->base + UART_IIR) & IIR_NONE)) {
        u8 received[FIFO_SIZE * 2];
        usize count = 0;
        u64 flags = lock_port(port);
        struct tty_struct* tty = port->tty;

        while (count < sizeof(received) && (inb(port->base + UART_LSR) & LSR_DATA))
            received[count++] = inb(port->base + UART_DATA);

        inb(port->base + UART_MSR);
        transmit(port);
        wake = port->head - port->tail < RING_SIZE / 2;
        lock_release_irqrestore(&port->lock, flags);

        // Without the lock, as echo comes back to serial_tty_write(). Terminals
        // of this driver are never freed.
        if (tty && count)
            tty_receive(tty, received, count);
        if (tty && wake)
            tty_wakeup(tty);
    }
}

static const struct tty_operations serial_ops = {
    .open = serial_open,
    .close = serial_close,
    .write = serial_tty_write,
    .write_room = serial_write_room,
    .chars_in_buffer = serial_chars_in_buffer,
    .flush_buffer = serial_flush_buffer,
    .start = serial_start,
    .set_termios = serial_set_termios,
    .tiocmget = serial_tiocmget,
    .tiocmset = serial_tiocmset,
    .send_break = serial_send_break,
};

static struct tty_driver serial_driver = {
    .name = "ttyS",
    .driver_name = "serial",
    .major = TTY_MAJOR,
    .first_minor = 64,
    .count = PORTS,
    .ops = &serial_ops,
};

// Kernel messages do not wait for interrupts
static void serial_console_write(struct console* con, cstr text, usize length) {
    struct port* port = &ports[con->index];
    u64 flags = lock_port(port);

    for (usize i = 0; i < length; i++) {
        for (int part = text[i] == '\n' ? 0 : 1; part < 2; part++) {
            for (int spin = 0; spin < TX_SPINS && !(inb(port->base + UART_LSR) & LSR_TX_READY); spin++) { }

            outb(port->base + UART_DATA, part ? text[i] : '\r');
        }
    }

    lock_release_irqrestore(&port->lock, flags);
}

// Sends a byte in a circle. The first port has been set up during boot already.
static bool probe(struct port* port) {
    outb(port->base + UART_IER, 0);
    outb(port->base + UART_LCR, LCR_WORD8);
    outb(port->base + UART_IIR, FCR_ENABLE);
    outb(port->base + UART_MCR, MCR_LOOP);
    outb(port->base + UART_DATA, 0xAE);

    bool found = false;

    for (int i = 0; i < 1000 && !found; i++) {
        found = (inb(port->base + UART_LSR) & LSR_DATA) && inb(port->base + UART_DATA) == 0xAE;
        io_iowait();
    }

    port->mcr = MCR_DTR | MCR_RTS | MCR_OUT2;
    port->lcr = LCR_WORD8;
    outb(port->base + UART_MCR, found ? port->mcr : 0);

    return found;
}

static int serial_init_ports(void) {
    static struct console consoles[PORTS];
    u64 shown = serial_hand_over() ? log_next_seq() : 0;

    serial_driver.init_termios = tty_std_termios;
    serial_driver.init_termios.c_cflag = B115200 | CS8 | CREAD | HUPCL | CLOCAL;
    serial_driver.init_termios.c_ispeed = serial_driver.init_termios.c_ospeed = BASE_BAUD;

    int result = tty_register_driver(&serial_driver);
    if (result < 0) return result;

    for (int i = 0; i < PORTS; i++) {
        struct port* port = &ports[i];

        port->present = probe(port);
        if (!port->present) continue;

        pr_info("serial: ttyS%d at 0x%x, irq %d\n", i, port->base, port->irq);

        struct console* con = &consoles[i];

        snprintf(con->name, sizeof(con->name), "ttyS%d", i);

        if (!irq_register(port->irq, serial_interrupt, port, consoles[i].name))
            pr_err("serial: no interrupt for ttyS%d\n", i);

        tty_register_device(&serial_driver, i);

        con->index = i;
        con->driver = &serial_driver;
        con->write = serial_console_write;
        con->priority = 10 + i;
        con->first_seq = i == 0 ? shown : 0;
        register_console(con);
    }

    return 0;
}

device_initcall(serial_init_ports);

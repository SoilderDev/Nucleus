#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/stdio.h>
#include <nucleus/arch/io.h>
#include <nucleus/irq/irq.h>
#include <nucleus/proc/sched.h>
#include <nucleus/time/timer.h>
#include "i8042.h"

// The i8042 controller. The first port has the keyboard, whose codes it translates to
// those of the first PC keyboard. The second one, if there is one, has the mouse.

#define DATA_PORT   0x60
#define STATUS_PORT 0x64            // command port when written

#define STATUS_OUTPUT_FULL 0x01
#define STATUS_INPUT_FULL  0x02
#define STATUS_MOUSE       0x20     // the byte comes from the second port
#define STATUS_TIMEOUT     0x40
#define STATUS_PARITY      0x80

#define CTL_READ_CONFIG   0x20
#define CTL_WRITE_CONFIG  0x60
#define CTL_DISABLE_MOUSE 0xA7
#define CTL_ENABLE_MOUSE  0xA8
#define CTL_DISABLE_KBD   0xAD
#define CTL_ENABLE_KBD    0xAE
#define CTL_WRITE_MOUSE   0xD4

#define CONFIG_KBD_IRQ     0x01
#define CONFIG_MOUSE_IRQ   0x02
#define CONFIG_KBD_OFF     0x10
#define CONFIG_MOUSE_OFF   0x20
#define CONFIG_TRANSLATE   0x40

#define SPINS       50000           // of about a microsecond
#define ACK_TIME    200             // ms
#define ANSWER_TIME 500
#define MAX_RETRY   3
#define MAX_ANSWER  16

struct i8042_port {
    u8 irq, irq_bit;
    bool present;
    i8042_handler handler;

    // While a command waits, bytes go here
    bool waiting;
    u8 answer[MAX_ANSWER];
    u32 head, tail;
};

static struct i8042_port ports[] = {
    [I8042_KBD] = { .irq = 1, .irq_bit = CONFIG_KBD_IRQ },
    [I8042_AUX] = { .irq = 12, .irq_bit = CONFIG_MOUSE_IRQ },
};

static spinlock_t i8042_lock;           // the registers, and everything above
static spinlock_t receive_lock;        // taken first; keeps bytes in order between CPUs
static mutex_t command_mutex = MUTEX_INIT;
static bool ready = false;
static u8 config;

static void wait_input_empty(void) {
    for (int i = 0; i < SPINS && (inb(STATUS_PORT) & STATUS_INPUT_FULL); i++)
        io_iowait();
}

static int read_data(void) {
    for (int i = 0; i < SPINS; i++) {
        if (inb(STATUS_PORT) & STATUS_OUTPUT_FULL) return inb(DATA_PORT);

        io_iowait();
    }

    return -1;
}

static void send_control(u8 command) {
    wait_input_empty();
    outb(STATUS_PORT, command);
}

static void send_data(u8 data) {
    wait_input_empty();
    outb(DATA_PORT, data);
}

static void write_config(void) {
    send_control(CTL_WRITE_CONFIG);
    send_data(config);
}

static int read_config(void) {
    send_control(CTL_READ_CONFIG);

    return read_data();
}

// The clock line of the second port follows these commands if it exists
static bool detect_mouse_port(void) {
    send_control(CTL_ENABLE_MOUSE);
    int on = read_config();

    send_control(CTL_DISABLE_MOUSE);
    int off = read_config();

    return on >= 0 && off >= 0 && !(on & CONFIG_MOUSE_OFF) && (off & CONFIG_MOUSE_OFF);
}

static void set_up(void) {
    // Without a controller, the ports read as FF
    if (inb(STATUS_PORT) == 0xFF) return;

    send_control(CTL_DISABLE_KBD);
    send_control(CTL_DISABLE_MOUSE);

    for (int i = 0; i < 32 && (inb(STATUS_PORT) & STATUS_OUTPUT_FULL); i++)
        inb(DATA_PORT);

    int value = read_config();
    if (value < 0) return;

    ports[I8042_KBD].present = true;
    ports[I8042_AUX].present = detect_mouse_port();

    config = (value & ~(CONFIG_KBD_IRQ | CONFIG_MOUSE_IRQ | CONFIG_KBD_OFF)) | CONFIG_TRANSLATE | CONFIG_MOUSE_OFF;
    write_config();
    send_control(CTL_ENABLE_KBD);
}

bool i8042_has_port(enum i8042_port_id id) {
    mutex_lock(&command_mutex);

    if (!ready)
        set_up();

    ready = true;
    mutex_unlock(&command_mutex);

    return ports[id].present;
}

// Takes one byte from the controller. Returns whether there was one.
static bool receive_byte(void) {
    u64 flags = lock_acquire_irqsave(&receive_lock);

    lock_acquire(&i8042_lock);

    u8 status = inb(STATUS_PORT);

    if (!(status & STATUS_OUTPUT_FULL)) {
        lock_release(&i8042_lock);
        lock_release_irqrestore(&receive_lock, flags);
        return false;
    }

    struct i8042_port* port = &ports[status & STATUS_MOUSE ? I8042_AUX : I8042_KBD];
    i8042_handler handler = port->handler;
    u8 data = inb(DATA_PORT);

    if (port->waiting) {
        if (port->head - port->tail < MAX_ANSWER)
            port->answer[port->head++ % MAX_ANSWER] = data;

        handler = NULL;
    }

    lock_release(&i8042_lock);

    if (handler)
        handler(data, status & (STATUS_TIMEOUT | STATUS_PARITY));

    lock_release_irqrestore(&receive_lock, flags);

    return true;
}

static void i8042_interrupt(interrupt_frame_t* frame, void* ctx) {
    (void)frame;
    (void)ctx;

    while (receive_byte()) { }
}

static void write_locked(enum i8042_port_id id, u8 data) {
    if (id == I8042_AUX)
        send_control(CTL_WRITE_MOUSE);

    send_data(data);
}

void i8042_write(enum i8042_port_id id, u8 data) {
    u64 flags = lock_acquire_irqsave(&i8042_lock);

    write_locked(id, data);
    lock_release_irqrestore(&i8042_lock, flags);
}

// Waits for a byte during a command, without needing interrupts
static int next_answer(struct i8042_port* port, u32 ms) {
    for (u32 waited = 0; waited <= ms; waited++) {
        int data = -ETIMEDOUT;

        while (receive_byte()) { }

        u64 flags = lock_acquire_irqsave(&i8042_lock);

        if (port->head != port->tail)
            data = port->answer[port->tail++ % MAX_ANSWER];

        lock_release_irqrestore(&i8042_lock, flags);

        if (data >= 0) return data;

        timer_sleep_ms(1);
    }

    return -ETIMEDOUT;
}

static int send_and_wait(enum i8042_port_id id, u8 byte) {
    struct i8042_port* port = &ports[id];

    for (int tries = 0; tries < MAX_RETRY; tries++) {
        u64 flags = lock_acquire_irqsave(&i8042_lock);

        port->tail = port->head;
        write_locked(id, byte);
        lock_release_irqrestore(&i8042_lock, flags);

        int answer;

        // Something may be pressed or moved right now, so skip what comes before
        do {
            answer = next_answer(port, ACK_TIME);
        } while (answer >= 0 && answer != PS2_ACK && answer != PS2_RESEND);

        if (answer == PS2_ACK) return 0;
        if (answer < 0) return answer;
    }

    return -EIO;
}

int i8042_command(enum i8042_port_id id, u8 command, const u8* params, int nr_params, u8* answer, int nr_answer) {
    struct i8042_port* port = &ports[id];

    if (!port->present) return -ENODEV;

    mutex_lock(&command_mutex);

    u64 flags = lock_acquire_irqsave(&i8042_lock);

    port->waiting = true;

    if (id == I8042_AUX && (config & CONFIG_MOUSE_OFF)) {
        config &= ~CONFIG_MOUSE_OFF;
        send_control(CTL_ENABLE_MOUSE);
        write_config();
    }

    lock_release_irqrestore(&i8042_lock, flags);

    int result = send_and_wait(id, command);

    for (int i = 0; i < nr_params && !result; i++)
        result = send_and_wait(id, params[i]);

    for (int i = 0; i < nr_answer && !result; i++) {
        int data = next_answer(port, ANSWER_TIME);

        if (data < 0)
            result = data;
        else
            answer[i] = data;
    }

    flags = lock_acquire_irqsave(&i8042_lock);
    port->waiting = false;
    lock_release_irqrestore(&i8042_lock, flags);
    mutex_unlock(&command_mutex);

    return result;
}

int i8042_open(enum i8042_port_id id, i8042_handler handler) {
    struct i8042_port* port = &ports[id];

    if (!irq_register(port->irq, i8042_interrupt, NULL, "i8042")) return -EIO;

    u64 flags = lock_acquire_irqsave(&i8042_lock);

    port->handler = handler;
    config |= port->irq_bit;
    write_config();
    lock_release_irqrestore(&i8042_lock, flags);

    // The interrupt of a byte that was already waiting may be over
    while (receive_byte()) { }

    return 0;
}

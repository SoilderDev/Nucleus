#include <nucleus/kernel.h>
#include <nucleus/arch/arch.h>
#include <nucleus/arch/io.h>
#include <nucleus/irq/pic.h>
#include <nucleus/util/spinlock.h>

#define PIC1_CMD  0x20
#define PIC1_DATA 0x21
#define PIC2_CMD  0xA0
#define PIC2_DATA 0xA1
#define PIC_EOI   0x20
#define PIC_READ_ISR 0x0B

static spinlock_t pic_lock = SPINLOCK_INIT;

static void pic_write(u16 port, u8 value) {
    outb(port, value);
    io_iowait();
}

void pic_init(void) {
    pic_write(PIC1_CMD, 0x11);
    pic_write(PIC2_CMD, 0x11);
    pic_write(PIC1_DATA, 0x20);
    pic_write(PIC2_DATA, 0x28);
    pic_write(PIC1_DATA, 0x04);
    pic_write(PIC2_DATA, 0x02);
    pic_write(PIC1_DATA, 0x01);
    pic_write(PIC2_DATA, 0x01);
    pic_write(PIC1_DATA, 0xFF);
    pic_write(PIC2_DATA, 0xFF);
}

static void pic_set_mask(u8 irq, bool masked) {
    u16 port = irq < 8 ? PIC1_DATA : PIC2_DATA;
    u8 bit = 1 << (irq & 7);
    u8 value = inb(port);

    outb(port, masked ? (value | bit) : (value & ~bit));
}

void pic_mask(u8 irq) {
    if (irq >= 16) return;

    u64 flags = lock_acquire_irqsave(&pic_lock);
    pic_set_mask(irq, true);
    lock_release_irqrestore(&pic_lock, flags);
}

void pic_unmask(u8 irq) {
    if (irq >= 16) return;

    u64 flags = lock_acquire_irqsave(&pic_lock);

    pic_set_mask(irq, false);

    if (irq >= 8)
        pic_set_mask(2, false);

    lock_release_irqrestore(&pic_lock, flags);
}

void pic_eoi(u8 irq) {
    if (irq >= 8)
        outb(PIC2_CMD, PIC_EOI);

    outb(PIC1_CMD, PIC_EOI);
}

bool pic_in_service(u8 irq) {
    u16 port = irq < 8 ? PIC1_CMD : PIC2_CMD;

    outb(port, PIC_READ_ISR);

    return inb(port) & (1 << (irq & 7));
}

#include <nucleus/kernel.h>
#include <nucleus/arch/arch.h>
#include <nucleus/acpi/acpi.h>
#include <nucleus/irq/apic.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/util/spinlock.h>

#define IOAPIC_REG_VERSION 0x01
#define IOAPIC_REG_REDIR   0x10
#define IOAPIC_MASKED      (1 << 16)
#define IOAPIC_LEVEL       (1 << 15)
#define IOAPIC_ACTIVE_LOW  (1 << 13)

typedef struct {
    volatile u32* mmio;
    u32 gsi_base;
    u32 count;
} ioapic_t;

static ioapic_t ioapics[ACPI_MAX_IOAPICS];
static usize ioapic_total = 0;
static spinlock_t ioapic_lock = SPINLOCK_INIT;

static u32 ioapic_read(ioapic_t* io, u32 reg) {
    io->mmio[0] = reg;
    return io->mmio[4];
}

static void ioapic_write(ioapic_t* io, u32 reg, u32 value) {
    io->mmio[0] = reg;
    io->mmio[4] = value;
}

static ioapic_t* ioapic_for(u32 gsi) {
    for (usize i = 0; i < ioapic_total; i++) {
        if (gsi >= ioapics[i].gsi_base && gsi - ioapics[i].gsi_base < ioapics[i].count)
            return &ioapics[i];
    }

    return NULL;
}

bool ioapic_init(void) {
    const acpi_madt_info_t* madt = acpi_get_madt_info();

    for (usize i = 0; i < madt->ioapic_count; i++) {
        ioapic_t* io = &ioapics[ioapic_total];

        io->mmio = ioremap(madt->ioapics[i].address, 4096);
        if (!io->mmio) continue;

        io->gsi_base = madt->ioapics[i].gsi_base;
        io->count = ((ioapic_read(io, IOAPIC_REG_VERSION) >> 16) & 0xFF) + 1;

        for (u32 pin = 0; pin < io->count; pin++) {
            ioapic_write(io, IOAPIC_REG_REDIR + pin * 2, IOAPIC_MASKED);
            ioapic_write(io, IOAPIC_REG_REDIR + pin * 2 + 1, 0);
        }

        ioapic_total++;
    }

    return ioapic_total != 0;
}

bool ioapic_route(u32 gsi, u8 vector, u16 flags, u32 apic_id) {
    ioapic_t* io = ioapic_for(gsi);
    if (!io) return false;

    u32 low = vector;

    if ((flags & 0x3) == 0x3)
        low |= IOAPIC_ACTIVE_LOW;

    if ((flags & 0xC) == 0xC)
        low |= IOAPIC_LEVEL;

    u32 reg = IOAPIC_REG_REDIR + (gsi - io->gsi_base) * 2;
    u64 irq_flags = lock_acquire_irqsave(&ioapic_lock);

    ioapic_write(io, reg, IOAPIC_MASKED);
    ioapic_write(io, reg + 1, apic_id << 24);
    ioapic_write(io, reg, low);

    lock_release_irqrestore(&ioapic_lock, irq_flags);

    return true;
}

bool ioapic_has(u32 gsi) {
    return ioapic_for(gsi) != NULL;
}

void ioapic_mask(u32 gsi) {
    ioapic_t* io = ioapic_for(gsi);
    if (!io) return;

    u32 reg = IOAPIC_REG_REDIR + (gsi - io->gsi_base) * 2;
    u64 flags = lock_acquire_irqsave(&ioapic_lock);

    ioapic_write(io, reg, ioapic_read(io, reg) | IOAPIC_MASKED);

    lock_release_irqrestore(&ioapic_lock, flags);
}


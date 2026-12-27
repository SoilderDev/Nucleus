#include <nucleus/kernel.h>
#include <nucleus/stdio.h>
#include <nucleus/arch/arch.h>
#include <nucleus/arch/cpu.h>
#include <nucleus/arch/io.h>
#include <nucleus/arch/isr.h>
#include <nucleus/acpi/acpi.h>
#include <nucleus/irq/apic.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/time/pit.h>
#include <nucleus/smp/smp.h>

#define APIC_BASE_X2APIC (1 << 10)
#define APIC_BASE_ENABLE (1 << 11)
#define X2APIC_MSR_BASE  0x800
#define X2APIC_MSR_ICR   0x830

#define LAPIC_ID          0x020
#define LAPIC_TPR         0x080
#define LAPIC_EOI         0x0B0
#define LAPIC_SVR         0x0F0
#define LAPIC_ICR_LOW     0x300
#define LAPIC_ICR_HIGH    0x310
#define LAPIC_LVT_TIMER   0x320
#define LAPIC_LVT_LINT0   0x350
#define LAPIC_LVT_LINT1   0x360
#define LAPIC_LVT_ERROR   0x370
#define LAPIC_TIMER_INIT  0x380
#define LAPIC_TIMER_COUNT 0x390
#define LAPIC_TIMER_DIV   0x3E0

#define LVT_MASKED    (1 << 16)
#define LVT_PERIODIC  (1 << 17)
#define DELIVERY_NMI  (4 << 8)
#define ICR_PENDING   (1 << 12)
#define ICR_ASSERT    (1 << 14)

#define CALIBRATE_US 10000

static volatile u8* lapic_mmio = NULL;
static bool x2apic = false;

static u32 lapic_read(u32 reg) {
    if (x2apic)
        return cpu_rdmsr(X2APIC_MSR_BASE + (reg >> 4));

    return *(volatile u32*)(lapic_mmio + reg);
}

static void lapic_write(u32 reg, u32 value) {
    if (x2apic)
        cpu_wrmsr(X2APIC_MSR_BASE + (reg >> 4), value);
    else
        *(volatile u32*)(lapic_mmio + reg) = value;
}

bool lapic_setup(void) {
    x2apic = cpu_rdmsr(MSR_APIC_BASE) & APIC_BASE_X2APIC;

    if (x2apic) return true;

    lapic_mmio = ioremap(acpi_get_madt_info()->lapic_address, 4096);

    return lapic_mmio != NULL;
}

void lapic_init_cpu(void) {
    cpu_wrmsr(MSR_APIC_BASE, cpu_rdmsr(MSR_APIC_BASE) | APIC_BASE_ENABLE);

    if (x2apic)
        cpu_wrmsr(MSR_APIC_BASE, cpu_rdmsr(MSR_APIC_BASE) | APIC_BASE_X2APIC);

    lapic_write(LAPIC_TPR, 0);
    lapic_write(LAPIC_LVT_TIMER, LVT_MASKED);
    lapic_write(LAPIC_LVT_LINT0, LVT_MASKED);
    lapic_write(LAPIC_LVT_LINT1, DELIVERY_NMI);
    lapic_write(LAPIC_LVT_ERROR, LVT_MASKED);
    lapic_write(LAPIC_SVR, 0x100 | VECTOR_SPURIOUS);
}

u32 lapic_id(void) {
    u32 id = lapic_read(LAPIC_ID);

    return x2apic ? id : id >> 24;
}

void lapic_eoi(void) {
    lapic_write(LAPIC_EOI, 0);
}

static void lapic_icr(u32 apic_id, u32 command) {
    bool enabled = cpu_interrupts_enabled();
    io_disable_interrupts();

    if (x2apic) {
        cpu_mfence();
        cpu_wrmsr(X2APIC_MSR_ICR, ((u64)apic_id << 32) | command);
    } else {
        while (lapic_read(LAPIC_ICR_LOW) & ICR_PENDING)
            cpu_pause();

        lapic_write(LAPIC_ICR_HIGH, apic_id << 24);
        lapic_write(LAPIC_ICR_LOW, command);
    }

    if (enabled)
        io_enable_interrupts();
}

void lapic_send_ipi(u32 apic_id, u8 vector) {
    lapic_icr(apic_id, ICR_ASSERT | vector);
}

void lapic_send_nmi(u32 apic_id) {
    lapic_icr(apic_id, ICR_ASSERT | DELIVERY_NMI);
}

void lapic_timer_calibrate(void) {
    lapic_write(LAPIC_TIMER_DIV, 0x3);
    lapic_write(LAPIC_LVT_TIMER, LVT_MASKED);
    lapic_write(LAPIC_TIMER_INIT, 0xFFFFFFFF);

    pit_wait_us(CALIBRATE_US);

    u32 elapsed = 0xFFFFFFFF - lapic_read(LAPIC_TIMER_COUNT);

    lapic_write(LAPIC_TIMER_INIT, 0);

    smp_this_cpu()->lapic_ticks_per_ms = elapsed / (CALIBRATE_US / 1000);
}

static void lapic_timer_program(u32 mode, u64 count) {
    if (!count) count = 1;
    if (count > 0xFFFFFFFF) count = 0xFFFFFFFF;

    lapic_write(LAPIC_TIMER_DIV, 0x3);
    lapic_write(LAPIC_LVT_TIMER, VECTOR_TIMER | mode);
    lapic_write(LAPIC_TIMER_INIT, count);
}

void lapic_timer_start(u32 hz) {
    if (!hz) return;

    if (!smp_this_cpu()->lapic_ticks_per_ms)
        lapic_timer_calibrate();

    lapic_timer_program(LVT_PERIODIC, smp_this_cpu()->lapic_ticks_per_ms * 1000 / hz);
}

void lapic_timer_oneshot(u64 us) {
    if (!smp_this_cpu()->lapic_ticks_per_ms)
        lapic_timer_calibrate();

    lapic_timer_program(0, smp_this_cpu()->lapic_ticks_per_ms * us / 1000);
}

void lapic_timer_stop(void) {
    lapic_write(LAPIC_LVT_TIMER, LVT_MASKED);
    lapic_write(LAPIC_TIMER_INIT, 0);
}


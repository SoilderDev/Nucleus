#include <nucleus/kernel.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/arch/arch.h>
#include <nucleus/arch/cpu.h>
#include <nucleus/acpi/acpi.h>
#include <nucleus/irq/irq.h>
#include <nucleus/irq/pic.h>
#include <nucleus/irq/apic.h>
#include <nucleus/smp/smp.h>
#include <nucleus/mem/slab.h>
#include <nucleus/util/spinlock.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/proc/sched.h>

#define CPUID_APIC (1 << 9)
#define MSI_ADDRESS 0xFEE00000U     // with the APIC ID of the CPU from bit 12 on

static bool apic_mode = false;

// Leaves out the vector of 32-bit system calls
static u8 apic_vector(u8 irq) {
    u8 vector = VECTOR_APIC_BASE + irq;

    return vector >= VECTOR_IA32_SYSCALL ? vector + 1 : vector;
}

void irq_init(void) {
    pic_init();

    bool has_apic = cpu_cpuid_edx(1) & CPUID_APIC;
    const acpi_madt_info_t* madt = acpi_get_madt_info();

    if (has_apic && madt->lapic_address && madt->ioapic_count)
        apic_mode = lapic_setup() && ioapic_init();

    if (!apic_mode && has_apic)
        cpu_wrmsr(MSR_APIC_BASE, cpu_rdmsr(MSR_APIC_BASE) & ~(1ULL << 11));

    pr_notice("irq: using %s\n", apic_mode ? "apic" : "legacy pic");
}

void irq_init_cpu(void) {
    if (apic_mode)
        lapic_init_cpu();
}

bool irq_uses_apic(void) {
    return apic_mode;
}

typedef struct irq_action {
    isr_handler_t handler;
    void* ctx;
    cstr name;
    struct irq_action* next;
} irq_action_t;

typedef struct {
    spinlock_t lock;
    irq_action_t* actions;
    u32 running;
    usize cpu;
    bool unmasked;
    msi_write_t msi_write;          // NULL if this is a real line
    void* msi_ctx;
    u64 counts[SMP_MAX_CPUS];
} irq_line_t;

static irq_line_t lines[IRQ_MAX];

static inline usize irq_limit(void) {
    return apic_mode ? IRQ_MAX : 16;
}

static u32 irq_to_gsi(u8 irq, u16* flags) {
    if (irq < 16)
        return acpi_irq_to_gsi(irq, flags);

    *flags = 0xF;
    return irq;
}

// The I/O APIC can only address CPUs with an 8-bit APIC ID
static bool cpu_accepts_irqs(usize id) {
    cpu_t* cpu = smp_get_cpu(id);

    return cpu && cpu->lapic_id < 0xFF &&
           __atomic_load_n(&cpu->online, __ATOMIC_SEQ_CST) &&
           __atomic_load_n(&cpu->ready, __ATOMIC_ACQUIRE);
}

// Spreads lines over the online CPUs in turn, never choosing `exclude`
static usize pick_cpu(usize exclude) {
    static usize next = 0;
    usize total = smp_cpu_count();

    for (usize i = 0; i < total; i++) {
        usize id = __atomic_fetch_add(&next, 1, __ATOMIC_RELAXED) % total;

        if (id != exclude && cpu_accepts_irqs(id))
            return id;
    }

    return 0;
}

static void line_mask(u8 irq) {
    lines[irq].unmasked = false;

    if (lines[irq].msi_write) {
        lines[irq].msi_write(lines[irq].msi_ctx, 0, 0);
        return;
    }

    if (!apic_mode) {
        pic_mask(irq);
        return;
    }

    u16 flags;
    ioapic_mask(irq_to_gsi(irq, &flags));
}

static bool line_unmask(u8 irq) {
    lines[irq].unmasked = true;

    if (!apic_mode) {
        pic_unmask(irq);
        return true;
    }

    u32 target = smp_get_cpu(lines[irq].cpu)->lapic_id;

    if (lines[irq].msi_write) {
        lines[irq].msi_write(lines[irq].msi_ctx, MSI_ADDRESS | target << 12, apic_vector(irq));
        return true;
    }

    u16 flags;
    u32 gsi = irq_to_gsi(irq, &flags);

    if (ioapic_route(gsi, apic_vector(irq), flags, target))
        return true;

    lines[irq].unmasked = false;
    pr_err("irq: cannot route irq %d\n", irq);
    return false;
}

void irq_mask(u8 irq) {
    if (irq >= irq_limit()) return;

    u64 flags = lock_acquire_irqsave(&lines[irq].lock);
    line_mask(irq);
    lock_release_irqrestore(&lines[irq].lock, flags);
}

void irq_unmask(u8 irq) {
    if (irq >= irq_limit()) return;

    u64 flags = lock_acquire_irqsave(&lines[irq].lock);
    line_unmask(irq);
    lock_release_irqrestore(&lines[irq].lock, flags);
}

// Walks the handlers without the line's lock. irq_unregister waits for
// `running` to reach zero before it frees an entry.
static void irq_dispatch(interrupt_frame_t* frame, void* ctx) {
    irq_line_t* line = ctx;

    line->counts[smp_cpu_id()]++;
    cpu_stats[smp_cpu_id()].interrupts++;
    __atomic_add_fetch(&line->running, 1, __ATOMIC_SEQ_CST);

    irq_action_t* action = __atomic_load_n(&line->actions, __ATOMIC_SEQ_CST);

    while (action) {
        action->handler(frame, action->ctx);
        action = __atomic_load_n(&action->next, __ATOMIC_SEQ_CST);
    }

    __atomic_sub_fetch(&line->running, 1, __ATOMIC_SEQ_CST);
}

bool irq_register(u8 irq, isr_handler_t handler, void* ctx, cstr name) {
    if (irq >= irq_limit() || !handler) return false;

    irq_action_t* action = kzalloc(sizeof(*action));
    if (!action) return false;

    action->handler = handler;
    action->ctx = ctx;
    action->name = name;

    irq_line_t* line = &lines[irq];
    u64 flags = lock_acquire_irqsave(&line->lock);
    bool first = !line->actions;
    bool ok = true;

    irq_action_t** link = &line->actions;

    while (*link)
        link = &(*link)->next;

    __atomic_store_n(link, action, __ATOMIC_SEQ_CST);

    if (first) {
        line->cpu = apic_mode ? pick_cpu(SMP_MAX_CPUS) : 0;
        isr_register(apic_mode ? apic_vector(irq) : VECTOR_PIC_BASE + irq, irq_dispatch, line);
        ok = line_unmask(irq);

        if (!ok)
            __atomic_store_n(link, NULL, __ATOMIC_SEQ_CST);
    }

    lock_release_irqrestore(&line->lock, flags);

    if (!ok)
        kfree(action);

    return ok;
}

void irq_unregister(u8 irq, isr_handler_t handler, void* ctx) {
    if (irq >= irq_limit()) return;

    irq_line_t* line = &lines[irq];
    u64 flags = lock_acquire_irqsave(&line->lock);
    irq_action_t** link = &line->actions;

    while (*link && ((*link)->handler != handler || (*link)->ctx != ctx))
        link = &(*link)->next;

    irq_action_t* action = *link;

    if (action) {
        __atomic_store_n(link, action->next, __ATOMIC_SEQ_CST);

        if (!line->actions)
            line_mask(irq);
    }

    lock_release_irqrestore(&line->lock, flags);

    if (!action) return;

    while (__atomic_load_n(&line->running, __ATOMIC_SEQ_CST))
        cpu_pause();

    kfree(action);
}

// Takes numbers from the end, where no I/O APIC has lines
u32 irq_alloc_msi(msi_write_t write, void* ctx) {
    if (!apic_mode) return 0;

    for (u32 irq = IRQ_MAX - 1; irq >= 16; irq--) {
        irq_line_t* line = &lines[irq];
        u64 flags = lock_acquire_irqsave(&line->lock);
        bool free = !line->msi_write && !line->actions && !ioapic_has(irq);

        if (free) {
            line->msi_ctx = ctx;
            line->msi_write = write;
            memset(line->counts, 0, sizeof(line->counts));
        }

        lock_release_irqrestore(&line->lock, flags);
        if (free) return irq;
    }

    return 0;
}

void irq_free_msi(u32 irq) {
    if (irq >= irq_limit()) return;

    u64 flags = lock_acquire_irqsave(&lines[irq].lock);
    lines[irq].msi_write = NULL;
    lock_release_irqrestore(&lines[irq].lock, flags);
}

bool irq_set_affinity(u8 irq, usize cpu) {
    if (!apic_mode || irq >= irq_limit() || !cpu_accepts_irqs(cpu)) return false;

    irq_line_t* line = &lines[irq];
    u64 flags = lock_acquire_irqsave(&line->lock);

    line->cpu = cpu;
    bool ok = !line->unmasked || line_unmask(irq);

    lock_release_irqrestore(&line->lock, flags);

    return ok;
}

void irq_migrate(usize cpu) {
    if (!apic_mode) return;

    for (usize irq = 0; irq < IRQ_MAX; irq++) {
        irq_line_t* line = &lines[irq];
        u64 flags = lock_acquire_irqsave(&line->lock);

        if (line->actions && line->cpu == cpu) {
            line->cpu = pick_cpu(cpu);

            if (line->unmasked)
                line_unmask(irq);
        }

        lock_release_irqrestore(&line->lock, flags);
    }
}

void interrupts_show(struct seq_file* m) {
    seq_puts(m, "     ");

    for (usize cpu = 0; cpu < smp_cpu_count(); cpu++)
        seq_printf(m, "       CPU%-3llu", (u64)cpu);

    seq_putc(m, '\n');

    for (usize irq = 0; irq < irq_limit(); irq++) {
        irq_line_t* line = &lines[irq];
        char names[64] = "";

        // The lock keeps the list alive
        u64 flags = lock_acquire_irqsave(&line->lock);

        for (irq_action_t* action = line->actions; action; action = action->next) {
            usize length = strlen(names);

            snprintf(names + length, sizeof(names) - length, "%s%s", length ? ", " : "", action->name);
        }

        lock_release_irqrestore(&line->lock, flags);

        if (!names[0]) continue;

        seq_printf(m, "%4llu:", (u64)irq);

        for (usize cpu = 0; cpu < smp_cpu_count(); cpu++)
            seq_printf(m, " %12llu", line->counts[cpu]);

        seq_printf(m, "  %s  %s\n", line->msi_write ? "PCI-MSI" : apic_mode ? "IO-APIC" : "XT-PIC", names);
    }

    seq_puts(m, " LOC:");

    for (usize cpu = 0; cpu < smp_cpu_count(); cpu++)
        seq_printf(m, " %12llu", cpu_stats[cpu].ticks);

    seq_puts(m, "  Local timer interrupts\n");
}

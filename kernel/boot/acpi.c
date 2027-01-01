#include <nucleus/kernel.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/arch/arch.h>
#include <nucleus/arch/io.h>
#include <nucleus/boot/limine_req.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/smp/smp.h>
#include <nucleus/acpi/acpi.h>

#define ACPI_MAX_TABLES 64
#define ACPI_MAX_TABLE_SIZE (16 * 1024 * 1024)

#define FADT_RESET_SUPPORTED (1u << 10)
#define GAS_MEMORY 0
#define GAS_IO 1

#define PM1_SCI_EN       (1 << 0)
#define PM1_SLP_TYP_MASK (7 << 10)
#define PM1_SLP_EN       (1 << 13)

typedef struct {
    char signature[8];
    u8 checksum;
    char oem_id[6];
    u8 revision;
    u32 rsdt_address;
    u32 length;
    u64 xsdt_address;
    u8 extended_checksum;
    u8 reserved[3];
} __attribute__((packed)) acpi_rsdp_t;

typedef struct {
    u8 space;
    u8 bit_width;
    u8 bit_offset;
    u8 access_size;
    u64 address;
} __attribute__((packed)) acpi_gas_t;

typedef struct {
    acpi_header_t header;
    u32 firmware_ctrl;
    u32 dsdt;
    u8 reserved0[4];
    u32 smi_command;
    u8 acpi_enable;
    u8 reserved1[11];
    u32 pm1a_control;
    u32 pm1b_control;
    u8 reserved2[40];
    u32 flags;
    acpi_gas_t reset_reg;
    u8 reset_value;
    u8 reserved3[11];
    u64 x_dsdt;
} __attribute__((packed)) acpi_fadt_t;

_Static_assert(__builtin_offsetof(acpi_fadt_t, pm1a_control) == 64, "bad fadt layout");
_Static_assert(__builtin_offsetof(acpi_fadt_t, flags) == 112, "bad fadt layout");
_Static_assert(__builtin_offsetof(acpi_fadt_t, x_dsdt) == 140, "bad fadt layout");

static acpi_header_t* tables[ACPI_MAX_TABLES];
static usize table_count = 0;
static acpi_madt_info_t madt_info;
static acpi_fadt_t fadt;
static acpi_header_t* dsdt = NULL;

#ifdef X86_64
static inline void triple_fault(void) {
    struct {
        u16 limit;
        u64 base;
    } __attribute__((packed)) idt = {0, 0};

    __asm__ volatile("lidt %0\n\tint3" :: "m"(idt));
}
#endif

static bool checksum_ok(const void* data, usize length) {
    const u8* bytes = data;
    u8 sum = 0;

    for (usize i = 0; i < length; i++)
        sum += bytes[i];

    return sum == 0;
}

static acpi_header_t* map_table(u64 phys) {
    acpi_header_t* header = ioremap_cache(phys, sizeof(acpi_header_t));
    if (!header) return NULL;

    u32 length = header->length;
    iounmap(header);

    if (length < sizeof(acpi_header_t) || length > ACPI_MAX_TABLE_SIZE) return NULL;

    header = ioremap_cache(phys, length);
    if (!header) return NULL;

    if (!checksum_ok(header, length)) {
        pr_warn("acpi: bad checksum at 0x%llx\n", phys);
        iounmap(header);
        return NULL;
    }

    return header;
}

acpi_header_t* acpi_find_table(cstr signature, usize index) {
    for (usize i = 0; i < table_count; i++) {
        if (memcmp(tables[i]->signature, signature, 4))
            continue;

        if (!index--)
            return tables[i];
    }

    return NULL;
}

static void parse_madt(void) {
    acpi_header_t* table = acpi_find_table("APIC", 0);
    if (!table || table->length < sizeof(acpi_header_t) + 8) return;

    u8* entry = (u8*)(table + 1);
    u8* end = (u8*)table + table->length;

    u32 lapic = 0;
    memcpy(&lapic, entry, 4);
    madt_info.lapic_address = lapic;
    entry += 8;

    while (entry + 2 <= end && entry[1] >= 2 && entry + entry[1] <= end) {
        u8 type = entry[0];
        u8 length = entry[1];
        u32 id = 0;
        u32 cpu_flags = 0;

        if (type == 0 && length >= 8) {
            id = entry[3];
            memcpy(&cpu_flags, entry + 4, 4);
        } else if (type == 9 && length >= 16) {
            memcpy(&id, entry + 4, 4);
            memcpy(&cpu_flags, entry + 8, 4);
        } else if (type == 1 && length >= 12 && madt_info.ioapic_count < ACPI_MAX_IOAPICS) {
            acpi_ioapic_t* io = &madt_info.ioapics[madt_info.ioapic_count++];
            io->id = entry[2];
            memcpy(&io->address, entry + 4, 4);
            memcpy(&io->gsi_base, entry + 8, 4);
        } else if (type == 2 && length >= 10 && madt_info.override_count < ACPI_MAX_OVERRIDES) {
            acpi_override_t* iso = &madt_info.overrides[madt_info.override_count++];
            iso->source = entry[3];
            memcpy(&iso->gsi, entry + 4, 4);
            memcpy(&iso->flags, entry + 8, 2);
        } else if (type == 5 && length >= 12) {
            memcpy(&madt_info.lapic_address, entry + 4, 8);
        }

        if ((cpu_flags & 1) && madt_info.cpu_count < ACPI_MAX_CPUS)
            madt_info.cpu_ids[madt_info.cpu_count++] = id;

        entry += length;
    }
}

static void parse_fadt(void) {
    acpi_header_t* table = acpi_find_table("FACP", 0);
    if (!table) return;

    usize length = table->length < sizeof(fadt) ? table->length : sizeof(fadt);
    memcpy(&fadt, table, length);

    u64 phys = fadt.x_dsdt ? fadt.x_dsdt : fadt.dsdt;

    if (phys)
        dsdt = map_table(phys);
}

int acpi_init(void) {
    u64 address = (u64)limine_get_rsdp();
    if (!address) {
        pr_err("acpi: no rsdp\n");
        return -1;
    }

    if (address >= hhdm_offset)
        address -= hhdm_offset;

    acpi_rsdp_t* rsdp = ioremap_cache(address, sizeof(acpi_rsdp_t));
    if (!rsdp) return -1;

    if (memcmp(rsdp->signature, "RSD PTR ", 8) || !checksum_ok(rsdp, 20)) {
        pr_err("acpi: invalid rsdp\n");
        iounmap(rsdp);
        return -1;
    }

    bool xsdt = rsdp->revision >= 2 && rsdp->xsdt_address;
    u64 root_phys = xsdt ? rsdp->xsdt_address : rsdp->rsdt_address;
    iounmap(rsdp);

    acpi_header_t* root = map_table(root_phys);
    if (!root) {
        pr_err("acpi: invalid root table\n");
        return -1;
    }

    usize width = xsdt ? 8 : 4;
    usize entries = (root->length - sizeof(acpi_header_t)) / width;
    u8* data = (u8*)(root + 1);

    for (usize i = 0; i < entries && table_count < ACPI_MAX_TABLES; i++) {
        u64 phys = 0;
        memcpy(&phys, data + i * width, width);

        acpi_header_t* table = phys ? map_table(phys) : NULL;

        if (table) {
            tables[table_count++] = table;
            pr_debug("acpi: %.4s at 0x%llx, %u bytes\n", table->signature, phys, table->length);
        }
    }

    iounmap(root);

    parse_madt();
    parse_fadt();

    pr_notice("acpi: %llu tables, %llu cpus\n", (u64)table_count, (u64)madt_info.cpu_count);
    pr_info("acpi: local apic at 0x%llx, %llu io apics, %llu irq overrides\n", (u64)madt_info.lapic_address,
            (u64)madt_info.ioapic_count, (u64)madt_info.override_count);
    return 0;
}

const acpi_madt_info_t* acpi_get_madt_info(void) {
    return &madt_info;
}

u32 acpi_irq_to_gsi(u8 irq, u16* flags) {
    for (usize i = 0; i < madt_info.override_count; i++) {
        if (madt_info.overrides[i].source != irq)
            continue;

        if (flags)
            *flags = madt_info.overrides[i].flags;

        return madt_info.overrides[i].gsi;
    }

    if (flags)
        *flags = 0;

    return irq;
}

u64 acpi_get_hpet_address(void) {
    acpi_header_t* table = acpi_find_table("HPET", 0);
    if (!table || table->length < 52) return 0;

    u64 address = 0;
    memcpy(&address, (u8*)table + 44, 8);

    return address;
}

bool acpi_get_mcfg_entry(usize index, acpi_mcfg_entry_t* out) {
    acpi_header_t* table = acpi_find_table("MCFG", 0);
    usize start = sizeof(acpi_header_t) + 8;

    if (!table || !out || table->length < start) return false;
    if (index >= (table->length - start) / sizeof(acpi_mcfg_entry_t)) return false;

    memcpy(out, (u8*)table + start + index * sizeof(acpi_mcfg_entry_t), sizeof(acpi_mcfg_entry_t));

    return true;
}

static bool aml_integer(const u8** cursor, const u8* end, u8* out) {
    const u8* p = *cursor;

    if (p < end && *p == 0x0A)
        p++;

    if (p >= end) return false;

    *out = *p;
    *cursor = p + 1;

    return true;
}

static bool find_s5(u8* type_a, u8* type_b) {
    if (!dsdt) return false;

    const u8* start = (const u8*)(dsdt + 1);
    const u8* end = (const u8*)dsdt + dsdt->length;

    for (const u8* p = start + 2; p + 6 < end; p++) {
        if (memcmp(p, "_S5_", 4) || p[4] != 0x12)
            continue;

        if (p[-1] != 0x08 && !(p[-1] == '\\' && p[-2] == 0x08))
            continue;

        const u8* cursor = p + 5;
        cursor += (*cursor >> 6) + 2;

        return aml_integer(&cursor, end, type_a) && aml_integer(&cursor, end, type_b);
    }

    return false;
}

static bool enable_acpi_mode(void) {
    u16 port = fadt.pm1a_control;

    if (inw(port) & PM1_SCI_EN) return true;
    if (!fadt.smi_command || !fadt.acpi_enable) return false;

    outb(fadt.smi_command, fadt.acpi_enable);

    for (u64 i = 0; i < 3000000; i++) {
        if (inw(port) & PM1_SCI_EN) return true;
        io_iowait();
    }

    return false;
}

static void enter_sleep(u16 port, u8 type) {
    u16 value = inw(port) & ~(PM1_SLP_TYP_MASK | PM1_SLP_EN);

    outw(port, value | ((type & 7) << 10) | PM1_SLP_EN);
}

bool acpi_poweroff(void) {
    u8 type_a, type_b;

    if (!fadt.pm1a_control || !find_s5(&type_a, &type_b)) {
        pr_err("acpi: poweroff not supported\n");
        return false;
    }

    if (!enable_acpi_mode()) {
        pr_err("acpi: failed to enable acpi mode\n");
        return false;
    }

    smp_stop_others();
    io_disable_interrupts();

    enter_sleep(fadt.pm1a_control, type_a);

    if (fadt.pm1b_control)
        enter_sleep(fadt.pm1b_control, type_b);

    for (u64 i = 0; i < 1000000; i++)
        io_iowait();

    pr_err("acpi: poweroff failed\n");
    return false;
}

void acpi_reboot(void) {
    volatile u8* reset = NULL;

    if ((fadt.flags & FADT_RESET_SUPPORTED) && fadt.reset_reg.space == GAS_MEMORY)
        reset = ioremap(fadt.reset_reg.address, 1);

    smp_stop_others();
    io_disable_interrupts();

    if (fadt.flags & FADT_RESET_SUPPORTED) {
        if (reset)
            *reset = fadt.reset_value;
        else if (fadt.reset_reg.space == GAS_IO)
            outb(fadt.reset_reg.address, fadt.reset_value);

        for (u64 i = 0; i < 100000; i++)
            io_iowait();
    }

    for (u64 i = 0; i < 100000 && (inb(0x64) & 2); i++)
        io_iowait();

    outb(0x64, 0xFE);

    for (u64 i = 0; i < 100000; i++)
        io_iowait();

#ifdef X86_64
    triple_fault();
#endif

    io_hlt_loop();
}

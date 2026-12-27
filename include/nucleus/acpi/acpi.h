#ifndef _ACPI_H
#define _ACPI_H

#include <nucleus/kernel.h>

#define ACPI_MAX_CPUS      64
#define ACPI_MAX_IOAPICS   8
#define ACPI_MAX_OVERRIDES 16

typedef struct {
    char signature[4];
    u32 length;
    u8 revision;
    u8 checksum;
    char oem_id[6];
    char oem_table_id[8];
    u32 oem_revision;
    u32 creator_id;
    u32 creator_revision;
} __attribute__((packed)) acpi_header_t;

typedef struct {
    u8 id;
    u32 address;
    u32 gsi_base;
} acpi_ioapic_t;

typedef struct {
    u8 source;
    u32 gsi;
    u16 flags;
} acpi_override_t;

typedef struct {
    u64 lapic_address;
    u32 cpu_ids[ACPI_MAX_CPUS];
    usize cpu_count;
    acpi_ioapic_t ioapics[ACPI_MAX_IOAPICS];
    usize ioapic_count;
    acpi_override_t overrides[ACPI_MAX_OVERRIDES];
    usize override_count;
} acpi_madt_info_t;

typedef struct {
    u64 base;
    u16 segment;
    u8 start_bus;
    u8 end_bus;
    u32 reserved;
} __attribute__((packed)) acpi_mcfg_entry_t;

int acpi_init(void);

acpi_header_t* acpi_find_table(cstr signature, usize index);

const acpi_madt_info_t* acpi_get_madt_info(void);
u32 acpi_irq_to_gsi(u8 irq, u16* flags);
u64 acpi_get_hpet_address(void);
bool acpi_get_mcfg_entry(usize index, acpi_mcfg_entry_t* out);

bool acpi_poweroff(void);
void acpi_reboot(void);

#endif // _ACPI_H

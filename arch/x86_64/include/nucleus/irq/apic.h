#ifndef _APIC_H
#define _APIC_H

#include <nucleus/kernel.h>

bool lapic_setup(void);
void lapic_init_cpu(void);
u32 lapic_id(void);
void lapic_eoi(void);
void lapic_send_ipi(u32 apic_id, u8 vector);
void lapic_send_nmi(u32 apic_id);

void lapic_timer_calibrate(void);
void lapic_timer_start(u32 hz);
void lapic_timer_oneshot(u64 us);
void lapic_timer_stop(void);

bool ioapic_init(void);
bool ioapic_route(u32 gsi, u8 vector, u16 flags, u32 apic_id);
void ioapic_mask(u32 gsi);
bool ioapic_has(u32 gsi);

#endif // _APIC_H

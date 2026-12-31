# Interrupts, time and ACPI

## Entry path

`isr_stubs.asm` generates 256 stubs. Each pushes a vector number, plus a dummy error code when the CPU does not supply one, then jumps to `isr_common`. That saves the general registers, runs `swapgs` if the interrupt came from user mode, and calls `isr_dispatch(interrupt_frame_t*)`.

`isr_dispatch` (`arch/x86_64/isr.c`) calls the registered handler and acknowledges the interrupt. **Handlers must not send an EOI themselves.** `traps.c` handles the exceptions: those from user mode become signals or page-ins, and those in the kernel panic, except for faults on user memory in the copy functions. Before returning to user mode, `exit_to_user_mode` reschedules and delivers signals.

System calls enter through `syscall_entry.asm`, which builds the same frame with vector 256.

| Vector | Use |
|---|---|
| `0x00`–`0x1F` | CPU exceptions; vector 2 (NMI) always goes to the SMP code |
| `0x20`–`0x2F` | IRQs 0–15 in PIC mode |
| `0x30`–`0xEF` | IRQs 0–190 in APIC mode, without `0x80` |
| `0x80` | System calls of [32-bit programs](ia32.md) |
| `0xF0` | Local APIC timer |
| `0xF1` | Inter-processor interrupt |
| `0xFF` | APIC spurious interrupt |

Double fault, NMI and machine check use separate 16 KiB stacks (IST 1, 2 and 3), so they work even when the current stack is broken.

## Handling an IRQ

```c
#include <nucleus/irq/irq.h>

static void my_handler(interrupt_frame_t* frame, void* ctx) {
    struct my_device* dev = ctx;
    /* interrupts are off: be brief, take no mutex_t, do not wait */
}

if (!irq_register(5, my_handler, dev, "mydev"))
    pr_err("mydev: cannot register irq\n");
```

`irq_register` adds the handler and unmasks the line if it is the first. Handlers can share an IRQ: each one is called on every interrupt, so it must check whether its own device raised it. Registering allocates memory, so do not do it in an interrupt handler.

`irq_unregister(irq, handler, ctx)` removes one handler and waits until it is no longer running. A handler must not remove itself. The line is masked when the last handler goes. `irq_mask` and `irq_unmask` affect everyone sharing the line.

To handle an exception or a fixed vector, use `isr_register(vector, handler, ctx)`.

## Softirqs

`<nucleus/proc/softirq.h>`

Work that is too long for an interrupt handler, but cannot wait for a thread, runs in a softirq: right after the interrupt, with interrupts on. If there is too much of it, the thread `ksoftirqd` of the CPU does the rest.

| Function | Purpose |
|---|---|
| `raise_softirq(nr)` | Runs the function that `open_softirq` has set. The numbers are fixed, for the network |
| `tasklet_schedule(tasklet)` | Runs a function once. The same tasklet never runs on two CPUs at a time |
| `mod_soft_timer(timer, tick)` | A timer whose function runs in a softirq |

A softirq must not sleep. Data that it shares with tasks needs `spin_lock_bh`, which keeps softirqs away from this CPU. With an interrupt handler, use `lock_acquire_irqsave` as before.

## Interrupt controllers

`irq_init` selects the controller at boot:

- **APIC mode** needs CPU support plus a local APIC address and at least one I/O APIC in the ACPI MADT. x2APIC is used only if firmware or Limine already enabled it.
- **PIC mode** is the fallback, with 16 IRQs. SMP is unavailable.

In APIC mode, ISA IRQs 0–15 follow the MADT's overrides. IRQs 16 and above map directly to the same global interrupt number as active-low, level-triggered lines. IRQs are spread over the online CPUs in turn as they are registered. `irq_set_affinity(irq, cpu)` moves one to a chosen CPU, and `smp_stop_cpu` moves IRQs away from the CPU it stops.

`irq_alloc_msi` returns numbers from the end, at most 191, for PCI devices that send [messages](devices.md#interrupts) instead of using a line. They work with all functions above.

## Time

`<nucleus/time/timer.h>`

| Function | Purpose |
|---|---|
| `timer_ticks()` | Milliseconds since the timer started (`TIMER_HZ` is 1000) |
| `timer_sleep_ms(ms)` | Sleeps; busy-waits if interrupts are off |
| `udelay(us)` | Busy-waits for microseconds, in any context. Do not loop on `ktime_get_ns` with interrupts off: it stops before the next tick |
| `timer_set_callback(fn)` | Runs `fn` on every tick, on every CPU, in interrupt context |
| `timer_setup`, `mod_timer`, `del_timer_sync` | One-shot timers whose function runs in the tick interrupt |
| `current_time()` | Wall-clock time |
| `pit_wait_us(us)` | Busy-waits **with interrupts off**; returns at once before `timer_init` |

In APIC mode each CPU has its own periodic timer, calibrated once against the PIT, but only the boot CPU advances the counter. In PIC mode the PIT drives the tick.

Clocks have the resolution of the tick, 1 ms. The wall clock starts from the date that Limine reports, and is not written back to hardware.

## ACPI

`kernel/boot/acpi.c`, `<nucleus/acpi/acpi.h>`

`acpi_init` maps and checksums the tables listed in the XSDT or RSDT, then parses the MADT and FADT.

| Function | Returns |
|---|---|
| `acpi_find_table(sig, index)` | The table with that four-letter signature, or `NULL` |
| `acpi_get_madt_info()` | CPUs, I/O APICs and interrupt overrides |
| `acpi_get_hpet_address()` | HPET physical address, or 0 |
| `acpi_get_mcfg_entry(index, &out)` | PCI Express configuration space ranges |
| `acpi_poweroff()` | Only returns on failure |
| `acpi_reboot()` | Does not return |

There is no AML interpreter. Power-off searches the DSDT for the `_S5_` package by pattern, which may not work on every machine. Reboot tries the ACPI reset register, then the keyboard controller, then a triple fault.

# SMP

`arch/x86_64/smp.c`, `<nucleus/smp/smp.h>`

`smp_init` records up to 64 CPUs reported by Limine, and `arch_main` starts them all before `kmain`. Each then runs its idle task until the [scheduler](processes.md#scheduler) has something for it. SMP requires APIC mode.

## Per-CPU data

Each CPU has a `cpu_t` with its ID, local APIC ID, GDT, TSS, stacks, current task and work slots. The GS base points to it, so `smp_this_cpu()` is one instruction. CPU IDs are assigned by the kernel and start at 0 for the boot CPU; they are not APIC IDs.

## Starting CPUs

`smp_start_all(fn, arg)` calls `smp_start_cpu` for every CPU. Each gets a 64 KiB stack and three exception stacks, and has one second to report ready. If `fn` is not `NULL`, it then runs once on that CPU. This needs the PIT, so it must come after `timer_init`.

Calling `smp_start_cpu` again for a CPU that timed out waits for it once more. For a CPU that is already running it returns `false`, and a CPU halted by `smp_stop_cpu` cannot be restarted.

`smp_set_setup_hook(fn)` registers a function to run on each AP during startup, before it is marked ready. Set it before `arch_main` starts the CPUs.

## Running work on another CPU

```c
static void hello(void* arg) {
    pr_info("hello from cpu %llu\n", (u64)smp_cpu_id());
}

smp_run(1, hello, NULL);
```

| | `smp_run(id, fn, arg)` | `smp_call(id, fn, arg, wait)` |
|---|---|---|
| Runs in | Idle task, interrupts on; must not sleep | Interrupt handler, interrupts off |
| Suitable for | Work during boot; later use `kernel_thread` with a CPU | Very short functions |
| If the target is busy | Returns `false` | Waits for the call slot |
| Can wait for completion | No | Yes, with `wait` |
| Can target the caller | No; also never CPU 0 | Yes |

Both return `false` if the CPU is not running. `smp_call` to another CPU also returns `false` if the caller has interrupts disabled, which avoids two CPUs deadlocking on each other. `smp_call_others` calls every other CPU.

`smp_kick(id)` only wakes a halted CPU. The scheduler uses it when it gives a task to another CPU.

## TLB shootdown

`smp_tlb_flush(space, address, pages)` flushes the local TLB, then sends an NMI to every other CPU that uses the address space, or to all for the kernel's, and waits for them. The VMM does this for you. NMIs are used so that CPUs with interrupts off still respond. Above 32 pages, the whole non-global TLB is flushed instead of individual pages.

Because the caller waits, frequent mapping changes become more expensive as CPUs are added. `vmm_release_range` therefore works in batches of 32 pages.

## Stopping CPUs

`smp_stop_others()` halts every other CPU with an NMI. `kernel_panic`, `acpi_poweroff` and `acpi_reboot` call it. It also releases the log lock, in case a stopped CPU was holding it.

# Architecture

Nucleus is a monolithic kernel. Everything links into one image and runs in ring 0. CPU-specific code is in `arch/x86_64/`; hardware drivers are in `drivers/`, and the rest is in `kernel/`, although some of it uses x86 facilities directly inside `#ifdef X86_64`.

## Boot sequence

1. **Limine** loads `/Image` as described in `iso/limine.conf`, switches to 64-bit mode with paging enabled, answers the requests in the `.limine_requests` section, and jumps to `start`.
2. **`start`** (`arch/x86_64/entry.asm`) disables interrupts, switches to a 16 KiB stack, clears `.bss`, enables SSE and calls `arch_main`.
3. **`arch_main`** (`arch/x86_64/arch.c`) initialises the subsystems, in the order below.
4. **`kmain`** (`kernel/boot/kernel.c`) initialises the VFS and the device layer and starts pid 1. That runs the [init functions](devices.md#adding-a-driver) of frameworks, file systems and drivers, unpacks the initramfs, mounts the disk that `root=` names, and then [runs the init program](processes.md#running-a-program).
5. `arch_main` becomes the idle task of the boot CPU.

| Step | Purpose | Depends on |
|---|---|---|
| `limine_init` | Saves bootloader responses | |
| `smp_init_bsp` | Boot CPU's GDT, TSS and per-CPU pointer | |
| `arch_init_cpu`, `traps_init` | FPU, SYSCALL registers, exception handlers | |
| `idt_init`, `idt_load` | Exception handling | GDT |
| `pmm_init` | Physical pages | Limine memory map |
| `vmm_init` | PAT and kernel page tables | PMM |
| `kmem_cache_init` | `kmalloc` | PMM |
| `vmalloc_init` | `vmalloc`, `ioremap` | VMM, slab |
| `acpi_init` | ACPI tables | `ioremap` |
| `irq_init`, `irq_init_cpu` | APIC or PIC | ACPI MADT |
| `smp_init` | Records the other CPUs | APIC |
| `timer_init`, `timer_init_cpu` | System tick | Interrupt controller |
| `timekeeping_init` | Wall clock, from Limine's boot date | Tick |
| `sched_init` | Run queue and idle task | Slab, per-CPU data |
| `syscall_init` | System call table | |
| `io_enable_interrupts` | Interrupts on | All of the above |
| `smp_start_all` | Starts the other CPUs | Timer, IPIs |
| `reclaim_boot_memory` | Frees the bootloader's memory | All CPUs started |

If the kernel cannot run without a step, its failure is a panic. Other failures, such as those of drivers, are only logged, so a later problem may have an earlier cause. Read the log from the top.

### Limine data

`kernel/boot/limine.c` requests the bootloader information, direct-map offset, memory map, framebuffer, CPU list, modules, RSDP, boot date and command line. These helpers give access to it:

- `limine_get_fb()` returns the framebuffer response. Only the [driver for it](graphics.md) should need this.
- `limine_get_module(name, &size)` finds a module whose path contains `name`. The ISO supplies `kfont.bdf`.
- `cmdline_get(key, out, size)` copies the value of `key=value` from the command line, cut to fit `size`. It returns the full length, or -1 if the key is missing. An option without `=` has an empty value.

### Reclaiming bootloader memory

Limine leaves its responses, page tables and the code that waiting CPUs run in "bootloader-reclaimable" memory. `vmm_init` copies the page tables. Once every CPU has started, `reclaim_boot_memory` copies the responses, drops the lower-half identity mapping, so that `NULL` dereferences fault, and frees the memory. If any CPU did not start, the memory is kept.

After this, `mp_info` is `NULL` and the `response` pointers in the request structures are stale. Use `memmap`, `framebuffer` and the helpers above.

## Address space

| Virtual address | Use |
|---|---|
| `0` – `0x00007FFFFFFFEFFF` | User programs; the last page below the limit is never mapped |
| `hhdm_offset` onwards | Higher-half direct map (HHDM): physical memory at a fixed offset chosen by Limine |
| `0xFFFFC90000000000` – `0xFFFFE90000000000` | `vmalloc` and `ioremap` |
| `0xFFFFFF7F00000000` | 16 scratch pages; page tables are created but nothing uses them |
| `0xFFFFFFFF80000000` | Kernel image |

To access physical memory that the HHDM covers, add `hhdm_offset`. For device registers, use `ioremap()`.

`linker.ld` places the image's Limine requests, entry code, text, read-only data, data and `.bss` in that order. It also collects sections between start and end symbols: `.syscall_defines`, filled by `SYSCALL_DEFINE`, the table of kernel instructions that may fault on user memory, and `.initmods` with the [init functions](devices.md#adding-a-driver).

## Execution contexts

| Context | Interrupts | Notes |
|---|---|---|
| Task in the kernel | On | System calls, exceptions from user mode, kernel threads. May sleep; is not preempted |
| Boot, `arch_main`/`kmain` | On during `kmain` | Runs as the idle task, so it must not sleep |
| Interrupt handler | Off | Must not take a `mutex_t` or wait |
| NMI | Off | Used internally for TLB shootdown and stopping CPUs |
| Idle task | On while running work | One per CPU; see [SMP](smp.md) |

Each task has a 32 KiB kernel stack. The kernel is compiled without floating-point and SSE instructions, so interrupt entry does not save those registers; the context switch does.

## Lock ordering

Take locks from left to right. Locks on different lines have no established order.

```text
vmalloc_lock → vmm_lock → page cache → pmm_lock
vmalloc_lock → tlb_lock
slab_lock    → page cache → pmm_lock
vfs_lock     → inode->lock → slab_lock or vmalloc_lock
file->pos_lock → mmap_lock → inode->lock
tasklist_lock → siglock → wait queue and mutex internals → pi_lock → run queue lock
mount_mutex → disk->open_mutex → block_lock → vfs_lock → sysfs_lock
disk->open_mutex, mmap_lock or inode->lock → mapping->write_lock
mapping->write_lock → page lock → ext4 handle → orphan_lock → inode lock of a filesystem → its superblock lock
tty_mutex → vfs_lock
lock of a USB device → lock of its interface → input_mutex → evdev_mutex
event_lock of an input device → lock of its driver → lock of the USB controller → urb_list_lock
pty slave->lock → pty master->lock → terminal driver → tasklist_lock
rtnl_lock → lock of a listening socket → lock of a connection → accept_lock
lock of a socket → bucket of its table, neighbour, tx_lock of an interface, lock of a queue
open_mutex of a PCM device → link_mutex → buffer_mutex → lock of a stream → lock of a sound timer or of the driver
master_mutex → mutex of a mode_config → fb_lock or idr_mutex of it
event_lock of a graphics card → lock of a vblank → wait queue
```

`vfs_lock`, `inode->lock`, `pos_lock`, `mmap_lock`, `tty_mutex`, `mount_mutex`, `open_mutex`, `block_lock`, `write_lock`, `input_mutex`, `evdev_mutex`, `rtnl_lock`, the mutexes of sound, those of graphics cards that are called so, and the locks of disk filesystems and devices are sleeping mutexes, the others spinlocks. A mutex cannot be taken with a spinlock held. Copying to or from user memory can take `mmap_lock` and `inode->lock`, so never do it with a spinlock, `mmap_lock` or `vfs_lock` held.

`rtnl_lock` serialises changes of interfaces, addresses and routes; packets only read them, with [RCU](library.md#lists-without-locks-for-readers). The locks of the network are also used in softirqs, so tasks take them with `spin_lock_bh` or `lock_sock`.

`tasklist_lock` protects the relations between tasks and `task->mm`, `siglock` the signal state of a process. Adding or removing a thread takes both, so either is enough to walk the list.

`vmalloc` allocates its bookkeeping from the slab allocator before taking `vmalloc_lock`. Allocating memory can take cached pages away, so the lock of the page cache comes after those of the allocators, and nothing is allocated while it is held. Any path may log, so `debug_lock` is always innermost.

Filesystem callbacks for path operations run with `vfs_lock` held and must not call `vfs_*` functions that take it. The `open`, `read`, `write` and `release` file callbacks, and driver `probe` and `remove`, run without `vfs_lock` or `device_lock`; `probe` and `remove` hold the lock of their device. USB controller drivers must release their lock before `usb_hcd_giveback_urb`.

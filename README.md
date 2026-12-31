# Nucleus

Nucleus is a 64-bit hobby operating system kernel for x86_64, written in C99 and NASM assembly. It boots through the [Limine](https://github.com/limine-bootloader/limine) protocol from BIOS or UEFI firmware, and has been tested in QEMU and on some real hardware.

It runs unmodified x86_64 and i386 Linux programs, static or dynamically linked, through a Linux-compatible system call interface. It has a text console with a keyboard, pseudo terminals, `/proc` and `/sys`, so shells and tools such as `ps`, `lsblk` and `gdb` work. It starts from an initramfs and can mount disks with ext2, ext3, ext4, FAT or exFAT. It speaks IPv4 and IPv6, plays sound, and has drivers for graphics cards.

The current version is **3.0.0-rc2 (Lyra)**. [Versions](CONTRIBUTING.md#versions) explains the numbers.

## Status

| Area | State |
|---|---|
| Boot | Limine protocol, higher-half kernel, BIOS and UEFI |
| Memory | Bitmap page allocator, 4-level paging, slab allocator, `vmalloc`/`ioremap`, bootloader memory reclaimed |
| Interrupts | IDT, exceptions, local APIC (xAPIC and x2APIC), I/O APIC, legacy PIC fallback |
| Time | 1000 Hz tick from the local APIC timer (calibrated against the PIT) or the PIT |
| ACPI | Table discovery, MADT/HPET/MCFG accessors, power-off, reboot |
| SMP | All CPUs started at boot, cross-CPU calls, TLB shootdown |
| Processes | Threads, `fork`, `execve`, signals, futexes, copy-on-write, preemptive per-CPU scheduling of user programs |
| Executables | ELF64, PIE and non-PIE, static or with an interpreter; `#!` scripts |
| System calls | 272, with the numbers and structures of x86_64 Linux, and those of the [i386](docs/ia32.md); see [the list](docs/syscalls.md) |
| Debugging | `ptrace` for debuggers and tracers, without hardware breakpoints |
| Filesystems | VFS with mounts, symlinks, permissions, `poll` and `epoll`; `ext4`, `ext3`, `ext2`, `ext`, `vfat`, `msdos`, `exfat`, `iso9660`, `ramfs`, `devtmpfs`, `devpts`, `proc` and `sysfs` |
| Disks | NVMe SSDs, SATA disks on AHCI controllers with NCQ and hotplug, ATA disks on IDE controllers, USB sticks and disks; GPT and MBR partitions, page cache |
| CD drives | On SATA, IDE and USB, for reading |
| Devices | Bus/driver model with PCI, character and misc devices; `/dev/null`, `/dev/zero`, `/dev/full`, `/dev/random`, `/dev/urandom` |
| Terminals | Virtual terminals on the screen, serial ports, pseudo terminals, job control |
| Graphics | DRM and KMS for Xorg, Wayland and Mesa, with [drivers](docs/drm.md) for `virtio-gpu`, also for 3D, VMware, VirtualBox and Bochs, and for [NVIDIA cards](docs/nvidia.md) from GTX 16xx to RTX 40xx. All others work in the mode of the firmware |
| Console | On all framebuffers, with BDF, PSF and TrueType fonts |
| Input | Keyboards for the console, mice in `/dev/input/mice`, and `/dev/input/eventN` for both; PS/2 and USB |
| Sound | Interface of ALSA for playing and recording, controls and timers; drivers for [HD Audio, AC'97, USB and virtio](docs/sound.md) |
| USB | Framework for all controller types, hubs, hotplug; drivers for xHCI (USB 3), EHCI (USB 2), UHCI, keyboards, mice, tablets and mass storage |
| Network | IPv4 and IPv6 with TCP, UDP and ICMP; routes, ARP, neighbour discovery, address autoconfiguration, multicast; set up with `ip`, `ifconfig` and DHCP clients |
| Network cards | Realtek RTL8125, RTL8168, RTL8169 and relatives; Intel 8254x to I219, I210, I225, I350 and relatives; `virtio-net`. [All of them](docs/networking.md#network-cards) |
| Sockets | Internet, packet, UNIX and netlink |

## Quick start

You need GNU Make, NASM, xorriso and QEMU, plus an `x86_64-elf` cross-compiler that the build can produce for you.

```sh
make toolchain     # once: downloads and builds binutils and GCC into toolchain/
make iso           # builds out/Image and build/kernel.iso
```

Then boot it. The log appears in the QEMU window, and in your terminal through the debug port:

```sh
qemu-system-x86_64 -machine q35 -cpu qemu64,+x2apic -m 4G -smp 4 \
    -debugcon stdio -cdrom build/kernel.iso -boot d
```

Without a program to run, a successful boot ends with a kernel panic:

```text
[        0.013000] <NOTICE> dev: ready
...
[        0.070000] <INFO  > console: tty0 is the system console
[        0.071000] <EMERG > boot/init: no init program found, see docs/processes.md
```

The option `NOINIT_WARN` in `make menuconfig` turns the panic into a warning.

To run a program, give the image a [first filesystem](docs/processes.md#running-a-program):

```sh
mkdir -p root && gcc -static -o root/init hello.c
make iso INITRAMFS=root
```

To try the kernel out, `make test` boots into a BusyBox shell with a FAT32 and an ext2 disk partition; see [Trying it out](docs/building.md#trying-it-out). `make release` builds `out/nucleus.iso` for real computers, with [a guide](release/README.txt).

The `./run` script starts the first VM. To add a disk, see [Block devices](docs/block.md#trying-it).

## Repository layout

| Path | Contents |
|---|---|
| `arch/x86_64/` | CPU-specific code: entry, GDT/IDT, interrupts, APIC, paging, SMP |
| `arch/x86_64/include/` | Headers for that code |
| `kernel/boot/` | Limine requests, ACPI, `kmain` |
| `kernel/mem/` | Physical, slab and virtual allocators, user address spaces |
| `kernel/fs/` | VFS, ramfs, devtmpfs, pipes, poll, epoll, eventfd, signalfd, timerfd |
| `kernel/fs/proc/`, `kernel/fs/sysfs/` | `/proc` and `/sys` |
| `kernel/fs/ext4/`, `kernel/fs/ext1/`, `kernel/fs/fat/`, `kernel/fs/exfat/`, `kernel/fs/isofs/` | Disk filesystems |
| `kernel/net/` | Sockets: UNIX and netlink |
| `kernel/net/core/`, `kernel/net/inet/`, `kernel/net/packet/` | Network interfaces, IPv4 and IPv6, packet sockets |
| `kernel/tty/` | Terminals, virtual terminals, the system console |
| `kernel/input/` | Input framework and `/dev/input` |
| `kernel/drm/`, `kernel/dma-buf/` | Graphics cards: screens, buffers, fences |
| `kernel/sound/` | Sound: cards, streams, controls |
| `kernel/usb/` | USB framework and hubs |
| `kernel/video/`, `kernel/font/` | Framebuffer framework, fonts |
| `kernel/proc/` | Scheduler, processes, signals, futexes, `ptrace`, namespaces, ELF loader |
| `kernel/ipc/` | Shared memory, semaphores and message queues of System V |
| `kernel/syscall/` | System calls |
| `kernel/dev/` | Device model, PCI bus, character devices |
| `kernel/block/` | Disks, partitions, request queues |
| `kernel/scsi/` | SCSI layer, for USB storage and CD drives |
| `kernel/time/` | PIT, system tick, clocks, timers |
| `kernel/std/` | Formatting, logging, strings, mutexes, wait queues, completions, random numbers |
| `drivers/` | Hardware drivers, each with an option in `make menuconfig` |
| `include/nucleus/` | Architecture-independent headers |
| `build_scripts/` | Compiler settings and toolchain rules |
| `tests/` | Tests that run on Linux and on Nucleus |
| `release/` | Root filesystem and user guide of the release image |
| `iso/` | Limine binaries, `limine.conf` and font copied into the ISO |
| `tools/kconfig/` | Kconfig, from the Linux kernel |
| `toolchain/`, `build/`, `out/` | Generated; ignored by Git |

## Documentation

Start with the [documentation index](docs/README.md). To make changes, read [CONTRIBUTING.md](CONTRIBUTING.md) and the [known issues](docs/known-issues.md).

## License

Nucleus is released under the [MIT License](LICENSE). Bundled third-party parts carry their own terms: `tools/kconfig/` comes from the Linux kernel (GPL-2.0), `include/nucleus/boot/limine.h` is 0BSD, `drivers/net/r8125.c` is partly from OpenBSD (ISC), and the Terminus font in `iso/kfont.bdf` is under the SIL Open Font License 1.1.

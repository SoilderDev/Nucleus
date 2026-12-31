# Nucleus documentation

| Document | Covers |
|---|---|
| [Building and running](building.md) | Toolchain, make targets, QEMU, debugging |
| [Architecture](architecture.md) | Boot sequence, address space, lock ordering |
| [Memory management](memory.md) | Page allocator, paging, `kmalloc`, `vmalloc`, `ioremap`, memory for DMA |
| [Interrupts, time and ACPI](interrupts.md) | Vectors, IRQ registration, timers, ACPI tables |
| [SMP](smp.md) | Starting CPUs, running work on them, TLB shootdown |
| [Virtual filesystem](vfs.md) | Files, paths, mounts, `poll` and `epoll`, writing a filesystem |
| [Disk filesystems](filesystems.md) | ext2, ext3, ext4, FAT, exFAT and ISO 9660: mounting, options, limits |
| [/proc](procfs.md) | What it contains, adding files |
| [/sys](sysfs.md) | Devices and their attributes as files, adding files |
| [Sockets](sockets.md) | UNIX and netlink sockets, adding a protocol family |
| [Networking](networking.md) | IPv4 and IPv6, interfaces, drivers for network cards, virtio |
| [Processes and scheduling](processes.md) | Running programs, ELF loader, scheduler, signals, `ptrace` |
| [Users, capabilities and namespaces](namespaces.md) | Credentials, ids, `unshare`, `setns` |
| [System calls](syscalls.md) | Linux compatibility, adding and testing calls |
| [32-bit programs](ia32.md) | System calls, segments and signals of the i386 |
| [Devices](devices.md) | Adding drivers and options, driver model, character, misc and PCI devices |
| [Block devices](block.md) | Disks, partitions, the page cache, the ATA and NVMe drivers |
| [SCSI](scsi.md) | USB storage, CD drives, changing discs |
| [Terminals](terminals.md) | Virtual, serial and pseudo terminals, the system console |
| [Framebuffers and fonts](graphics.md) | `/dev/fb0`, drawing, font formats |
| [Graphics cards](drm.md) | DRM: screens, buffers, 3D, writing a driver |
| [NVIDIA graphics cards](nvidia.md) | Which cards work, their firmware, how the driver works |
| [Sound](sound.md) | ALSA: cards, streams, controls, writing a driver |
| [Input devices](input.md) | Keyboards, `/dev/input` |
| [USB](usb.md) | Writing drivers for USB devices and controllers |
| [Kernel library](library.md) | Types, logging, strings, lists, locks, waiting, background work |
| [Known issues](known-issues.md) | Bugs, limitations and rough edges |

If you are new to the code, read Architecture first, then the page for the area you want to change.

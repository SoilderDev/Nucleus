# Building and running

## Requirements

| Tool | Used for |
|---|---|
| GNU Make, NASM | Every build |
| xorriso | `make iso` |
| `qemu-system-x86_64` | Running |
| ncurses (`libncursesw.so.6`) | `make menuconfig` |
| wget, host GCC/G++, bison, flex, texinfo, and the GMP, MPFR and MPC development files | `make toolchain` |

### Cross-compiler

`make toolchain` downloads, builds and installs binutils 2.37 and GCC 15.3.0 for `x86_64-elf` in `toolchain/x86_64-elf/`. It takes a while, and the directory grows to nearly 6 GB. The build puts this toolchain first on its own `PATH`, so you do not need to change yours.

If a toolchain build is interrupted, run `make clean-toolchain` before retrying. It removes the sources and build directories but keeps the downloads and installed files, and it is also a safe way to reclaim space afterwards. `make clean-toolchain-all` deletes everything in `toolchain/`.

## Configuration

The first build creates `.config` from the defaults. `make menuconfig` edits it.

| Menu | Options |
|---|---|
| Top level | [System call tracing](syscalls.md#tracing), and whether a missing init program is a panic |
| File systems | [`/proc`](procfs.md), [`/sys`](sysfs.md), [ext2, ext3, ext4, vfat, exfat and others](filesystems.md) |
| The others | Partition tables, sockets, fonts, terminals and the hardware drivers |

If you turn off a file system, `mount` reports it as unknown.

## Make targets

| Target | Result |
|---|---|
| `make` | Generates `include/generated/version.h`, builds every module, links `out/Image` |
| `make iso` | Does the same, then builds `build/kernel.iso` |
| `make iso INITRAMFS=dir` | Also packs `dir` as the [first filesystem](processes.md#running-a-program); needs `cpio` |
| `make iso CMDLINE="..."` | Replaces the kernel command line in the image |
| `make test` | Builds everything and boots into [a shell](#trying-it-out) |
| `make release` | Builds [`out/nucleus.iso`](#release-image) for others to try, with `out/README.txt` |
| `make menuconfig` | Edits `.config` |
| `make clean` | Empties `build/` and `out/` |
| `make toolchain` | Builds the cross-compiler |

The version is at the top of the `Makefile`, in `MAJOR`, `MINOR`, `PATCH`, `EXTRA` and `NAME`. [Versions](../CONTRIBUTING.md#versions) says when to change which. For a single build, you can also set them on the command line:

```sh
make EXTRA=rc1
```

The version appears in the first line of the kernel log, in `uname -v` and `/proc/version`, and in the title of `make menuconfig`.

## How the build works

1. The top-level `Makefile` runs Make in each directory listed in `MODULES`.
2. Each module compiles its `*.c` and `*.asm` files to `build/<module>/c/` and `build/<module>/asm/`, then combines them into one relocatable object, such as `build/kernel/mem/mem.o`.
3. The objects in `MODULE_OBJS` are linked with `linker.ld` into `out/Image`, an ELF64 executable with debug information.
4. `make iso` copies `iso/` and the image to `build/iso/`, then runs xorriso.

Compiler settings are in `build_scripts/config.mk`. Module flags (`-ffreestanding -mcmodel=kernel -mno-red-zone -mgeneral-regs-only -Werror` and others) are in `build_scripts/module.mk`, which every module's `Makefile` links to. Optimisation is off by default.

The compiler writes a `.d` file next to each object, so header changes rebuild the files that use them. `arch.c` is rebuilt every time because it prints the build date.

## Running

```sh
qemu-system-x86_64 -machine q35 -cpu qemu64,+x2apic -m 4G -smp 4 \
    -debugcon stdio -cdrom build/kernel.iso -boot d
```

`-debugcon stdio` shows the kernel log, which goes to I/O port `0xE9`. To save the log instead, use `-debugcon file:boot.log`.

To use a terminal instead of the QEMU window, add `console=ttyS0` to the [kernel command line](#kernel-command-line) and `-serial stdio -display none` to QEMU, and leave out `-debugcon stdio`.

To boot through UEFI, add `-bios` with your distribution's OVMF image, for example `-bios /usr/share/edk2/x64/OVMF.4m.fd`.

### Trying it out

```sh
make test
```

This boots with [BusyBox](https://busybox.net) as init, shell and tools. There is a shell in the QEMU window, a second one there on Alt+F2, and one in your terminal, where Ctrl-A X quits QEMU. The window types on a [USB keyboard](usb.md) if its drivers are enabled, and on a PS/2 keyboard otherwise. `poweroff` shuts down cleanly. The kernel log is in `build/test/kernel.log`.

A virtio [network card](networking.md) gets its addresses by itself, and reaches the internet through your computer. An ATA disk with a FAT32 partition on `/mnt/fat` and an ext2 partition on `/mnt/ext2` is attached. It is the file `build/test/disk.img` and keeps its contents until `make clean`.

- The first run downloads a static BusyBox to `toolchain/`, with `wget`. Use your own with `BUSYBOX=file`.
- Creating the disk needs `sfdisk`, `mkfs.fat` (dosfstools 4.2 or newer) and `mkfs.ext2`; the image needs `cpio`.
- `QEMUFLAGS="..."` adds options for QEMU, for example `-display none`.
- `SOUND=pipewire` plays the sound of the virtio [sound card](sound.md) on your computer; other drivers of QEMU are `pa` and `alsa`. Otherwise it is silent.
- `GPU=virtio-vga-gl QEMUFLAGS="-display gtk,gl=on"` gives programs the 3D of your [graphics card](drm.md). `GPU=VGA` and `GPU=vmware-svga` are cards with other drivers, and `GPU=cirrus-vga` is one without.
- Files in `tests/rootfs/` are copied into the root filesystem.

The automatic tests are separate: see [System calls](syscalls.md#testing).

### Release image

```sh
make release
```

This builds `out/nucleus.iso`, which also boots from a USB stick on computers with UEFI, and copies `release/README.txt`, a simple guide for users, next to it. The image has the same BusyBox as `make test`, but nothing that is only there for testing: no shell on the serial port, no disks mounted, and after booting only warnings on the screen. Its root filesystem comes from `release/rootfs/`. The kernel uses your `.config`.

### The `run` script

`./run` starts the command above. To type on a [USB keyboard](usb.md), add `-device qemu-xhci -device usb-kbd`.

### Disks

[Block devices](block.md#trying-it) shows how to attach a disk image.

### Kernel command line

The `cmdline` entry in `iso/limine.conf` accepts:

| Option | Effect |
|---|---|
| `init=PATH` | Program to run as pid 1 |
| `root=DEVICE` | [Use a disk as the root filesystem](filesystems.md#the-root-filesystem) |
| `rootfstype=ext4,ext2` | Types to try for it, instead of all |
| `rootflags=OPTIONS` | Mount options for it |
| `rootwait` | Wait for it as long as it takes, instead of 10 seconds |
| `ro`, `rw` | Mount it read-only, which is the default, or writable |
| `console=NAME` | Where kernel messages go: `tty0` or `ttyS0`; see [Terminals](terminals.md#the-system-console) |
| `video=1280x720` | Resolution, if the driver can change it. `video=NAME:1280x720` is for one [connector](drm.md#trying-it) |
| `font=NAME`, `fontsize=N` | [Font](graphics.md#fonts) of the console, and its line height in pixels if it is TrueType |
| `nvidia.modeset=0` | Leave [NVIDIA cards](nvidia.md) in the mode of the BIOS |
| `noxsave` | Do not use the AVX registers |
| `norandmaps` | Do not randomise the addresses of programs |
| `loglevel=N` | Show messages up to level N during boot, from 0 (emergencies only) to 7 (everything, the default); see [Terminals](terminals.md#the-system-console) for what comes after it |

### Real hardware

Use the [release image](#release-image). The one from `make test` starts a shell on `ttyS0`, so without a serial port, init reports errors all the time. Port `0xE9` exists only in emulators, so read the log on the screen, or with `console=ttyS0` from the first serial port (COM1, 115200 baud, 8N1).

## Debugging

### Crash addresses

An unhandled exception prints the registers and stops all CPUs:

```text
<ALERT > exception 6 error=0x0 cpu=0
<ALERT > rip=0xffffffff8000a48a cs=0x10 rflags=0x10292
...
<EMERG > kernel panic: unhandled exception
```

Convert `rip` to a function and line, using the same build that crashed:

```sh
toolchain/x86_64-elf/bin/x86_64-elf-addr2line -f -e out/Image 0xffffffff8000a48a
```

For a page fault (exception 14), `cr2` is the address that was accessed.

### GDB

The bundled toolchain does not include GDB, but a host GDB with x86-64 support works. Add `-s -S` to the QEMU command to make it wait, then:

```sh
gdb out/Image -ex 'target remote :1234' -ex 'hbreak arch_main' -ex 'continue'
```

Use a hardware breakpoint (`hbreak`) for early code, because the kernel is not in memory until Limine loads it.

### Triple faults

If the VM resets without a message, add `-no-reboot -d int,cpu_reset -D qemu.log` to QEMU and look at the last exceptions in `qemu.log`.

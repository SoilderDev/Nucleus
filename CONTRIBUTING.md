# Contributing to Nucleus

Set up the build by following [Building and running](docs/building.md), then skim the [architecture overview](docs/architecture.md).

## Development loop

```sh
make iso
qemu-system-x86_64 -machine q35 -cpu qemu64,+x2apic -m 4G -smp 4 \
    -debugcon stdio -cdrom build/kernel.iso -boot d
```

Header changes are tracked, a compile error stops the build, and `make -j` works.

## Testing a change

`tests/run.sh [QEMU options]` runs the [system call tests](docs/syscalls.md#testing) on your Linux and then on Nucleus. Run at least the first configuration, and all of them for changes to interrupts, timers, SMP or paging:

| Configuration | QEMU options | Exercises |
|---|---|---|
| Default | `-cpu qemu64,+x2apic -smp 4` | x2APIC, I/O APIC |
| xAPIC | `-cpu qemu64,-x2apic -smp 4` | Memory-mapped local APIC |
| No APIC | `-cpu qemu64,-apic -smp 1` | Legacy PIC and PIT tick |
| UEFI | add `-bios /path/to/OVMF.fd` | UEFI boot path |

The last line must be `TESTS PASSED`, or `all clean` if the file systems were tested as well. For changes to the network, also run [`tests/nic.sh`](docs/networking.md#testing). Add a check to the matching file in `tests/` for every system call or behaviour you change. Races show up more often with `-enable-kvm -cpu host` and several CPUs, so use that too.

Without an initramfs, check that the log reaches `dev: ready` with no `ERROR`, `CRIT`, `ALERT` or `EMERG` lines. With several CPUs, also check that it reports all of them started and the bootloader memory reclaimed.

If you add or change an option in `make menuconfig`, also build and boot with it turned off.

[Debugging](docs/building.md#debugging) explains how to turn a crash address into a source line.

## Code style

Follow the file you are editing. Most of the code uses these conventions:

- C99 with GNU extensions where needed. Write `__asm__`, not `asm`: `-std=c99` disables the short form.
- Four-space indentation, and braces on the same line as the function name.
- `snake_case` for functions and variables, `UPPER_CASE` for macros.
- Pointers written as `type* name`.
- Types from `<nucleus/kernel.h>`: `u8`–`u64`, `usize`, `cstr`. **`isize` and `iptr` are 32-bit**, so use `i64` or `ssize_t` for signed sizes.
- Everything private to a file is `static`.
- Early returns for invalid arguments, rather than nested conditions.
- Log messages start with the subsystem and end with a newline: `pr_err("vmm: alloc contig failed\n")`.

### Compiler checks

- Calling a function without including its header is an error.
- Kernel code is compiled with `-mgeneral-regs-only`, so floating-point code is rejected. This is what lets interrupt entry skip saving the SSE registers.

### Errors

- VFS, device and socket functions return `0` or a non-negative result on success and a negative code from `<nucleus/errno.h>` on failure, such as `-ENOMEM`. Use this for new code.
- Allocators return `NULL`.
- Some low-level functions return `bool`, and a few `*_init` functions return `-1`.

### Locking

- `mutex_t` sleeps. Never take one in an interrupt handler, with interrupts disabled or while holding a spinlock.
- Copying to or from user memory can sleep and can take `mmap_lock`, so hold neither a spinlock nor `mmap_lock` or `vfs_lock` there.
- For data shared with an interrupt handler, use `lock_acquire_irqsave()` and `lock_release_irqrestore()`.
- Locks are not recursive. See [lock ordering](docs/architecture.md#lock-ordering) before nesting them.

## Adding code

**A source file:** put the `.c` or `.asm` file in an existing module directory. The Makefile there picks it up automatically, unless the directory has a `Kbuild` file: then add it there, with a `Kconfig` option.

**A module directory:**

1. Create the directory, for example `kernel/crypto/`.
2. Link the shared Makefile into it: `ln -s ../../build_scripts/module.mk kernel/crypto/Makefile`.
3. In the top-level `Makefile`, add `kernel/crypto` to `MODULES` and `$(BUILD_DIR)/kernel/crypto/crypto.o` to `MODULE_OBJS`. The object is named after the directory.

**A header:** put it in `include/nucleus/<area>/`, or in `arch/x86_64/include/nucleus/<area>/` if it depends on the CPU. Keep declarations shared within one module in a private header, as `kernel/fs/internal.h` does.

**A system call:** see [System calls](docs/syscalls.md#adding-a-system-call).

**A driver or filesystem:** see [Devices](docs/devices.md#adding-a-driver) and [Virtual filesystem](docs/vfs.md#adding-a-filesystem).

## Versions

Versions look like `MAJOR.MINOR.PATCH[-EXTRA](NAME)`, for example `2.0.0-rc1(Iris)`. They are set at the top of the `Makefile`:

| Part | Changes with |
|---|---|
| `MAJOR` | Big changes to the architecture, such as a new framework (for example, for networking or sound) |
| `MINOR` | Normal updates: new drivers, or more functionality in a subsystem |
| `PATCH` | Bug fixes and other small corrections |
| `EXTRA` | Marks special versions, such as the release candidates `rc1`, `rc2`, or `dev` before them; empty for a normal release |
| `NAME` | Only together with `MAJOR` |

When a number goes up, the ones after it start at 0 again: `1.2.3` is followed by `1.2.4`, `1.3.0` or `2.0.0`.

If you change the version, also update it in the [README](README.md).

## Before you submit

- Build from clean (`make clean && make iso`) and check the output for errors.
- Boot the relevant configurations above.
- Keep each change to one topic, and say what you tested.
- Update `docs/` when behaviour or an interface changes, and remove entries you fix from [known issues](docs/known-issues.md).
- Leave out generated files: `build/`, `out/`, `toolchain/`, `.config`, `include/generated/` and `include/config/`.

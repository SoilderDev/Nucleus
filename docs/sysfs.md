# /sys

`kernel/fs/sysfs/`, `<nucleus/fs/sysfs.h>`, `<nucleus/dev/kobject.h>`, option `SYSFS`

Mount it with `mount -t sysfs sysfs /sys`. Paths and formats are those of Linux, so `lsblk`, `lspci`, `lscpu` and `udevadm info` work.

| Directory | Contents |
|---|---|
| `devices/` | All devices, each below the one it is attached to |
| `class/`, `block/`, `bus/`, `dev/` | Links to them by kind, bus and device number |
| `bus/*/drivers/` | Drivers, with links to the devices they use |
| `devices/system/cpu/` | CPUs and their topology |
| `kernel/` | `uevent_seqnum` |
| `firmware/`, `fs/`, `module/`, `power/` | Empty, for programs that expect them |

## Objects

A directory is a `kobject` and a file is one of its attributes, usually a single value. Every `struct device` contains a `kobject`, so registering a device creates its directory, its links, and the files `uevent` and `dev`.

Without `SYSFS`, the functions still exist and do nothing. Drivers need no `#ifdef`.

## Adding a file to a device

This adds `/sys/class/misc/counter/value`, which can be read and written:

```c
#include <nucleus/init.h>
#include <nucleus/string.h>
#include <nucleus/dev/device.h>

static const struct file_operations counter_fops = { 0 };
static struct miscdevice counter = { .name = "counter", .mode = 0600, .fops = &counter_fops };
static u32 value;

static ssize_t value_show(struct device* dev, const struct device_attribute* attr, char* buf) {
    (void)dev;
    (void)attr;

    return sysfs_emit(buf, "%u\n", value);
}

static ssize_t value_store(struct device* dev, const struct device_attribute* attr, const char* buf, usize count) {
    (void)dev;
    (void)attr;

    int error = kstrtou32(buf, 10, &value);

    return error ? error : (ssize_t)count;
}

DEVICE_ATTR_RW(value);

static int counter_init(void) {
    int error = misc_register(&counter);

    return error ? error : device_create_file(counter.device, &dev_attr_value);
}

device_initcall(counter_init);
```

If all devices of a class or bus have the same files, put them in its `dev_groups` instead. They then exist before the message about the new device is sent. `kernel/block/sysfs.c` is an example.

- `show` gets a page and returns the length. Use `sysfs_emit`.
- `store` gets text that ends with a zero byte, and returns how much of it was used. `kstrtou32` reads a number and accepts the newline that `echo` adds.
- Removing a file waits until nobody is in these functions. They must not take a lock that is held while the device is removed.
- Reading an open file after its device is gone fails with `ENODEV`.
- `sysfs_notify` wakes programs that wait for a change with `poll`.

Use a `bin_attribute` for binary data and an `attribute_group` with a name for a subdirectory. For a directory without a device, use `kobject_create_and_add` with `kobj_attribute`s.

## Messages about devices

Devices that come and go are announced over [netlink](sockets.md), with the path of their directory. Writing an action such as `add` or `change` to a file `uevent` sends a message again, which `udevadm trigger` does.

## Graphics cards

`boot_vga` of a graphics card is 1 if the picture of the bootloader was in its memory. Xorg needs it if there are several cards, or it says `no screens found`.

## Limitations

- Drivers cannot be bound or unbound by writing to `bind` and `unbind`.
- The configuration space of PCI devices can only be read, and their memory cannot be mapped through `resource0` and so on.
- CPUs have no `cache/` or `cpufreq/` directories.
- There are no queue settings that can be changed.
- `udevd` and `udevadm monitor` have not been made to work. They need calls such as `inotify` that are [missing](syscalls.md#implemented).

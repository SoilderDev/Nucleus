# Devices

`kernel/dev/`, `<nucleus/dev/device.h>`

`device_init` registers the platform bus and creates `/dev/null`, `/dev/zero`, `/dev/full`, `/dev/random` and `/dev/urandom`. Hardware drivers are in `drivers/`; the frameworks they register with are in `kernel/`:

| Framework | Drivers |
|---|---|
| [Block devices](block.md) | `drivers/ata/ahci.c`, `ata_ide.c` |
| [Input](input.md) | `drivers/input/ps2kbd.c`, `ps2mouse.c` |
| [Framebuffer](graphics.md) | `drivers/video/limine_fb.c`, `bochs_fb.c`, `virtual_fb.c` |
| [Graphics cards](drm.md) | `drivers/gpu/virtgpu_drv.c`, `simpledrm.c`, `bochs.c`, [`nvidia/`](nvidia.md) |
| [Terminals](terminals.md) | `drivers/tty/serial8250.c` |
| [Sound](sound.md): HDA, AC'97, USB, virtio | `drivers/sound/` |
| [USB](usb.md) | `drivers/usb/host/xhci.c` for controllers, `drivers/usb/usbkbd.c`, `usbmouse.c` for devices |

## Adding a driver

1. Put the source file in a directory below `drivers/`, for example `drivers/input/joystick.c`.
2. Add an option to the `Kconfig` file there:

   ```text
   config JOYSTICK_ANALOG
   	bool "Analog joystick"
   	default y
   	help
   	  What it supports, and when it is needed.
   ```

3. Add it to the `Kbuild` file: `obj-$(CONFIG_JOYSTICK_ANALOG) += joystick.o`. A file that is not listed is not compiled.
4. Register the driver from an init function:

   ```c
   static int joystick_init(void) {
       if (!joystick_present()) return -ENODEV;

       return input_register_device(&joystick);
   }

   device_initcall(joystick_init);
   ```

Init functions run once at boot, in this order: `subsys_initcall` for frameworks, `fs_initcall` for file systems and protocols, `device_initcall` for drivers and `late_initcall` for what depends on them. They run in process 1 and may sleep. `-ENODEV` means that the hardware is absent and is not reported as an error.

Choose options with `make menuconfig`. Code outside the driver can test one with `#ifdef CONFIG_JOYSTICK_ANALOG`.

A new directory also needs a `Makefile` link and an entry in the top-level `Makefile`, as described in [CONTRIBUTING.md](../CONTRIBUTING.md#adding-code), and a `source` line in the top-level `Kconfig`.

## Choosing an interface

| You are writing | Use |
|---|---|
| A single device node | `misc_register` |
| Several character devices sharing a major number | `register_chrdev`, then `device_create` for each node |
| A disk | `alloc_disk` or `blk_mq_alloc_disk`, then `add_disk`; see [Block devices](block.md) |
| A driver for a PCI device | [`pci_register_driver`](#pci-drivers) |
| A driver for a USB device or controller | [`usb_register` or `usb_add_hcd`](usb.md) |
| A driver for a graphics card | [`drm_dev_init`](drm.md#writing-a-driver) |
| A driver for a sound card | [`snd_card_new`](sound.md#writing-a-driver) |
| A driver bound to devices on another bus | `driver_register` |
| A setting or value as a file | [An attribute in `/sys`](sysfs.md#adding-a-file-to-a-device) |

## A misc device

This creates `/dev/hello`, which can be read once per open:

```c
#include <nucleus/init.h>
#include <nucleus/string.h>
#include <nucleus/dev/device.h>

static ssize_t hello_read(struct file* file, void* buf, usize count, off_t* pos) {
    static const char message[] = "hello\n";
    usize size = sizeof(message) - 1;

    if ((u64)*pos >= size) return 0;
    if (count > size - *pos) count = size - *pos;

    memcpy(buf, message + *pos, count);
    *pos += count;

    return count;
}

static const struct file_operations hello_fops = { .read = hello_read };

static struct miscdevice hello = {
    .name = "hello",
    .mode = 0444,
    .fops = &hello_fops,
};

static int hello_init(void) {
    return misc_register(&hello);
}

device_initcall(hello_init);
```

A `minor` of 0 selects a free minor from 64 upwards. The structure must stay valid until `misc_deregister`.

## Character devices

A `cdev` connects a range of device numbers to `file_operations`. Opening a node finds the `cdev`, switches the file to its operations, copies `private_data` to the file, and calls the driver's `open` if it has one.

`register_chrdev(major, name, fops, private_data)` claims minors 0–255 and returns the major number. Pass 0 to have one chosen, from 254 down to 234. It does not create a node; use `device_create` for that:

```c
int major = register_chrdev(0, "mydev", &my_fops, NULL);
if (major < 0) return major;

device_create(&my_class, NULL, MKDEV(major, 0), NULL, "mydev%d", 0);
```

`device_destroy` removes a device made this way.

Position locking applies only to regular files and block devices, so character drivers must protect their own state. A driver that waits should honour `O_NONBLOCK` in `file->flags`. Wait with `wait_event_interruptible` and return its error, so that signals work.

`read` and `write` get kernel buffers. The argument of `ioctl` comes straight from the user program: if it is a pointer, use [`copy_from_user` and `copy_to_user`](memory.md#user-memory). Return `-ENOTTY` for unknown commands.

## Block devices

Disks, partitions and the page cache are described in [Block devices](block.md).

## Buses and drivers

A `bus_type` has a `match` function that decides whether a driver fits a device. When either is registered, the core pairs unbound devices with matching drivers and calls `probe`. If `probe` returns a negative code, the device stays unbound and other drivers can try; all but `-ENODEV` are logged.

`probe` and `remove` of a device never run at the same time, as `dev->lock` is held. A driver that needs several devices takes the others in `probe` with `device_claim`, and `device_release_driver` gives them back.

On `platform_bus`, a device matches a driver whose name equals its `match_name`, or its `name` if that is unset:

```c
static struct device_driver uart_driver = {
    .name = "uart",
    .bus = &platform_bus,
    .probe = uart_probe,
    .remove = uart_remove,
};

driver_register(&uart_driver);
```

`probe` runs on the caller's stack during registration, so keep it short. Store per-device state with `dev_set_drvdata` and read it with `dev_get_drvdata`.

`device_register` creates a directory in [`/sys`](sysfs.md), and a `/dev` node if `devt` is set, called `devnode` or else `name`, with permissions from the device, its class, or 0600. Devices are reference-counted: `release` is called when the last reference is dropped, and must free the structure if it was allocated.

## Shutting down

`reboot(2)` calls `device_shutdown` before the system restarts, halts or loses its power:

1. New writes to disks are held back and those that are running end, for at most 30 seconds.
2. The write caches of all disks are emptied.
3. The function `shutdown` of each driver is called, for the newest devices first.

| Driver | What it does |
|---|---|
| NVMe | Deletes the queues, and waits until the SSD has saved its tables |
| AHCI, IDE | Stops all commands. Before the power goes off, disks go into standby, which parks their heads. |
| SCSI disks (USB) | Before the power goes off, stops the motor, unless the medium is removable |
| xHCI, EHCI, UHCI | Stop the controller, so that it does not touch memory any more |

Write a `shutdown` function if your device moves data on its own or can lose some. It may sleep, but must end after a while even if the device does not answer. Do not free anything, as other code still runs. `system_state` says what comes next.

Changes that are only in the page cache are not written, as in Linux: programs call `sync` or `umount` first, which init does.

## Firmware

`<nucleus/dev/firmware.h>`

Some devices need a program that the driver loads into them. `request_firmware` reads it from `/lib/firmware/`:

```c
const struct firmware* fw;
int error = request_firmware(&fw, "nic/nic-1.2.bin", &pdev->dev);

if (error) return error;

upload(fw->data, fw->size);
release_firmware(fw);
```

It waits until the root filesystem is there, which is after the init functions. So never call it from `probe`, but from a `kernel_thread` or a work item. `firmware_request_nowarn` is the same, but does not complain about a missing file.

## PCI drivers

`kernel/dev/pci.c`, `<nucleus/dev/pci.h>`

All PCI devices are found before the drivers start. A driver lists those it is for, by vendor and device or by class:

```c
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/dev/pci.h>

static int nic_probe(struct pci_dev* dev) {
    struct pci_area* area = &dev->areas[0];

    if (!(area->flags & IORESOURCE_MEM)) return -ENODEV;

    pr_info("%s: registers at 0x%lx, irq %u\n", dev->dev.name, area->start, dev->irq);
    return 0;
}

static const struct pci_device_id nic_ids[] = {
    { .vendor = 0x8086, .device = 0x10D3 },
    { 0 },
};

static struct pci_driver nic_driver = { .name = "nic", .id_table = nic_ids, .probe = nic_probe };

static int nic_init(void) {
    return pci_register_driver(&nic_driver);
}

device_initcall(nic_init);
```

`pci_enable_device` switches the device on. If it accesses memory on its own, call `pci_set_master`, and see [Memory for devices](memory.md#memory-for-devices).

`areas` are the memory and port ranges of the device. Map memory with `ioremap`. `<nucleus/arch/pci.h>` reads and writes the configuration space.

### Interrupts

`kernel/dev/msi.c`

```c
int vectors = pci_alloc_irq_vectors(dev, 1, 1, PCI_IRQ_ALL_TYPES);

if (vectors > 0)
    irq_register(pci_irq_vector(dev, 0), nic_interrupt, nic, "nic");
```

This takes MSI-X, MSI or the interrupt line, whichever is there first. With the first two, the device sends its interrupts as messages: they are never shared, and do not depend on the line that the firmware assigned, which can be wrong in APIC mode. They need an APIC.

The second and third argument are the least and the most vectors to take. A device with several queues can ask for one for each, and register a handler for `pci_irq_vector(dev, 1)` and so on. Only MSI-X has more than one, so be prepared to get less than you asked for.

When the driver is removed, call `irq_unregister` and then `pci_free_irq_vectors`.

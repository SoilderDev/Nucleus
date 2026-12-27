# Block devices

`kernel/block/`, `kernel/mem/filemap.c`, `drivers/ata/`, `drivers/nvme/`, `<nucleus/block/blkdev.h>`

The structure and names follow Linux:

```text
/dev/sda1 → page cache → bio → request queue → driver
                             ↘ fops->submit_bio, for devices without a queue
```

| File | Contents |
|---|---|
| `bdev.c`, `ioctl.c` | Opening, `/dev` files, ioctls |
| `genhd.c` | Disks, device numbers, `/proc/partitions`, `/proc/diskstats` |
| `partition.c`, `msdos.c`, `efi.c` | Finding, adding and removing partitions |
| `bio.c` | Transfers, statistics |
| `blk_mq.c` | Request queues: merging, order, timeouts |
| `sysfs.c` | Attributes in `/sys/block` |
| `kernel/mem/filemap.c` | The page cache |
| `drivers/ata/ahci.c`, `ata_ide.c` | Drivers for ATA controllers |
| `drivers/ata/ata_disk.c`, `ata_scsi.c` | What they have in common: `/dev/sda`, and how disks and CD drives appear in `/sys` |
| `drivers/nvme/pci.c` | NVMe: queues, transfers, recovery |
| `drivers/nvme/core.c`, `ctrl.c` | NVMe: namespaces, and `/dev/nvme0` |

USB sticks and CD drives are described in [SCSI](scsi.md).

## Trying it

Create a disk and attach it. QEMU's `q35` machine has an AHCI controller with the buses `ide.0` to `ide.5`:

```sh
truncate -s 1G disk.img
printf 'label: gpt\nsize=100M\n,\n' | sfdisk disk.img

qemu-system-x86_64 -machine q35 -m 4G -smp 4 -cdrom build/kernel.iso -boot d \
    -drive if=none,id=disk,format=raw,file=disk.img -device ide-hd,drive=disk,bus=ide.0
```

Other ways to attach it, instead of the last `-device`:

| Device | Options |
|---|---|
| NVMe | `-device nvme,serial=1,drive=disk` |
| IDE | `-device piix3-ide,id=pata -device ide-hd,drive=disk,bus=pata.0` |
| USB stick | `-device qemu-xhci -device usb-storage,drive=disk` |

Keep `-boot d`: the firmware prefers a disk with a partition table to the CD. With `-machine pc`, `-hda disk.img` is enough.

[Disk filesystems](filesystems.md) shows how to format and mount the partitions.

## Partitions

The table is read when a disk is added and on `BLKRRPART`. GPT (`EFI_PARTITION`) is tried before MBR (`MSDOS_PARTITION`), including logical partitions. A damaged GPT is replaced by its backup copy. `BLKPG` changes single partitions, as `partx` and `sfdisk` do.

Partitions of `sda` have the numbers 8:1 to 8:15, and those after that a number under major 259. If the name of a disk ends in a digit, they are called `nvme0n1p1`. All numbers of NVMe disks are under major 259.

To add a format, write a function that calls `put_partition` for each entry and returns 1 if it found its table, then list it in `partition.c`.

## Using a disk in the kernel

```c
struct block_device* bdev;
int error = blkdev_get_by_path("/dev/sda1", FMODE_READ | FMODE_WRITE, holder, &bdev);
if (error) return error;

ssize_t n = bdev_read(bdev, 1024, buf, sizeof(buf));

blkdev_put(bdev, holder);
```

`holder` is any address that identifies you, such as a superblock. Others then cannot open the device with a holder or `O_EXCL`. Pass `NULL` to share it.

`bdev_read` and `bdev_write` use the page cache. `sync_blockdev` writes changes back, and `blkdev_issue_flush` makes the disk empty its own cache. For direct transfers, build a `bio` and call `submit_bio` or `submit_bio_wait`.

## Writing a driver

A driver for hardware uses a request queue. It provides two functions:

- `queue_rq` starts a request and returns. When it is done, usually in an interrupt, call `blk_mq_end_request`.
- `timeout` is called in an interrupt if that takes too long. Take note, recover in a thread, and still end the request.

A `blk_mq_tag_set` limits how many requests run at a time. Disks that share a cable share one set. `ata_ide.c` is a complete example for one request at a time, and `ahci.c` for many.

A device made of software needs no queue:

```c
#include <nucleus/block/blkdev.h>
#include <nucleus/init.h>
#include <nucleus/string.h>
#include <nucleus/mem/vmalloc.h>

#define RAMDISK_SIZE (4 << 20)

extern u64 hhdm_offset;
static u8* memory;

static void ramdisk_submit(struct bio* bio) {
    u8* at = memory + (bio->disk_sector << SECTOR_SHIFT);

    for (u32 i = 0; i < bio->vcnt; i++) {
        void* data = (void*)(bio->vecs[i].phys + hhdm_offset);

        if (bio->op == REQ_OP_READ)
            memcpy(data, at, bio->vecs[i].len);
        else if (bio->op == REQ_OP_WRITE)
            memcpy(at, data, bio->vecs[i].len);

        at += bio->vecs[i].len;
    }

    bio_endio(bio, 0);
}

static const struct block_device_operations ramdisk_ops = { .submit_bio = ramdisk_submit };

static int ramdisk_init(void) {
    struct gendisk* disk = alloc_disk();

    memory = vzalloc(RAMDISK_SIZE);
    if (!disk || !memory) return -ENOMEM;

    strncpy(disk->disk_name, "ram0", DISK_NAME_LEN - 1);
    disk->fops = &ramdisk_ops;
    set_capacity(disk, RAMDISK_SIZE / SECTOR_SIZE);

    return add_disk(disk);
}

device_initcall(ramdisk_init);
```

- Sectors are always 512 bytes. Hardware with larger blocks sets `limits.logical_block_size`; transfers are then aligned to it.
- Use `bio->disk_sector`, which already includes the start of the partition.
- Set `write_cache` if the device can lose data that it has confirmed, and handle `REQ_OP_FLUSH`.
- If the disk belongs to a device, use `device_add_disk(parent, disk)` instead of `add_disk`, so that `/sys` shows where it is attached.
- If the device wants a list of memory pages, set `limits.virt_boundary_mask`. Only the first and last piece of a request can then be a part of a page.
- For media that can be changed, set `GENHD_FL_REMOVABLE`, look for a new one in `open`, and set `media_changed`.
- If the hardware has to be stopped before the power goes off, set `shutdown` in the driver; see [Devices](devices.md#shutting-down).
- To remove a disk, call `del_gendisk`, then `put_disk`. Programs that still have it open get errors.

## The page cache

`<nucleus/mem/pagemap.h>`

A `page_mapping` holds the cached pages of one file. Block devices have one each, and so do files on disks. [Disk filesystems](vfs.md#on-a-disk) use it through the `generic_` functions.

- Changed pages are written after 30 seconds, when 10% of memory is changed, on `fsync` and `sync`, and when the device is closed for the last time.
- Clean pages are given up when memory runs out. `free` counts them as `buff/cache`.
- As in Linux, a disk and its partitions have separate caches. Do not use both at the same time.

## The ATA drivers

`ahci.c` (`SATA_AHCI`) is for the SATA controllers of all machines since about 2006. If disk and controller support it (NCQ), the disk gets up to 32 commands and does them in the order that suits it. FLUSH cannot be mixed with these, so it waits until the others are done, and new ones wait for it.

After an error, a thread resets the disk and repeats all commands that were running, one at a time. That also shows which one was the problem. NCQ is switched off if it causes errors three times. After each reset, the thread checks that it is still the same disk, and gives it up otherwise.

`ata_ide.c` (`ATA_IDE`) supports two channels with two disks each, at the traditional ports and interrupts 14 and 15. It uses bus master DMA if the firmware has set it up, and falls back to PIO after repeated errors. After an error or a timeout, a thread resets the channel and tries again.

Both also find CD drives, which get [SCSI](scsi.md) commands in packets (ATAPI). An IDE channel does nothing else during such a command.

### Changing SATA disks

Disks and CD drives on AHCI controllers can be plugged in and pulled out while the system runs. Whether that works also depends on the computer: the firmware often has a setting for "hot plug" for each port.

- Unmount a disk before you pull it out. `echo 1 > /sys/block/sdb/device/delete` also writes back its cache and stops it.
- A disk with the same serial number that comes back within a few seconds goes on as before, for example after a loose cable. Otherwise it is removed, and programs that still use it get errors.
- If a new disk is not noticed, `echo '- - -' > /sys/class/scsi_host/host1/scan` looks for one.

## The NVMe driver

`BLK_DEV_NVME` is for SSDs on PCI Express. `/dev/nvme0n1` is *namespace* 1 of controller 0. Most SSDs have only one.

There is one queue for transfers with up to 127 requests, and one for commands to the controller. If a request has no answer after 30 seconds, the driver looks whether an interrupt was lost, and otherwise resets the controller and sends all requests again. If the controller does not start any more, its disks are removed.

`/dev/nvme0` takes any command for the controller with `NVME_IOCTL_ADMIN_CMD`, which `smartctl` and `nvme` use to read its health. Commands for namespaces, `NVME_IOCTL_IO_CMD`, are missing.

| File in `/sys/class/nvme/nvme0/` | Contents |
|---|---|
| `model`, `serial`, `firmware_rev` | What it says about itself |
| `state` | `live`, `resetting` or `dead` |
| `reset_controller`, `rescan_controller` | Write 1 to reset it, or to look for namespaces |

When the system goes down, the driver deletes the queues, tells the controller to save its tables and waits until it has done so.

## Limitations

- Changing SATA disks was only tested by simulating it, because QEMU cannot do it.
- NVMe disks cannot be changed while the system runs. The driver has one queue for all CPUs, does not switch SSDs to states that save power, and does not know blocks with metadata.
- No SATA port multipliers, and no controllers in RAID mode, in which some firmware also hides NVMe disks.
- No discard (TRIM) and no I/O priorities; the readahead size is fixed.
- IDE controllers in native PCI mode are used only if they can be switched to compatibility mode.
- PIO writes are very slow under KVM, about 0.3 MB/s. DMA is not affected.

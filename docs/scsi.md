# SCSI

`kernel/scsi/`, `drivers/scsi/`, `<nucleus/scsi/scsi.h>`

USB sticks, card readers and all CD drives are controlled with SCSI commands, however they are attached. This layer keeps the two sides apart, with the structure of Linux:

```text
/dev/sda, /dev/sr0 → sd.c, sr.c → SCSI layer → host: USB storage, AHCI, IDE
```

| File | Contents |
|---|---|
| `kernel/scsi/hosts.c` | Hosts, devices, the `scsi` bus, files in `/sys` |
| `kernel/scsi/scan.c` | Finding devices |
| `kernel/scsi/lib.c` | Running commands, repeating them, understanding errors |
| `kernel/scsi/disks.c` | The names `sda`, `sdb` and so on, which all drivers share |
| `drivers/scsi/sd.c` (`BLK_DEV_SD`) | Disks |
| `drivers/scsi/sr.c` (`BLK_DEV_SR`) | CD, DVD and Blu-ray drives |

A *host* is whatever carries commands to devices: a controller, or a USB stick as a whole. Each device on it has an ID and a number below that (LUN), as in `2:0:0:0` for host 2, channel 0, ID 0 and LUN 0.

ATA disks do not use SCSI commands. They only appear in `/sys/bus/scsi`, because programs expect them there (`scsi_add_emulated`).

## Writing a host driver

```c
static int my_transfer(struct scsi_cmnd* cmd) {
    // Send cmd->cdb, move cmd->length bytes with scsi_copy_data()
    // or directly, then set cmd->status and cmd->transferred
    return 0;
}

static const struct scsi_host_ops my_ops = { .name = "my-host", .transfer = my_transfer };

struct scsi_host* host = scsi_alloc_host(&my_ops, my_data);

host->max_lun = 7;
if (!scsi_add_host(host, &pdev->dev)) scsi_scan_host(host);
```

- `transfer` gets one command at a time in a thread, and may sleep. When it returns, nothing of the command may still be running, even after a timeout.
- Return `-ENODEV` if the device is gone. `scsi_remove_host` waits for the current command and fails all others.
- The layer asks for sense data by itself if the driver has not filled in `sense`.

## Media that can be changed

`/dev/sr0` exists without a disc. Opening it then fails with `ENOMEDIUM`, unless with `O_NONBLOCK`. A new disc is noticed when the drive is opened, and gets a `change` message. While something uses the disc, the drive is locked.

If a stick or disc is taken out while it is in use, everything that has it open gets errors until it closes it, even if the same one comes back. `umount` always works.

`/dev/sr0` knows the `ioctl`s of `eject`, and those that read the state, the table of contents and the last session.

To remove a device before you unplug it, and to look for new ones:

```sh
echo 1 > /sys/block/sdb/device/delete
echo '- - -' > /sys/class/scsi_host/host0/scan
```

## Limitations

- One command at a time for each host.
- New discs are not reported before somebody opens the drive.
- No `SG_IO` and no `/dev/sg0`, so discs cannot be burned.
- No audio CDs.

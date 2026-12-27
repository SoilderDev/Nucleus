#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/mem/slab.h>
#include <nucleus/scsi/scsi.h>

// Disks that speak SCSI, such as USB sticks and card readers

#define SD_TIMEOUT 30000            // ms
#define SD_RETRIES 3
#define SD_STOP_TIMEOUT 15000
#define MODE_BYTES 192              // what Windows asks for, so that all devices can answer

#define PAGE_CACHING 0x08
#define PAGE_ALL     0x3F

struct sd_disk {
    struct scsi_device* sdev;
    struct gendisk* disk;
    int index;
    bool no_medium;
    bool locked;                    // the medium cannot be taken out
};

static int sd_prepare(struct scsi_device* sdev, struct request* rq, struct scsi_cmnd* cmd) {
    u32 factor = rq->queue->disk->limits.logical_block_size / SECTOR_SIZE;
    u64 block = rq->sector / factor;
    u32 count = rq->nr_sectors / factor;
    bool writing = rq->op == REQ_OP_WRITE;

    (void)sdev;
    cmd->timeout = SD_TIMEOUT;
    cmd->retries = SD_RETRIES;
    cmd->cdb_len = 10;

    if (rq->op == REQ_OP_FLUSH) {
        cmd->cdb[0] = SYNCHRONIZE_CACHE;
    } else if (block + count > UINT32_MAX) {
        cmd->cdb_len = 16;
        cmd->cdb[0] = writing ? WRITE_16 : READ_16;
        put_be64(cmd->cdb + 2, block);
        put_be32(cmd->cdb + 10, count);
    } else {
        cmd->cdb[0] = writing ? WRITE_10 : READ_10;
        put_be32(cmd->cdb + 2, block);
        put_be16(cmd->cdb + 7, count);
    }

    return 0;
}

// Returns the length of the answer, or 0
static u32 mode_sense(struct scsi_device* sdev, u8 page, u8* data) {
    u8 cdb[6] = { MODE_SENSE_6, 0, page, 0, MODE_BYTES };
    u32 length = 0;

    memset(data, 0, MODE_BYTES);

    if (scsi_command(sdev, cdb, sizeof(cdb), SCSI_READ, data, MODE_BYTES, 10000, &length) || length < 4) return 0;

    return length;
}

static void read_modes(struct sd_disk* sd) {
    u8* data = kmalloc(MODE_BYTES);

    sd->disk->part0->read_only = false;
    sd->disk->write_cache = false;

    if (!data) return;

    // Not all devices know the page, and then the header alone is not to be trusted
    if (mode_sense(sd->sdev, PAGE_ALL, data))
        sd->disk->part0->read_only = data[2] & 0x80;

    u32 length = mode_sense(sd->sdev, PAGE_CACHING, data);
    u32 page = 4 + data[3];

    if (page + 3 <= length && (data[page] & 0x3F) == PAGE_CACHING)
        sd->disk->write_cache = data[page + 2] & 4;

    kfree(data);
}

// Finds out about the medium. Without one, or if it is of no use, the size is 0.
static int read_medium(struct sd_disk* sd) {
    struct gendisk* disk = sd->disk;
    u64 blocks = 0;
    u32 size = 0;

    __atomic_store_n(&sd->sdev->changed, false, __ATOMIC_RELEASE);

    int result = scsi_read_capacity(sd->sdev, &blocks, &size);

    sd->no_medium = result != 0;
    set_capacity(disk, 0);

    if (result) return result;

    if (size < SECTOR_SIZE || size > PAGE_SIZE || (size & (size - 1)) || blocks > UINT64_MAX / size) {
        pr_err("%s: blocks of %u bytes are not supported\n", disk->disk_name, size);
        return -EINVAL;
    }

    disk->limits.logical_block_size = disk->limits.physical_block_size = size;
    set_capacity(disk, blocks * (size / SECTOR_SIZE));
    read_modes(sd);
    pr_info("%s: %llu %u-byte logical blocks, %llu MiB%s\n", disk->disk_name, blocks, size, blocks * size >> 20,
            disk->part0->read_only ? ", write protected" : "");

    return 0;
}

static int sd_open(struct gendisk* disk, u32 mode) {
    struct sd_disk* sd = disk->private_data;

    if (!sd->sdev->removable) return 0;

    if (!disk_in_use(disk)) {
        int result = scsi_test_medium(sd->sdev);

        if (result) {
            sd->no_medium = true;
        } else if (sd->no_medium || __atomic_load_n(&sd->sdev->changed, __ATOMIC_ACQUIRE)) {
            read_medium(sd);
            disk->media_changed = true;
        }

        if (sd->no_medium)
            set_capacity(disk, 0);
    }

    if (sd->no_medium || __atomic_load_n(&sd->sdev->changed, __ATOMIC_ACQUIRE))
        return mode & FMODE_NDELAY ? 0 : -ENOMEDIUM;

    // Not all devices can do that
    if (!sd->locked)
        sd->locked = !scsi_lock_medium(sd->sdev, true);

    return 0;
}

static void sd_release(struct gendisk* disk) {
    struct sd_disk* sd = disk->private_data;

    if (disk_in_use(disk) || !sd->locked) return;

    scsi_lock_medium(sd->sdev, false);
    sd->locked = false;
}

static int sd_ioctl(struct block_device* bdev, u32 mode, u32 cmd, void* arg) {
    struct sd_disk* sd = bdev->disk->private_data;

    (void)mode;

    return scsi_ioctl(sd->sdev, cmd, arg);
}

static int sd_getgeo(struct gendisk* disk, struct hd_geometry* geo) {
    u64 cylinders = disk->part0->nr_sectors / (255 * 63);

    geo->heads = 255;
    geo->sectors = 63;
    geo->cylinders = cylinders < 0xFFFF ? cylinders : 0xFFFF;

    return 0;
}

static void sd_free_disk(struct gendisk* disk) {
    struct sd_disk* sd = disk->private_data;

    scsi_disk_put_index(sd->index);
    put_device(&sd->sdev->dev);
    kfree(sd);
}

static const struct block_device_operations sd_fops = {
    .open = sd_open,
    .release = sd_release,
    .ioctl = sd_ioctl,
    .getgeo = sd_getgeo,
    .free_disk = sd_free_disk,
};

static int sd_probe(struct device* dev) {
    struct scsi_device* sdev = to_scsi_device(dev);
    struct sd_disk* sd = kzalloc(sizeof(*sd));
    int index = scsi_disk_get_index();
    struct gendisk* disk = sd && index >= 0 ? blk_mq_alloc_disk(&sdev->host->set, sdev) : NULL;

    if (!disk) {
        if (index >= 0)
            scsi_disk_put_index(index);

        kfree(sd);
        return -ENOMEM;
    }

    get_device(dev);
    sd->sdev = sdev;
    sd->disk = disk;
    sd->index = index;
    sdev->prepare = sd_prepare;
    disk->fops = &sd_fops;
    disk->private_data = sd;
    disk->flags = sdev->removable ? GENHD_FL_REMOVABLE : 0;
    disk->rotational = true;
    disk->limits.max_sectors = sdev->host->max_sectors;
    scsi_disk_set_name(disk, index);

    // A disk may have to be told to start its motor
    if (scsi_test_medium(sdev) == -EIO && !scsi_start_stop(sdev, true, false))
        scsi_test_medium(sdev);

    int result = read_medium(sd);

    if (result == -ENOMEDIUM)
        pr_info("%s: no medium\n", disk->disk_name);
    else if (result)
        pr_err("%s: cannot be used (%d)\n", disk->disk_name, result);

    dev_set_drvdata(dev, sd);
    result = device_add_disk(dev, disk);

    if (result)
        put_disk(disk);

    return result;
}

static void sd_remove(struct device* dev) {
    struct sd_disk* sd = dev_get_drvdata(dev);

    // Fails if the disk is gone already
    if (sd->disk->write_cache && !sd->sdev->host->gone)
        blkdev_issue_flush(sd->disk->part0);

    del_gendisk(sd->disk);
    put_disk(sd->disk);
}

// Stops the motor, so that the heads are parked before the power goes away. The cache has
// been written back already.
static void sd_shutdown(struct device* dev) {
    struct sd_disk* sd = dev_get_drvdata(dev);

    if (!sd || system_state != SYSTEM_POWER_OFF || sd->sdev->removable) return;

    struct scsi_cmnd stop = {
        .device = sd->sdev, .cdb = { START_STOP }, .cdb_len = 6, .timeout = SD_STOP_TIMEOUT, .nowait = true,
    };

    pr_info("%s: stopping\n", sd->disk->disk_name);

    // Many do not know that, and have nothing to stop
    scsi_execute(&stop);
}

static bool sd_match(u8 type) {
    return type == TYPE_DISK || type == TYPE_MOD || type == TYPE_RBC;
}

static struct scsi_driver sd_driver = {
    .driver = { .name = "sd", .probe = sd_probe, .remove = sd_remove, .shutdown = sd_shutdown },
    .match = sd_match,
};

static int sd_init(void) {
    return scsi_register_driver(&sd_driver);
}

device_initcall(sd_init);

#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/uaccess.h>
#include "ata.h"

// Disks as programs see them, no matter which driver talks to them

#define SD_MINORS 16
#define HDIO_GET_IDENTITY 0x030D
#define SCSI_IOCTL_GET_IDLUN 0x5382
#define SCSI_IOCTL_GET_BUS_NUMBER 0x5386

static int next_port = 1;
static int next_disk = 0;
static int sd_major = 0;

int ata_new_port(void) {
    return next_port++;
}

bool ata_is_disk(struct ata_disk* disk) {
    disk->lba48 = (disk->id[83] & 0xC400) == 0x4400;

    // An ATA disk that can count its sectors
    return !(disk->id[0] & 0x8000) && (disk->id[49] & 0x0200);
}

bool ata_needs_ext(const struct ata_disk* disk, const struct request* rq) {
    return disk->lba48 && (rq->sector + rq->nr_sectors > ATA_LIMIT_28 || rq->nr_sectors > ATA_MAX_SECTORS_28);
}

bool ata_error_is_final(u8 status, u8 error) {
    return (status & ATA_STATUS_ERR) && (error & (ATA_ERROR_UNC | ATA_ERROR_IDNF | ATA_ERROR_ABRT)) &&
           !(error & ATA_ERROR_ICRC);
}

cstr ata_op_name(enum req_op op) {
    return op == REQ_OP_READ ? "read" : op == REQ_OP_WRITE ? "write" : "flush";
}

static int ata_getgeo(struct gendisk* disk, struct hd_geometry* geo) {
    u64 cylinders = disk->part0->nr_sectors / (255 * 63);

    geo->heads = 255;
    geo->sectors = 63;
    geo->cylinders = cylinders < 0xFFFF ? cylinders : 0xFFFF;

    return 0;
}

static int ata_ioctl(struct block_device* bdev, u32 mode, u32 cmd, void* arg) {
    struct ata_disk* ata = bdev->disk->private_data;

    (void)mode;

    if (cmd == HDIO_GET_IDENTITY) return copy_to_user(arg, ata->id, sizeof(ata->id)) ? -EFAULT : 0;

    // Linux shows ATA disks as SCSI disks, and some programs ask for the address
    if (cmd == SCSI_IOCTL_GET_IDLUN) {
        u32 address[2] = { ata->number | (u32)(ata->port - 1) << 24, ata->port };

        return copy_to_user(arg, address, sizeof(address)) ? -EFAULT : 0;
    }

    if (cmd == SCSI_IOCTL_GET_BUS_NUMBER) return put_user(ata->port - 1, (int*)arg) ? -EFAULT : 0;

    return -ENOTTY;
}

static const struct block_device_operations ata_fops = {
    .ioctl = ata_ioctl,
    .getgeo = ata_getgeo,
};

// Text in the identification has its bytes swapped and is filled with blanks
static void id_string(const u16* words, int count, char* out) {
    int length = 0;

    for (int i = 0; i < count; i++) {
        out[length++] = words[i] >> 8;
        out[length++] = words[i];
    }

    while (length && (out[length - 1] == ' ' || !out[length - 1]))
        length--;

    out[length] = '\0';
}

static void disk_name(int number, char* out, usize size) {
    char letters[8];
    int count = 0;

    // sda to sdz, then sdaa
    for (number++; number > 0; number /= 26)
        letters[count++] = 'a' + --number % 26;

    usize pos = snprintf(out, size, "sd");

    while (count && pos + 1 < size)
        out[pos++] = letters[--count];

    out[pos] = '\0';
}

int ata_add_disk(struct ata_disk* ata, struct device* host, struct blk_mq_tag_set* set, void* queuedata, cstr mode,
                 u32 max_segments) {
    const u16* id = ata->id;
    char model[41], revision[9];
    u64 sectors = id[60] | (u32)id[61] << 16;

    if (ata->lba48)
        sectors = id[100] | (u64)id[101] << 16 | (u64)id[102] << 32 | (u64)id[103] << 48;

    if (!sectors) return -ENODEV;

    struct gendisk* disk = blk_mq_alloc_disk(set, queuedata);
    if (!disk) return -ENOMEM;

    ata->disk = disk;
    disk->major = sd_major;
    disk->first_minor = next_disk * SD_MINORS;
    disk->minors = SD_MINORS;
    disk->fops = &ata_fops;
    disk->private_data = ata;
    disk->write_cache = id[85] & 0x20;
    disk->rotational = id[217] != 1;
    disk->limits.max_sectors = ata->lba48 ? ATA_MAX_SECTORS_48 : ATA_MAX_SECTORS_28;

    if (max_segments)
        disk->limits.max_segments = max_segments;

    // Word 106 is only valid with these bits
    if ((id[106] & 0xE000) == 0x6000)
        disk->limits.physical_block_size = SECTOR_SIZE << (id[106] & 0xF);

    disk_name(next_disk, disk->disk_name, sizeof(disk->disk_name));
    set_capacity(disk, sectors);
    id_string(id + 27, 20, model);
    id_string(id + 23, 4, revision);
    pr_info("ata%d.%02d: %s, %s%s\n", ata->port, ata->number, model, mode, ata->lba48 ? ", LBA48" : "");
    pr_info("%s: %llu 512-byte logical blocks, %llu MiB\n", disk->disk_name, sectors, sectors / 2048);

    if ((id[106] & 0xD000) == 0x5000) {
        pr_warn("%s: logical blocks of this size are not supported\n", disk->disk_name);
        put_disk(disk);
        return -EINVAL;
    }

    int result = device_add_disk(ata_add_scsi_device(host, ata, set->queue_depth, model, revision), disk);

    if (result < 0)
        put_disk(disk);
    else
        next_disk++;

    return result;
}

static int ata_init(void) {
    sd_major = register_blkdev(SCSI_DISK0_MAJOR, "sd") < 0 ? 0 : SCSI_DISK0_MAJOR;

    return 0;
}

subsys_initcall(ata_init);

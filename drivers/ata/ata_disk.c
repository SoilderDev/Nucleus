#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/mem/slab.h>
#include <nucleus/uaccess.h>
#include "ata.h"

// Disks as programs see them, no matter which driver talks to them

#define HDIO_GET_IDENTITY 0x030D

// Belongs to the disk, which programs can still have open when the driver has another one
struct ata_gendisk {
    struct scsi_device* sdev;
    int index;
    u16 id[ATA_ID_WORDS];
};

static int next_port = 1;

int ata_new_port(void) {
    return next_port++;
}

bool ata_is_disk(struct ata_disk* disk) {
    disk->lba48 = (disk->id[83] & 0xC400) == 0x4400;

    // An ATA disk that can count its sectors
    return !(disk->id[0] & 0x8000) && (disk->id[49] & 0x0200);
}

u32 atapi_packet_length(const u16* id) {
    if ((id[0] & 0xC000) != 0x8000) return 0;

    return (id[0] & 3) == 1 ? 16 : 12;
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
    struct ata_gendisk* own = bdev->disk->private_data;

    (void)mode;

    if (cmd == HDIO_GET_IDENTITY) return copy_to_user(arg, own->id, sizeof(own->id)) ? -EFAULT : 0;

    // Linux shows ATA disks as SCSI disks, and some programs ask for the address
    return scsi_ioctl(own->sdev, cmd, arg);
}

static void ata_free_disk(struct gendisk* disk) {
    struct ata_gendisk* own = disk->private_data;

    scsi_disk_put_index(own->index);
    put_device(&own->sdev->dev);
    kfree(own);
}

static const struct block_device_operations ata_fops = {
    .ioctl = ata_ioctl,
    .getgeo = ata_getgeo,
    .free_disk = ata_free_disk,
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

int ata_add_disk(struct ata_disk* ata, struct scsi_host* host, struct blk_mq_tag_set* set, void* queuedata, cstr mode,
                 u32 max_segments) {
    const u16* id = ata->id;
    char model[41], revision[9];
    u64 sectors = id[60] | (u32)id[61] << 16;

    if (ata->lba48)
        sectors = id[100] | (u64)id[101] << 16 | (u64)id[102] << 32 | (u64)id[103] << 48;

    if (!sectors) return -ENODEV;

    id_string(id + 27, 20, model);
    id_string(id + 23, 4, revision);
    pr_info("ata%d.%02d: %s, %s%s\n", ata->port, ata->number, model, mode, ata->lba48 ? ", LBA48" : "");

    if ((id[106] & 0xD000) == 0x5000) {
        pr_warn("ata%d.%02d: logical blocks of this size are not supported\n", ata->port, ata->number);
        return -EINVAL;
    }

    // The end of the revision says more, if it does not fit
    usize length = strlen(revision);
    struct ata_gendisk* own = kzalloc(sizeof(*own));
    int index = scsi_disk_get_index();
    struct gendisk* disk = own && index >= 0 ? blk_mq_alloc_disk(set, queuedata) : NULL;
    struct scsi_device* sdev = disk ? scsi_add_emulated(host, ata->number, "ATA", model,
                                                        length > 4 ? revision + length - 4 : revision,
                                                        set->queue_depth) : NULL;

    if (!sdev) {
        if (index >= 0)
            scsi_disk_put_index(index);

        put_disk(disk);
        kfree(own);
        return -ENOMEM;
    }

    get_device(&sdev->dev);
    own->sdev = sdev;
    own->index = index;
    memcpy(own->id, id, sizeof(own->id));
    disk->fops = &ata_fops;
    disk->private_data = own;
    disk->write_cache = id[85] & 0x20;
    disk->rotational = id[217] != 1;
    disk->limits.max_sectors = ata->lba48 ? ATA_MAX_SECTORS_48 : ATA_MAX_SECTORS_28;

    if (max_segments)
        disk->limits.max_segments = max_segments;

    // Word 106 is only valid with these bits
    if ((id[106] & 0xE000) == 0x6000)
        disk->limits.physical_block_size = SECTOR_SIZE << (id[106] & 0xF);

    scsi_disk_set_name(disk, index);
    set_capacity(disk, sectors);
    pr_info("%s: %llu 512-byte logical blocks, %llu MiB\n", disk->disk_name, sectors, sectors / 2048);

    // The interrupt handler can need them as soon as the disk is there
    ata->disk = disk;
    ata->sdev = sdev;

    int result = device_add_disk(&sdev->dev, disk);

    if (result < 0) {
        ata->disk = NULL;
        put_disk(disk);
        scsi_remove_device(sdev);
    }

    return result;
}

void ata_remove_disk(struct ata_disk* ata) {
    struct gendisk* disk = ata->disk;

    if (!disk) return;

    pr_info("ata%d.%02d: %s is gone\n", ata->port, ata->number, disk->disk_name);
    del_gendisk(disk);
    ata->disk = NULL;
    put_disk(disk);
    scsi_remove_device(ata->sdev);
    ata->sdev = NULL;
}

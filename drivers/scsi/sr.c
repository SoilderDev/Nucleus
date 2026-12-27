#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/uaccess.h>
#include <nucleus/mem/slab.h>
#include <nucleus/scsi/scsi.h>

// CD, DVD and Blu-ray drives, for reading

#define SCSI_CDROM_MAJOR 11
#define MAX_DRIVES 32
#define SR_TIMEOUT 30000            // ms
#define SR_RETRIES 3
#define SR_BLOCK   2048

#define CDROMREADTOCHDR     0x5305
#define CDROMREADTOCENTRY   0x5306
#define CDROMEJECT          0x5309
#define CDROMMULTISESSION   0x5310
#define CDROM_SET_OPTIONS   0x5320
#define CDROM_CLEAR_OPTIONS 0x5321
#define CDROM_SELECT_SPEED  0x5322
#define CDROM_MEDIA_CHANGED 0x5325
#define CDROM_DRIVE_STATUS  0x5326
#define CDROM_DISC_STATUS   0x5327
#define CDROM_LOCKDOOR      0x5329
#define CDROM_GET_CAPABILITY 0x5331

#define CDS_NO_INFO         0
#define CDS_NO_DISC         1
#define CDS_TRAY_OPEN       2
#define CDS_DRIVE_NOT_READY 3
#define CDS_DISC_OK         4
#define CDS_AUDIO           100
#define CDS_DATA_1          101
#define CDS_MIXED           105

#define CDC_CLOSE_TRAY      0x1
#define CDC_OPEN_TRAY       0x2
#define CDC_LOCK            0x4
#define CDC_SELECT_SPEED    0x8
#define CDC_MULTI_SESSION   0x20
#define CDC_MEDIA_CHANGED   0x80

#define CDO_LOCK            0x4     // while a disc is in use, which is the default

#define CDROM_LBA 1
#define CDROM_MSF 2
#define FRAMES_PER_SECOND 75
#define LEAD_IN_FRAMES    150

#define TOC_TRACKS   0
#define TOC_SESSIONS 1
#define TOC_BYTES    12

union cdrom_addr {
    struct {
        u8 minute, second, frame;
    } msf;
    i32 lba;
};

struct cdrom_tochdr {
    u8 first, last;
};

struct cdrom_tocentry {
    u8 track;
    u8 adr : 4, ctrl : 4;
    u8 format;
    union cdrom_addr addr;
    u8 datamode;
};

struct cdrom_multisession {
    union cdrom_addr addr;
    u8 xa_flag;
    u8 addr_format;
};

struct sr_drive {
    struct scsi_device* sdev;
    struct gendisk* disk;
    int index;
    bool no_medium;
    bool changed;                   // since a program has asked
    bool locked;
    u32 options;
};

static u32 used_drives = 0;
static mutex_t drives_lock = MUTEX_INIT;

static int sr_prepare(struct scsi_device* sdev, struct request* rq, struct scsi_cmnd* cmd) {
    (void)sdev;

    if (rq->op != REQ_OP_READ) return -EROFS;

    cmd->timeout = SR_TIMEOUT;
    cmd->retries = SR_RETRIES;
    cmd->cdb_len = 10;
    cmd->cdb[0] = READ_10;
    put_be32(cmd->cdb + 2, rq->sector / (SR_BLOCK / SECTOR_SIZE));
    put_be16(cmd->cdb + 7, rq->nr_sectors / (SR_BLOCK / SECTOR_SIZE));

    return 0;
}

static void read_medium(struct sr_drive* sr) {
    u64 blocks = 0;
    u32 size;

    __atomic_store_n(&sr->sdev->changed, false, __ATOMIC_RELEASE);

    // The size of a block can be that of audio data, but we only read 2048 bytes anyway
    int result = scsi_read_capacity(sr->sdev, &blocks, &size);

    sr->no_medium = result != 0;
    sr->changed = true;
    set_capacity(sr->disk, result ? 0 : blocks * (SR_BLOCK / SECTOR_SIZE));

    if (!result)
        pr_info("%s: disc with %llu MiB\n", sr->disk->disk_name, blocks * SR_BLOCK >> 20);
}

static int sr_open(struct gendisk* disk, u32 mode) {
    struct sr_drive* sr = disk->private_data;

    if ((mode & FMODE_WRITE) && !(mode & FMODE_NDELAY)) return -EROFS;

    if (!disk_in_use(disk)) {
        // Programs that only want to know the state or open the tray need not wait
        struct scsi_cmnd test = {
            .device = sr->sdev, .cdb = { TEST_UNIT_READY }, .cdb_len = 6, .timeout = SR_TIMEOUT, .retries = 1,
            .nowait = mode & FMODE_NDELAY,
        };

        int result = scsi_execute(&test);

        // Right after a change, the first answer can be about the time in between
        if (result == -ENOMEDIUM)
            result = scsi_execute(&test);

        if (result) {
            sr->no_medium = true;
        } else if (sr->no_medium || __atomic_load_n(&sr->sdev->changed, __ATOMIC_ACQUIRE)) {
            read_medium(sr);
            disk->media_changed = true;
        }

        if (sr->no_medium)
            set_capacity(disk, 0);
    }

    if (mode & FMODE_NDELAY) return 0;
    if (sr->no_medium || __atomic_load_n(&sr->sdev->changed, __ATOMIC_ACQUIRE)) return -ENOMEDIUM;

    if (!sr->locked && (sr->options & CDO_LOCK))
        sr->locked = !scsi_lock_medium(sr->sdev, true);

    return 0;
}

static void sr_release(struct gendisk* disk) {
    struct sr_drive* sr = disk->private_data;

    if (disk_in_use(disk) || !sr->locked) return;

    scsi_lock_medium(sr->sdev, false);
    sr->locked = false;
}

static int read_toc(struct sr_drive* sr, u8 format, u8 track, bool msf, u8* data) {
    u8 cdb[10] = { READ_TOC, msf ? 2 : 0, format, 0, 0, 0, track, 0, TOC_BYTES };
    u8* buffer = kzalloc(TOC_BYTES);
    u32 length = 0;

    if (!buffer) return -ENOMEM;

    int result = scsi_command(sr->sdev, cdb, sizeof(cdb), SCSI_READ, buffer, TOC_BYTES, SR_TIMEOUT, &length);

    memcpy(data, buffer, TOC_BYTES);
    kfree(buffer);

    return result ? result : length < 4 ? -EIO : 0;
}

// Discs can be written in several sessions. The last one has the valid directories.
static u32 sr_last_session(struct gendisk* disk) {
    u8 toc[TOC_BYTES];

    // DVDs and many virtual drives do not have this list
    if (read_toc(disk->private_data, TOC_SESSIONS, 0, false, toc) || toc[2] >= toc[3]) return 0;

    return get_be32(toc + 8);
}

static int drive_status(struct sr_drive* sr) {
    struct scsi_cmnd test = {
        .device = sr->sdev, .cdb = { TEST_UNIT_READY }, .cdb_len = 6, .timeout = SR_TIMEOUT, .retries = 1,
        .nowait = true,
    };
    u8 ascq;
    int result = scsi_execute(&test);

    if (!result) return CDS_DISC_OK;
    if (result != -ENOMEDIUM) return CDS_DRIVE_NOT_READY;

    scsi_sense(&test, NULL, &ascq);

    if (ascq == 1) return CDS_NO_DISC;
    if (ascq == 2) return CDS_TRAY_OPEN;

    // Not all drives say it there
    u8 cdb[10] = { GET_EVENT_STATUS, 1, 0, 0, 1 << 4, 0, 0, 0, 8 };
    u8* data = kzalloc(8);
    u32 length = 0;
    int status = CDS_NO_DISC;

    if (data && !scsi_command(sr->sdev, cdb, sizeof(cdb), SCSI_READ, data, 8, SR_TIMEOUT, &length) && length >= 6 &&
        (data[2] & 7) == 4 && (data[5] & 1))
        status = CDS_TRAY_OPEN;

    kfree(data);

    return status;
}

static int disc_status(struct sr_drive* sr) {
    u8 toc[TOC_BYTES];
    int status = drive_status(sr), audio = 0, data = 0;

    if (status != CDS_DISC_OK) return status;
    if (read_toc(sr, TOC_TRACKS, 0, false, toc)) return CDS_NO_INFO;

    for (int track = toc[2], last = toc[3]; track <= last; track++) {
        if (read_toc(sr, TOC_TRACKS, track, false, toc)) return CDS_NO_INFO;

        if (toc[5] & 4)
            data++;
        else
            audio++;
    }

    return audio && data ? CDS_MIXED : audio ? CDS_AUDIO : CDS_DATA_1;
}

static int read_toc_header(struct sr_drive* sr, void* arg) {
    u8 toc[TOC_BYTES];
    int result = read_toc(sr, TOC_TRACKS, 0, false, toc);

    if (result) return result;

    struct cdrom_tochdr header = { toc[2], toc[3] };

    return copy_to_user(arg, &header, sizeof(header)) ? -EFAULT : 0;
}

static int read_toc_entry(struct sr_drive* sr, void* arg) {
    struct cdrom_tocentry entry;
    u8 toc[TOC_BYTES];

    if (copy_from_user(&entry, arg, sizeof(entry))) return -EFAULT;
    if (entry.format != CDROM_LBA && entry.format != CDROM_MSF) return -EINVAL;

    int result = read_toc(sr, TOC_TRACKS, entry.track, entry.format == CDROM_MSF, toc);

    if (result) return result;

    entry.adr = toc[5] >> 4;
    entry.ctrl = toc[5] & 0xF;
    entry.datamode = toc[5] & 4 ? 1 : 0;

    if (entry.format == CDROM_MSF) {
        entry.addr.msf.minute = toc[9];
        entry.addr.msf.second = toc[10];
        entry.addr.msf.frame = toc[11];
    } else {
        entry.addr.lba = get_be32(toc + 8);
    }

    return copy_to_user(arg, &entry, sizeof(entry)) ? -EFAULT : 0;
}

static int read_multisession(struct sr_drive* sr, void* arg) {
    struct cdrom_multisession info;

    if (copy_from_user(&info, arg, sizeof(info))) return -EFAULT;
    if (info.addr_format != CDROM_LBA && info.addr_format != CDROM_MSF) return -EINVAL;

    u32 start = sr_last_session(sr->disk);

    info.xa_flag = start != 0;

    if (info.addr_format == CDROM_MSF) {
        u32 frames = start + LEAD_IN_FRAMES;

        info.addr.msf.minute = frames / FRAMES_PER_SECOND / 60;
        info.addr.msf.second = frames / FRAMES_PER_SECOND % 60;
        info.addr.msf.frame = frames % FRAMES_PER_SECOND;
    } else {
        info.addr.lba = start;
    }

    return copy_to_user(arg, &info, sizeof(info)) ? -EFAULT : 0;
}

static int select_speed(struct sr_drive* sr, u64 speed) {
    // In kB/s, with 177 for the speed of a music player. 0: as fast as possible.
    u32 rate = !speed || speed > 0xFFFF / 177 ? 0xFFFF : speed * 177;
    u8 cdb[12] = { SET_CD_SPEED, 0, rate >> 8, rate, 0xFF, 0xFF };

    return scsi_command(sr->sdev, cdb, sizeof(cdb), SCSI_NONE, NULL, 0, SR_TIMEOUT, NULL);
}

static int sr_ioctl(struct block_device* bdev, u32 mode, u32 cmd, void* arg) {
    struct sr_drive* sr = bdev->disk->private_data;
    u64 value = (u64)arg;
    int result;

    (void)mode;

    switch (cmd) {
    case CDROMEJECT:
        // Not while somebody else reads it
        if (__atomic_load_n(&bdev->openers, __ATOMIC_RELAXED) > 1) return -EBUSY;

        mutex_lock(&bdev->disk->open_mutex);

        if (sr->locked)
            scsi_lock_medium(sr->sdev, false);

        sr->locked = false;
        result = scsi_start_stop(sr->sdev, false, true);
        mutex_unlock(&bdev->disk->open_mutex);

        return result;
    case CDROM_LOCKDOOR:
        mutex_lock(&bdev->disk->open_mutex);
        result = scsi_lock_medium(sr->sdev, value);

        if (!result)
            sr->locked = value;

        mutex_unlock(&bdev->disk->open_mutex);

        return result;
    case CDROM_SET_OPTIONS:
    case CDROM_CLEAR_OPTIONS:
        if (value & ~(u64)CDO_LOCK) return -ENOSYS;

        sr->options = cmd == CDROM_SET_OPTIONS ? sr->options | value : sr->options & ~value;

        return sr->options;
    case CDROM_SELECT_SPEED:
        return select_speed(sr, value);
    case CDROM_MEDIA_CHANGED:
        drive_status(sr);
        result = sr->changed || __atomic_load_n(&sr->sdev->changed, __ATOMIC_ACQUIRE);
        sr->changed = false;

        return result;
    case CDROM_DRIVE_STATUS:
        return drive_status(sr);
    case CDROM_DISC_STATUS:
        return disc_status(sr);
    case CDROM_GET_CAPABILITY:
        return CDC_CLOSE_TRAY | CDC_OPEN_TRAY | CDC_LOCK | CDC_SELECT_SPEED | CDC_MULTI_SESSION | CDC_MEDIA_CHANGED;
    case CDROMREADTOCHDR:
        return read_toc_header(sr, arg);
    case CDROMREADTOCENTRY:
        return read_toc_entry(sr, arg);
    case CDROMMULTISESSION:
        return read_multisession(sr, arg);
    default:
        return scsi_ioctl(sr->sdev, cmd, arg);
    }
}

static void put_index(int index) {
    mutex_lock(&drives_lock);
    used_drives &= ~(1U << index);
    mutex_unlock(&drives_lock);
}

static void sr_free_disk(struct gendisk* disk) {
    struct sr_drive* sr = disk->private_data;

    put_index(sr->index);
    put_device(&sr->sdev->dev);
    kfree(sr);
}

static const struct block_device_operations sr_fops = {
    .open = sr_open,
    .release = sr_release,
    .ioctl = sr_ioctl,
    .last_session = sr_last_session,
    .free_disk = sr_free_disk,
};

static int sr_probe(struct device* dev) {
    struct scsi_device* sdev = to_scsi_device(dev);
    int index = -1;

    mutex_lock(&drives_lock);

    if (~used_drives) {
        index = __builtin_ctz(~used_drives);
        used_drives |= 1U << index;
    }

    mutex_unlock(&drives_lock);

    if (index < 0) return -ENOSPC;

    struct sr_drive* sr = kzalloc(sizeof(*sr));
    struct gendisk* disk = sr ? blk_mq_alloc_disk(&sdev->host->set, sdev) : NULL;

    if (!disk) {
        put_index(index);
        kfree(sr);
        return -ENOMEM;
    }

    get_device(dev);
    sr->sdev = sdev;
    sr->disk = disk;
    sr->index = index;
    sr->options = CDO_LOCK;
    // The disc is looked at when somebody opens the drive
    sr->no_medium = true;
    sdev->prepare = sr_prepare;
    snprintf(disk->disk_name, sizeof(disk->disk_name), "sr%d", index);
    disk->major = SCSI_CDROM_MAJOR;
    disk->first_minor = index;
    disk->minors = 1;
    disk->flags = GENHD_FL_REMOVABLE | GENHD_FL_NO_PART;
    disk->fops = &sr_fops;
    disk->private_data = sr;
    disk->rotational = true;
    disk->part0->read_only = true;
    disk->limits.logical_block_size = SR_BLOCK;
    disk->limits.max_sectors = sdev->host->max_sectors;
    pr_info("%s: %s %s\n", disk->disk_name, sdev->vendor, sdev->model);
    dev_set_drvdata(dev, sr);

    int result = device_add_disk(dev, disk);

    if (result)
        put_disk(disk);

    return result;
}

static void sr_remove(struct device* dev) {
    struct sr_drive* sr = dev_get_drvdata(dev);

    del_gendisk(sr->disk);
    put_disk(sr->disk);
}

static bool sr_match(u8 type) {
    return type == TYPE_ROM || type == TYPE_WORM;
}

static struct scsi_driver sr_driver = {
    .driver = { .name = "sr", .probe = sr_probe, .remove = sr_remove },
    .match = sr_match,
};

static int sr_init(void) {
    register_blkdev(SCSI_CDROM_MAJOR, "sr");

    return scsi_register_driver(&sr_driver);
}

device_initcall(sr_init);

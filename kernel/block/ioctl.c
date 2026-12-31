#include <nucleus/uaccess.h>
#include "internal.h"

#define BLKROSET      0x125D
#define BLKROGET      0x125E
#define BLKRRPART     0x125F
#define BLKGETSIZE    0x1260
#define BLKFLSBUF     0x1261
#define BLKRASET      0x1262
#define BLKRAGET      0x1263
#define BLKFRASET     0x1264
#define BLKFRAGET     0x1265
#define BLKSECTGET    0x1267
#define BLKSSZGET     0x1268
#define BLKPG         0x1269
#define BLKBSZGET     0x80081270
#define BLKBSZSET     0x40081271
#define BLKGETSIZE64  0x80081272
#define BLKDISCARD    0x1277
#define BLKIOMIN      0x1278
#define BLKIOOPT      0x1279
#define BLKALIGNOFF   0x127A
#define BLKPBSZGET    0x127B
#define BLKDISCARDZEROES 0x127C
#define BLKSECDISCARD 0x127D
#define BLKROTATIONAL 0x127E
#define BLKZEROOUT    0x127F
#define BLKGETDISKSEQ 0x80081280
#define HDIO_GETGEO   0x0301

#define BLKPG_ADD_PARTITION    1
#define BLKPG_DEL_PARTITION    2
#define BLKPG_RESIZE_PARTITION 3

#define ZERO_CHUNK (1024 * 1024)

struct blkpg_ioctl_arg {
    int op;
    int flags;
    int datalen;
    void* data;
};

struct blkpg_partition {
    i64 start;                      // in bytes
    i64 length;
    int pno;
    char devname[64];
    char volname[64];
};

static int put_int(void* arg, int value) {
    return put_user(value, (int*)arg) ? -EFAULT : 0;
}

static int put_long(void* arg, u64 value) {
    return put_user(value, (u64*)arg) ? -EFAULT : 0;
}

static int blkpg(struct block_device* bdev, void* user) {
    struct blkpg_ioctl_arg arg;
    struct blkpg_partition p;

    if (!capable(CAP_SYS_ADMIN)) return -EACCES;
    if (copy_from_user(&arg, user, sizeof(arg)) || copy_from_user(&p, arg.data, sizeof(p))) return -EFAULT;
    if (bdev->partno || p.pno <= 0) return -EINVAL;

    struct gendisk* disk = bdev->disk;
    u32 mask = bdev_logical_block_size(bdev) - 1;
    bool resizing = arg.op != BLKPG_DEL_PARTITION;
    sector_t start = (u64)p.start >> SECTOR_SHIFT;
    sector_t length = (u64)p.length >> SECTOR_SHIFT;
    int result;

    if (disk->flags & GENHD_FL_NO_PART) return -EINVAL;
    if (resizing && (p.start < 0 || p.length <= 0 || p.start + (u64)p.length > INT64_MAX)) return -EINVAL;
    if (resizing && ((p.start | p.length) & mask)) return -EINVAL;

    mutex_lock(&disk->open_mutex);

    switch (arg.op) {
    case BLKPG_ADD_PARTITION:
        if (start + length > bdev->nr_sectors)
            result = -EINVAL;
        else if (partition_overlaps(disk, start, length, 0))
            result = -EBUSY;
        else
            result = bdev_add_partition(disk, p.pno, start, length, NULL);
        break;
    case BLKPG_DEL_PARTITION:
        result = bdev_del_partition(disk, p.pno);
        break;
    case BLKPG_RESIZE_PARTITION:
        result = start + length > bdev->nr_sectors ? -EINVAL : bdev_resize_partition(disk, p.pno, start, length);
        break;
    default:
        result = -EINVAL;
        break;
    }

    mutex_unlock(&disk->open_mutex);

    return result;
}

static int reread_partitions(struct file* file, struct block_device* bdev) {
    struct gendisk* disk = bdev->disk;

    if (!capable(CAP_SYS_ADMIN)) return -EACCES;
    if (bdev->partno) return -EINVAL;

    mutex_lock(&disk->open_mutex);

    // Somebody else may rely on the disk staying as it is
    bool busy = (bdev->holder && bdev->holder != file) || disk->partition_holders;
    int result = busy ? -EBUSY : rescan_partitions(disk);

    mutex_unlock(&disk->open_mutex);

    return result;
}

static int zero_range(struct block_device* bdev, u32 mode, void* arg) {
    u64 range[2];
    u32 mask = bdev_logical_block_size(bdev) - 1;

    if (!(mode & FMODE_WRITE)) return -EBADF;
    if (copy_from_user(range, arg, sizeof(range))) return -EFAULT;
    if (bdev_read_only(bdev)) return -EPERM;
    if (((range[0] | range[1]) & mask) || !range[1]) return -EINVAL;
    if (range[0] > bdev_nr_bytes(bdev) || range[1] > bdev_nr_bytes(bdev) - range[0]) return -EINVAL;

    u8* zeros = kzalloc(PAGE_SIZE);
    if (!zeros) return -ENOMEM;

    int error = filemap_write_and_wait(&bdev->mapping, range[0], range[0] + range[1] - 1);

    for (u64 done = 0; done < range[1] && !error;) {
        usize chunk = range[1] - done < ZERO_CHUNK ? range[1] - done : ZERO_CHUNK;

        error = blkdev_rw(bdev, REQ_OP_WRITE, range[0] + done, NULL, chunk);

        for (usize i = 0; i < chunk && !error; i += PAGE_SIZE)
            filemap_update(&bdev->mapping, range[0] + done + i, zeros, chunk - i < PAGE_SIZE ? chunk - i : PAGE_SIZE);

        done += chunk;
    }

    kfree(zeros);

    return error;
}

static int get_geometry(struct block_device* bdev, void* arg) {
    struct hd_geometry geo = { 0 };

    if (!arg) return -EINVAL;
    if (!bdev->disk->fops->getgeo) return -ENOTTY;

    int error = bdev->disk->fops->getgeo(bdev->disk, &geo);
    if (error) return error;

    geo.start = bdev->start_sect;

    return copy_to_user(arg, &geo, sizeof(geo)) ? -EFAULT : 0;
}

int blkdev_ioctl(struct file* file, u64 cmd, void* arg) {
    struct block_device* bdev = file->private_data;
    struct gendisk* disk = bdev->disk;
    int value;

    switch ((u32)cmd) {
    case BLKROSET:
        if (!capable(CAP_SYS_ADMIN)) return -EACCES;
        if (get_user(value, (int*)arg)) return -EFAULT;

        bdev->read_only = value;
        return 0;
    case BLKROGET:
        return put_int(arg, bdev_read_only(bdev));
    case BLKRRPART:
        return reread_partitions(file, bdev);
    case BLKGETSIZE:
        return put_long(arg, bdev->nr_sectors);
    case BLKGETSIZE64:
        return put_long(arg, bdev_nr_bytes(bdev));
    case BLKFLSBUF:
        if (!capable(CAP_SYS_ADMIN)) return -EACCES;

        sync_blockdev(bdev);
        return 0;
    case BLKRASET:
    case BLKFRASET:
        // The readahead is fixed
        return capable(CAP_SYS_ADMIN) ? 0 : -EACCES;
    case BLKRAGET:
    case BLKFRAGET:
        return arg ? put_long(arg, READAHEAD_PAGES * PAGE_SIZE / SECTOR_SIZE) : -EINVAL;
    case BLKSECTGET: {
        u32 sectors = disk->limits.max_sectors;

        return put_user((u16)(sectors < 0xFFFF ? sectors : 0xFFFF), (u16*)arg) ? -EFAULT : 0;
    }
    case BLKSSZGET:
        return put_int(arg, bdev_logical_block_size(bdev));
    case BLKPBSZGET:
    case BLKIOMIN:
        return put_int(arg, disk->limits.physical_block_size);
    case BLKIOOPT:
    case BLKALIGNOFF:
    case BLKDISCARDZEROES:
        return put_int(arg, 0);
    case BLKBSZGET:
        return put_int(arg, PAGE_SIZE);
    case BLKBSZSET:
        if (!capable(CAP_SYS_ADMIN)) return -EACCES;
        if (!arg) return -EINVAL;
        if (get_user(value, (int*)arg)) return -EFAULT;

        // Only matters for the size of buffers, which are always pages here
        return value < (int)bdev_logical_block_size(bdev) || value > PAGE_SIZE || (value & (value - 1)) ? -EINVAL : 0;
    case BLKROTATIONAL:
        return put_user((u16)disk->rotational, (u16*)arg) ? -EFAULT : 0;
    case BLKGETDISKSEQ:
        return put_long(arg, disk->diskseq);
    case BLKPG:
        return blkpg(bdev, arg);
    case BLKZEROOUT:
        return zero_range(bdev, file->mode, arg);
    case BLKDISCARD:
    case BLKSECDISCARD:
        return file->mode & FMODE_WRITE ? -EOPNOTSUPP : -EBADF;
    case HDIO_GETGEO:
        return get_geometry(bdev, arg);
    default:
        return disk->fops->ioctl ? disk->fops->ioctl(bdev, file->mode, cmd, arg) : -ENOTTY;
    }
}

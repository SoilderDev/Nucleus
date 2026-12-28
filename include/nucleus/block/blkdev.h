#ifndef _BLKDEV_H
#define _BLKDEV_H

#include <nucleus/block/bio.h>
#include <nucleus/dev/device.h>
#include <nucleus/mem/pagemap.h>

#define SCSI_DISK0_MAJOR 8

#define DISK_NAME_LEN  32
#define DISK_MAX_PARTS 256          // including number 0, the disk

struct gendisk;
struct request_queue;
struct seq_file;

struct hd_geometry {
    u8 heads;
    u8 sectors;
    u16 cylinders;
    u64 start;
};

struct partition_info {
    char uuid[37];
    char name[73];                  // in UTF-8
};

struct disk_stats {
    u64 ios[2], merges[2], sectors[2], ticks[2];
    u64 flushes, flush_ticks;
    u64 io_ticks;                   // with at least one transfer running
    u64 stamp;
    u32 in_flight;
};

// A disk or one of its partitions
struct block_device {
    struct device dev;
    struct gendisk* disk;
    u32 partno;                     // 0: the whole disk
    sector_t start_sect;
    sector_t nr_sectors;
    bool read_only;
    struct partition_info info;

    // Protected by disk->open_mutex
    u32 openers;
    void* holder;                   // has it to itself
    u32 holders;

    struct page_mapping mapping;
    struct disk_stats stats;        // protected by stats_lock
    struct list_head node;          // all devices
    struct list_head part_node;     // in disk->partitions, by number
};

struct block_device_operations {
    // Handles a bio without a request queue, for devices made of software. Calls
    // bio_endio() when it is done.
    void (*submit_bio)(struct bio* bio);

    // The rest is optional. `mode` is FMODE_READ, FMODE_WRITE and FMODE_NDELAY. open()
    // sets disk->media_changed if there is another medium than before, but only while
    // nobody else uses the disk.
    int  (*open)(struct gendisk* disk, u32 mode);
    void (*release)(struct gendisk* disk);
    int  (*ioctl)(struct block_device* bdev, u32 mode, u32 cmd, void* arg); // -ENOTTY: not mine
    int  (*getgeo)(struct gendisk* disk, struct hd_geometry* geo);
    u32  (*last_session)(struct gendisk* disk); // of a CD: the block where it starts
    void (*free_disk)(struct gendisk* disk);    // no references are left
};

struct queue_limits {
    u32 logical_block_size;         // smallest transfer
    u32 physical_block_size;        // smallest one that needs no read before a write
    u32 max_sectors;                // per request
    u32 max_segments;
    // If not 0, a request may only go from one piece of memory to another where both
    // addresses have none of these bits, or where the second piece follows the first. For
    // devices that get a list of pages, of which only the first and last can be partial.
    u32 virt_boundary_mask;
};

static inline bool limits_allow_gap(const struct queue_limits* limits, const struct bio_vec* before, u64 phys) {
    u64 end = before->phys + before->len;

    return end == phys || !((end | phys) & limits->virt_boundary_mask);
}

#define GENHD_FL_NO_PART   1        // has no partitions
#define GENHD_FL_REMOVABLE 2        // the medium can be changed

struct gendisk {
    // Set by the driver before add_disk(). Partitions get the minor numbers
    // behind the disk, up to `minors`. With major 0, all numbers are chosen
    // automatically.
    char disk_name[DISK_NAME_LEN];
    u32 major, first_minor, minors;
    u32 flags;                      // GENHD_FL_*
    const struct block_device_operations* fops;
    struct request_queue* queue;    // NULL with fops->submit_bio
    struct queue_limits limits;
    bool write_cache;               // needs REQ_OP_FLUSH
    bool rotational;
    void* private_data;

    struct block_device* part0;
    struct list_head partitions;
    mutex_t open_mutex;             // opening, closing and partitions
    u32 open_partitions;
    u32 idle_openers;               // of the whole disk, that do not care about the medium
    u32 partition_holders;
    bool media_changed;
    bool unflushed;                 // something was written since the last flush
    bool added;
    bool dead;
    u32 active;                     // bios on their way
    u32 writes;                     // those of them that write
    u64 diskseq;
};

// Drivers ---------------------------------------------------------------------

// Claims a major number and its name in /proc/devices. 0 has one chosen, which
// is returned.
int register_blkdev(u32 major, cstr name);
void unregister_blkdev(u32 major);

// A disk with one reference and usual limits. Fill in the rest, then add it.
struct gendisk* alloc_disk(void);
void set_capacity(struct gendisk* disk, sector_t sectors);
int add_disk(struct gendisk* disk);
int device_add_disk(struct device* parent, struct gendisk* disk);     // the device it belongs to

// The disk is gone: fails all transfers from now on and waits for those that
// are running. Programs may still have it open.
void del_gendisk(struct gendisk* disk);
void put_disk(struct gendisk* disk);

// Users -----------------------------------------------------------------------

// A holder is any address that stands for the user. With one, the call fails with
// -EBUSY if another holder has the device, or the disk or a partition of it.
int blkdev_get_by_dev(dev_t devt, u32 mode, void* holder, struct block_device** out);
int blkdev_get_by_path(cstr path, u32 mode, void* holder, struct block_device** out);
void blkdev_put(struct block_device* bdev, void* holder);

// Through the page cache, with the position in bytes
ssize_t bdev_read(struct block_device* bdev, u64 pos, void* buf, usize count);
ssize_t bdev_write(struct block_device* bdev, u64 pos, const void* buf, usize count);

// Transfers kernel memory directly, without the cache. A `buf` of NULL writes
// zeros.
int blkdev_rw(struct block_device* bdev, enum req_op op, u64 pos, void* buf, usize count);

// Writes back what is cached and empties the cache of the device
int sync_blockdev(struct block_device* bdev);
int blkdev_issue_flush(struct block_device* bdev);
void sync_blockdevs(void);
// Before the disks are stopped: lets no more writes through, waits for those that are
// running and empties the caches of all disks. Later writes wait forever.
void blk_shutdown(void);

static inline u64 bdev_nr_bytes(struct block_device* bdev) {
    return bdev->nr_sectors << SECTOR_SHIFT;
}

static inline u32 bdev_logical_block_size(struct block_device* bdev) {
    return bdev->disk->limits.logical_block_size;
}

// Whether anybody uses the medium. Those who opened the disk only for reading and with
// FMODE_NDELAY do not count: they may just want to know when there is one. With
// disk->open_mutex, as in open().
static inline bool disk_in_use(struct gendisk* disk) {
    return disk->part0->openers > disk->idle_openers || disk->open_partitions;
}

static inline bool bdev_read_only(struct block_device* bdev) {
    return bdev->read_only || bdev->disk->part0->read_only;
}

// /proc
void block_devices_show(struct seq_file* m);
// Calls a function for all devices, disks with their partitions, without holding a lock
void for_each_bdev(void (*fn)(struct block_device* bdev, void* arg), void* arg);
// Finds a device as the option root= names it, such as /dev/sda2 or PARTUUID=..., and
// writes its name without /dev/
bool blkdev_find(cstr which, char* name, usize size);
void partitions_show(struct seq_file* m);
void diskstats_show(struct seq_file* m);

struct block_totals {
    u64 read, written;              // sectors since boot
};

extern struct block_totals block_totals;

#endif // _BLKDEV_H

#ifndef _BLOCK_INTERNAL_H
#define _BLOCK_INTERNAL_H

#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/block/blkdev.h>
#include <nucleus/block/blk_mq.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/proc/sched.h>
#include <nucleus/util/wait.h>

extern u64 hhdm_offset;

// bio.c
void hold_writes(void);              // from now on, writes never end
extern wait_queue_head_t disk_idle;
void stats_merge(struct bio* bio);
struct disk_stats stats_read(struct block_device* bdev);

// Transfers kernel memory directly, without the cache. A `buf` of NULL writes
// zeros.
int blkdev_rw(struct block_device* bdev, enum req_op op, u64 pos, void* buf, usize count);

// bdev.c
extern const struct page_mapping_operations blkdev_mapping_ops;

// genhd.c
struct block_device* bdev_lookup(dev_t devt);
struct block_device* bdev_alloc(struct gendisk* disk, u32 partno);
int bdev_publish(struct block_device* bdev);
void bdev_withdraw(struct block_device* bdev);

// sysfs.c: files of disks and partitions
extern const struct attribute_group* const disk_groups[];
extern const struct attribute_group* const part_groups[];

// ioctl.c
int blkdev_ioctl(struct file* file, u64 cmd, void* arg);

// partition.c. The caller has disk->open_mutex.
struct block_device* disk_get_part(struct gendisk* disk, u32 partno);
int bdev_add_partition(struct gendisk* disk, u32 partno, sector_t start, sector_t length,
                       const struct partition_info* info);
int bdev_del_partition(struct gendisk* disk, u32 partno);
int bdev_resize_partition(struct gendisk* disk, u32 partno, sector_t start, sector_t length);
bool partition_overlaps(struct gendisk* disk, sector_t start, sector_t length, u32 skip);
void drop_partitions(struct gendisk* disk);
// The disk is open
int rescan_partitions(struct gendisk* disk);

// What a partition table says
struct parsed_partitions {
    struct block_device* bdev;
    struct cached_page* page;       // from the last read_part_sector()
    u32 limit;
    struct {
        sector_t from, size;
        struct partition_info info;
    } parts[DISK_MAX_PARTS];
    char text[1024];                // for the log
};

void* read_part_sector(struct parsed_partitions* state, sector_t sector);
void put_partition(struct parsed_partitions* state, u32 partno, sector_t from, sector_t size);
void part_print(struct parsed_partitions* state, cstr fmt, ...);

// Formats return 1 if they found their table, 0 if not, or an error
int msdos_partition(struct parsed_partitions* state);
int efi_partition(struct parsed_partitions* state);

#endif // _BLOCK_INTERNAL_H

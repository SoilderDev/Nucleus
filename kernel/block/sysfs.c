#include "internal.h"

// Files of disks and partitions in /sys. None of these functions may take
// disk->open_mutex, which is held while a partition is removed.

static struct block_device* to_bdev(struct device* dev) {
    return container_of(dev, struct block_device, dev);
}

#define BDEV_ATTR(name, format, value)                                                          \
    static ssize_t name##_show(struct device* dev, const struct device_attribute* attr, char* buf) { \
        struct block_device* bdev = to_bdev(dev);                                               \
        struct gendisk* disk = bdev->disk;                                                      \
        (void)attr;                                                                             \
        (void)disk;                                                                             \
        return sysfs_emit(buf, format "\n", value);                                             \
    }                                                                                           \
    DEVICE_ATTR_RO(name)

// What this system does not have, but programs ask for
#define FIXED_ATTR(name, text)                                                                  \
    static ssize_t name##_show(struct device* dev, const struct device_attribute* attr, char* buf) { \
        (void)dev;                                                                              \
        (void)attr;                                                                             \
        return sysfs_emit(buf, "%s\n", text);                                                   \
    }                                                                                           \
    DEVICE_ATTR_RO(name)

BDEV_ATTR(size, "%llu", bdev->nr_sectors);
BDEV_ATTR(ro, "%u", bdev_read_only(bdev));
BDEV_ATTR(partition, "%u", bdev->partno);
BDEV_ATTR(start, "%llu", bdev->start_sect);
BDEV_ATTR(diskseq, "%llu", disk->diskseq);
BDEV_ATTR(range, "%u", disk->minors);
BDEV_ATTR(ext_range, "%u", disk->flags & GENHD_FL_NO_PART ? 1 : DISK_MAX_PARTS);
BDEV_ATTR(removable, "%u", !!(disk->flags & GENHD_FL_REMOVABLE));
FIXED_ATTR(hidden, "0");
FIXED_ATTR(capability, "0");
FIXED_ATTR(alignment_offset, "0");
FIXED_ATTR(discard_alignment, "0");

static ssize_t stat_show(struct device* dev, const struct device_attribute* attr, char* buf) {
    struct disk_stats s = stats_read(to_bdev(dev));
    u64 ms = TIMER_HZ / 1000;

    (void)attr;

    return sysfs_emit(buf, "%8llu %8llu %8llu %8llu %8llu %8llu %8llu %8llu %8u %8llu %8llu "
                           "%8u %8u %8u %8u %8llu %8llu\n",
                      s.ios[0], s.merges[0], s.sectors[0], s.ticks[0] / ms,
                      s.ios[1], s.merges[1], s.sectors[1], s.ticks[1] / ms,
                      s.in_flight, s.io_ticks / ms, (s.ticks[0] + s.ticks[1] + s.flush_ticks) / ms,
                      0, 0, 0, 0, s.flushes, s.flush_ticks / ms);
}

DEVICE_ATTR_RO(stat);

// The directory "queue"
BDEV_ATTR(logical_block_size, "%u", disk->limits.logical_block_size);
BDEV_ATTR(hw_sector_size, "%u", disk->limits.logical_block_size);
BDEV_ATTR(physical_block_size, "%u", disk->limits.physical_block_size);
BDEV_ATTR(minimum_io_size, "%u", disk->limits.physical_block_size);
BDEV_ATTR(max_sectors_kb, "%u", disk->limits.max_sectors / 2);
BDEV_ATTR(max_hw_sectors_kb, "%u", disk->limits.max_sectors / 2);
BDEV_ATTR(max_segments, "%u", disk->limits.max_segments);
BDEV_ATTR(rotational, "%u", disk->rotational);
BDEV_ATTR(write_cache, "%s", disk->write_cache ? "write back" : "write through");
BDEV_ATTR(nr_requests, "%u", disk->queue ? disk->queue->set->queue_depth : 0);
FIXED_ATTR(read_ahead_kb, "128");
FIXED_ATTR(scheduler, "[none]");
FIXED_ATTR(iostats, "1");
FIXED_ATTR(zoned, "none");
FIXED_ATTR(optimal_io_size, "0");
FIXED_ATTR(chunk_sectors, "0");
FIXED_ATTR(discard_granularity, "0");
FIXED_ATTR(discard_max_bytes, "0");
FIXED_ATTR(discard_max_hw_bytes, "0");
FIXED_ATTR(discard_zeroes_data, "0");
FIXED_ATTR(write_zeroes_max_bytes, "0");
FIXED_ATTR(write_same_max_bytes, "0");
FIXED_ATTR(fua, "0");
FIXED_ATTR(dax, "0");
FIXED_ATTR(add_random, "0");
FIXED_ATTR(nomerges, "0");

static const struct attribute* const disk_attrs[] = {
    &dev_attr_size.attr, &dev_attr_ro.attr, &dev_attr_removable.attr, &dev_attr_hidden.attr, &dev_attr_range.attr,
    &dev_attr_ext_range.attr, &dev_attr_capability.attr, &dev_attr_alignment_offset.attr,
    &dev_attr_discard_alignment.attr, &dev_attr_diskseq.attr, &dev_attr_stat.attr, NULL
};
static const struct attribute* const part_attrs[] = {
    &dev_attr_partition.attr, &dev_attr_start.attr, &dev_attr_size.attr, &dev_attr_ro.attr,
    &dev_attr_alignment_offset.attr, &dev_attr_discard_alignment.attr, &dev_attr_stat.attr, NULL
};
static const struct attribute* const queue_attrs[] = {
    &dev_attr_logical_block_size.attr, &dev_attr_hw_sector_size.attr, &dev_attr_physical_block_size.attr,
    &dev_attr_minimum_io_size.attr, &dev_attr_optimal_io_size.attr, &dev_attr_max_sectors_kb.attr,
    &dev_attr_max_hw_sectors_kb.attr, &dev_attr_max_segments.attr, &dev_attr_rotational.attr,
    &dev_attr_write_cache.attr, &dev_attr_nr_requests.attr, &dev_attr_read_ahead_kb.attr, &dev_attr_scheduler.attr,
    &dev_attr_iostats.attr, &dev_attr_zoned.attr, &dev_attr_chunk_sectors.attr, &dev_attr_discard_granularity.attr,
    &dev_attr_discard_max_bytes.attr, &dev_attr_discard_max_hw_bytes.attr, &dev_attr_discard_zeroes_data.attr,
    &dev_attr_write_zeroes_max_bytes.attr, &dev_attr_write_same_max_bytes.attr, &dev_attr_fua.attr,
    &dev_attr_dax.attr, &dev_attr_add_random.attr, &dev_attr_nomerges.attr, NULL
};

static const struct attribute_group disk_group = { .attrs = disk_attrs };
static const struct attribute_group part_group = { .attrs = part_attrs };
static const struct attribute_group queue_group = { .name = "queue", .attrs = queue_attrs };
// Devices made of others, which there are none of yet
static const struct attribute_group holders_group = { .name = "holders" };
static const struct attribute_group slaves_group = { .name = "slaves" };

const struct attribute_group* const disk_groups[] = {
    &disk_group, &queue_group, &holders_group, &slaves_group, NULL
};
const struct attribute_group* const part_groups[] = { &part_group, &holders_group, NULL };

#include "internal.h"

static int (*const formats[])(struct parsed_partitions* state) = {
#ifdef CONFIG_EFI_PARTITION
    // First, as these disks also have a table in the old format
    efi_partition,
#endif
#ifdef CONFIG_MSDOS_PARTITION
    msdos_partition,
#endif
    NULL
};

void* read_part_sector(struct parsed_partitions* state, sector_t sector) {
    if (state->page)
        put_cache_page(state->page);

    state->page = NULL;

    if (sector >= state->bdev->nr_sectors) return NULL;
    if (read_cache_page(&state->bdev->mapping, sector / (PAGE_SIZE / SECTOR_SIZE), 1, &state->page)) return NULL;

    return (u8*)page_address(state->page) + sector % (PAGE_SIZE / SECTOR_SIZE) * SECTOR_SIZE;
}

void put_partition(struct parsed_partitions* state, u32 partno, sector_t from, sector_t size) {
    if (partno >= state->limit) return;

    state->parts[partno].from = from;
    state->parts[partno].size = size;
    cstr disk = state->bdev->dev.name;
    char last = disk[strlen(disk) - 1];

    part_print(state, last >= '0' && last <= '9' ? " %sp%u" : " %s%u", disk, partno);
}

void part_print(struct parsed_partitions* state, cstr fmt, ...) {
    usize length = strlen(state->text);
    va_list args;

    va_start(args, fmt);
    kvprintf(state->text + length, sizeof(state->text) - length, fmt, args);
    va_end(args);
}

struct block_device* disk_get_part(struct gendisk* disk, u32 partno) {
    struct block_device* part;

    if (!partno) return disk->part0;

    list_for_each_entry(part, &disk->partitions, part_node) {
        if (part->partno == partno) return part;
    }

    return NULL;
}

bool partition_overlaps(struct gendisk* disk, sector_t start, sector_t length, u32 skip) {
    struct block_device* part;

    list_for_each_entry(part, &disk->partitions, part_node) {
        if (part->partno != skip && start < part->start_sect + part->nr_sectors && part->start_sect < start + length)
            return true;
    }

    return false;
}

static void set_part_size(struct block_device* part, sector_t sectors) {
    part->nr_sectors = sectors;
    part->mapping.size = sectors << SECTOR_SHIFT;
}

int bdev_add_partition(struct gendisk* disk, u32 partno, sector_t start, sector_t length,
                       const struct partition_info* info) {
    if (partno >= DISK_MAX_PARTS) return -EINVAL;
    if (disk->dead) return -ENXIO;
    if (disk_get_part(disk, partno)) return -EBUSY;

    struct block_device* part = bdev_alloc(disk, partno);
    if (!part) return -ENOMEM;

    part->start_sect = start;
    part->dev.parent = &disk->part0->dev;
    set_part_size(part, length);

    if (info)
        part->info = *info;

    int result = bdev_publish(part);

    if (result < 0) {
        // Registering would have added the reference to the disk
        part->dev.parent = NULL;
        put_device(&part->dev);
        return result;
    }

    struct block_device* next;
    struct list_head* at = &disk->partitions;

    list_for_each_entry(next, &disk->partitions, part_node) {
        if (next->partno > partno) {
            at = &next->part_node;
            break;
        }
    }

    list_add_tail(&part->part_node, at);

    return 0;
}

static void delete_partition(struct block_device* part) {
    list_del(&part->part_node);
    bdev_withdraw(part);
}

int bdev_del_partition(struct gendisk* disk, u32 partno) {
    struct block_device* part = partno ? disk_get_part(disk, partno) : NULL;

    if (!part) return -ENXIO;
    if (part->openers) return -EBUSY;

    delete_partition(part);

    return 0;
}

int bdev_resize_partition(struct gendisk* disk, u32 partno, sector_t start, sector_t length) {
    struct block_device* part = partno ? disk_get_part(disk, partno) : NULL;

    if (!part) return -ENXIO;
    if (start != part->start_sect) return -EINVAL;
    if (partition_overlaps(disk, start, length, partno)) return -EBUSY;

    set_part_size(part, length);

    return 0;
}

void drop_partitions(struct gendisk* disk) {
    while (!list_empty(&disk->partitions))
        delete_partition(list_entry(disk->partitions.next, struct block_device, part_node));
}

static void add_found(struct gendisk* disk, struct parsed_partitions* state) {
    sector_t capacity = disk->part0->nr_sectors;

    for (u32 i = 1; i < state->limit; i++) {
        sector_t from = state->parts[i].from;
        sector_t size = state->parts[i].size;

        if (!size) continue;

        if (from >= capacity) {
            pr_warn("%s: p%u start %llu is beyond EOD, ignored\n", disk->disk_name, i, from);
            continue;
        }

        if (size > capacity - from) {
            pr_warn("%s: p%u size %llu extends beyond EOD, truncated\n", disk->disk_name, i, size);
            size = capacity - from;
        }

        int result = bdev_add_partition(disk, i, from, size, &state->parts[i].info);

        if (result < 0)
            pr_err("%s: p%u could not be added: %d\n", disk->disk_name, i, result);
    }
}

int rescan_partitions(struct gendisk* disk) {
    if (disk->flags & GENHD_FL_NO_PART) return -EINVAL;
    if (disk->dead) return -ENXIO;
    if (disk->open_partitions) return -EBUSY;

    struct parsed_partitions* state = kvzalloc(sizeof(*state));
    if (!state) return -ENOMEM;

    int result = 0;

    sync_blockdev(disk->part0);
    drop_partitions(disk);
    state->bdev = disk->part0;
    state->limit = DISK_MAX_PARTS;
    part_print(state, " %s:", disk->disk_name);

    for (int i = 0; formats[i] && !result; i++)
        result = formats[i](state);

    if (state->page)
        put_cache_page(state->page);

    if (result > 0) {
        pr_info("%s\n", state->text);
        add_found(disk, state);
    } else if (result < 0) {
        pr_warn("%s: unable to read partition table\n", disk->disk_name);
    }

    kvfree(state);

    return result < 0 ? result : 0;
}

#include <nucleus/fs/seq_file.h>
#include "internal.h"

#define BLK_MAJORS        512
#define DYNAMIC_MAJOR_TOP 254
#define DYNAMIC_MAJOR_END 234
#define EXT_MINORS        4096
#define SHUTDOWN_TIME     (30 * TIMER_HZ)   // for writes that are running

struct blk_major {
    u32 major;
    cstr name;
    struct list_head node;
};

// Protects the lists below. Taken inside disk->open_mutex.
static mutex_t block_lock = MUTEX_INIT;
static LIST_HEAD(majors);
static LIST_HEAD(all_bdevs);
static u8 ext_minors[EXT_MINORS / 8];       // numbers of BLKEXT_MAJOR in use
static u64 last_diskseq = 0;

static usize block_uevent(struct device* dev, char* buf, usize size);
static struct device_class block_class = { .name = "block", .mode = 0600, .uevent = block_uevent };

static struct blk_major* find_major(u32 major) {
    struct blk_major* m;

    list_for_each_entry(m, &majors, node) {
        if (m->major == major) return m;
    }

    return NULL;
}

int register_blkdev(u32 major, cstr name) {
    if (major >= BLK_MAJORS || major == BLKEXT_MAJOR || !name) return -EINVAL;

    struct blk_major* new = kzalloc(sizeof(*new));
    if (!new) return -ENOMEM;

    mutex_lock(&block_lock);

    int result = 0;

    if (!major) {
        for (u32 m = DYNAMIC_MAJOR_TOP; m >= DYNAMIC_MAJOR_END && !major; m--) {
            if (!find_major(m))
                result = major = m;
        }
    }

    if (!major || find_major(major)) {
        result = -EBUSY;
        kfree(new);
    } else {
        struct blk_major* next;
        struct list_head* at = &majors;

        // Sorted, for /proc/devices
        list_for_each_entry(next, &majors, node) {
            if (next->major > major) {
                at = &next->node;
                break;
            }
        }

        new->major = major;
        new->name = name;
        list_add_tail(&new->node, at);
    }

    mutex_unlock(&block_lock);

    return result;
}

void unregister_blkdev(u32 major) {
    mutex_lock(&block_lock);

    struct blk_major* m = find_major(major);

    if (m)
        list_del(&m->node);

    mutex_unlock(&block_lock);
    kfree(m);
}

static int alloc_ext_minor(void) {
    int result = -EBUSY;

    mutex_lock(&block_lock);

    for (int i = 0; i < EXT_MINORS && result < 0; i++) {
        if (!(ext_minors[i / 8] & 1 << i % 8)) {
            ext_minors[i / 8] |= 1 << i % 8;
            result = i;
        }
    }

    mutex_unlock(&block_lock);

    return result;
}

static void free_ext_minor(dev_t devt) {
    if (MAJOR(devt) != BLKEXT_MAJOR) return;

    mutex_lock(&block_lock);
    ext_minors[MINOR(devt) / 8] &= ~(1 << MINOR(devt) % 8);
    mutex_unlock(&block_lock);
}

static void bdev_release(struct device* dev) {
    struct block_device* bdev = container_of(dev, struct block_device, dev);
    struct gendisk* disk = bdev->disk;

    free_ext_minor(dev->devt);

    // Partitions have a reference to the disk, so this one is the last to go
    if (!bdev->partno) {
        if (disk->fops && disk->fops->free_disk)
            disk->fops->free_disk(disk);

        kfree(disk->queue);
        kfree(disk);
    }

    kfree(bdev);
}

struct block_device* bdev_alloc(struct gendisk* disk, u32 partno) {
    struct block_device* bdev = kzalloc(sizeof(*bdev));
    if (!bdev) return NULL;

    bdev->disk = disk;
    bdev->partno = partno;
    device_initialize(&bdev->dev);
    bdev->dev.cls = &block_class;
    bdev->dev.groups = partno ? part_groups : disk_groups;
    bdev->dev.is_block = true;
    bdev->dev.release = bdev_release;
    page_mapping_init(&bdev->mapping, &blkdev_mapping_ops);

    return bdev;
}

// Gives a device its number, its name and its file in /dev
int bdev_publish(struct block_device* bdev) {
    struct gendisk* disk = bdev->disk;
    usize length = strlen(disk->disk_name);
    bool digit = disk->disk_name[length - 1] >= '0' && disk->disk_name[length - 1] <= '9';

    if (bdev->partno)
        snprintf(bdev->dev.name, sizeof(bdev->dev.name), digit ? "%sp%u" : "%s%u", disk->disk_name, bdev->partno);
    else
        snprintf(bdev->dev.name, sizeof(bdev->dev.name), "%s", disk->disk_name);

    if (disk->major && (!bdev->partno || bdev->partno < disk->minors)) {
        bdev->dev.devt = MKDEV(disk->major, disk->first_minor + bdev->partno);
    } else {
        int minor = alloc_ext_minor();
        if (minor < 0) return minor;

        bdev->dev.devt = MKDEV(BLKEXT_MAJOR, minor);
    }

    // With the lock held, so that those who hear about the device find it
    mutex_lock(&block_lock);

    int result = device_add(&bdev->dev);

    if (!result)
        list_add_tail(&bdev->node, &all_bdevs);

    mutex_unlock(&block_lock);

    return result;
}

// Drops the reference that the list has. Files that are open keep the device.
void bdev_withdraw(struct block_device* bdev) {
    mutex_lock(&block_lock);
    list_del(&bdev->node);
    mutex_unlock(&block_lock);
    device_unregister(&bdev->dev);
}

struct block_device* bdev_lookup(dev_t devt) {
    struct block_device* found = NULL;
    struct block_device* bdev;

    mutex_lock(&block_lock);

    list_for_each_entry(bdev, &all_bdevs, node) {
        if (bdev->dev.devt == devt) {
            get_device(&bdev->dev);
            found = bdev;
            break;
        }
    }

    mutex_unlock(&block_lock);

    return found;
}

struct gendisk* alloc_disk(void) {
    struct gendisk* disk = kzalloc(sizeof(*disk));
    if (!disk) return NULL;

    disk->part0 = bdev_alloc(disk, 0);

    if (!disk->part0) {
        kfree(disk);
        return NULL;
    }

    disk->limits = (struct queue_limits) {
        .logical_block_size = SECTOR_SIZE,
        .physical_block_size = SECTOR_SIZE,
        .max_sectors = BIO_MAX_VECS * PAGE_SIZE / SECTOR_SIZE,
        .max_segments = BIO_MAX_VECS,
    };
    INIT_LIST_HEAD(&disk->partitions);
    mutex_init(&disk->open_mutex);

    return disk;
}

void set_capacity(struct gendisk* disk, sector_t sectors) {
    disk->part0->nr_sectors = sectors;
    disk->part0->mapping.size = sectors << SECTOR_SHIFT;
}

int add_disk(struct gendisk* disk) {
    return device_add_disk(NULL, disk);
}

int device_add_disk(struct device* parent, struct gendisk* disk) {
    u32 block = disk->limits.logical_block_size;

    if (!disk->disk_name[0] || !disk->fops || (!disk->queue && !disk->fops->submit_bio)) return -EINVAL;
    if (block < SECTOR_SIZE || block > PAGE_SIZE || (block & (block - 1))) return -EINVAL;
    if (disk->part0->nr_sectors % (block / SECTOR_SIZE)) return -EINVAL;

    if (disk->limits.physical_block_size < block)
        disk->limits.physical_block_size = block;

    // Every bio must have room for a page
    if (disk->limits.max_sectors < PAGE_SIZE / SECTOR_SIZE || !disk->limits.max_segments) return -EINVAL;

    disk->diskseq = __atomic_add_fetch(&last_diskseq, 1, __ATOMIC_RELAXED);

    disk->part0->dev.parent = parent;

    int result = bdev_publish(disk->part0);

    if (result < 0) {
        // It has got no reference to the parent
        disk->part0->dev.parent = NULL;
        return result;
    }

    disk->added = true;

    if (disk->flags & GENHD_FL_NO_PART) return 0;

    // Partitions are looked for when the disk is opened, and programs see them
    // as soon as the disk
    struct block_device* bdev;

    if (!blkdev_get_by_dev(disk->part0->dev.devt, FMODE_READ, NULL, &bdev)) {
        mutex_lock(&disk->open_mutex);
        rescan_partitions(disk);
        mutex_unlock(&disk->open_mutex);
        blkdev_put(bdev, NULL);
    }

    return 0;
}

void del_gendisk(struct gendisk* disk) {
    if (!disk->added) return;

    mutex_lock(&disk->open_mutex);
    __atomic_store_n(&disk->dead, true, __ATOMIC_SEQ_CST);
    drop_partitions(disk);
    mutex_unlock(&disk->open_mutex);

    wait_event(disk_idle, !__atomic_load_n(&disk->active, __ATOMIC_SEQ_CST));

    if (disk->queue)
        blk_mq_quiesce(disk->queue);

    disk->added = false;

    // put_disk() still needs its reference
    get_device(&disk->part0->dev);
    bdev_withdraw(disk->part0);
}

void put_disk(struct gendisk* disk) {
    if (!disk) return;

    // Never added: the driver still has the only reference
    if (disk->queue && !disk->dead)
        blk_mq_quiesce(disk->queue);

    put_device(&disk->part0->dev);
}

void for_each_bdev(void (*fn)(struct block_device* bdev, void* arg), void* arg) {
    struct block_device* last = NULL;

    for (;;) {
        struct block_device* next = NULL;
        struct block_device* bdev;

        mutex_lock(&block_lock);

        // By number, as this position also stays valid if devices go away
        list_for_each_entry(bdev, &all_bdevs, node) {
            if (last && (bdev->disk->diskseq < last->disk->diskseq ||
                         (bdev->disk == last->disk && bdev->partno <= last->partno))) continue;

            if (!next || bdev->disk->diskseq < next->disk->diskseq ||
                (bdev->disk == next->disk && bdev->partno < next->partno))
                next = bdev;
        }

        if (next)
            get_device(&next->dev);

        mutex_unlock(&block_lock);

        if (last)
            put_device(&last->dev);

        if (!next) return;

        fn(next, arg);
        last = next;
    }
}

static void flush_one(struct block_device* bdev, void* arg) {
    (void)arg;

    if (!bdev->partno)
        blkdev_issue_flush(bdev);
}

struct search {
    cstr which;
    char* name;
    usize size;
    bool found;
};

static bool same_text(cstr a, cstr b, bool ignore_case) {
    for (; *a && *b; a++, b++) {
        if (*a != *b && !(ignore_case && (*a | 0x20) == (*b | 0x20))) return false;
    }

    return *a == *b;
}

static void compare(struct block_device* bdev, void* arg) {
    struct search* search = arg;
    cstr which = search->which;
    char number[24];

    if (search->found) return;

    snprintf(number, sizeof(number), "%u:%u", MAJOR(bdev->dev.devt), MINOR(bdev->dev.devt));

    if (!strncmp(which, "PARTUUID=", 9))
        search->found = bdev->info.uuid[0] && same_text(which + 9, bdev->info.uuid, true);
    else if (!strncmp(which, "PARTLABEL=", 10))
        search->found = bdev->info.name[0] && same_text(which + 10, bdev->info.name, false);
    else if (!strncmp(which, "/dev/", 5))
        search->found = same_text(which + 5, bdev->dev.name, false);
    else
        search->found = same_text(which, number, false);

    if (search->found)
        snprintf(search->name, search->size, "%s", bdev->dev.name);
}

bool blkdev_find(cstr which, char* name, usize size) {
    struct search search = { .which = which, .name = name, .size = size };

    for_each_bdev(compare, &search);

    return search.found;
}

void sync_blockdevs(void) {
    sync_mappings();
    for_each_bdev(flush_one, NULL);
}

static void finish_disk(struct block_device* bdev, void* arg) {
    struct gendisk* disk = bdev->disk;
    u64* end = arg;

    if (bdev->partno || __atomic_load_n(&disk->dead, __ATOMIC_SEQ_CST)) return;

    while (__atomic_load_n(&disk->writes, __ATOMIC_SEQ_CST) && timer_ticks() < *end)
        timer_sleep_ms(1);

    if (__atomic_load_n(&disk->writes, __ATOMIC_SEQ_CST))
        pr_crit("%s: writes are still running\n", disk->disk_name);

    if (blkdev_issue_flush(bdev))
        pr_crit("%s: the cache cannot be written back\n", disk->disk_name);
}

void blk_shutdown(void) {
    u64 end = timer_ticks() + SHUTDOWN_TIME;

    hold_writes();
    for_each_bdev(finish_disk, &end);
}

void block_devices_show(struct seq_file* m) {
    struct blk_major* major;
    bool ext = false;

    seq_puts(m, "\nBlock devices:\n");
    mutex_lock(&block_lock);

    list_for_each_entry(major, &majors, node) {
        if (major->major > BLKEXT_MAJOR && !ext) {
            seq_printf(m, "%3u blkext\n", BLKEXT_MAJOR);
            ext = true;
        }

        seq_printf(m, "%3u %s\n", major->major, major->name);
    }

    if (!ext)
        seq_printf(m, "%3u blkext\n", BLKEXT_MAJOR);

    mutex_unlock(&block_lock);
}

static void show_partition(struct block_device* bdev, void* m) {
    if (bdev->nr_sectors)
        seq_printf(m, "%4u  %7u %10llu %s\n", MAJOR(bdev->dev.devt), MINOR(bdev->dev.devt),
                   bdev->nr_sectors / 2, bdev->dev.name);
}

void partitions_show(struct seq_file* m) {
    seq_puts(m, "major minor  #blocks  name\n\n");
    for_each_bdev(show_partition, m);
}

static void show_stats(struct block_device* bdev, void* m) {
    struct disk_stats s = stats_read(bdev);
    u64 ms = TIMER_HZ / 1000;

    seq_printf(m, "%4u %7u %s %llu %llu %llu %llu %llu %llu %llu %llu %u %llu %llu 0 0 0 0 %llu %llu\n",
               MAJOR(bdev->dev.devt), MINOR(bdev->dev.devt), bdev->dev.name,
               s.ios[0], s.merges[0], s.sectors[0], s.ticks[0] / ms,
               s.ios[1], s.merges[1], s.sectors[1], s.ticks[1] / ms,
               s.in_flight, s.io_ticks / ms, (s.ticks[0] + s.ticks[1] + s.flush_ticks) / ms,
               s.flushes, s.flush_ticks / ms);
}

void diskstats_show(struct seq_file* m) {
    for_each_bdev(show_stats, m);
}

static usize block_uevent(struct device* dev, char* buf, usize size) {
    struct block_device* bdev = container_of(dev, struct block_device, dev);
    usize pos = 0;

    pos += snprintf(buf, size, "DEVTYPE=%s", bdev->partno ? "partition" : "disk") + 1;
    pos += snprintf(buf + pos, size - pos, "DISKSEQ=%llu", bdev->disk->diskseq) + 1;

    if (bdev->partno)
        pos += snprintf(buf + pos, size - pos, "PARTN=%u", bdev->partno) + 1;

    if (bdev->info.uuid[0])
        pos += snprintf(buf + pos, size - pos, "PARTUUID=%s", bdev->info.uuid) + 1;

    if (bdev->info.name[0])
        pos += snprintf(buf + pos, size - pos, "PARTNAME=%s", bdev->info.name) + 1;

    return pos;
}

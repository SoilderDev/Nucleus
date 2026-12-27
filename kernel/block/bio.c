#include "internal.h"

#define VIRT_TO_PHYS(addr) ((u64)(addr) - hhdm_offset)

static spinlock_t stats_lock = SPINLOCK_INIT;
struct block_totals block_totals;
DECLARE_WAIT_QUEUE_HEAD(disk_idle);
static DECLARE_WAIT_QUEUE_HEAD(bio_done);
static bool writes_held;            // the system goes down

struct bio* bio_alloc(struct block_device* bdev, u32 max_vecs, enum req_op op) {
    if (max_vecs > BIO_MAX_VECS)
        max_vecs = BIO_MAX_VECS;

    if (max_vecs > bdev->disk->limits.max_segments)
        max_vecs = bdev->disk->limits.max_segments;

    struct bio* bio = kmalloc(sizeof(*bio) + max_vecs * sizeof(struct bio_vec));
    if (!bio) return NULL;

    memset(bio, 0, sizeof(*bio));
    bio->bdev = bdev;
    bio->op = op;
    bio->max_vecs = max_vecs;

    return bio;
}

void bio_put(struct bio* bio) {
    kfree(bio);
}

bool bio_add_page(struct bio* bio, u64 phys, u32 len) {
    const struct queue_limits* limits = &bio->bdev->disk->limits;

    if (bio->vcnt == bio->max_vecs) return false;
    if (bio->size + len > (u64)limits->max_sectors << SECTOR_SHIFT) return false;
    if (bio->vcnt && !limits_allow_gap(limits, &bio->vecs[bio->vcnt - 1], phys)) return false;

    bio->vecs[bio->vcnt++] = (struct bio_vec) { phys, len };
    bio->size += len;

    return true;
}

static void update_io_ticks(struct disk_stats* stats, u64 now) {
    if (stats->in_flight)
        stats->io_ticks += now - stats->stamp;

    stats->stamp = now;
}

static void account_start(struct disk_stats* stats, u64 now) {
    update_io_ticks(stats, now);
    stats->in_flight++;
}

static void account_end(struct disk_stats* stats, struct bio* bio, u64 now) {
    update_io_ticks(stats, now);
    stats->in_flight--;

    if (bio->op == REQ_OP_FLUSH) {
        stats->flushes++;
        stats->flush_ticks += now - bio->started;
    } else {
        stats->ios[bio->op]++;
        stats->sectors[bio->op] += bio_sectors(bio);
        stats->ticks[bio->op] += now - bio->started;
    }
}

// The bio did not need a request of its own
void stats_merge(struct bio* bio) {
    struct block_device* whole = bio->bdev->disk->part0;
    u64 flags = lock_acquire_irqsave(&stats_lock);

    whole->stats.merges[bio->op]++;

    if (bio->bdev != whole)
        bio->bdev->stats.merges[bio->op]++;

    lock_release_irqrestore(&stats_lock, flags);
}

struct disk_stats stats_read(struct block_device* bdev) {
    u64 flags = lock_acquire_irqsave(&stats_lock);

    update_io_ticks(&bdev->stats, timer_ticks());

    struct disk_stats stats = bdev->stats;

    lock_release_irqrestore(&stats_lock, flags);

    return stats;
}

void bio_endio(struct bio* bio, int status) {
    struct gendisk* disk = bio->bdev->disk;
    struct block_device* whole = disk->part0;
    u64 now = timer_ticks();
    u64 flags = lock_acquire_irqsave(&stats_lock);

    account_end(&whole->stats, bio, now);

    if (bio->bdev != whole)
        account_end(&bio->bdev->stats, bio, now);

    if (bio->op == REQ_OP_READ)
        block_totals.read += bio_sectors(bio);
    else
        block_totals.written += bio_sectors(bio);

    lock_release_irqrestore(&stats_lock, flags);

    if (bio->op == REQ_OP_WRITE) {
        __atomic_store_n(&disk->unflushed, true, __ATOMIC_RELEASE);
        __atomic_sub_fetch(&disk->writes, 1, __ATOMIC_SEQ_CST);
    }

    if (!__atomic_sub_fetch(&disk->active, 1, __ATOMIC_SEQ_CST) && __atomic_load_n(&disk->dead, __ATOMIC_SEQ_CST))
        wake_up_all(&disk_idle);

    bio->status = status;
    bio->end_io(bio);
}

void hold_writes(void) {
    __atomic_store_n(&writes_held, true, __ATOMIC_SEQ_CST);
}

void submit_bio(struct bio* bio) {
    struct block_device* bdev = bio->bdev;
    struct gendisk* disk = bdev->disk;

    if (bio->op == REQ_OP_WRITE) {
        __atomic_add_fetch(&disk->writes, 1, __ATOMIC_SEQ_CST);

        // An error would make file systems complain, so this one just never ends
        if (__atomic_load_n(&writes_held, __ATOMIC_SEQ_CST)) {
            __atomic_sub_fetch(&disk->writes, 1, __ATOMIC_SEQ_CST);
            return;
        }
    }

    u32 mask = disk->limits.logical_block_size / SECTOR_SIZE - 1;
    int error = 0;

    bio->next = NULL;
    bio->started = timer_ticks();
    bio->disk_sector = bdev->start_sect + bio->sector;

    __atomic_add_fetch(&disk->active, 1, __ATOMIC_SEQ_CST);

    u64 flags = lock_acquire_irqsave(&stats_lock);
    account_start(&disk->part0->stats, bio->started);

    if (bdev != disk->part0)
        account_start(&bdev->stats, bio->started);

    lock_release_irqrestore(&stats_lock, flags);

    if (__atomic_load_n(&disk->dead, __ATOMIC_SEQ_CST))
        error = -ENXIO;
    else if (bio->op != REQ_OP_FLUSH &&
             (!bio->size || (bio->sector & mask) || (bio_sectors(bio) & mask) ||
              bio->sector > bdev->nr_sectors || bio_sectors(bio) > bdev->nr_sectors - bio->sector))
        error = -EIO;

    if (error)
        bio_endio(bio, error);
    else if (disk->fops->submit_bio)
        disk->fops->submit_bio(bio);
    else
        blk_mq_submit_bio(bio);
}

static void wake_waiter(struct bio* bio) {
    // The waiter may free the bio as soon as it sees this
    __atomic_store_n((bool*)bio->private_data, true, __ATOMIC_RELEASE);
    wake_up_all(&bio_done);
}

int submit_bio_wait(struct bio* bio) {
    bool done = false;

    bio->private_data = &done;
    bio->end_io = wake_waiter;
    submit_bio(bio);
    wait_event(bio_done, __atomic_load_n(&done, __ATOMIC_ACQUIRE));

    return bio->status;
}

int blkdev_issue_flush(struct block_device* bdev) {
    struct gendisk* disk = bdev->disk;

    // Writes that end from here on set it again
    if (!disk->write_cache || !__atomic_exchange_n(&disk->unflushed, false, __ATOMIC_ACQ_REL)) return 0;

    struct bio* bio = bio_alloc(bdev, 0, REQ_OP_FLUSH);
    int error = bio ? submit_bio_wait(bio) : -ENOMEM;

    if (error)
        __atomic_store_n(&disk->unflushed, true, __ATOMIC_RELEASE);

    bio_put(bio);

    return error;
}

int blkdev_rw(struct block_device* bdev, enum req_op op, u64 pos, void* buf, usize count) {
    // Memory that is not contiguous or aligned goes through a page
    bool direct = (u64)buf >= hhdm_offset && (u64)buf < VMALLOC_START && !((u64)buf % SECTOR_SIZE);
    u64 bounce = direct ? 0 : (u64)pmm_alloc();
    int error = 0;

    if (!direct && !bounce) return -ENOMEM;

    while (count && !error) {
        struct bio* bio = bio_alloc(bdev, count / PAGE_SIZE + 2, op);

        if (!bio) {
            error = -ENOMEM;
            break;
        }

        bio->sector = pos >> SECTOR_SHIFT;

        if (direct) {
            for (usize left = count; left;) {
                u64 phys = VIRT_TO_PHYS((u8*)buf + bio->size);
                usize chunk = PAGE_SIZE - phys % PAGE_SIZE < left ? PAGE_SIZE - phys % PAGE_SIZE : left;

                if (!bio_add_page(bio, phys, chunk)) break;

                left -= chunk;
            }

            // Large blocks can start in one page and end in the next one, for
            // which there may have been no room
            bio->size &= ~(bdev_logical_block_size(bdev) - 1);

            u32 size = 0;

            for (u32 i = 0; i < bio->vcnt; i++) {
                if (size + bio->vecs[i].len >= bio->size) {
                    bio->vecs[i].len = bio->size - size;
                    bio->vcnt = i + 1;
                }

                size += bio->vecs[i].len;
            }
        } else {
            u32 chunk = count < PAGE_SIZE ? count : PAGE_SIZE;

            // The same zeros can be written many times
            if (buf || bio->op == REQ_OP_READ)
                bio_add_page(bio, bounce, chunk);
            else
                for (usize left = count; left && bio_add_page(bio, bounce, left < PAGE_SIZE ? left : PAGE_SIZE);)
                    left -= left < PAGE_SIZE ? left : PAGE_SIZE;

            if (buf && op == REQ_OP_WRITE)
                memcpy((void*)(bounce + hhdm_offset), buf, chunk);
        }

        u32 size = bio->size;

        error = submit_bio_wait(bio);

        if (!error && !direct && op == REQ_OP_READ)
            memcpy(buf, (void*)(bounce + hhdm_offset), size);

        bio_put(bio);
        pos += size;
        count -= size;

        if (buf)
            buf = (u8*)buf + size;

        if (fatal_signal_pending(current) && !error && count)
            error = -EINTR;
    }

    if (bounce)
        pmm_free((void*)bounce);

    return error;
}

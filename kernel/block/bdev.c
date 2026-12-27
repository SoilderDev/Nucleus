#include <nucleus/proc/signal.h>
#include <nucleus/net/netlink.h>
#include "internal.h"

// Page cache ------------------------------------------------------------------

void page_io_start(struct cached_page* page) {
    page->error = 0;
    page->pending = 1;
}

static void put_page_io(struct cached_page* page, bool write, int error) {
    if (error)
        __atomic_store_n(&page->error, error, __ATOMIC_RELAXED);

    if (__atomic_sub_fetch(&page->pending, 1, __ATOMIC_ACQ_REL)) return;

    // The mapping can go away with the last page
    if (write)
        page_end_write(page, page->error);
    else
        page_end_read(page, page->error);
}

static void end_page_bio(struct bio* bio) {
    struct cached_page** pages = bio->private_data;

    for (u32 i = 0; i < bio->vcnt; i++)
        put_page_io(pages[i], bio->op == REQ_OP_WRITE, bio->status);

    kfree(pages);
    bio_put(bio);
}

static struct bio* alloc_page_bio(struct block_device* bdev, usize count, enum req_op op) {
    struct bio* bio = bio_alloc(bdev, count < BIO_MAX_VECS ? count : BIO_MAX_VECS, op);
    if (!bio) return NULL;

    bio->private_data = kmalloc(bio->max_vecs * sizeof(struct cached_page*));
    bio->end_io = end_page_bio;

    if (bio->private_data) return bio;

    bio_put(bio);

    return NULL;
}

void page_io_submit(struct page_io* io) {
    if (io->bio)
        submit_bio(io->bio);

    io->bio = NULL;
}

void page_io_add(struct page_io* io, struct cached_page* page, u32 offset, u32 len, u64 pos) {
    for (;;) {
        struct bio* bio = io->bio;

        if (bio && bio->sector + bio_sectors(bio) == pos >> SECTOR_SHIFT &&
            bio_add_page(bio, page->phys + offset, len)) {
            ((struct cached_page**)bio->private_data)[bio->vcnt - 1] = page;
            __atomic_add_fetch(&page->pending, 1, __ATOMIC_RELAXED);
            return;
        }

        page_io_submit(io);

        // At least enough for one page with small blocks
        while (!(bio = alloc_page_bio(io->bdev, io->expected + 7, io->write ? REQ_OP_WRITE : REQ_OP_READ))) {
            if (!io->write) {
                __atomic_store_n(&page->error, -ENOMEM, __ATOMIC_RELAXED);
                return;
            }

            // Data must not get lost, and the writes that run will free memory
            timer_sleep_ms(10);
        }

        bio->sector = pos >> SECTOR_SHIFT;
        io->bio = bio;
    }
}

void page_io_end(struct page_io* io, struct cached_page* page, int error) {
    io->expected--;
    put_page_io(page, io->write, error);
}

static void blkdev_read_pages(struct page_mapping* mapping, struct cached_page** pages, usize count) {
    struct page_io io = { .bdev = container_of(mapping, struct block_device, mapping), .expected = count };

    for (usize i = 0; i < count; i++) {
        // The last page can be longer than the device
        u64 pos = pages[i]->index * PAGE_SIZE;

        page_io_start(pages[i]);
        page_io_add(&io, pages[i], 0, mapping->size - pos < PAGE_SIZE ? mapping->size - pos : PAGE_SIZE, pos);
        page_io_end(&io, pages[i], 0);
    }

    page_io_submit(&io);
}

static void blkdev_write_pages(struct page_mapping* mapping, struct cached_page** pages, usize count) {
    struct page_io io = { .bdev = container_of(mapping, struct block_device, mapping), .write = true, .expected = count };
    u32 step = bdev_logical_block_size(io.bdev) > PAGE_SECTOR ? bdev_logical_block_size(io.bdev) : PAGE_SECTOR;

    for (usize i = 0; i < count; i++) {
        struct cached_page* page = pages[i];
        u64 pos = page->index * PAGE_SIZE;
        u32 end = mapping->size - pos < PAGE_SIZE ? mapping->size - pos : PAGE_SIZE;
        u32 blocks = step / PAGE_SECTOR;
        u32 mask = (1U << blocks) - 1;

        page_io_start(page);

        for (u32 from = 0; from < end;) {
            u32 to = from;

            while (to < end && (page->writing_parts >> to / PAGE_SECTOR & mask))
                to += step;

            if (to > from)
                page_io_add(&io, page, from, (to < end ? to : end) - from, pos + from);

            from = to + step;
        }

        page_io_end(&io, page, 0);
    }

    page_io_submit(&io);
}

const struct page_mapping_operations blkdev_mapping_ops = {
    .read_pages = blkdev_read_pages,
    .write_pages = blkdev_write_pages,
};

// Opening and closing ---------------------------------------------------------

static int claim(struct block_device* bdev, void* holder) {
    struct gendisk* disk = bdev->disk;

    if (bdev->holder && bdev->holder != holder) return -EBUSY;

    // A disk and its partitions exclude each other
    if (bdev->partno ? disk->part0->holder != NULL : disk->partition_holders != 0) return -EBUSY;

    bdev->holder = holder;

    if (!bdev->holders++ && bdev->partno)
        disk->partition_holders++;

    return 0;
}

static void unclaim(struct block_device* bdev) {
    if (--bdev->holders) return;

    bdev->holder = NULL;

    if (bdev->partno)
        bdev->disk->partition_holders--;
}

static bool is_idle(struct block_device* bdev, u32 mode) {
    return !bdev->partno && (mode & FMODE_NDELAY) && !(mode & FMODE_WRITE);
}

// There is another medium in the drive. The disk is not in use, so what is in the cache of
// the old one was only read.
static void reread_media(struct gendisk* disk) {
    bool registered = disk->part0->openers;

    disk->media_changed = false;
    filemap_invalidate(&disk->part0->mapping);

    if (!registered)
        page_mapping_register(&disk->part0->mapping);

    if (!(disk->flags & GENHD_FL_NO_PART))
        rescan_partitions(disk);

    if (!registered)
        page_mapping_unregister(&disk->part0->mapping);

#ifdef CONFIG_NETLINK
    kobject_uevent(&disk->part0->dev, "change");
#endif
}

int blkdev_get_by_dev(dev_t devt, u32 mode, void* holder, struct block_device** out) {
    struct block_device* bdev = bdev_lookup(devt);
    if (!bdev) return -ENXIO;

    struct gendisk* disk = bdev->disk;
    int result = 0;

    mutex_lock(&disk->open_mutex);

    if (disk->dead)
        result = -ENXIO;

    if (!result && disk->fops->open)
        result = disk->fops->open(disk, mode);

    bool opened = !result;

    if (opened && disk->media_changed)
        reread_media(disk);

    // A partition can also have been deleted since
    if (!result && bdev->partno && disk_get_part(disk, bdev->partno) != bdev)
        result = -ENXIO;

    if (!result && holder)
        result = claim(bdev, holder);

    if (result && opened && disk->fops->release)
        disk->fops->release(disk);

    if (!result && !bdev->openers++) {
        page_mapping_register(&bdev->mapping);

        if (bdev->partno)
            disk->open_partitions++;
    }

    if (!result && is_idle(bdev, mode))
        disk->idle_openers++;

    mutex_unlock(&disk->open_mutex);

    if (result) {
        put_device(&bdev->dev);
        return result;
    }

    *out = bdev;
    return 0;
}

int blkdev_get_by_path(cstr path, u32 mode, void* holder, struct block_device** out) {
    struct kstat st;
    int result = vfs_stat(path, &st);

    if (result < 0) return result;
    if (!S_ISBLK(st.mode)) return -ENOTBLK;

    return blkdev_get_by_dev(st.rdev, mode, holder, out);
}

static void put_opener(struct block_device* bdev, void* holder, u32 mode) {
    struct gendisk* disk = bdev->disk;

    mutex_lock(&disk->open_mutex);

    if (holder)
        unclaim(bdev);

    if (is_idle(bdev, mode))
        disk->idle_openers--;

    if (!--bdev->openers) {
        filemap_write_and_wait(&bdev->mapping, 0, UINT64_MAX);
        page_mapping_unregister(&bdev->mapping);

        if (bdev->partno)
            disk->open_partitions--;
    }

    if (disk->fops->release)
        disk->fops->release(disk);

    mutex_unlock(&disk->open_mutex);
    put_device(&bdev->dev);
}

void blkdev_put(struct block_device* bdev, void* holder) {
    put_opener(bdev, holder, 0);
}

int sync_blockdev(struct block_device* bdev) {
    int error = filemap_write_and_wait(&bdev->mapping, 0, UINT64_MAX);

    filemap_invalidate(&bdev->mapping);

    return error;
}

ssize_t bdev_read(struct block_device* bdev, u64 pos, void* buf, usize count) {
    struct file ahead = { 0 };
    off_t at = pos;

    return filemap_read(&ahead, &bdev->mapping, buf, count, &at);
}

ssize_t bdev_write(struct block_device* bdev, u64 pos, const void* buf, usize count) {
    off_t at = pos;

    return filemap_write(&bdev->mapping, buf, count, &at);
}

// Files -----------------------------------------------------------------------

static int blkdev_open(struct inode* inode, struct file* file) {
    struct block_device* bdev;

    // The flag can be changed later
    if (file->flags & O_NONBLOCK)
        file->mode |= FMODE_NDELAY;

    int result = blkdev_get_by_dev(inode->rdev, file->mode, file->flags & O_EXCL ? file : NULL, &bdev);

    if (result) return result;

    file->private_data = bdev;
    file->write_errors = bdev->mapping.errors;

    return 0;
}

static void blkdev_release(struct inode* inode, struct file* file) {
    struct block_device* bdev = file->private_data;

    (void)inode;

    // Other files only have a holder of their own
    put_opener(bdev, bdev->holder == file ? file : NULL, file->mode);
}

// O_DIRECT: past the cache, but what is in the cache stays right
static ssize_t direct_io(struct block_device* bdev, void* buf, usize count, off_t* pos, bool writing) {
    u64 size = bdev_nr_bytes(bdev);
    u32 mask = bdev_logical_block_size(bdev) - 1;

    if ((*pos & mask) || (count & mask)) return -EINVAL;
    if (count > size - *pos) count = size - *pos;

    int error = filemap_write_and_wait(&bdev->mapping, *pos, *pos + count - 1);

    if (!error)
        error = blkdev_rw(bdev, writing ? REQ_OP_WRITE : REQ_OP_READ, *pos, buf, count);

    if (error) return error;

    if (writing)
        filemap_update(&bdev->mapping, *pos, buf, count);

    *pos += count;

    return count;
}

static ssize_t blkdev_read(struct file* file, void* buf, usize count, off_t* pos) {
    struct block_device* bdev = file->private_data;

    if (!count || (u64)*pos >= bdev_nr_bytes(bdev)) return 0;
    if (file->flags & O_DIRECT) return direct_io(bdev, buf, count, pos, false);

    return filemap_read(file, &bdev->mapping, buf, count, pos);
}

static int blkdev_fsync(struct file* file) {
    struct block_device* bdev = file->private_data;
    int error = filemap_fsync(file, &bdev->mapping);
    int flush = blkdev_issue_flush(bdev);

    return error ? error : flush;
}

static ssize_t blkdev_write(struct file* file, const void* buf, usize count, off_t* pos) {
    struct block_device* bdev = file->private_data;

    if (bdev_read_only(bdev)) return -EPERM;
    if (!count) return 0;
    if ((u64)*pos >= bdev_nr_bytes(bdev)) return -ENOSPC;

    ssize_t done = file->flags & O_DIRECT ? direct_io(bdev, (void*)buf, count, pos, true)
                                          : filemap_write(&bdev->mapping, buf, count, pos);

    if (done > 0 && (file->flags & O_DSYNC)) {
        int error = blkdev_fsync(file);
        if (error) return error;
    }

    return done;
}

static off_t blkdev_llseek(struct file* file, off_t offset, int whence) {
    off_t size = bdev_nr_bytes(file->private_data);
    off_t base = whence == SEEK_CUR ? file->pos : whence == SEEK_END ? size : 0;
    off_t result;

    if (whence < SEEK_SET || whence > SEEK_END) return -EINVAL;
    if (__builtin_add_overflow(base, offset, &result) || result < 0 || result > size) return -EINVAL;

    file->pos = result;

    return result;
}

static int blkdev_get_page(struct file* file, u64 index, u64* phys) {
    struct block_device* bdev = file->private_data;

    return filemap_get_page(file, &bdev->mapping, index, phys);
}

const struct file_operations def_blk_fops = {
    .open = blkdev_open,
    .release = blkdev_release,
    .read = blkdev_read,
    .write = blkdev_write,
    .llseek = blkdev_llseek,
    .ioctl = blkdev_ioctl,
    .get_page = blkdev_get_page,
    .fsync = blkdev_fsync,
};

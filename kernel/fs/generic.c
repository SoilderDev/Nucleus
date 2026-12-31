#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/string.h>
#include <nucleus/block/blkdev.h>
#include <nucleus/fs/vfs.h>
#include <nucleus/mem/pagemap.h>
#include <nucleus/proc/sched.h>
#include "internal.h"

// Files that are stored in blocks on a disk. The file system only has to know
// which blocks: see map_blocks() in struct super_operations.

// The part of a file that map_blocks() found last
struct mapped {
    u64 block;
    struct block_map map;
};

static int find_blocks(struct inode* inode, struct mapped* m, u64 block, u32 max, bool create) {
    if (m->map.count && block >= m->block && block < m->block + m->map.count && (!create || m->map.phys)) return 0;

    m->block = block;
    m->map = (struct block_map) { 0 };

    return inode->sb->s_op->map_blocks(inode, block, max, create, &m->map);
}

static u64 find_phys(const struct mapped* m, u64 block) {
    return m->map.phys ? m->map.phys + (block - m->block) : 0;
}

static bool all_zero(const u8* data, usize size) {
    const u64* words = (const u64*)data;

    for (usize i = 0; i < size / sizeof(u64); i++) {
        if (words[i]) return false;
    }

    return true;
}

// Adds the blocks of a page to a transfer, those next to each other as one piece
static int transfer_page(struct page_io* io, struct cached_page* page, struct mapped* m, u32 blocks_left) {
    struct inode* inode = page->mapping->host;
    struct super_block* sb = inode->sb;
    u64 size = __atomic_load_n(&page->mapping->size, __ATOMIC_ACQUIRE);
    u64 start = page->index * PAGE_SIZE;
    u8* data = page_address(page);
    u32 piece = 0, length = 0;
    u64 piece_phys = 0;

    if (start >= size) return 0;

    u32 end = size - start < PAGE_SIZE ? size - start : PAGE_SIZE;

    // It got no contents, as there was no room for them
    if (io->write && !(__atomic_load_n(&page->flags, __ATOMIC_ACQUIRE) & PG_UPTODATE)) return 0;

    // A program may have written behind the end through a mapping
    if (io->write)
        memset(data + end, 0, PAGE_SIZE - end);

    for (u32 offset = 0; offset < end; offset += sb->blocksize) {
        u64 block = (start + offset) >> sb->blkbits;
        int error = find_blocks(inode, m, block, blocks_left, false);

        // Mappings can also write to holes
        if (!error && io->write && !m->map.phys && !all_zero(data + offset, sb->blocksize))
            error = find_blocks(inode, m, block, 1, true);

        if (error) return error;

        u64 phys = find_phys(m, block);

        if (!phys && !io->write)
            memset(data + offset, 0, sb->blocksize);

        if (length && phys && phys == piece_phys + (length >> sb->blkbits)) {
            length += sb->blocksize;
            continue;
        }

        if (length)
            page_io_add(io, page, piece, length, piece_phys << sb->blkbits);

        piece = offset;
        piece_phys = phys;
        length = phys ? sb->blocksize : 0;
    }

    if (length)
        page_io_add(io, page, piece, length, piece_phys << sb->blkbits);

    return 0;
}

static void transfer_pages(struct page_mapping* mapping, struct cached_page** pages, usize count, bool write) {
    struct super_block* sb = mapping->host->sb;
    struct page_io io = { .bdev = sb->bdev, .write = write, .expected = count };
    struct mapped m = { 0 };

    for (usize i = 0; i < count; i++) {
        page_io_start(pages[i]);

        int error = transfer_page(&io, pages[i], &m, (count - i) * (PAGE_SIZE >> sb->blkbits));

        page_io_end(&io, pages[i], error);
    }

    page_io_submit(&io);
}

static void generic_read_pages(struct page_mapping* mapping, struct cached_page** pages, usize count) {
    transfer_pages(mapping, pages, count, false);
}

static void generic_write_pages(struct page_mapping* mapping, struct cached_page** pages, usize count) {
    transfer_pages(mapping, pages, count, true);
}

const struct page_mapping_operations generic_mapping_ops = {
    .read_pages = generic_read_pages,
    .write_pages = generic_write_pages,
};

ssize_t generic_file_read(struct file* file, void* buf, usize count, off_t* pos) {
    if (!count) return 0;

    ssize_t done = filemap_read(file, file->inode->mapping, buf, count, pos);

    file_accessed(file);

    return done;
}

static int allocate(struct page_mapping* mapping, u64 pos, usize count) {
    struct inode* inode = mapping->host;
    u32 bits = inode->sb->blkbits;
    u64 block = pos >> bits, last = (pos + count - 1) >> bits;

    while (block <= last) {
        struct block_map map = { .end = pos + count };
        int error = inode->sb->s_op->map_blocks(inode, block, last - block + 1, true, &map);

        if (error) return error;

        block += map.count;
    }

    return 0;
}

// Makes a file longer. Some file systems have to write zeros for that.
static int extend(struct inode* inode, u64 size) {
    struct page_mapping* mapping = inode->mapping;
    int error = filemap_zero_tail(mapping);

    if (error) return error;

    if (inode->sb->flags & SB_NO_HOLES) {
        off_t pos = mapping->size;

        while ((u64)pos < size) {
            ssize_t done = filemap_write_file(mapping, NULL, size - pos, &pos, allocate);

            inode->size = mapping->size;

            if (done < 0) return done;
            if (fatal_signal_pending(current)) return -EINTR;
        }
    } else {
        filemap_set_size(mapping, size);
        inode->size = size;
    }

    return 0;
}

static void set_size_back(struct inode* inode, u64 size) {
    filemap_set_size(inode->mapping, size);
    inode->size = size;
    inode->sb->s_op->trim(inode);
}

static void touch(struct inode* inode) {
    inode->mtime = inode->ctime = current_time();

    // Nobody should be able to change what runs as somebody else
    if ((inode->mode & (S_ISUID | S_ISGID)) && !capable_wrt_inode(inode, CAP_FSETID)) {
        inode->mode &= ~S_ISUID;

        if (inode->mode & 010)
            inode->mode &= ~S_ISGID;
    }

    mark_inode_dirty(inode);
}

ssize_t generic_file_write(struct file* file, const void* buf, usize count, off_t* pos) {
    struct inode* inode = file->inode;
    struct super_block* sb = inode->sb;
    ssize_t done = 0;
    int error = 0;

    if (!count) return 0;

    mutex_lock(&inode->lock);

    u64 size = inode->size;

    if (file->flags & O_APPEND)
        *pos = size;

    if (sb->flags & SB_RDONLY)
        error = -EROFS;
    else if (inode->flags & S_IMMUTABLE)
        error = -EPERM;
    else if ((u64)*pos >= sb->max_bytes)
        error = -EFBIG;
    else if (count > sb->max_bytes - *pos)
        count = sb->max_bytes - *pos;

    u64 start = *pos;

    if (!error && start > size)
        error = extend(inode, start);

    while (!error && done < (ssize_t)count) {
        ssize_t written = filemap_write_file(inode->mapping, (const u8*)buf + done, count - done, pos, allocate);

        inode->size = inode->mapping->size;

        if (written > 0)
            done += written;
        else if (written != -ENOSPC || !sb->s_op->reclaim_space || !sb->s_op->reclaim_space(sb))
            error = written;
    }

    if (done > 0)
        touch(inode);

    // Room that was found for what then could not be written, or a gap that
    // nothing follows
    if (done < (ssize_t)count && start + count > size && !(sb->flags & SB_RDONLY))
        set_size_back(inode, done > 0 ? inode->size : size);

    mutex_unlock(&inode->lock);

    bool sync = (file->flags & O_DSYNC) || (inode->flags & S_SYNC) ||
                (file->path.mnt && (file->path.mnt->flags & MS_SYNCHRONOUS));

    if (done > 0 && sync) {
        error = file_fsync(file);
        if (error) return error;
    } else if (done > 0 && (file->flags & O_DIRECT)) {
        error = filemap_write_and_wait(inode->mapping, start, *pos - 1);
        if (error) return error;
    }

    return done > 0 ? done : error;
}

int generic_file_get_page(struct file* file, u64 index, u64* phys) {
    return filemap_get_page(file, file->inode->mapping, index, phys);
}

int generic_file_fsync(struct file* file) {
    struct inode* inode = file->inode;
    struct super_block* sb = inode->sb;
    int error = inode->mapping ? filemap_fsync(file, inode->mapping) : 0;

    if (sb->flags & SB_RDONLY) return error;

    write_inode_now(inode);

    // The blocks that say where the contents are belong to the device. Others
    // are written with them.
    int metadata = filemap_write_and_wait(&sb->bdev->mapping, 0, UINT64_MAX);
    int flush = blkdev_issue_flush(sb->bdev);

    return error ? error : metadata ? metadata : flush;
}

int generic_truncate(struct inode* inode, off_t size) {
    struct super_block* sb = inode->sb;
    int error = 0;

    if (sb->flags & SB_RDONLY) return -EROFS;
    if ((u64)size > sb->max_bytes) return -EFBIG;

    mutex_lock(&inode->lock);

    u64 old = inode->size;

    if ((u64)size > old) {
        error = extend(inode, size);

        if (error)
            set_size_back(inode, old);
    } else if ((u64)size < old) {
        set_size_back(inode, size);
        error = filemap_zero_tail(inode->mapping);
    }

    if (!error)
        touch(inode);

    mutex_unlock(&inode->lock);

    return error;
}

const struct file_operations generic_file_fops = {
    .read = generic_file_read,
    .write = generic_file_write,
    .get_page = generic_file_get_page,
    .fsync = generic_file_fsync,
};

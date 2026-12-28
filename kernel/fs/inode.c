#include <nucleus/kernel.h>
#include <nucleus/string.h>
#include <nucleus/block/blkdev.h>
#include <nucleus/fs/vfs.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>
#include <nucleus/time/timer.h>
#include <nucleus/util/wait.h>
#include "internal.h"

#define HASH_BUCKETS 1024
#define DAY_NS (24LL * 60 * 60 * 1000000000)

// Inodes of file systems on disks: which are in memory, and which have to be
// written
static spinlock_t inode_lock = SPINLOCK_INIT;
static struct list_head inode_table[HASH_BUCKETS];      // set up when first used
static LIST_HEAD(dirty_inodes);                         // oldest first
static DECLARE_WAIT_QUEUE_HEAD(inode_gone);

// Superblocks with a device. Changed with this lock and the one for mounting.
static mutex_t supers_lock = MUTEX_INIT;
static LIST_HEAD(disk_supers);

static struct list_head* inode_bucket(struct super_block* sb, u64 key) {
    u64 hash = ((u64)sb / 64 + key) * 0x9E3779B97F4A7C15ULL;
    struct list_head* bucket = &inode_table[(hash >> 32) % HASH_BUCKETS];

    if (!bucket->next)
        INIT_LIST_HEAD(bucket);

    return bucket;
}

struct inode* ihold(struct inode* inode) {
    __atomic_add_fetch(&inode->count, 1, __ATOMIC_RELAXED);
    return inode;
}

static struct inode* find_locked(struct super_block* sb, u64 key) {
    struct list_head* bucket = inode_bucket(sb, key);
    struct inode* inode;

    list_for_each_entry(inode, bucket, hash_node) {
        if (inode->sb == sb && inode->key == key) return inode;
    }

    return NULL;
}

static bool is_freeing(struct super_block* sb, u64 key) {
    u64 flags = lock_acquire_irqsave(&inode_lock);
    struct inode* inode = find_locked(sb, key);
    bool freeing = inode && (inode->state & I_FREEING);

    lock_release_irqrestore(&inode_lock, flags);

    return freeing;
}

static struct inode* lookup(struct super_block* sb, u64 key, bool writer) {
    for (;;) {
        u64 flags = lock_acquire_irqsave(&inode_lock);
        struct inode* inode = find_locked(sb, key);
        bool freeing = inode && (inode->state & I_FREEING);

        if (inode && !freeing) {
            ihold(inode);
            inode->writers += writer;
        }

        lock_release_irqrestore(&inode_lock, flags);

        if (!freeing) return inode;

        // It is being written, and can be read again after that
        wait_event(inode_gone, !is_freeing(sb, key));
    }
}

struct inode* ilookup(struct super_block* sb, u64 key) {
    return lookup(sb, key, false);
}

struct inode* ilookup_writer(struct super_block* sb, u64 key) {
    return lookup(sb, key, true);
}

void insert_inode_hash(struct inode* inode, u64 key) {
    struct super_block* sb = inode->sb;
    u64 flags = lock_acquire_irqsave(&inode_lock);

    inode->key = key;
    inode->state |= I_HASHED;
    list_add(&inode->hash_node, inode_bucket(sb, key));
    sb->hashed++;
    lock_release_irqrestore(&inode_lock, flags);

    if (inode->mapping)
        page_mapping_register(inode->mapping);
}

void rehash_inode(struct inode* inode, u64 key) {
    u64 flags = lock_acquire_irqsave(&inode_lock);

    inode->key = key;
    list_del(&inode->hash_node);
    list_add(&inode->hash_node, inode_bucket(inode->sb, key));
    lock_release_irqrestore(&inode_lock, flags);
}

void mark_inode_dirty(struct inode* inode) {
    struct super_block* sb = inode->sb;

    if (!sb->s_op || !sb->s_op->write_inode || (sb->flags & SB_RDONLY)) return;

    u64 flags = lock_acquire_irqsave(&inode_lock);

    if ((inode->state & I_HASHED) && !(inode->state & I_DIRTY)) {
        inode->state |= I_DIRTY;
        inode->dirtied = timer_ticks();
        list_add_tail(&inode->dirty_node, &dirty_inodes);
    }

    lock_release_irqrestore(&inode_lock, flags);
}

// Takes it off the list first, so that changes from here on count
void write_inode_now(struct inode* inode) {
    u64 flags = lock_acquire_irqsave(&inode_lock);
    bool dirty = inode->state & I_DIRTY;

    inode->state &= ~I_DIRTY;
    list_del(&inode->dirty_node);
    lock_release_irqrestore(&inode_lock, flags);

    if (dirty && !(inode->sb->flags & SB_RDONLY))
        inode->sb->s_op->write_inode(inode);
}

void writeback_inodes(u64 before) {
    for (;;) {
        struct inode* found = NULL;
        struct inode* inode;
        u64 flags = lock_acquire_irqsave(&inode_lock);

        list_for_each_entry(inode, &dirty_inodes, dirty_node) {
            if (inode->dirtied > before) break;

            // iput() writes those that are about to go
            if (!(inode->state & I_FREEING)) {
                found = ihold(inode);
                found->writers++;
                break;
            }
        }

        lock_release_irqrestore(&inode_lock, flags);

        if (!found) return;

        write_inode_now(found);
        iput_writer(found);
    }
}

static bool is_being_deleted(struct super_block* sb, u64 key, struct inode* inode) {
    u64 flags = lock_acquire_irqsave(&inode_lock);
    bool result = find_locked(sb, key) == inode && !inode->nlink;

    lock_release_irqrestore(&inode_lock, flags);

    return result;
}

static void put(struct inode* inode, bool writer) {
    if (!inode) return;

    struct super_block* sb = inode->sb;

    if (!(inode->state & I_HASHED)) {
        if (__atomic_sub_fetch(&inode->count, 1, __ATOMIC_ACQ_REL)) return;

        if (sb && sb->s_op && sb->s_op->evict_inode)
            sb->s_op->evict_inode(inode);

        kfree(inode);
        return;
    }

    // With the lock, as ilookup() can find it until the state says otherwise
    u64 flags = lock_acquire_irqsave(&inode_lock);
    u32 left = __atomic_sub_fetch(&inode->count, 1, __ATOMIC_ACQ_REL);
    u64 key = inode->key;

    inode->writers -= writer;

    // Whoever writes it back deletes it after that. Its room should be free when this
    // returns. But the writer may need the journal, which waits for those who change it.
    bool wait = left && left == inode->writers && !inode->nlink && !writer && !current->journal;

    if (!left)
        inode->state |= I_FREEING;

    lock_release_irqrestore(&inode_lock, flags);

    if (wait)
        wait_event(inode_gone, !is_being_deleted(sb, key, inode));

    if (left) return;

    if (inode->mapping && inode->nlink)
        filemap_write_and_wait(inode->mapping, 0, UINT64_MAX);

    if (inode->mapping)
        page_mapping_unregister(inode->mapping);

    if (inode->nlink)
        write_inode_now(inode);

    if (sb->s_op->evict_inode)
        sb->s_op->evict_inode(inode);

    flags = lock_acquire_irqsave(&inode_lock);
    list_del(&inode->hash_node);
    list_del(&inode->dirty_node);
    sb->hashed--;
    lock_release_irqrestore(&inode_lock, flags);
    wake_up_all(&inode_gone);
    kfree(inode);
}

void iput(struct inode* inode) {
    put(inode, false);
}

void iput_writer(struct inode* inode) {
    put(inode, true);
}

bool has_deleted_inodes(struct super_block* sb) {
    bool found = false;
    u64 flags = lock_acquire_irqsave(&inode_lock);

    for (usize i = 0; i < HASH_BUCKETS && !found; i++) {
        struct inode* inode;

        if (!inode_table[i].next) continue;

        list_for_each_entry(inode, &inode_table[i], hash_node) {
            if (inode->sb == sb && !inode->nlink)
                found = true;
        }
    }

    lock_release_irqrestore(&inode_lock, flags);

    return found;
}

void sync_filesystems(void) {
    struct super_block* sb;

    // In this order: contents can need new blocks, which changes the attributes
    // and other metadata, and those are in the cache of the device
    sync_mappings();
    writeback_inodes(timer_ticks());

    mutex_lock(&supers_lock);

    list_for_each_entry(sb, &disk_supers, node) {
        if (sb->s_op->sync_fs && !(sb->flags & SB_RDONLY))
            sb->s_op->sync_fs(sb);
    }

    mutex_unlock(&supers_lock);
    sync_mappings();
}

void sb_shutdown(struct super_block* sb) {
    // The writer or a lookup elsewhere can still have an inode for a moment
    wait_event(inode_gone, !__atomic_load_n(&sb->hashed, __ATOMIC_ACQUIRE));

    if (sb->bdev) {
        mutex_lock(&supers_lock);
        list_del(&sb->node);
        mutex_unlock(&supers_lock);
    }

    if (sb->s_op && sb->s_op->put_super)
        sb->s_op->put_super(sb);

    if (sb->bdev) {
        sync_blockdev(sb->bdev);
        blkdev_issue_flush(sb->bdev);
        blkdev_put(sb->bdev, sb);
    }

    kfree(sb);
}

int mount_bdev(struct file_system_type* type, u32 flags, cstr source, void* data,
               fill_super_t fill_super, struct super_block** out) {
    bool read_only = flags & MS_RDONLY;
    struct super_block* sb;
    struct kstat st;

    if (!source || !*source) return -EINVAL;

    int result = vfs_stat(source, &st);

    if (result < 0) return result;
    if (!S_ISBLK(st.mode)) return -ENOTBLK;

    list_for_each_entry(sb, &disk_supers, node) {
        if (sb->dev != st.rdev) continue;
        if (sb->type != type || read_only != !!(sb->flags & SB_RDONLY)) return -EBUSY;

        *out = sb;
        return 0;
    }

    sb = sb_alloc(type, NULL);
    if (!sb) return -ENOMEM;

    result = blkdev_get_by_dev(st.rdev, read_only ? FMODE_READ : FMODE_READ | FMODE_WRITE, sb, &sb->bdev);

    if (!result && !read_only && bdev_read_only(sb->bdev)) {
        blkdev_put(sb->bdev, sb);
        result = -EACCES;
    }

    if (result) {
        kfree(sb);
        return result;
    }

    sb->dev = st.rdev;
    sb->flags = SB_PRUNE | (read_only ? SB_RDONLY : 0) | (flags & MS_SILENT ? SB_SILENT : 0);
    result = fill_super(sb, data);

    if (result) {
        blkdev_put(sb->bdev, sb);
        kfree(sb);
        return result;
    }

    mutex_lock(&supers_lock);
    list_add_tail(&sb->node, &disk_supers);
    mutex_unlock(&supers_lock);
    *out = sb;

    return 0;
}

int sb_set_blocksize(struct super_block* sb, u32 size) {
    if (size < SECTOR_SIZE || size > PAGE_SIZE || (size & (size - 1))) return -EINVAL;
    if (size < bdev_logical_block_size(sb->bdev)) return -EINVAL;

    sb->blocksize = size;
    sb->blkbits = __builtin_ctz(size);

    return 0;
}

void file_accessed(struct file* file) {
    struct inode* inode = file->inode;
    struct super_block* sb = inode->sb;
    u32 flags = file->path.mnt ? file->path.mnt->flags : 0;

    if ((flags & (MS_NOATIME | MS_RDONLY)) || (sb->flags & SB_RDONLY) || (inode->flags & S_NOATIME)) return;
    if ((flags & MS_NODIRATIME) && S_ISDIR(inode->mode)) return;

    i64 now = current_time();

    // Once per change of the file and once a day is enough for most programs, and
    // saves many writes
    if (!(flags & MS_STRICTATIME) && inode->atime > inode->mtime && inode->atime > inode->ctime &&
        now - inode->atime < DAY_NS) return;

    inode->atime = now;
    mark_inode_dirty(inode);
}

// Blocks of metadata ----------------------------------------------------------

int sb_bread(struct super_block* sb, u64 block, struct buffer* b) {
    u64 pos = block << sb->blkbits;

    b->page = NULL;

    if (block >= bdev_nr_bytes(sb->bdev) >> sb->blkbits) return -EIO;

    int error = read_cache_page(&sb->bdev->mapping, pos / PAGE_SIZE, 1, &b->page);

    if (error) return error;

    b->data = (u8*)page_address(b->page) + pos % PAGE_SIZE;
    b->block = block;

    return 0;
}

int sb_getblk(struct super_block* sb, u64 block, struct buffer* b) {
    int error = sb_bread(sb, block, b);

    if (error) return error;

    memset(b->data, 0, sb->blocksize);
    mark_buffer_dirty(sb, b);

    return 0;
}

void mark_buffer_dirty(struct super_block* sb, struct buffer* b) {
    filemap_dirty(b->page, (b->block << sb->blkbits) % PAGE_SIZE, sb->blocksize);
}

void brelse(struct buffer* b) {
    if (b->page)
        put_cache_page(b->page);

    b->page = NULL;
}

void sb_forget(struct super_block* sb, u64 block, u32 count) {
    filemap_forget(&sb->bdev->mapping, block << sb->blkbits, (u64)count << sb->blkbits);
}

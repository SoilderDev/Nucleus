#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/mem/pagemap.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/proc/sched.h>
#include <nucleus/time/timer.h>
#include <nucleus/util/wait.h>

#define PHYS_TO_VIRT(addr) ((void*)((u64)(addr) + hhdm_offset))

#define WAIT_QUEUES     64
#define READ_BATCH      64
#define WRITE_BATCH     1024
#define WRITE_BATCH_MIN 16
#define RECLAIM_BATCH   64

#define FLUSH_INTERVAL (5 * TIMER_HZ)
#define DIRTY_EXPIRE   (30 * TIMER_HZ)

extern u64 hhdm_offset;

// Protects everything about cached pages except their contents. Memory is
// reclaimed with this lock from inside the allocators, so nothing may be
// allocated or given to kfree() while it is held.
static spinlock_t cache_lock = SPINLOCK_INIT;
static struct cached_page** table;
static u64 table_mask;
static LIST_HEAD(lru);                      // oldest first
static struct cached_page* spare = NULL;    // descriptors to use again
struct page_cache_stats page_cache_stats;

static wait_queue_head_t page_waits[WAIT_QUEUES];
static DECLARE_WAIT_QUEUE_HEAD(writing_wait);

static mutex_t mappings_lock = MUTEX_INIT;
static LIST_HEAD(mappings);
static DECLARE_WAIT_QUEUE_HEAD(pins_wait);
static DECLARE_WAIT_QUEUE_HEAD(flusher_wait);
static bool flush_now = false;

static struct cached_page** bucket(struct page_mapping* mapping, u64 index) {
    u64 hash = ((u64)mapping / 64 + index) * 0x9E3779B97F4A7C15ULL;

    return &table[(hash >> 32) & table_mask];
}

static wait_queue_head_t* wait_queue(struct cached_page* page) {
    return &page_waits[((u64)page / 64) % WAIT_QUEUES];
}

void* page_address(struct cached_page* page) {
    return PHYS_TO_VIRT(page->phys);
}

static struct cached_page* find_locked(struct page_mapping* mapping, u64 index) {
    struct cached_page* page = *bucket(mapping, index);

    while (page && (page->mapping != mapping || page->index != index))
        page = page->hash_next;

    return page;
}

static struct cached_page* find_page(struct page_mapping* mapping, u64 index) {
    u64 flags = lock_acquire_irqsave(&cache_lock);
    struct cached_page* page = find_locked(mapping, index);

    if (page) {
        page->users++;
        page->flags |= PG_REFERENCED;
    }

    lock_release_irqrestore(&cache_lock, flags);

    return page;
}

// Takes an unused page out of the cache
static void remove_locked(struct cached_page* page) {
    struct cached_page** link = bucket(page->mapping, page->index);

    while (*link != page)
        link = &(*link)->hash_next;

    *link = page->hash_next;
    list_del(&page->lru);
    list_del(&page->node);
    page_cache_stats.pages--;

    if (page->flags & PG_DIRTY)
        page_cache_stats.dirty--;

    pmm_free((void*)page->phys);
    page->mapping = NULL;
    page->hash_next = spare;
    spare = page;
}

static bool reclaimable(struct cached_page* page) {
    return !page->users && !(page->flags & (PG_LOCKED | PG_DIRTY)) && !pmm_page_shared((void*)page->phys);
}

usize page_cache_reclaim(usize count) {
    if (!table) return 0;

    usize freed = 0;
    u64 flags = lock_acquire_irqsave(&cache_lock);

    // Twice around, as the first look only clears PG_REFERENCED
    for (u64 left = page_cache_stats.pages * 2; left && freed < count && !list_empty(&lru); left--) {
        struct cached_page* page = list_entry(lru.next, struct cached_page, lru);

        if (!(page->flags & PG_REFERENCED) && reclaimable(page)) {
            remove_locked(page);
            freed++;
            continue;
        }

        page->flags &= ~PG_REFERENCED;
        list_del(&page->lru);
        list_add_tail(&page->lru, &lru);
    }

    lock_release_irqrestore(&cache_lock, flags);

    return freed;
}

static struct cached_page* alloc_page(void) {
    // Leave some memory for those who cannot wait
    if (pmm_get_free_memory() < pmm_get_total_memory() / 16)
        page_cache_reclaim(RECLAIM_BATCH);

    u64 flags = lock_acquire_irqsave(&cache_lock);
    struct cached_page* page = spare;

    if (page)
        spare = page->hash_next;

    lock_release_irqrestore(&cache_lock, flags);

    if (!page)
        page = kmalloc(sizeof(*page));

    if (!page) return NULL;

    memset(page, 0, sizeof(*page));
    page->phys = (u64)pmm_alloc();

    if (!page->phys) {
        kfree(page);
        return NULL;
    }

    return page;
}

static u64 page_count(struct page_mapping* mapping) {
    return (mapping->size + PAGE_SIZE - 1) / PAGE_SIZE;
}

// Finds a page or adds one without contents. Returns a reference. Only writers
// may go beyond the end: a file that was cut off must not get old pages back.
static struct cached_page* get_page(struct page_mapping* mapping, u64 index, bool beyond) {
    struct cached_page* page = find_page(mapping, index);
    if (page) return page;

    struct cached_page* new = alloc_page();
    if (!new) return NULL;

    u64 flags = lock_acquire_irqsave(&cache_lock);

    page = find_locked(mapping, index);

    if (page || (!beyond && index >= page_count(mapping))) {
        // Somebody else was faster
        pmm_free((void*)new->phys);
        new->hash_next = spare;
        spare = new;
    } else {
        struct cached_page** link = bucket(mapping, index);

        page = new;
        page->mapping = mapping;
        page->index = index;
        page->hash_next = *link;
        *link = page;
        list_add_tail(&page->lru, &lru);
        list_add_tail(&page->node, &mapping->clean);
        page_cache_stats.pages++;
    }

    if (page)
        page->users++;

    lock_release_irqrestore(&cache_lock, flags);

    return page;
}

void get_cache_page(struct cached_page* page) {
    u64 flags = lock_acquire_irqsave(&cache_lock);
    page->users++;
    lock_release_irqrestore(&cache_lock, flags);
}

void put_cache_page(struct cached_page* page) {
    u64 flags = lock_acquire_irqsave(&cache_lock);
    page->users--;
    lock_release_irqrestore(&cache_lock, flags);
}

static bool try_lock_page(struct cached_page* page) {
    u64 flags = lock_acquire_irqsave(&cache_lock);
    bool locked = !(page->flags & PG_LOCKED);

    page->flags |= PG_LOCKED;
    lock_release_irqrestore(&cache_lock, flags);

    return locked;
}

static bool page_has(struct cached_page* page, u32 flag) {
    return __atomic_load_n(&page->flags, __ATOMIC_ACQUIRE) & flag;
}

static void wait_on_page(struct cached_page* page) {
    wait_event(*wait_queue(page), !page_has(page, PG_LOCKED));
}

static void lock_page(struct cached_page* page) {
    while (!try_lock_page(page))
        wait_on_page(page);
}

#define ALL_PARTS 0xFF

static u8 parts_of(usize offset, usize count) {
    u32 first = offset / PAGE_SECTOR, last = (offset + count - 1) / PAGE_SECTOR;

    return ALL_PARTS << first & ALL_PARTS >> (7 - last);
}

static void set_dirty_locked(struct cached_page* page, u8 parts) {
    page->dirty_parts |= parts;

    if (page->flags & PG_DIRTY) return;

    page->flags |= PG_DIRTY;
    page->dirtied = timer_ticks();
    list_del(&page->node);
    list_add_tail(&page->node, &page->mapping->dirty);
    page_cache_stats.dirty++;
}

// Unlocks a page and drops the reference that the caller has. With PG_DIRTY,
// `parts` says where.
static void release_page(struct cached_page* page, u32 set, u8 parts) {
    // The page can be gone once the lock is released
    wait_queue_head_t* wq = wait_queue(page);
    u64 flags = lock_acquire_irqsave(&cache_lock);

    if (set & PG_DIRTY)
        set_dirty_locked(page, parts);

    page->flags = (page->flags | set) & ~PG_LOCKED;
    page->users--;
    lock_release_irqrestore(&cache_lock, flags);
    wake_up_all(wq);
}

void filemap_dirty(struct cached_page* page, usize offset, usize count) {
    u64 flags = lock_acquire_irqsave(&cache_lock);
    set_dirty_locked(page, parts_of(offset, count));
    lock_release_irqrestore(&cache_lock, flags);
}

void page_end_read(struct cached_page* page, int error) {
    u64 start = page->index * PAGE_SIZE;
    u64 size = __atomic_load_n(&page->mapping->size, __ATOMIC_RELAXED);
    u64 valid = __atomic_load_n(&page->mapping->valid, __ATOMIC_RELAXED);

    if (size > valid)
        size = valid;

    // What the disk has behind the end is not part of the file
    if (!error && size > start && size - start < PAGE_SIZE)
        memset((u8*)page_address(page) + (size - start), 0, PAGE_SIZE - (size - start));

    release_page(page, error ? 0 : PG_UPTODATE, 0);
}

void page_end_write(struct cached_page* page, int error) {
    struct page_mapping* mapping = page->mapping;

    if (error) {
        __atomic_store_n(&mapping->error, error, __ATOMIC_RELAXED);
        __atomic_add_fetch(&mapping->errors, 1, __ATOMIC_RELEASE);
    }

    // Programs that have the page mapped may have changed it meanwhile
    release_page(page, page_has(page, PG_SHARED) ? PG_DIRTY : 0, ALL_PARTS);

    u64 flags = lock_acquire_irqsave(&cache_lock);
    mapping->writing--;
    page_cache_stats.writing--;
    lock_release_irqrestore(&cache_lock, flags);
    wake_up_all(&writing_wait);
}

// Starts reading the missing pages of a range
static void read_ahead(struct page_mapping* mapping, u64 index, usize count) {
    struct cached_page* batch[READ_BATCH];
    usize pending = 0;
    u64 end = page_count(mapping);

    if (index < end && count < end - index)
        end = index + count;

    for (; index < end; index++) {
        struct cached_page* page = get_page(mapping, index, false);
        bool missing = page && !page_has(page, PG_UPTODATE) && try_lock_page(page);

        if (missing && page_has(page, PG_UPTODATE)) {
            release_page(page, 0, 0);
            page = NULL;
            missing = false;
        }

        // The end of a read releases the reference
        if (missing)
            batch[pending++] = page;
        else if (page)
            put_cache_page(page);

        if (pending && (!missing || pending == READ_BATCH || index + 1 == end)) {
            mapping->ops->read_pages(mapping, batch, pending);
            pending = 0;
        }
    }
}

int read_cache_page(struct page_mapping* mapping, u64 index, usize readahead, struct cached_page** out) {
    if (index >= page_count(mapping)) return -EIO;

    struct cached_page* page = get_page(mapping, index, false);
    if (!page) return index < page_count(mapping) ? -ENOMEM : -EIO;

    if (!page_has(page, PG_UPTODATE)) {
        read_ahead(mapping, index, readahead ? readahead : 1);
        wait_on_page(page);
    }

    // An error of one page can make the whole transfer fail, so try this one alone
    if (!page_has(page, PG_UPTODATE)) {
        lock_page(page);

        struct cached_page* again = find_page(mapping, index);

        if (page_has(page, PG_UPTODATE))
            release_page(again, 0, 0);
        else
            mapping->ops->read_pages(mapping, &again, 1);

        wait_on_page(page);
    }

    if (!page_has(page, PG_UPTODATE)) {
        put_cache_page(page);
        return -EIO;
    }

    *out = page;
    return 0;
}

ssize_t filemap_read(struct file* file, struct page_mapping* mapping, void* buf, usize count, off_t* pos) {
    u64 size = mapping->size;
    usize done = 0;

    if ((u64)*pos >= size) return 0;
    if (count > size - *pos) count = size - *pos;

    while (done < count) {
        struct cached_page* page;
        u64 index = *pos / PAGE_SIZE;
        usize offset = *pos % PAGE_SIZE;
        usize chunk = PAGE_SIZE - offset < count - done ? PAGE_SIZE - offset : count - done;
        usize ahead = (offset + count - done + PAGE_SIZE - 1) / PAGE_SIZE;

        // Those who read in order will want more than they asked for
        if (ahead < READAHEAD_PAGES && (!index || index == file->next_page))
            ahead = READAHEAD_PAGES;

        int error = read_cache_page(mapping, index, ahead, &page);
        if (error) return done ? (ssize_t)done : error;

        memcpy((u8*)buf + done, (u8*)page_address(page) + offset, chunk);
        put_cache_page(page);
        file->next_page = index + 1;
        done += chunk;
        *pos += chunk;
    }

    return done;
}

// Slows down those who write faster than the disk
static void balance_dirty(struct page_mapping* mapping) {
    u64 total = pmm_get_total_memory() / PAGE_SIZE;
    u64 dirty = __atomic_load_n(&page_cache_stats.dirty, __ATOMIC_RELAXED);

    if (dirty > total / 10 && !__atomic_exchange_n(&flush_now, true, __ATOMIC_ACQ_REL))
        wake_up_all(&flusher_wait);

    if (dirty > total / 5)
        filemap_write_and_wait(mapping, 0, UINT64_MAX);
}

ssize_t filemap_write(struct page_mapping* mapping, const void* buf, usize count, off_t* pos) {
    u64 size = mapping->size;
    usize done = 0;
    int error = 0;

    if ((u64)*pos >= size) return count ? -ENOSPC : 0;
    if (count > size - *pos) count = size - *pos;

    while (done < count) {
        u64 index = *pos / PAGE_SIZE;
        usize offset = *pos % PAGE_SIZE;
        usize chunk = PAGE_SIZE - offset < count - done ? PAGE_SIZE - offset : count - done;
        bool whole = !offset && (chunk == PAGE_SIZE || (u64)*pos + chunk == size);
        struct cached_page* page;

        // What the program does not write has to come from the disk
        if (whole) {
            page = get_page(mapping, index, false);
            error = page ? 0 : -ENOMEM;
        } else {
            error = read_cache_page(mapping, index, 1, &page);
        }

        if (error) break;

        lock_page(page);
        memcpy((u8*)page_address(page) + offset, (const u8*)buf + done, chunk);
        release_page(page, PG_UPTODATE | PG_DIRTY | PG_REFERENCED, parts_of(offset, chunk));
        done += chunk;
        *pos += chunk;
    }

    balance_dirty(mapping);

    return done ? (ssize_t)done : error;
}

ssize_t filemap_write_file(struct page_mapping* mapping, const void* buf, usize count, off_t* pos,
                           int (*prepare)(struct page_mapping* mapping, u64 pos, usize count)) {
    usize done = 0;
    int error = 0;

    while (done < count) {
        u64 index = *pos / PAGE_SIZE;
        usize offset = *pos % PAGE_SIZE;
        usize chunk = PAGE_SIZE - offset < count - done ? PAGE_SIZE - offset : count - done;
        struct cached_page* page;

        // Nothing is kept of the old contents, or there are none
        if (index >= page_count(mapping) || (!offset && *pos + chunk >= mapping->size) || chunk == PAGE_SIZE) {
            page = get_page(mapping, index, true);
            error = page ? 0 : -ENOMEM;
        } else {
            error = read_cache_page(mapping, index, 1, &page);
        }

        if (error) break;

        lock_page(page);
        filemap_dirty(page, 0, PAGE_SIZE);
        error = prepare(mapping, *pos, chunk);

        if (error) {
            release_page(page, 0, 0);
            break;
        }

        u8* data = page_address(page);

        if (!page_has(page, PG_UPTODATE))
            memset(data, 0, PAGE_SIZE);

        if (buf)
            memcpy(data + offset, (const u8*)buf + done, chunk);
        else
            memset(data + offset, 0, chunk);

        done += chunk;
        *pos += chunk;

        // Before the page is unlocked: nothing behind the end is written back
        if ((u64)*pos > mapping->size)
            __atomic_store_n(&mapping->size, *pos, __ATOMIC_RELEASE);

        release_page(page, PG_UPTODATE | PG_DIRTY | PG_REFERENCED, ALL_PARTS);
    }

    balance_dirty(mapping);

    return done ? (ssize_t)done : error;
}

int filemap_get_page(struct file* file, struct page_mapping* mapping, u64 index, u64* phys) {
    struct cached_page* page;
    int error = read_cache_page(mapping, index, READAHEAD_PAGES, &page);

    if (error) return error;

    // Changes through a mapping are not noticed, so assume that there are some
    if (file->mode & FMODE_WRITE) {
        u64 flags = lock_acquire_irqsave(&cache_lock);
        page->flags |= PG_SHARED;
        set_dirty_locked(page, ALL_PARTS);
        lock_release_irqrestore(&cache_lock, flags);
    }

    pmm_get_page((void*)page->phys);
    *phys = page->phys;
    put_cache_page(page);

    return 0;
}

void filemap_update(struct page_mapping* mapping, u64 pos, const void* buf, usize count) {
    for (usize done = 0; done < count;) {
        usize offset = (pos + done) % PAGE_SIZE;
        usize chunk = PAGE_SIZE - offset < count - done ? PAGE_SIZE - offset : count - done;
        struct cached_page* page = find_page(mapping, (pos + done) / PAGE_SIZE);

        if (page) {
            lock_page(page);

            if (page_has(page, PG_UPTODATE))
                memcpy((u8*)page_address(page) + offset, (const u8*)buf + done, chunk);

            release_page(page, 0, 0);
        }

        done += chunk;
    }
}

void filemap_forget(struct page_mapping* mapping, u64 pos, u64 count) {
    while (count) {
        usize offset = pos % PAGE_SIZE;
        usize chunk = PAGE_SIZE - offset < count ? PAGE_SIZE - offset : count;
        struct cached_page* page = find_page(mapping, pos / PAGE_SIZE);

        if (page) {
            u8 parts = parts_of(offset, chunk);

            // Waits for a write that is running
            lock_page(page);

            u64 flags = lock_acquire_irqsave(&cache_lock);

            page->dirty_parts &= ~parts;
            page->writing_parts &= ~parts;

            if ((page->flags & PG_DIRTY) && !page->dirty_parts) {
                page->flags &= ~PG_DIRTY;
                list_del(&page->node);
                list_add_tail(&page->node, &mapping->clean);
                page_cache_stats.dirty--;
            }

            lock_release_irqrestore(&cache_lock, flags);
            release_page(page, 0, 0);
        }

        pos += chunk;
        count -= chunk;
    }
}

// Drops the pages from an index on. One that is in use is returned instead, with
// a reference.
static struct cached_page* drop_pages(struct page_mapping* mapping, struct list_head* list, u64 first) {
    struct cached_page* page;
    struct cached_page* next;
    struct cached_page* busy = NULL;
    u64 flags = lock_acquire_irqsave(&cache_lock);

    list_for_each_entry_safe(page, next, list, node) {
        if (page->index < first) continue;

        if (page->users || (page->flags & PG_LOCKED)) {
            busy = page;
            continue;
        }

        remove_locked(page);
    }

    if (busy)
        busy->users++;

    lock_release_irqrestore(&cache_lock, flags);

    return busy;
}

static void drop_all_pages(struct page_mapping* mapping, u64 first) {
    for (;;) {
        struct cached_page* busy = drop_pages(mapping, &mapping->dirty, first);

        if (!busy)
            busy = drop_pages(mapping, &mapping->clean, first);

        if (!busy) return;

        wait_on_page(busy);
        put_cache_page(busy);
        cond_resched();
    }
}

void filemap_set_size(struct page_mapping* mapping, u64 size) {
    u64 flags = lock_acquire_irqsave(&cache_lock);
    bool shrinks = size < mapping->size;

    __atomic_store_n(&mapping->size, size, __ATOMIC_RELEASE);
    lock_release_irqrestore(&cache_lock, flags);

    if (!shrinks) return;

    // With this lock, no page is on its way to the disk
    mutex_lock(&mapping->write_lock);
    drop_all_pages(mapping, page_count(mapping));
    mutex_unlock(&mapping->write_lock);
}

int filemap_zero_tail(struct page_mapping* mapping) {
    usize offset = mapping->size % PAGE_SIZE;
    struct cached_page* page;

    if (!offset) return 0;

    int error = read_cache_page(mapping, mapping->size / PAGE_SIZE, 1, &page);

    if (error) return error;

    lock_page(page);
    memset((u8*)page_address(page) + offset, 0, PAGE_SIZE - offset);
    release_page(page, PG_DIRTY, ALL_PARTS);

    return 0;
}

static void sort_pages(struct cached_page** pages, usize count) {
    for (usize gap = count / 2; gap; gap /= 2) {
        for (usize i = gap; i < count; i++) {
            struct cached_page* page = pages[i];
            usize j = i;

            for (; j >= gap && pages[j - gap]->index > page->index; j -= gap)
                pages[j] = pages[j - gap];

            pages[j] = page;
        }
    }
}

// Collects dirty pages from before a tick. They are marked as clean now, so that
// changes from here on make them dirty again.
static usize take_dirty(struct page_mapping* mapping, u64 start, u64 end, u64 before,
                        struct cached_page** pages, usize max) {
    struct cached_page* page;
    struct cached_page* next;
    usize count = 0;
    u64 flags = lock_acquire_irqsave(&cache_lock);

    list_for_each_entry_safe(page, next, &mapping->dirty, node) {
        if (count == max || page->dirtied > before) break;
        if (page->index < start || page->index >= end) continue;

        page->users++;
        page->flags &= ~PG_DIRTY;
        page->writing_parts = page->dirty_parts;
        page->dirty_parts = 0;
        list_del(&page->node);
        list_add_tail(&page->node, &mapping->clean);
        page_cache_stats.dirty--;
        page_cache_stats.writing++;
        mapping->writing++;
        pages[count++] = page;
    }

    lock_release_irqrestore(&cache_lock, flags);

    return count;
}

// Writes what became dirty up to a tick, and waits until it is on the disk
static void write_back(struct page_mapping* mapping, u64 start, u64 end, u64 before) {
    struct cached_page* few[WRITE_BATCH_MIN];
    struct cached_page** pages = kmalloc(WRITE_BATCH * sizeof(*pages));
    usize max = pages ? WRITE_BATCH : WRITE_BATCH_MIN;
    usize count;

    if (!pages)
        pages = few;

    mutex_lock(&mapping->write_lock);

    while ((count = take_dirty(mapping, start, end, before, pages, max))) {
        sort_pages(pages, count);

        for (usize i = 0; i < count; i++) {
            lock_page(pages[i]);

            // Once nobody has it mapped any more, this is the last time
            u64 flags = lock_acquire_irqsave(&cache_lock);

            if (!pmm_page_shared((void*)pages[i]->phys))
                pages[i]->flags &= ~PG_SHARED;

            lock_release_irqrestore(&cache_lock, flags);
        }

        mapping->ops->write_pages(mapping, pages, count);
        wait_event(writing_wait, !__atomic_load_n(&mapping->writing, __ATOMIC_ACQUIRE));
    }

    mutex_unlock(&mapping->write_lock);

    if (pages != few)
        kfree(pages);
}

int filemap_write_and_wait(struct page_mapping* mapping, u64 start, u64 end) {
    u32 errors = __atomic_load_n(&mapping->errors, __ATOMIC_ACQUIRE);

    write_back(mapping, start / PAGE_SIZE, end / PAGE_SIZE + 1, timer_ticks());

    return errors == __atomic_load_n(&mapping->errors, __ATOMIC_ACQUIRE) ? 0 : mapping->error;
}

int filemap_fsync(struct file* file, struct page_mapping* mapping) {
    write_back(mapping, 0, UINT64_MAX, timer_ticks());

    // Also reports what failed in the background since this file last asked
    u32 errors = __atomic_load_n(&mapping->errors, __ATOMIC_ACQUIRE);
    bool failed = errors != file->write_errors;

    file->write_errors = errors;

    return failed ? mapping->error : 0;
}

void filemap_invalidate(struct page_mapping* mapping) {
    struct cached_page* page;
    struct cached_page* next;
    u64 flags = lock_acquire_irqsave(&cache_lock);

    list_for_each_entry_safe(page, next, &mapping->clean, node) {
        if (reclaimable(page))
            remove_locked(page);
    }

    lock_release_irqrestore(&cache_lock, flags);
}

void page_mapping_init(struct page_mapping* mapping, const struct page_mapping_operations* ops) {
    memset(mapping, 0, sizeof(*mapping));
    mapping->ops = ops;
    mapping->valid = UINT64_MAX;
    INIT_LIST_HEAD(&mapping->clean);
    INIT_LIST_HEAD(&mapping->dirty);
    mutex_init(&mapping->write_lock);
}

void page_mapping_register(struct page_mapping* mapping) {
    mutex_lock(&mappings_lock);
    list_add_tail(&mapping->list, &mappings);
    mutex_unlock(&mappings_lock);
}

void page_mapping_unregister(struct page_mapping* mapping) {
    mutex_lock(&mappings_lock);

    while (mapping->pins) {
        mutex_unlock(&mappings_lock);
        wait_event(pins_wait, !__atomic_load_n(&mapping->pins, __ATOMIC_ACQUIRE));
        mutex_lock(&mappings_lock);
    }

    list_del(&mapping->list);
    mutex_unlock(&mappings_lock);

    // Nobody has the file open. What is still in use is being read ahead.
    drop_all_pages(mapping, 0);
    mapping->error = 0;
}

// Writes back all files, without keeping others from opening and closing them
static void write_back_all(u64 before) {
    mutex_lock(&mappings_lock);

    struct list_head* at = mappings.next;

    while (at != &mappings) {
        struct page_mapping* mapping = list_entry(at, struct page_mapping, list);

        if (!list_empty(&mapping->dirty) || __atomic_load_n(&mapping->writing, __ATOMIC_ACQUIRE)) {
            mapping->pins++;
            mutex_unlock(&mappings_lock);
            write_back(mapping, 0, UINT64_MAX, before);
            mutex_lock(&mappings_lock);
            mapping->pins--;
            wake_up_all(&pins_wait);
        }

        at = at->next;
    }

    mutex_unlock(&mappings_lock);
}

void sync_mappings(void) {
    write_back_all(timer_ticks());
}

static int flusher(void* arg) {
    (void)arg;

    for (;;) {
        bool full = __atomic_exchange_n(&flush_now, false, __ATOMIC_ACQ_REL);
        u64 now = timer_ticks();

        // Attributes first, as they become dirty pages of the disk
        if (full || now > DIRTY_EXPIRE)
            writeback_inodes(full ? now : now - DIRTY_EXPIRE);

        if (full)
            write_back_all(now);
        else if (now > DIRTY_EXPIRE)
            write_back_all(now - DIRTY_EXPIRE);

        (void)wait_event_interruptible_deadline(flusher_wait, __atomic_load_n(&flush_now, __ATOMIC_ACQUIRE),
                                                timer_ticks() + FLUSH_INTERVAL);
    }

    return 0;
}

static int filemap_init(void) {
    u64 entries = 1024;

    // About one bucket for four pages of memory
    while (entries < pmm_get_total_memory() / PAGE_SIZE / 4)
        entries *= 2;

    for (int i = 0; i < WAIT_QUEUES; i++)
        init_waitqueue_head(&page_waits[i]);

    struct cached_page** buckets = kvzalloc(entries * sizeof(*buckets));
    if (!buckets) return -ENOMEM;

    table_mask = entries - 1;
    __atomic_store_n(&table, buckets, __ATOMIC_RELEASE);

    pid_t pid = kernel_thread(flusher, NULL, "kflushd", -1);

    return pid < 0 ? pid : 0;
}

subsys_initcall(filemap_init);

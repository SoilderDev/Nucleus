#ifndef _PAGEMAP_H
#define _PAGEMAP_H

#include <nucleus/fs/vfs.h>
#include <nucleus/mem/pmm.h>

// The page cache: contents of files that are stored somewhere else, such as on
// a disk. Reads, writes and shared mappings of a file all use the same pages.
// Changed pages are written back later, and clean ones are dropped when memory
// is needed.

#define PG_LOCKED     1     // being read, written back or changed
#define PG_UPTODATE   2
#define PG_DIRTY      4
#define PG_REFERENCED 8     // used since the last look by the reclaimer
#define PG_SHARED     16    // programs may change it through a mapping at any time

struct page_mapping;
struct bio;
struct block_device;

#define PAGE_SECTOR (PAGE_SIZE / 8)

struct cached_page {
    struct page_mapping* mapping;
    u64 index;
    u64 phys;
    u32 flags;                      // PG_*
    u32 users;                      // it stays in the cache while there are any
    // What has changed, with one bit for each PAGE_SECTOR bytes. Block devices
    // write only that: other parts of the page can belong to files, whose own
    // pages are newer.
    u8 dirty_parts;
    u8 writing_parts;               // the same for the transfer that comes next
    u32 pending;                    // transfers that are not done
    int error;                      // of one of them
    u64 dirtied;                    // tick
    struct cached_page* hash_next;
    struct list_head lru;
    struct list_head node;          // in the clean or the dirty list
};

struct page_mapping_operations {
    // Both get locked pages in ascending order and only start the transfer.
    // page_end_read() or page_end_write() must follow for each page, from any
    // context.
    void (*read_pages)(struct page_mapping* mapping, struct cached_page** pages, usize count);
    void (*write_pages)(struct page_mapping* mapping, struct cached_page** pages, usize count);
};

// The cached pages of one file. Known as struct address_space in Linux.
struct page_mapping {
    const struct page_mapping_operations* ops;
    struct inode* host;             // for files, not for block devices
    u64 size;                       // in bytes
    u64 valid;                      // what the disk has behind this is not part of the file either

    // Protected by the lock of the cache
    struct list_head clean;
    struct list_head dirty;
    u32 writing;                    // pages on their way to the disk

    mutex_t write_lock;             // one write back at a time
    int error;                      // of the last failed write
    u32 errors;                     // how many there were

    u32 pins;                       // protected by the list of mappings
    struct list_head list;
};

void page_mapping_init(struct page_mapping* mapping, const struct page_mapping_operations* ops);

// While registered, dirty pages are written back in the background and by sync().
// The second function drops all pages, also those that could not be written.
void page_mapping_register(struct page_mapping* mapping);
void page_mapping_unregister(struct page_mapping* mapping);

void page_end_read(struct cached_page* page, int error);
void page_end_write(struct cached_page* page, int error);

// A page with its contents and a reference, or an error
int read_cache_page(struct page_mapping* mapping, u64 index, usize readahead, struct cached_page** out);
void get_cache_page(struct cached_page* page);      // one more reference
void put_cache_page(struct cached_page* page);
void* page_address(struct cached_page* page);

// For file operations. The file remembers how far it read ahead.
ssize_t filemap_read(struct file* file, struct page_mapping* mapping, void* buf, usize count, off_t* pos);
ssize_t filemap_write(struct page_mapping* mapping, const void* buf, usize count, off_t* pos);
// The same for a file that grows. `prepare` finds room on the disk for each piece
// before it is written. A `buf` of NULL writes zeros. The caller keeps other
// writers away. The page is locked and dirty while `prepare` runs, so whoever
// writes back the file from then on waits for the new contents.
ssize_t filemap_write_file(struct page_mapping* mapping, const void* buf, usize count, off_t* pos,
                           int (*prepare)(struct page_mapping* mapping, u64 pos, usize count));
int filemap_get_page(struct file* file, struct page_mapping* mapping, u64 index, u64* phys);

// Writes dirty pages in a range of bytes and waits for them
int filemap_write_and_wait(struct page_mapping* mapping, u64 start, u64 end);
// The same for everything, and reports errors once for each open file
int filemap_fsync(struct file* file, struct page_mapping* mapping);
// Changes what is cached after the disk was written directly
void filemap_update(struct page_mapping* mapping, u64 pos, const void* buf, usize count);
// Marks a part of a page that has just been changed
void filemap_dirty(struct cached_page* page, usize offset, usize count);
// Makes sure that changes of this part never get to the disk, not even later
void filemap_forget(struct page_mapping* mapping, u64 pos, u64 count);
// Cuts the contents off, or only sets the size if the file grows. No page behind
// the end is in use when this returns.
void filemap_set_size(struct page_mapping* mapping, u64 size);
// Overwrites what follows the end of the file in its last page with zeros
int filemap_zero_tail(struct page_mapping* mapping);
// Drops pages that are clean and not in use
void filemap_invalidate(struct page_mapping* mapping);
void sync_mappings(void);

// Frees up to `count` clean pages, in any context. Returns how many.
usize page_cache_reclaim(usize count);

struct page_cache_stats {
    u64 pages, dirty, writing;
};

extern struct page_cache_stats page_cache_stats;

// Transfers between pages and any places on a disk. Call page_io_start() for
// each page, then page_io_add() for its pieces, which must be whole blocks of the
// device, and page_io_end(). That ends the read or write of the page once all
// pieces are done.
struct page_io {
    struct block_device* bdev;
    bool write;
    usize expected;                 // pages that may still come
    struct bio* bio;
};

void page_io_start(struct cached_page* page);
void page_io_add(struct page_io* io, struct cached_page* page, u32 offset, u32 len, u64 pos);
void page_io_end(struct page_io* io, struct cached_page* page, int error);
void page_io_submit(struct page_io* io);

// Default readahead in pages
#define READAHEAD_PAGES 32

#endif // _PAGEMAP_H

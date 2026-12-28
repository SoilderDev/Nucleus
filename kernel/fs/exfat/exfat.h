#ifndef _EXFAT_H
#define _EXFAT_H

#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/block/blkdev.h>
#include <nucleus/mem/pagemap.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>

#define EXFAT_SUPER_MAGIC 0x2011BAB0

#define ATTR_RO     0x01
#define ATTR_HIDDEN 0x02
#define ATTR_SYS    0x04
#define ATTR_DIR    0x10
#define ATTR_ARCH   0x20

// Types of entries. Without the highest bit they are free, and 0 ends the directory.
#define ENTRY_USED   0x80
#define ENTRY_BITMAP 0x81
#define ENTRY_UPCASE 0x82
#define ENTRY_FILE   0x85
#define ENTRY_STREAM 0xC0
#define ENTRY_NAME   0xC1
#define ENTRY_VENDOR_ALLOC 0xE1

#define STREAM_ALLOCATED  1         // may have clusters
#define STREAM_CONTIGUOUS 2         // they follow each other, and are not in the table

#define FIRST_CLUSTER 2
#define FAT_EOF 0xFFFFFFFF

#define EXFAT_MAX_DIR_SIZE (256U << 20)
#define EXFAT_MAX_NAME 255          // characters of UTF-16
#define EXFAT_CHARS_PER_ENTRY 15
#define EXFAT_MAX_SET 19            // entries of one file

union exfat_entry {
    u8 type;
    u8 bytes[32];
    struct {
        u8 type, more;              // how many entries follow
        u16 checksum;               // of all of them
        u16 attr, reserved;
        u16 ctime, cdate, mtime, mdate, atime, adate;
        u8 ctime_cs, mtime_cs;      // 10 ms
        u8 ctime_zone, mtime_zone, atime_zone;
        u8 reserved2[7];
    } file;
    struct {
        u8 type, flags, reserved, name_length;
        u16 name_hash, reserved2;
        u64 valid_size;             // behind this, the contents are zeros
        u32 reserved3, start;
        u64 size;
    } stream;
    struct {
        u8 type, flags;
        u16 text[EXFAT_CHARS_PER_ENTRY];
    } name;
    struct {
        u8 type, flags;
        u8 reserved[18];
        u32 start;
        u64 size;
    } bitmap;
    struct {
        u8 type, reserved[3];
        u32 checksum;
        u8 reserved2[12];
        u32 start;
        u64 size;
    } upcase;
};

_Static_assert(sizeof(union exfat_entry) == 32, "bad entry layout");

// Clusters that are next to each other in a file and on the disk
struct exfat_run {
    u32 index;                      // in the file
    u32 cluster;
    u32 count;
};

struct exfat_chain {
    u32 start;                      // first cluster, or 0
    bool contiguous;                // not in the table
    struct exfat_run* runs;         // what is known, from the start
    u32 run_count, run_room;
    bool complete;                  // that is all of it
};

struct exfat_sb {
    u32 cluster_bits;
    u32 cluster_size;
    u32 blocks_per_cluster;
    u32 clusters;
    u32 max_cluster;                // one more than the last
    u32 fat_start, heap_start;      // in blocks
    u32 serial;
    u32 root_cluster;

    mutex_t lock;                   // the bitmap and the table
    struct exfat_chain bitmap;
    u32 free_clusters;
    u32 next_free;                  // where to look first
    u16* upcase;                    // for all 65536 characters
    bool was_dirty;

    // Options
    uid_t uid;
    gid_t gid;
    u32 fmask, dmask;
    bool keep_last_dots;
    bool panic_on_error, continue_on_error;
    i64 time_offset;                // ns that times without a zone are ahead of UTC
};

// Where the entries of a file are. They can continue in another cluster.
struct exfat_place {
    u64 blocks[3];
    u32 offset;                     // in the first block
    u32 count;                      // 0: nowhere
};

struct exfat_inode {
    struct exfat_place place;
    u16 attrs;                      // those that the mode does not show
    u64 valid;                      // the disk has contents up to here
    u32 first_free;                 // of a directory: no entry before this one is free
    mutex_t lock;                   // all of this. Taken before the lock of the bitmap.
    struct exfat_chain chain;
    struct page_mapping mapping;
};

// All entries of a file
struct exfat_set {
    union exfat_entry entries[EXFAT_MAX_SET];
    u32 count;
    struct exfat_place place;
    u16 name[EXFAT_MAX_NAME];
    u32 name_length;
};

static inline struct exfat_sb* EXFAT_SB(struct super_block* sb) {
    return sb->private_data;
}

static inline struct exfat_inode* EXFAT_I(struct inode* inode) {
    return inode->private_data;
}

static inline u64 exfat_cluster_block(struct exfat_sb* sbi, u32 cluster) {
    return sbi->heap_start + (u64)(cluster - FIRST_CLUSTER) * sbi->blocks_per_cluster;
}

static inline u32 exfat_clusters_for(struct exfat_sb* sbi, u64 size) {
    return (size + sbi->cluster_size - 1) >> sbi->cluster_bits;
}

// super.c
void exfat_error(struct super_block* sb, cstr fmt, ...);

// balloc.c. The caller has the lock of what the chain belongs to.
int exfat_open_chain(struct super_block* sb, struct exfat_chain* chain, u32 start, bool contiguous, u64 size);
void exfat_close_chain(struct exfat_chain* chain);
int exfat_count_clusters(struct super_block* sb, struct exfat_chain* chain, u32* count);
// Finds cluster `index` and how many follow it on the disk. -ENOENT behind the end.
int exfat_find_cluster(struct super_block* sb, struct exfat_chain* chain, u32 index, u32* cluster, u32* count);
int exfat_add_clusters(struct super_block* sb, struct exfat_chain* chain, u32 count);   // all or nothing
void exfat_cut_chain(struct super_block* sb, struct exfat_chain* chain, u32 keep, bool metadata);
int exfat_count_free(struct super_block* sb);

// inode.c
struct inode* exfat_new_inode(struct super_block* sb, const struct exfat_set* set);
int exfat_make_root(struct super_block* sb, struct inode** out);
int exfat_map_blocks(struct inode* inode, u64 block, u32 max, bool create, struct block_map* map);
void exfat_trim(struct inode* inode);
void exfat_write_inode(struct inode* inode);
void exfat_evict_inode(struct inode* inode);

// dir.c
struct exfat_reader;
struct exfat_reader* exfat_reader_open(struct inode* dir);
void exfat_reader_close(struct exfat_reader* r);
int exfat_read_entry(struct exfat_reader* r, u32 index, union exfat_entry** out);   // 1, 0 at the end, or an error
// Finds the next file and moves *index behind it. 1, 0 at the end, or an error.
int exfat_read_set(struct exfat_reader* r, u32* index, struct exfat_set* out);
int exfat_set_name(struct super_block* sb, struct exfat_set* set, cstr name);
void exfat_sum_set(struct exfat_set* set);
int exfat_load_set(struct super_block* sb, const struct exfat_place* place, struct exfat_set* out);
int exfat_store_set(struct super_block* sb, const struct exfat_set* set);
int exfat_find(struct inode* dir, cstr name, struct exfat_set* out);
int exfat_add_set(struct inode* dir, struct exfat_set* set);        // finds a place for it
int exfat_remove_set(struct super_block* sb, const struct exfat_place* place);
int exfat_init_dir(struct inode* dir);
bool exfat_dir_is_empty(struct inode* dir);
u32 exfat_count_subdirs(struct inode* dir);
u64 exfat_place_key(struct super_block* sb, const struct exfat_place* place);
bool exfat_same_name(struct super_block* sb, cstr a, cstr b);
extern const struct file_operations exfat_dir_fops;
int exfat_ioctl(struct file* file, u64 cmd, void* arg);

// upcase.c
int exfat_load_upcase(struct super_block* sb, const union exfat_entry* entry);

#endif // _EXFAT_H

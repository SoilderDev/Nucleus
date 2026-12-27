#ifndef _FAT_H
#define _FAT_H

#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/block/blkdev.h>
#include <nucleus/mem/pagemap.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>

#define MSDOS_SUPER_MAGIC 0x4D44

#define ATTR_RO     0x01
#define ATTR_HIDDEN 0x02
#define ATTR_SYS    0x04
#define ATTR_VOLUME 0x08
#define ATTR_DIR    0x10
#define ATTR_ARCH   0x20
#define ATTR_LONG   (ATTR_RO | ATTR_HIDDEN | ATTR_SYS | ATTR_VOLUME)   // a piece of a long name

#define FAT_NAME 11                 // 8 and 3 characters, without the dot
#define DELETED 0xE5
#define LCASE_BASE 0x08             // the short name is shown in small letters
#define LCASE_EXT  0x10

#define FAT_START 2                 // the first cluster
#define FAT_EOF   0xFFFFFFFF        // for all kinds of FAT
#define FAT_BAD   0xFFFFFFF7

#define FAT_MAX_DIR_SIZE (65536 * 32)
#define FAT_MAX_LONG 255            // characters of UTF-16
#define FAT_LONG_SLOTS 20
#define FAT_CHARS_PER_SLOT 13

struct fat_dirent {
    u8 name[FAT_NAME];
    u8 attr;
    u8 lcase;
    u8 ctime_cs;                    // 10 ms
    u16 ctime, cdate;               // creation
    u16 adate;
    u16 starthi;
    u16 time, date;
    u16 start;
    u32 size;
};

struct fat_long {
    u8 id;                          // the last one has bit 6 and comes first
    u16 name0_4[5];
    u8 attr, reserved, checksum;
    u16 name5_10[6];
    u16 start;
    u16 name11_12[2];
} __attribute__((packed));

_Static_assert(sizeof(struct fat_dirent) == 32 && sizeof(struct fat_long) == 32, "bad directory layout");

struct fat_codepage {
    u32 number;
    u16 unicode[128];
    u8 upper[128];
};

// How short names are shown and made
#define SHORT_SHOW_LOWER   1
#define SHORT_SHOW_WINNT   2        // as LCASE_* says
#define SHORT_CREATE_WIN95 4        // only capitals need no long name
#define SHORT_CREATE_WINNT 8

struct fat_sb;
struct fat_found;

// What differs between msdos and vfat
struct fat_names {
    int (*find)(struct inode* dir, cstr name, struct fat_found* out);
    // Adds an entry with a copy of `entry`, whose name is still missing
    int (*add)(struct inode* dir, cstr name, struct fat_dirent* entry, struct fat_found* out);
    bool (*same)(struct super_block* sb, cstr a, cstr b);
};

struct fat_sb {
    const struct fat_names* names;
    bool vfat;
    u32 bits;                       // 12, 16 or 32
    u32 sectors_per_cluster;
    u32 cluster_size;
    u32 fats, fat_start, fat_length;    // in sectors
    u32 root_start, root_entries;   // not with FAT32
    u32 root_cluster;               // FAT32
    u32 data_start;
    u32 max_cluster;                // one more than the last
    u32 info_sector;                // FAT32
    u32 volume_id;

    mutex_t lock;                   // the table
    u32 free_clusters;              // UINT32_MAX: no idea
    bool free_known;                // it was counted
    u32 next_free;                  // where to look first
    bool was_dirty;

    // Options
    uid_t uid;
    gid_t gid;
    u32 fmask, dmask;
    const struct fat_codepage* codepage;
    bool utf8;
    u32 shortname;                  // SHORT_*
    bool numtail;
    bool quiet, showexec, sys_immutable, rodir;
    bool panic_on_error, continue_on_error;
    i64 time_offset;                // ns that the disk is ahead of UTC
};

// Clusters that are next to each other in a file and on the disk
struct fat_run {
    u32 index;                      // in the file
    u32 cluster;
    u32 count;
};

struct fat_inode {
    u32 start;                      // first cluster, or 0
    u8 attrs;                       // those that the mode does not show
    bool fixed;                     // the root directory, which is not made of clusters
    u64 pos;                        // of the directory entry, or 0 if it has none
    u16 ctime, cdate;
    u8 ctime_cs;

    mutex_t lock;                   // the clusters. Taken before the lock of the table.
    struct fat_run* runs;           // what is known of the chain, from its start
    u32 run_count, run_room;
    bool complete;                  // that is all of it
    struct page_mapping mapping;
};

// An entry with its long name
struct fat_found {
    off_t offset;                   // of the first slot, in the directory
    u32 slots;
    u64 pos;                        // of the short entry
    struct fat_dirent entry;
};

static inline struct fat_sb* FAT_SB(struct super_block* sb) {
    return sb->private_data;
}

static inline struct fat_inode* FAT_I(struct inode* inode) {
    return inode->private_data;
}

static inline u32 fat_entry_start(struct fat_sb* sbi, const struct fat_dirent* entry) {
    return entry->start | (sbi->bits == 32 ? (u32)entry->starthi << 16 : 0);
}

static inline void fat_set_start(struct fat_dirent* entry, u32 cluster) {
    entry->start = cluster;
    entry->starthi = cluster >> 16;
}

static inline u64 fat_cluster_sector(struct fat_sb* sbi, u32 cluster) {
    return sbi->data_start + (u64)(cluster - FAT_START) * sbi->sectors_per_cluster;
}

// super.c
void fat_error(struct super_block* sb, cstr fmt, ...);
int fat_fill_super(struct super_block* sb, cstr options, const struct fat_names* names, bool vfat);

// fatent.c: the table
int fat_map_blocks(struct inode* inode, u64 block, u32 max, bool create, struct block_map* map);
int fat_add_clusters(struct inode* inode, u32 count);   // one or more
int fat_count_clusters(struct inode* inode, u32* count);
void fat_trim(struct inode* inode);
void fat_forget_runs(struct inode* inode);
int fat_count_free(struct super_block* sb);

// inode.c
int fat_iget(struct super_block* sb, const struct fat_found* found, struct inode** out);
struct inode* fat_new_inode(struct super_block* sb, const struct fat_dirent* entry);   // not in the table yet
void fat_attach(struct inode* inode, u64 pos);          // the entry of the inode is there now
void fat_detach(struct inode* inode);                   // or it has none
int fat_make_root(struct super_block* sb, struct inode** out);
mode_t fat_make_mode(struct fat_sb* sbi, u8 attrs, mode_t mode);
void fat_write_inode(struct inode* inode);
void fat_evict_inode(struct inode* inode);
int fat_setattr(struct inode* inode, mode_t mode, uid_t uid, gid_t gid);
// Any of the results can be NULL
void fat_time_to_disk(struct fat_sb* sbi, i64 ns, u16* time, u16* date, u8* cs);
int fat_ioctl(struct file* file, u64 cmd, void* arg);
extern const struct inode_operations fat_dir_iops, fat_file_iops;
extern const struct file_operations fat_dir_fops, fat_file_fops;

// dir.c
struct fat_reader;
struct fat_reader* fat_reader_open(struct inode* dir);
void fat_reader_close(struct fat_reader* r);
// Finds the next entry with its long name, and moves *offset behind it. 1, 0 at the
// end, or an error.
int fat_read_entry(struct fat_reader* r, off_t* offset, struct fat_found* out);
const char* fat_long_name(struct fat_reader* r);        // empty if there is none
const char* fat_short_name(struct fat_reader* r);       // as it is shown
int fat_add_entries(struct inode* dir, const struct fat_dirent* slots, u32 count, struct fat_found* out);
int fat_remove_entries(struct inode* dir, const struct fat_found* found);
u8 fat_checksum(const u8* name);     // of a short name, for the slots of the long one
int fat_find_raw(struct inode* dir, const u8* name, struct fat_found* out);
bool fat_dir_is_empty(struct inode* dir);
u32 fat_count_subdirs(struct inode* dir);
int fat_init_dir(struct inode* dir, struct inode* parent, const struct fat_dirent* entry);
int fat_set_dotdot(struct inode* dir, struct inode* parent);
int fat_entry_at(struct super_block* sb, u64 pos, struct buffer* b, struct fat_dirent** out);

// nls.c
const struct fat_codepage* fat_find_codepage(u32 number);
u16 fat_from_codepage(const struct fat_codepage* page, u8 c);
int fat_to_codepage(const struct fat_codepage* page, u16 c);
u8 fat_upper(const struct fat_codepage* page, u8 c);
u8 fat_lower(const struct fat_codepage* page, u8 c);
int fat_name_to_utf16(struct fat_sb* sbi, cstr name, u16* out, usize max);
usize fat_utf16_to_name(struct fat_sb* sbi, const u16* in, usize count, char* out, usize size);

#endif // _FAT_H

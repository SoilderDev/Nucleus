#ifndef _EXT4_H
#define _EXT4_H

#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/block/blkdev.h>
#include <nucleus/mem/pagemap.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>
#include <nucleus/util/crc.h>

// ext2, ext3 and ext4 are one format with different features

#define EXT4_SUPER_MAGIC 0xEF53
#define EXT4_ROOT_INO    2
#define EXT4_LINK_MAX    65000
#define EXT2_LINK_MAX    32000

#define EXT4_NDIR_BLOCKS 12
#define EXT4_IND_BLOCK   12
#define EXT4_N_BLOCKS    15
#define EXT4_FAST_SYMLINK (EXT4_N_BLOCKS * 4)   // shorter targets are in the inode

#define EXT4_VALID_FS 1
#define EXT4_ERROR_FS 2

#define EXT4_ERRORS_CONTINUE 1
#define EXT4_ERRORS_RO       2
#define EXT4_ERRORS_PANIC    3

#define COMPAT_HAS_JOURNAL   0x0004
#define COMPAT_DIR_INDEX     0x0020
#define COMPAT_SPARSE_SUPER2 0x0200
#define COMPAT_ORPHAN_FILE   0x1000

#define INCOMPAT_FILETYPE    0x0002
#define INCOMPAT_RECOVER     0x0004         // the journal has to be replayed
#define INCOMPAT_JOURNAL_DEV 0x0008
#define INCOMPAT_META_BG     0x0010
#define INCOMPAT_EXTENTS     0x0040
#define INCOMPAT_64BIT       0x0080
#define INCOMPAT_FLEX_BG     0x0200
#define INCOMPAT_CSUM_SEED   0x2000
#define INCOMPAT_LARGEDIR    0x4000

#define RO_COMPAT_SPARSE_SUPER   0x0001
#define RO_COMPAT_LARGE_FILE     0x0002
#define RO_COMPAT_BTREE_DIR      0x0004
#define RO_COMPAT_HUGE_FILE      0x0008
#define RO_COMPAT_GDT_CSUM       0x0010
#define RO_COMPAT_DIR_NLINK      0x0020
#define RO_COMPAT_EXTRA_ISIZE    0x0040
#define RO_COMPAT_METADATA_CSUM  0x0400
#define RO_COMPAT_ORPHAN_PRESENT 0x10000    // the orphan file is not empty

#define EXT2_INCOMPAT  (INCOMPAT_FILETYPE | INCOMPAT_META_BG)
#define EXT3_INCOMPAT  (EXT2_INCOMPAT | INCOMPAT_RECOVER)
#define EXT4_INCOMPAT  (EXT3_INCOMPAT | INCOMPAT_EXTENTS | INCOMPAT_64BIT | INCOMPAT_FLEX_BG | INCOMPAT_CSUM_SEED | \
                        INCOMPAT_LARGEDIR)
#define EXT2_RO_COMPAT (RO_COMPAT_SPARSE_SUPER | RO_COMPAT_LARGE_FILE | RO_COMPAT_BTREE_DIR)
#define EXT4_RO_COMPAT (EXT2_RO_COMPAT | RO_COMPAT_HUGE_FILE | RO_COMPAT_GDT_CSUM | RO_COMPAT_DIR_NLINK | \
                        RO_COMPAT_EXTRA_ISIZE | RO_COMPAT_METADATA_CSUM | RO_COMPAT_ORPHAN_PRESENT)

// Flags of an inode, see chattr
#define EXT4_SYNC_FL      0x00000008
#define EXT4_IMMUTABLE_FL 0x00000010
#define EXT4_APPEND_FL    0x00000020
#define EXT4_NOATIME_FL   0x00000080
#define EXT4_INDEX_FL     0x00001000        // the directory has a hash tree
#define EXT4_DIRSYNC_FL   0x00010000
#define EXT4_TOPDIR_FL    0x00020000
#define EXT4_HUGE_FILE_FL 0x00040000        // counts its blocks in those of the file system
#define EXT4_EXTENTS_FL   0x00080000
#define EXT4_FL_VISIBLE    0x000BDFFF
#define EXT4_FL_MODIFIABLE 0x000380FF
#define EXT4_FL_INHERITED  0x0001C6CF
#define EXT4_FL_REG_ONLY   (EXT4_DIRSYNC_FL | EXT4_TOPDIR_FL)       // not for files

#define EXT4_SIGNED_HASH   1                // es->flags: how old systems took characters
#define EXT4_UNSIGNED_HASH 2

// On the disk everything is little endian, except for the journal

struct ext4_super {
    u32 inodes_count, blocks_count, r_blocks_count;
    u32 free_blocks_count, free_inodes_count;
    u32 first_data_block;
    u32 log_block_size, log_frag_size;
    u32 blocks_per_group, frags_per_group, inodes_per_group;
    u32 mtime, wtime;
    u16 mnt_count;
    i16 max_mnt_count;
    u16 magic, state, errors, minor_rev_level;
    u32 lastcheck, checkinterval;
    u32 creator_os, rev_level;
    u16 def_resuid, def_resgid;
    // Since revision 1
    u32 first_ino;
    u16 inode_size, block_group_nr;
    u32 feature_compat, feature_incompat, feature_ro_compat;
    u8 uuid[16];
    char volume_name[16];
    char last_mounted[64];
    u32 algorithm_usage_bitmap;
    u8 prealloc_blocks, prealloc_dir_blocks;
    u16 reserved_gdt_blocks;
    u8 journal_uuid[16];
    u32 journal_inum, journal_dev, last_orphan;
    u32 hash_seed[4];
    u8 def_hash_version, jnl_backup_type;
    u16 desc_size;
    u32 default_mount_opts, first_meta_bg, mkfs_time;
    u32 jnl_blocks[17];
    u32 blocks_count_hi, r_blocks_count_hi, free_blocks_count_hi;
    u16 min_extra_isize, want_extra_isize;
    u32 flags;
    u16 raid_stride, mmp_interval;
    u64 mmp_block;
    u32 raid_stripe_width;
    u8 log_groups_per_flex, checksum_type;
    u16 reserved_pad;
    u8 history[212];                // statistics, errors and options
    u32 backup_bgs[2];
    u8 encryption[28];
    u32 checksum_seed;
    u8 more[12];
    u32 orphan_file_inum;
    u32 reserved[94];
    u32 checksum;
} __attribute__((packed));

_Static_assert(sizeof(struct ext4_super) == 1024 && __builtin_offsetof(struct ext4_super, desc_size) == 0xFE &&
               __builtin_offsetof(struct ext4_super, backup_bgs) == 0x24C &&
               __builtin_offsetof(struct ext4_super, checksum_seed) == 0x270 &&
               __builtin_offsetof(struct ext4_super, orphan_file_inum) == 0x280, "bad superblock layout");

#define BG_INODE_UNINIT 1           // the bitmap was never written
#define BG_BLOCK_UNINIT 2

struct ext4_group_desc {
    u32 block_bitmap, inode_bitmap, inode_table;
    u16 free_blocks_count, free_inodes_count, used_dirs_count;
    u16 flags;
    u32 exclude_bitmap;
    u16 block_bitmap_csum, inode_bitmap_csum;
    u16 itable_unused;              // inodes at the end that were never used
    u16 checksum;
    // Only with INCOMPAT_64BIT
    u32 block_bitmap_hi, inode_bitmap_hi, inode_table_hi;
    u16 free_blocks_count_hi, free_inodes_count_hi, used_dirs_count_hi;
    u16 itable_unused_hi;
    u32 exclude_bitmap_hi;
    u16 block_bitmap_csum_hi, inode_bitmap_csum_hi;
    u32 reserved;
} __attribute__((packed));

#define DESC_SIZE 32                // without the second half

_Static_assert(sizeof(struct ext4_group_desc) == 64, "bad group layout");

struct ext4_raw_inode {
    u16 mode, uid;
    u32 size;
    u32 atime, ctime, mtime, dtime;
    u16 gid, links_count;
    u32 blocks;                     // of 512 bytes
    u32 flags;
    u32 osd1;
    u32 block[EXT4_N_BLOCKS];
    u32 generation, file_acl;
    u32 size_high;
    u32 faddr;
    u16 blocks_high, file_acl_high;
    u16 uid_high, gid_high;
    u16 checksum, reserved;
    // Only in larger inodes, as far as extra_isize says
    u16 extra_isize, checksum_hi;
    u32 ctime_extra, mtime_extra, atime_extra;      // 2 more bits of seconds, then nanoseconds
    u32 crtime, crtime_extra;
    u32 version_hi, projid;
} __attribute__((packed));

#define OLD_INODE_SIZE 128

_Static_assert(__builtin_offsetof(struct ext4_raw_inode, extra_isize) == OLD_INODE_SIZE &&
               sizeof(struct ext4_raw_inode) == 160, "bad inode layout");

struct ext4_dirent {
    u32 inode;                      // 0: unused
    u16 rec_len;
    u8 name_len, file_type;
    char name[];
} __attribute__((packed));

#define EXT4_DIR_REC_LEN(length) (((length) + 8 + 3) & ~3U)

// With checksums, the last entry of each block only looks like one
struct ext4_dir_tail {
    u32 inode;
    u16 rec_len;
    u8 name_len, file_type;
    u32 checksum;
} __attribute__((packed));

#define DIR_TAIL_TYPE 0xDE

// The numbers of blocks that hold bitmaps, descriptors and inodes
struct ext4_zone {
    u64 start;
    u64 count;
};

// sb->private_data
struct ext4_sb {
    struct buffer super_buffer;
    struct ext4_super* es;
    struct buffer* group_buffers;   // of the descriptors, always in memory
    u32 group_buffer_count;
    u32 groups;
    u32 descs_per_block, desc_size;
    u32 inode_size, first_ino, itable_blocks;
    u64 blocks_count, r_blocks;
    u32 csum_seed;
    u32 mount_state;                // es->state before, and errors since
    u32 errors;                     // EXT4_ERRORS_*
    uid_t resuid;
    gid_t resgid;
    u64 overhead;
    struct ext4_zone* zones;        // in ascending order
    u32 zone_count;

    // Protects bitmaps, descriptors and counters. Taken inside a handle of the journal.
    mutex_t lock;
    u64 free_blocks, free_inodes;
    u32 dirs;
    // One bitmap per group, or NULL, of blocks that are free but must not be used before
    // the next commit: after a crash they would still belong to their old file
    u8** pending;
    u64 pending_blocks;
    u8* scratch;                    // a block

    struct journal* journal;        // NULL without one, or while it is mounted read-only
    u32 commit_interval;            // seconds
    bool writeback_data;            // data=writeback

    mutex_t orphan_lock;            // taken before `lock`
    struct list_head orphans;       // newest first, as on the disk
};

// inode->private_data
struct ext4_inode {
    u32 data[EXT4_N_BLOCKS];        // block numbers, or the root of the extents
    u32 flags;                      // EXT4_*_FL
    u64 file_acl;                   // block with extended attributes
    u32 group;                      // where to look for room
    mutex_t lock;                   // the blocks. Taken after those of the cache.
    u64 last_block;                 // the one that was added last
    u64 last_phys;
    u32 room_hint;                  // directories: earlier blocks are full
    u32 csum_seed;
    // The size that the inode on the disk may have: it always covers all blocks
    u64 disk_size;
    i64 crtime;
    u32 dtime;                      // when it was read. Of orphans, the next one.
    bool fresh;                     // what the inode table has here is from another file
    u32 ordered_tid;                // the transaction that has to write the contents first
    struct inode* inode;
    struct list_head orphan;
    struct page_mapping mapping;
};

static inline struct ext4_sb* EXT4_SB(struct super_block* sb) {
    return sb->private_data;
}

static inline struct ext4_inode* EXT4_I(struct inode* inode) {
    return inode->private_data;
}

static inline bool ext4_has(struct super_block* sb, u32 incompat) {
    return EXT4_SB(sb)->es->rev_level && (EXT4_SB(sb)->es->feature_incompat & incompat);
}

static inline bool ext4_has_ro(struct super_block* sb, u32 ro_compat) {
    return EXT4_SB(sb)->es->rev_level && (EXT4_SB(sb)->es->feature_ro_compat & ro_compat);
}

static inline bool ext4_has_compat(struct super_block* sb, u32 compat) {
    return EXT4_SB(sb)->es->rev_level && (EXT4_SB(sb)->es->feature_compat & compat);
}

static inline bool ext4_has_csum(struct super_block* sb) {
    return ext4_has_ro(sb, RO_COMPAT_METADATA_CSUM);
}

// super.c
// Something on the disk is wrong. Does what the mount options say about it.
void ext4_error(struct super_block* sb, cstr function, cstr fmt, ...);
struct ext4_group_desc* ext4_group(struct super_block* sb, u32 group, struct buffer** b);
void* ext4_alloc_nofail(usize size);        // for what cannot be undone any more
#define ext4_err(sb, ...) ext4_error(sb, __func__, __VA_ARGS__)

// Numbers that are split into two halves
u64 ext4_block_bitmap(struct super_block* sb, const struct ext4_group_desc* desc);
u64 ext4_inode_bitmap(struct super_block* sb, const struct ext4_group_desc* desc);
u64 ext4_inode_table(struct super_block* sb, const struct ext4_group_desc* desc);
u32 ext4_free_blocks_count(struct super_block* sb, const struct ext4_group_desc* desc);
u32 ext4_free_inodes_count(struct super_block* sb, const struct ext4_group_desc* desc);
u32 ext4_used_dirs_count(struct super_block* sb, const struct ext4_group_desc* desc);
u32 ext4_itable_unused(struct super_block* sb, const struct ext4_group_desc* desc);
void ext4_set_free_blocks(struct super_block* sb, struct ext4_group_desc* desc, u32 count);
void ext4_set_free_inodes(struct super_block* sb, struct ext4_group_desc* desc, u32 count);
void ext4_set_used_dirs(struct super_block* sb, struct ext4_group_desc* desc, u32 count);
void ext4_set_itable_unused(struct super_block* sb, struct ext4_group_desc* desc, u32 count);

// checksum.c. Those that dirty something have to be called inside of a handle.
void ext4_init_seed(struct super_block* sb);
void ext4_init_inode_seed(struct inode* inode);
bool ext4_check_super(const struct ext4_super* es);
void ext4_dirty_super(struct super_block* sb);
bool ext4_check_group(struct super_block* sb, u32 group);
void ext4_dirty_group(struct super_block* sb, u32 group);
bool ext4_check_bitmap(struct super_block* sb, u32 group, const struct buffer* bitmap, bool inodes);
void ext4_dirty_bitmap(struct super_block* sb, u32 group, struct buffer* bitmap, bool inodes);  // and the group
bool ext4_check_raw_inode(struct inode* inode, struct ext4_raw_inode* raw);
void ext4_sum_raw_inode(struct inode* inode, struct ext4_raw_inode* raw);
bool ext4_check_extents(struct inode* inode, const struct buffer* b);
void ext4_dirty_extents(struct inode* inode, struct buffer* b);
bool ext4_check_dir_block(struct inode* dir, const struct buffer* b);
void ext4_dirty_dir_block(struct inode* dir, struct buffer* b);
void ext4_dirty_xattrs(struct super_block* sb, struct buffer* b);

// balloc.c. The first finds up to *count free blocks in a row near `goal`.
int ext4_new_blocks(struct inode* inode, u64 goal, u32* count, u64* first);
void ext4_free_blocks(struct super_block* sb, u64 block, u32 count);
void ext4_release_pending(struct super_block* sb, u64 block, u32 count);
bool ext4_group_has_super(struct super_block* sb, u32 group);
u64 ext4_group_start(struct super_block* sb, u32 group);
u32 ext4_base_blocks(struct super_block* sb, u32 group);    // superblock and descriptors there
int ext4_read_block_bitmap(struct super_block* sb, u32 group, struct buffer* b);
int ext4_find_zones(struct super_block* sb);
bool ext4_is_data(struct super_block* sb, u64 block, u32 count);

// ialloc.c
int ext4_new_inode(struct inode* dir, mode_t mode, struct inode** out);
void ext4_free_inode(struct inode* inode);

// inode.c
// Reserved inodes are only found if `special` is set, deleted ones if `deleted` is
int ext4_iget(struct super_block* sb, u32 ino, bool special, bool deleted, struct inode** out);
int ext4_setup_inode(struct inode* inode);      // private data
void ext4_set_operations(struct inode* inode);
void ext4_set_inode_flags(struct inode* inode);
void ext4_store_inode(struct inode* inode);     // into the inode table, inside of a handle
void ext4_set_dtime(struct inode* inode, u32 value);
void ext4_write_inode(struct inode* inode);
void ext4_evict_inode(struct inode* inode);
void ext4_trim(struct inode* inode);
int ext4_map_blocks(struct inode* inode, u64 block, u32 max, bool create, struct block_map* map);
// The contents of directories and links are metadata. With `create`, a missing
// block is added.
int ext4_bread(struct inode* inode, u64 block, bool create, struct buffer* b);
int ext4_getblk(struct super_block* sb, u64 block, struct buffer* b);   // with zeros, not dirty yet
void ext4_count_blocks(struct inode* inode, i64 count);

// Collects blocks that are next to each other, to free them at once
struct ext4_free_run {
    struct inode* inode;
    u64 first;
    u32 count;
    bool metadata;                  // may have changes in the cache
};

void ext4_free_collected(struct ext4_free_run* run);
void ext4_free_range(struct ext4_free_run* run, u64 block, u32 count, bool metadata);

// extents.c, with the lock of the inode held
void ext4_extents_init(struct inode* inode);
int ext4_extents_map(struct inode* inode, u64 block, u32 max, bool create, struct block_map* map);
void ext4_extents_trim(struct ext4_free_run* run, u64 keep);

// dir.c
// A position in a directory. The block stays in memory until it is left.
struct ext4_cursor {
    struct inode* dir;
    u64 block;
    struct buffer b;
    u32 offset;                     // in the block
    struct ext4_dirent* previous;   // in the same block, or NULL
};

int ext4_current_entry(struct ext4_cursor* c, struct ext4_dirent** out);
void ext4_advance(struct ext4_cursor* c, struct ext4_dirent* entry);
// The usable part of a block, and what makes one ready for use
u32 ext4_dir_room(struct super_block* sb);
void ext4_init_dir_tail(struct super_block* sb, u8* block);
bool ext4_insert_entry(struct inode* dir, u8* block, cstr name, struct inode* inode);   // false: no room
int ext4_append_dir_block(struct inode* dir, u64* block, struct buffer* b);
int ext4_find_name(struct inode* dir, cstr name, u32* ino);
int ext4_add_name(struct inode* dir, cstr name, struct inode* inode);
int ext4_delete_name(struct inode* dir, cstr name);
int ext4_set_name(struct inode* dir, cstr name, struct inode* inode);   // another file under it
int ext4_make_empty(struct inode* inode, struct inode* parent);
bool ext4_is_empty(struct inode* dir);
extern const struct file_operations ext4_dir_fops;

// htree.c: directories with an index. -EAGAIN means that it cannot be used.
int ext4_htree_find(struct ext4_cursor* c, cstr name, struct ext4_dirent** out);
int ext4_htree_add(struct inode* dir, cstr name, struct inode* inode);
int ext4_htree_create(struct inode* dir);       // from the only block
int ext4_htree_remove(struct inode* dir);       // makes it a simple directory again
int ext4_index_offset(const u8* block, u32 size);   // where the numbers start, or 0 for a block of names

// namei.c and ioctl.c
extern const struct inode_operations ext4_dir_iops, ext4_file_iops, ext4_link_iops, ext4_special_iops;
extern const struct file_operations ext4_file_fops;
int ext4_ioctl(struct file* file, u64 cmd, void* arg);
int ext4_fsync(struct file* file);

// journal.c -------------------------------------------------------------------

// All changes between start and stop get to the disk together or not at all. The calls can be
// nested. Between them, do not wait for pages of files, or for anybody who might.
//
// Take a handle before the locks above. With `may_wait`, it can take until the last
// transaction is on the disk, so a page of a file must not be locked, and an inode that
// is being freed must not be written.
//
// Without a journal, all this does nothing, and dirty blocks are written at any time.
void ext4_start(struct super_block* sb, bool may_wait);
void ext4_stop(struct super_block* sb);
void ext4_dirty(struct super_block* sb, struct buffer* b);
void ext4_forget(struct super_block* sb, u64 block, u32 count);     // metadata that is going to be freed
void ext4_order_data(struct inode* inode);      // writes its contents before the next commit ends
bool ext4_defer_free(struct super_block* sb, u64 block, u32 count);     // false: they can be used at once
int ext4_commit(struct super_block* sb);        // waits until all changes so far are on the disk

int ext4_journal_recover(struct super_block* sb);       // when mounting
int ext4_journal_open(struct super_block* sb);          // before the first change
void ext4_journal_close(struct super_block* sb);        // after the last one

// The journal is a file. Its numbers are big endian.
#define JBD2_MAGIC 0xC03B3998

enum { JBD2_DESCRIPTOR = 1, JBD2_COMMIT, JBD2_SUPER_V1, JBD2_SUPER_V2, JBD2_REVOKE };

#define JBD2_COMPAT_CHECKSUM     1
#define JBD2_INCOMPAT_REVOKE     1
#define JBD2_INCOMPAT_64BIT      2
#define JBD2_INCOMPAT_ASYNC      4
#define JBD2_INCOMPAT_CSUM_V2    8
#define JBD2_INCOMPAT_CSUM_V3    16
#define JBD2_INCOMPAT_FAST_COMMIT 32

#define JBD2_FLAG_ESCAPE    1       // the block started with the magic number
#define JBD2_FLAG_SAME_UUID 2
#define JBD2_FLAG_LAST      8

#define JBD2_CHECKSUM_CRC32C 4

struct jbd2_header {
    u32 magic, type, sequence;
};

struct jbd2_super {
    struct jbd2_header header;
    u32 blocksize, maxlen, first;
    u32 sequence, start;            // where the oldest transaction is, or 0 for none
    u32 error;
    u32 compat, incompat, ro_compat;
    u8 uuid[16];
    u32 users, dynsuper, max_transaction, max_trans_data;
    u8 checksum_type, padding[3];
    u32 fast_blocks, head;
    u32 reserved[40];
    u32 checksum;
    u8 user_ids[768];
} __attribute__((packed));

_Static_assert(sizeof(struct jbd2_super) == 1024 && __builtin_offsetof(struct jbd2_super, checksum) == 0xFC,
               "bad journal layout");

struct jbd2_commit {
    struct jbd2_header header;
    u8 checksum_type, checksum_size, padding[2];
    u32 checksum[8];
    u64 seconds;
    u32 nanoseconds;
} __attribute__((packed));

static inline u16 be16(u16 x) { return __builtin_bswap16(x); }
static inline u32 be32(u32 x) { return __builtin_bswap32(x); }
static inline u64 be64(u64 x) { return __builtin_bswap64(x); }

// Where the blocks of the journal are
struct jbd2_run {
    u64 phys;
    u32 start, count;
};

struct jbd2_layout {
    struct jbd2_run* runs;
    u32 run_count;
    u32 maxlen, first, last;        // `last` is one behind
    u32 csum_seed;
    struct jbd2_super* super;       // a block
};

u64 jbd2_phys(const struct jbd2_layout* l, u32 block);
u32 jbd2_tag_size(const struct jbd2_layout* l);
bool jbd2_has(const struct jbd2_layout* l, u32 incompat);
bool jbd2_has_csum(const struct jbd2_layout* l);
int jbd2_load(struct super_block* sb, struct jbd2_layout* l);
void jbd2_unload(struct jbd2_layout* l);
int jbd2_write_super(struct super_block* sb, struct jbd2_layout* l);    // and flushes

// orphan.c: files that must be deleted or cut off after a crash
void ext4_orphan_add(struct inode* inode);
void ext4_orphan_remove(struct inode* inode);
void ext4_orphan_cleanup(struct super_block* sb);       // when mounting

#endif // _EXT4_H

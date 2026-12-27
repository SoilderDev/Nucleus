#ifndef _EXT2_H
#define _EXT2_H

#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/block/blkdev.h>
#include <nucleus/mem/pagemap.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>

#define EXT2_SUPER_MAGIC 0xEF53
#define EXT2_ROOT_INO    2
#define EXT2_LINK_MAX    32000

#define EXT2_NDIR_BLOCKS 12
#define EXT2_IND_BLOCK   12
#define EXT2_N_BLOCKS    15
#define EXT2_FAST_SYMLINK (EXT2_N_BLOCKS * 4)   // shorter targets are in the inode

#define EXT2_VALID_FS 1
#define EXT2_ERROR_FS 2

#define EXT2_ERRORS_CONTINUE 1
#define EXT2_ERRORS_RO       2
#define EXT2_ERRORS_PANIC    3

#define EXT2_FEATURE_INCOMPAT_FILETYPE     0x0002
#define EXT2_FEATURE_INCOMPAT_META_BG      0x0010
#define EXT2_FEATURE_RO_COMPAT_SPARSE_SUPER 0x0001
#define EXT2_FEATURE_RO_COMPAT_LARGE_FILE   0x0002
#define EXT2_FEATURE_RO_COMPAT_BTREE_DIR    0x0004

#define EXT2_INCOMPAT_SUPPORTED  (EXT2_FEATURE_INCOMPAT_FILETYPE | EXT2_FEATURE_INCOMPAT_META_BG)
#define EXT2_RO_COMPAT_SUPPORTED (EXT2_FEATURE_RO_COMPAT_SPARSE_SUPER | EXT2_FEATURE_RO_COMPAT_LARGE_FILE | \
                                  EXT2_FEATURE_RO_COMPAT_BTREE_DIR)

// Flags of an inode, see chattr
#define EXT2_SYNC_FL      0x00000008
#define EXT2_IMMUTABLE_FL 0x00000010
#define EXT2_APPEND_FL    0x00000020
#define EXT2_NOATIME_FL   0x00000080
#define EXT2_INDEX_FL     0x00001000        // the directory has a hash tree
#define EXT2_DIRSYNC_FL   0x00010000
#define EXT2_TOPDIR_FL    0x00020000
#define EXT2_FL_VISIBLE    0x0003DFFF
#define EXT2_FL_MODIFIABLE 0x000380FF
#define EXT2_FL_INHERITED  0x0001C6CF
#define EXT2_FL_REG_ONLY   (EXT2_DIRSYNC_FL | EXT2_TOPDIR_FL)       // not for files

// On the disk everything is little endian

struct ext2_super {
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
    u16 padding1;
    u8 journal_uuid[16];
    u32 journal_inum, journal_dev, last_orphan;
    u32 hash_seed[4];
    u8 def_hash_version, reserved_char_pad;
    u16 reserved_word_pad;
    u32 default_mount_opts, first_meta_bg;
    u32 reserved[190];
} __attribute__((packed));

_Static_assert(sizeof(struct ext2_super) == 1024, "bad superblock layout");

struct ext2_group_desc {
    u32 block_bitmap, inode_bitmap, inode_table;
    u16 free_blocks_count, free_inodes_count, used_dirs_count;
    u16 pad;
    u32 reserved[3];
} __attribute__((packed));

struct ext2_raw_inode {
    u16 mode, uid;
    u32 size;
    u32 atime, ctime, mtime, dtime;
    u16 gid, links_count;
    u32 blocks;                     // of 512 bytes
    u32 flags;
    u32 osd1;
    u32 block[EXT2_N_BLOCKS];
    u32 generation, file_acl;
    u32 size_high;                  // of regular files
    u32 faddr;
    u32 osd2;
    u16 uid_high, gid_high;
    u32 reserved2;
} __attribute__((packed));

_Static_assert(sizeof(struct ext2_raw_inode) == 128, "bad inode layout");

struct ext2_dirent {
    u32 inode;                      // 0: unused
    u16 rec_len;
    u8 name_len, file_type;
    char name[];
} __attribute__((packed));

#define EXT2_DIR_REC_LEN(length) (((length) + 8 + 3) & ~3U)

// sb->private_data
struct ext2_sb {
    struct buffer super_buffer;
    struct ext2_super* es;
    struct buffer* group_buffers;   // of the descriptors, always in memory
    u32 group_buffer_count;
    u32 groups;
    u32 descs_per_block;
    u32 inode_size, first_ino;
    u32 mount_state;                // es->state before
    u32 errors;                     // EXT2_ERRORS_*
    uid_t resuid;
    gid_t resgid;
    u64 overhead;

    mutex_t lock;                   // bitmaps, descriptors and counters
    u64 free_blocks, free_inodes;
    u32 dirs;
    u32 next_generation;
};

// inode->private_data
struct ext2_inode {
    u32 data[EXT2_N_BLOCKS];
    u32 flags;                      // EXT2_*_FL
    u32 file_acl;                   // block with extended attributes
    u32 group;                      // where to look for room
    mutex_t lock;                   // the blocks. Taken after those of the cache.
    u64 last_block;                 // the one that was added last
    u32 last_phys;
    u32 room_hint;                  // directories: earlier blocks are full
    struct page_mapping mapping;
};

static inline struct ext2_sb* EXT2_SB(struct super_block* sb) {
    return sb->private_data;
}

static inline struct ext2_inode* EXT2_I(struct inode* inode) {
    return inode->private_data;
}

static inline bool ext2_has(struct super_block* sb, u32 incompat) {
    return EXT2_SB(sb)->es->feature_incompat & incompat;
}

// super.c
// Something on the disk is wrong. Does what the mount options say about it.
void ext2_error(struct super_block* sb, cstr function, cstr fmt, ...);
struct ext2_group_desc* ext2_group(struct super_block* sb, u32 group, struct buffer** b);
#define ext2_err(sb, ...) ext2_error(sb, __func__, __VA_ARGS__)

// balloc.c. The first finds up to *count free blocks in a row near `goal`.
int ext2_new_blocks(struct inode* inode, u32 goal, u32* count, u32* first);
void ext2_free_blocks(struct super_block* sb, u32 block, u32 count);
bool ext2_group_has_super(struct super_block* sb, u32 group);

// ialloc.c
int ext2_new_inode(struct inode* dir, mode_t mode, struct inode** out);
void ext2_free_inode(struct inode* inode);

// inode.c
int ext2_iget(struct super_block* sb, u32 ino, struct inode** out);
int ext2_setup_inode(struct inode* inode);      // private data
void ext2_set_operations(struct inode* inode);
void ext2_set_inode_flags(struct inode* inode);
void ext2_write_inode(struct inode* inode);
void ext2_evict_inode(struct inode* inode);
void ext2_trim(struct inode* inode);
int ext2_map_blocks(struct inode* inode, u64 block, u32 max, bool create, struct block_map* map);
// The contents of directories and links are metadata. With `create`, a missing
// block is added.
int ext2_bread(struct inode* inode, u64 block, bool create, struct buffer* b);

// dir.c
int ext2_find_name(struct inode* dir, cstr name, u32* ino);
int ext2_add_name(struct inode* dir, cstr name, struct inode* inode);
int ext2_delete_name(struct inode* dir, cstr name);
int ext2_set_name(struct inode* dir, cstr name, struct inode* inode);   // another file under it
int ext2_make_empty(struct inode* inode, struct inode* parent);
bool ext2_is_empty(struct inode* dir);
extern const struct file_operations ext2_dir_fops;

// namei.c and ioctl.c
extern const struct inode_operations ext2_dir_iops, ext2_file_iops, ext2_link_iops, ext2_special_iops;
extern const struct file_operations ext2_file_fops;
int ext2_ioctl(struct file* file, u64 cmd, void* arg);

#endif // _EXT2_H

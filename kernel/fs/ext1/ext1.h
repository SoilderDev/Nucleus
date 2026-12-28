#ifndef _EXT1_H
#define _EXT1_H

#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/block/blkdev.h>
#include <nucleus/mem/pagemap.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>

// The file system that Linux had before ext2. Blocks always have 1 KiB. There are no
// bitmaps: what is free forms lists, which are inside of the free blocks and inodes.

#define EXT1_SUPER_MAGIC 0x137D
#define EXT1_BLOCK_SIZE 1024
#define EXT1_ROOT_INO 1
#define EXT1_INODE_TABLE 2          // the first block of it
#define EXT1_LINK_MAX 32000
#define EXT1_NDIR_BLOCKS 9          // then a block with numbers of blocks, and so on

struct ext1_super {
    u32 inodes, blocks;
    u32 first_free_block, free_blocks;
    u32 first_free_inode, free_inodes;
    u32 first_data_block;
    u32 log_zone_size;
    u32 max_size;
    u32 reserved[5];
    u16 magic;
};

struct ext1_raw_inode {
    u16 mode, uid;
    u32 size, time;
    u16 gid, nlinks;
    u32 blocks[12];                 // or the device
};

// The first block or inode of a list
#define EXT1_FREE_BLOCKS 254
#define EXT1_FREE_INODES 14

struct ext1_free_block {
    u32 count, free[EXT1_FREE_BLOCKS];
    u32 next;                       // another one like this
};

struct ext1_free_inode {
    u32 count, free[EXT1_FREE_INODES];
    u32 next;
};

#define EXT1_INODES_PER_BLOCK (EXT1_BLOCK_SIZE / sizeof(struct ext1_raw_inode))

_Static_assert(sizeof(struct ext1_raw_inode) == 64 && sizeof(struct ext1_free_inode) == 64 &&
               sizeof(struct ext1_free_block) == EXT1_BLOCK_SIZE, "bad ext layout");

struct ext1_dirent {
    u32 inode;                      // 0: free
    u16 rec_len, name_len;
    char name[];
};

#define EXT1_DIR_REC_LEN(length) ((sizeof(struct ext1_dirent) + (length) + 7) & ~7UL)
#define EXT1_DIR_MIN_SIZE 12        // what is left of a free entry has to be this large

struct ext1_sb {
    struct buffer super_buffer;
    struct ext1_super* es;          // in that buffer
    mutex_t lock;                   // the lists
};

struct ext1_inode {
    u32 data[12];
    mutex_t lock;                   // this. Taken before the lock of the lists.
    struct page_mapping mapping;
};

static inline struct ext1_sb* EXT1_SB(struct super_block* sb) {
    return sb->private_data;
}

static inline struct ext1_inode* EXT1_I(struct inode* inode) {
    return inode->private_data;
}

// super.c
void ext1_error(struct super_block* sb, cstr fmt, ...);

// balloc.c
int ext1_new_block(struct super_block* sb, u32* block);
void ext1_free_block(struct super_block* sb, u32 block);
int ext1_new_number(struct super_block* sb, u32* ino);
void ext1_free_number(struct super_block* sb, u32 ino);
int ext1_raw_inode(struct super_block* sb, u32 ino, struct buffer* b, void** out);

// inode.c
int ext1_iget(struct super_block* sb, u32 ino, struct inode** out);
int ext1_new_inode(struct inode* dir, mode_t mode, struct inode** out);
int ext1_map_blocks(struct inode* inode, u64 block, u32 max, bool create, struct block_map* map);
int ext1_bread(struct inode* inode, u64 block, bool create, struct buffer* b);
void ext1_trim(struct inode* inode);
void ext1_write_inode(struct inode* inode);
void ext1_evict_inode(struct inode* inode);

// dir.c
int ext1_find_name(struct inode* dir, cstr name, u32* ino);
int ext1_add_name(struct inode* dir, cstr name, u32 ino);
int ext1_delete_name(struct inode* dir, cstr name);
int ext1_set_name(struct inode* dir, cstr name, u32 ino);
int ext1_make_empty(struct inode* inode, struct inode* parent);
bool ext1_is_empty(struct inode* dir);
extern const struct file_operations ext1_dir_fops;

// namei.c
extern const struct inode_operations ext1_dir_iops, ext1_file_iops, ext1_link_iops, ext1_special_iops;

#endif // _EXT1_H

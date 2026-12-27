#ifndef _ISOFS_H
#define _ISOFS_H

#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/block/blkdev.h>
#include <nucleus/fs/vfs.h>
#include <nucleus/mem/pagemap.h>
#include <nucleus/mem/slab.h>

// ISO 9660, with Rock Ridge and Joliet. Numbers are on the disc in both byte orders, one
// after the other, and we use the first, which is little-endian.

#define ISO_SECTOR     2048
#define ISO_MAX_RECORD 255
#define ISO_NAME_SIZE  (VFS_NAME_MAX + 1)

// An entry of a directory
struct iso_record {
    u8 length;
    u8 ext_attr_length;             // in blocks, before the data
    u32 extent, extent_be;
    u32 size, size_be;
    u8 date[7];
    u8 flags;                       // ISO_*
    u8 unit_size;                   // not 0: the file has gaps
    u8 gap;
    u16 volume, volume_be;
    u8 name_length;
    u8 name[ISO_MAX_RECORD - 33];   // then come extensions such as Rock Ridge
} __attribute__((packed));

_Static_assert(sizeof(struct iso_record) == ISO_MAX_RECORD, "bad record layout");

#define ISO_HIDDEN     0x01
#define ISO_DIRECTORY  0x02
#define ISO_ASSOCIATED 0x04         // belongs to the file with the same name, for the Mac
#define ISO_MORE       0x80         // the next record continues the file

struct iso_sb {
    u32 blocks;
    u32 session;                    // block where the last one starts
    u64 root;                       // position of the record
    bool joliet;
    bool rock;
    u8 rock_skip;                   // bytes before the extensions

    // Options
    bool use_rock, use_joliet;
    bool map;                       // make names of plain discs look nicer
    bool relaxed, strict;           // upper and lower case are the same, or not
    bool unhide, show_associated;
    bool utf8;
    bool override_perm;
    bool has_uid, has_gid, has_mode, has_dmode, has_session;
    uid_t uid;
    gid_t gid;
    mode_t mode, dmode;
};

// What the extensions say about a file
struct iso_rock {
    char name[ISO_NAME_SIZE];       // empty if there is none
    usize name_length;
    bool hidden;                    // a directory that was moved here
    u32 child;                      // or block of one that was moved away
    bool has_mode;
    mode_t mode;
    u32 nlink;
    uid_t uid;
    gid_t gid;
    dev_t rdev;
    i64 mtime, atime, ctime;        // 0: not there
    u32 link_size;                  // of the target, without the zero at the end
};

struct iso_section {
    u64 start;                      // block on the disc
    u32 blocks;
};

struct iso_inode {
    u64 pos;                        // of the record
    struct page_mapping mapping;
    u32 count;
    struct iso_section sections[];  // files of 4 GiB and more have several
};

static inline struct iso_sb* ISO_SB(struct super_block* sb) {
    return sb->private_data;
}

static inline struct iso_inode* ISO_I(struct inode* inode) {
    return inode->private_data;
}

// super.c
int iso_read(struct super_block* sb, u64 pos, void* buf, usize size);
bool iso_same_name(struct super_block* sb, cstr a, cstr b);

// inode.c
int iso_iget(struct super_block* sb, u64 pos, struct inode** out);
int iso_map_blocks(struct inode* inode, u64 block, u32 max, bool create, struct block_map* map);
void iso_evict_inode(struct inode* inode);
i64 iso_time(const u8* date);           // 7 bytes
i64 iso_long_time(const u8* date);      // 17 bytes
extern const struct inode_operations iso_dir_iops;
extern const struct file_operations iso_dir_fops;

// dir.c. Finds the next record that begins at *pos or behind it, but before `end`, and
// moves *pos behind it. 1, 0 at the end, or an error.
int iso_next_record(struct super_block* sb, u64* pos, u64 end, struct iso_record* record, u64* found);

// rock.c. `rock` is cleared first. The target of a link is written to `link`, unless that
// is NULL.
int iso_parse_rock(struct super_block* sb, const struct iso_record* record, struct iso_rock* rock, char* link,
                   usize link_space);
bool iso_find_rock(struct super_block* sb, const struct iso_record* root);     // sets rock_skip

#endif // _ISOFS_H

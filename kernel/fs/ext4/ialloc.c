#include <nucleus/random.h>
#include <nucleus/time/timer.h>
#include "ext4.h"

// Directories are spread over the disk, so that their files have room nearby
static int group_for_dir(struct super_block* sb, u32 parent) {
    struct ext4_sb* sbi = EXT4_SB(sb);
    u64 average = sbi->free_inodes / sbi->groups;
    int best = -1;
    u32 best_free = 0;

    for (u32 i = 0; i < sbi->groups; i++) {
        u32 group = (parent + i) % sbi->groups;
        struct ext4_group_desc* desc = ext4_group(sb, group, NULL);

        u32 inodes = ext4_free_inodes_count(sb, desc), blocks = ext4_free_blocks_count(sb, desc);

        if (!inodes || inodes < average) continue;

        if (best < 0 || blocks > best_free) {
            best = group;
            best_free = blocks;
        }
    }

    return best;
}

// Files stay near their directory
static int group_for_file(struct super_block* sb, u32 parent) {
    struct ext4_sb* sbi = EXT4_SB(sb);

    for (u32 pass = 0; pass < 2; pass++) {
        for (u32 i = 0; i < sbi->groups; i++) {
            u32 group = (parent + i) % sbi->groups;
            struct ext4_group_desc* desc = ext4_group(sb, group, NULL);

            if (ext4_free_inodes_count(sb, desc) && (pass || ext4_free_blocks_count(sb, desc))) return group;
        }
    }

    return -1;
}

// Of groups that were never used, mkfs does not write it
static void make_inode_bitmap(struct super_block* sb, u8* bitmap) {
    u32 used = EXT4_SB(sb)->es->inodes_per_group / 8;

    // There are no inodes for the rest
    memset(bitmap, 0, used);
    memset(bitmap + used, 0xFF, sb->blocksize - used);
}

static bool has_group_sums(struct super_block* sb) {
    return ext4_has_ro(sb, RO_COMPAT_GDT_CSUM | RO_COMPAT_METADATA_CSUM);
}

static int read_inode_bitmap(struct super_block* sb, u32 group, struct buffer* b) {
    struct ext4_group_desc* desc = ext4_group(sb, group, NULL);
    int error = sb_bread(sb, ext4_inode_bitmap(sb, desc), b);

    if (error) {
        ext4_err(sb, "cannot read the inode bitmap of group %u", group);
        return error;
    }

    if ((desc->flags & BG_INODE_UNINIT) && has_group_sums(sb)) {
        make_inode_bitmap(sb, b->data);
        desc->flags &= ~BG_INODE_UNINIT;
        ext4_dirty_bitmap(sb, group, b, true);
    } else if (!ext4_check_bitmap(sb, group, b, true)) {
        ext4_err(sb, "the checksum of the inode bitmap of group %u is wrong", group);
        brelse(b);
        return -EIO;
    }

    return 0;
}

// Takes a free number of a group, or returns 0
static u32 take_number(struct super_block* sb, u32 group, bool directory) {
    struct ext4_sb* sbi = EXT4_SB(sb);
    u32 per_group = sbi->es->inodes_per_group;
    struct ext4_group_desc* desc = ext4_group(sb, group, NULL);
    u32 free = ext4_free_inodes_count(sb, desc);
    struct buffer bitmap, blocks;
    u32 bit = 0;

    // The descriptor cannot say that only one of the two bitmaps is in use
    if (has_group_sums(sb) && (desc->flags & BG_BLOCK_UNINIT)) {
        if (ext4_read_block_bitmap(sb, group, &blocks)) return 0;

        brelse(&blocks);
    }

    if (read_inode_bitmap(sb, group, &bitmap)) return 0;

    while (bit < per_group && ((bitmap.data[bit / 8] & 1 << bit % 8) || group * per_group + bit + 1 < sbi->first_ino))
        bit++;

    if (bit == per_group) {
        // The counter was wrong. Do not look here again.
        ext4_err(sb, "group %u has no free inodes, but claims %u", group, free);
        sbi->free_inodes -= free;
        ext4_set_free_inodes(sb, desc, 0);
        ext4_dirty_group(sb, group);
        brelse(&bitmap);
        return 0;
    }

    bitmap.data[bit / 8] |= 1 << bit % 8;
    ext4_set_free_inodes(sb, desc, free - 1);
    ext4_set_used_dirs(sb, desc, ext4_used_dirs_count(sb, desc) + directory);

    if (has_group_sums(sb) && ext4_itable_unused(sb, desc) > per_group - bit - 1)
        ext4_set_itable_unused(sb, desc, per_group - bit - 1);

    ext4_dirty_bitmap(sb, group, &bitmap, true);
    brelse(&bitmap);
    sbi->free_inodes--;
    sbi->dirs += directory;

    return group * per_group + bit + 1;
}

static void release_number(struct super_block* sb, u32 ino, bool directory) {
    struct ext4_sb* sbi = EXT4_SB(sb);
    u32 group = (ino - 1) / sbi->es->inodes_per_group;
    u32 bit = (ino - 1) % sbi->es->inodes_per_group;
    struct ext4_group_desc* desc = ext4_group(sb, group, NULL);
    struct buffer bitmap;

    mutex_lock(&sbi->lock);

    if (!read_inode_bitmap(sb, group, &bitmap)) {
        if (!(bitmap.data[bit / 8] & 1 << bit % 8)) {
            ext4_err(sb, "inode %u is free already", ino);
        } else {
            bitmap.data[bit / 8] &= ~(1 << bit % 8);
            ext4_set_free_inodes(sb, desc, ext4_free_inodes_count(sb, desc) + 1);
            ext4_set_used_dirs(sb, desc, ext4_used_dirs_count(sb, desc) - directory);
            ext4_dirty_bitmap(sb, group, &bitmap, true);
            sbi->free_inodes++;
            sbi->dirs -= directory;
        }

        brelse(&bitmap);
    }

    mutex_unlock(&sbi->lock);
}

// Inside of a handle. The caller has to store it before that ends.
int ext4_new_inode(struct inode* dir, mode_t mode, struct inode** out) {
    struct super_block* sb = dir->sb;
    struct ext4_sb* sbi = EXT4_SB(sb);
    bool directory = S_ISDIR(mode);
    u32 ino = 0;

    mutex_lock(&sbi->lock);

    while (!ino && sbi->free_inodes) {
        u32 parent = (dir->ino - 1) / sbi->es->inodes_per_group;
        int group = directory ? group_for_dir(sb, parent) : -1;

        if (group < 0)
            group = group_for_file(sb, parent);

        if (group < 0 || (sb->flags & SB_RDONLY)) break;

        ino = take_number(sb, group, directory);
    }

    mutex_unlock(&sbi->lock);

    if (!ino) return sb->flags & SB_RDONLY ? -EROFS : -ENOSPC;

    struct inode* inode = new_inode(sb, mode);

    if (!inode || ext4_setup_inode(inode)) {
        release_number(sb, ino, directory);

        // Not in the table yet, so this only frees it
        kfree(inode);
        return -ENOMEM;
    }

    struct ext4_inode* ei = EXT4_I(inode);

    // Now, so that a crash after this transaction does not leave it to root
    inode_init_owner(inode, dir);

    inode->ino = ino;
    get_random_bytes(&inode->generation, sizeof(inode->generation));
    ei->fresh = true;
    ei->crtime = ktime_get_real_ns();
    ext4_init_inode_seed(inode);
    ei->flags = EXT4_I(dir)->flags & EXT4_FL_INHERITED;
    ei->group = (ino - 1) / sbi->es->inodes_per_group;

    if (S_ISLNK(mode))
        ei->flags &= ~(EXT4_IMMUTABLE_FL | EXT4_APPEND_FL);

    if (!directory)
        ei->flags &= ~EXT4_FL_REG_ONLY;

    // Device files and short links have something else there
    if (ext4_has(sb, INCOMPAT_EXTENTS) && (S_ISREG(mode) || directory))
        ext4_extents_init(inode);

    ext4_set_inode_flags(inode);
    ext4_set_operations(inode);
    insert_inode_hash(inode, ino);
    mark_inode_dirty(inode);
    *out = inode;

    return 0;
}

void ext4_free_inode(struct inode* inode) {
    release_number(inode->sb, inode->ino, S_ISDIR(inode->mode));
}

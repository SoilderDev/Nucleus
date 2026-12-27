#include <nucleus/random.h>
#include "ext2.h"

// Directories are spread over the disk, so that their files have room nearby
static int group_for_dir(struct super_block* sb, u32 parent) {
    struct ext2_sb* sbi = EXT2_SB(sb);
    u64 average = sbi->free_inodes / sbi->groups;
    int best = -1;
    u32 best_free = 0;

    for (u32 i = 0; i < sbi->groups; i++) {
        u32 group = (parent + i) % sbi->groups;
        struct ext2_group_desc* desc = ext2_group(sb, group, NULL);

        if (!desc->free_inodes_count || desc->free_inodes_count < average) continue;

        if (best < 0 || desc->free_blocks_count > best_free) {
            best = group;
            best_free = desc->free_blocks_count;
        }
    }

    return best;
}

// Files stay near their directory
static int group_for_file(struct super_block* sb, u32 parent) {
    struct ext2_sb* sbi = EXT2_SB(sb);

    for (u32 pass = 0; pass < 2; pass++) {
        for (u32 i = 0; i < sbi->groups; i++) {
            u32 group = (parent + i) % sbi->groups;
            struct ext2_group_desc* desc = ext2_group(sb, group, NULL);

            if (desc->free_inodes_count && (pass || desc->free_blocks_count)) return group;
        }
    }

    return -1;
}

// Takes a free number of a group, or returns 0
static u32 take_number(struct super_block* sb, u32 group, bool directory) {
    struct ext2_sb* sbi = EXT2_SB(sb);
    u32 per_group = sbi->es->inodes_per_group;
    struct buffer* desc_buffer;
    struct ext2_group_desc* desc = ext2_group(sb, group, &desc_buffer);
    struct buffer bitmap;
    u32 ino = 0;

    if (sb_bread(sb, desc->inode_bitmap, &bitmap)) {
        ext2_err(sb, "cannot read the inode bitmap of group %u", group);
        return 0;
    }

    for (u32 bit = 0; bit < per_group; bit++) {
        u32 candidate = group * per_group + bit + 1;

        if ((bitmap.data[bit / 8] & 1 << bit % 8) || candidate < sbi->first_ino) continue;

        bitmap.data[bit / 8] |= 1 << bit % 8;
        mark_buffer_dirty(sb, &bitmap);
        ino = candidate;
        break;
    }

    brelse(&bitmap);

    if (!ino) {
        // The counter was wrong. Do not look here again.
        ext2_err(sb, "group %u has no free inodes, but claims %u", group, desc->free_inodes_count);
        sbi->free_inodes -= desc->free_inodes_count;
        desc->free_inodes_count = 0;
    } else {
        desc->free_inodes_count--;
        desc->used_dirs_count += directory;
        sbi->free_inodes--;
        sbi->dirs += directory;
    }

    mark_buffer_dirty(sb, desc_buffer);

    return ino;
}

static void release_number(struct super_block* sb, u32 ino, bool directory) {
    struct ext2_sb* sbi = EXT2_SB(sb);
    u32 group = (ino - 1) / sbi->es->inodes_per_group;
    u32 bit = (ino - 1) % sbi->es->inodes_per_group;
    struct buffer* desc_buffer;
    struct ext2_group_desc* desc = ext2_group(sb, group, &desc_buffer);
    struct buffer bitmap;

    mutex_lock(&sbi->lock);

    if (sb_bread(sb, desc->inode_bitmap, &bitmap)) {
        ext2_err(sb, "cannot read the inode bitmap of group %u", group);
    } else if (!(bitmap.data[bit / 8] & 1 << bit % 8)) {
        ext2_err(sb, "inode %u is free already", ino);
        brelse(&bitmap);
    } else {
        bitmap.data[bit / 8] &= ~(1 << bit % 8);
        mark_buffer_dirty(sb, &bitmap);
        brelse(&bitmap);
        desc->free_inodes_count++;
        desc->used_dirs_count -= directory;
        mark_buffer_dirty(sb, desc_buffer);
        sbi->free_inodes++;
        sbi->dirs -= directory;
    }

    mutex_unlock(&sbi->lock);
}

int ext2_new_inode(struct inode* dir, mode_t mode, struct inode** out) {
    struct super_block* sb = dir->sb;
    struct ext2_sb* sbi = EXT2_SB(sb);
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

    if (!inode || ext2_setup_inode(inode)) {
        release_number(sb, ino, directory);

        // Not in the table yet, so this only frees it
        kfree(inode);
        return -ENOMEM;
    }

    struct ext2_inode* ei = EXT2_I(inode);

    inode->ino = ino;
    get_random_bytes(&inode->generation, sizeof(inode->generation));
    ei->flags = EXT2_I(dir)->flags & EXT2_FL_INHERITED;
    ei->group = (ino - 1) / sbi->es->inodes_per_group;

    if (S_ISLNK(mode))
        ei->flags &= ~(EXT2_IMMUTABLE_FL | EXT2_APPEND_FL);

    if (!directory)
        ei->flags &= ~EXT2_FL_REG_ONLY;

    ext2_set_inode_flags(inode);
    ext2_set_operations(inode);
    insert_inode_hash(inode, ino);
    mark_inode_dirty(inode);
    *out = inode;

    return 0;
}

void ext2_free_inode(struct inode* inode) {
    release_number(inode->sb, inode->ino, S_ISDIR(inode->mode));
}

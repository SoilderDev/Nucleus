#include "ext2.h"

static bool is_power_of(u32 number, u32 base) {
    while (number > base && number % base == 0)
        number /= base;

    return number == base;
}

bool ext2_group_has_super(struct super_block* sb, u32 group) {
    if (!(EXT2_SB(sb)->es->feature_ro_compat & EXT2_FEATURE_RO_COMPAT_SPARSE_SUPER)) return true;

    return group <= 1 || is_power_of(group, 3) || is_power_of(group, 5) || is_power_of(group, 7);
}

static u32 group_start(struct super_block* sb, u32 group) {
    struct ext2_super* es = EXT2_SB(sb)->es;

    return es->first_data_block + group * es->blocks_per_group;
}

static u32 group_blocks(struct super_block* sb, u32 group) {
    struct ext2_super* es = EXT2_SB(sb)->es;

    return group + 1 < EXT2_SB(sb)->groups ? es->blocks_per_group : es->blocks_count - group_start(sb, group);
}

// Whether blocks belong to files, and not to the bitmaps and inodes of a group
static bool is_data(struct super_block* sb, u32 block, u32 count) {
    struct ext2_sb* sbi = EXT2_SB(sb);
    struct ext2_super* es = sbi->es;

    if (block <= es->first_data_block || count > es->blocks_count || block > es->blocks_count - count) return false;

    u32 table = es->inodes_per_group * sbi->inode_size / sb->blocksize;
    u32 first = (block - es->first_data_block) / es->blocks_per_group;
    u32 last = (block + count - 1 - es->first_data_block) / es->blocks_per_group;

    for (u32 group = first; group <= last; group++) {
        struct ext2_group_desc* desc = ext2_group(sb, group, NULL);

        if ((desc->block_bitmap >= block && desc->block_bitmap < block + count) ||
            (desc->inode_bitmap >= block && desc->inode_bitmap < block + count) ||
            (desc->inode_table < block + count && block < desc->inode_table + table))
            return false;
    }

    return true;
}

void ext2_free_blocks(struct super_block* sb, u32 block, u32 count) {
    struct ext2_sb* sbi = EXT2_SB(sb);
    struct ext2_super* es = sbi->es;

    if (!is_data(sb, block, count)) {
        ext2_err(sb, "freeing blocks that are not data: %u, %u", block, count);
        return;
    }

    mutex_lock(&sbi->lock);

    while (count) {
        u32 group = (block - es->first_data_block) / es->blocks_per_group;
        u32 bit = (block - es->first_data_block) % es->blocks_per_group;
        u32 chunk = es->blocks_per_group - bit < count ? es->blocks_per_group - bit : count;
        struct buffer* desc_buffer;
        struct ext2_group_desc* desc = ext2_group(sb, group, &desc_buffer);
        struct buffer bitmap;
        u32 freed = 0;

        if (sb_bread(sb, desc->block_bitmap, &bitmap)) {
            ext2_err(sb, "cannot read the block bitmap of group %u", group);
            break;
        }

        for (u32 i = bit; i < bit + chunk; i++) {
            if (bitmap.data[i / 8] & 1 << i % 8)
                freed++;
            else
                ext2_err(sb, "block %u is free already", group_start(sb, group) + i);

            bitmap.data[i / 8] &= ~(1 << i % 8);
        }

        mark_buffer_dirty(sb, &bitmap);
        brelse(&bitmap);
        desc->free_blocks_count += freed;
        mark_buffer_dirty(sb, desc_buffer);
        sbi->free_blocks += freed;
        block += chunk;
        count -= chunk;
    }

    mutex_unlock(&sbi->lock);
}

static bool is_used(const u8* bitmap, u32 bit) {
    return bitmap[bit / 8] >> bit % 8 & 1;
}

// The first free block from a position on where some more are free as well, or
// any free block, or `end`
static u32 find_free(const u8* bitmap, u32 from, u32 end) {
    u32 any = end;

    for (u32 bit = from; bit < end;) {
        if (!(bit % 8) && bitmap[bit / 8] == 0xFF) {
            bit += 8;
            continue;
        }

        if (!(bit % 8) && !bitmap[bit / 8] && bit + 8 <= end) return bit;

        if (any == end && !is_used(bitmap, bit)) {
            any = bit;

            if (bit == from) return bit;    // just what was wished for
        }

        bit++;
    }

    return any;
}

int ext2_new_blocks(struct inode* inode, u32 goal, u32* count, u32* first) {
    struct super_block* sb = inode->sb;
    struct ext2_sb* sbi = EXT2_SB(sb);
    struct ext2_super* es = sbi->es;
    uid_t uid = current->cred.euid;
    bool privileged = !uid || uid == sbi->resuid || (sbi->resgid && in_group(sbi->resgid));

    if (goal <= es->first_data_block || goal >= es->blocks_count)
        goal = es->first_data_block + 1;

    u32 start = (goal - es->first_data_block) / es->blocks_per_group;
    u32 from = (goal - es->first_data_block) % es->blocks_per_group;
    int result = -ENOSPC;

    mutex_lock(&sbi->lock);

    if (!sbi->free_blocks || (!privileged && sbi->free_blocks <= es->r_blocks_count)) {
        mutex_unlock(&sbi->lock);
        return -ENOSPC;
    }

    // The first group once more at the end, for what is before the goal
    for (u32 i = 0; i <= sbi->groups && result == -ENOSPC; i++, from = 0) {
        u32 group = (start + i) % sbi->groups;
        struct buffer* desc_buffer;
        struct ext2_group_desc* desc = ext2_group(sb, group, &desc_buffer);
        struct buffer bitmap;

        if (!desc->free_blocks_count) continue;

        if (sb_bread(sb, desc->block_bitmap, &bitmap)) {
            ext2_err(sb, "cannot read the block bitmap of group %u", group);
            result = -EIO;
            break;
        }

        u32 end = group_blocks(sb, group);
        u32 bit = find_free(bitmap.data, from, end);
        u32 found = 0;

        if (bit < end) {
            while (found < *count && bit + found < end && !is_used(bitmap.data, bit + found))
                found++;

            // Taking these would destroy the file system
            if (!is_data(sb, group_start(sb, group) + bit, found)) {
                ext2_err(sb, "the block bitmap of group %u is wrong", group);
                result = -EIO;
                found = 0;
            }
        }

        for (u32 j = bit; j < bit + found; j++)
            bitmap.data[j / 8] |= 1 << j % 8;

        if (found) {
            mark_buffer_dirty(sb, &bitmap);
            desc->free_blocks_count -= found < desc->free_blocks_count ? found : desc->free_blocks_count;
            mark_buffer_dirty(sb, desc_buffer);
            sbi->free_blocks -= found < sbi->free_blocks ? found : sbi->free_blocks;
            *first = group_start(sb, group) + bit;
            *count = found;
            result = 0;
        }

        brelse(&bitmap);
    }

    mutex_unlock(&sbi->lock);

    return result;
}

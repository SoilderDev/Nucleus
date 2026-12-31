#include <nucleus/mem/vmalloc.h>
#include "ext4.h"

static bool is_power_of(u32 number, u32 base) {
    while (number > base && number % base == 0)
        number /= base;

    return number == base;
}

bool ext4_group_has_super(struct super_block* sb, u32 group) {
    struct ext4_super* es = EXT4_SB(sb)->es;

    if (!group) return true;
    if (ext4_has_compat(sb, COMPAT_SPARSE_SUPER2)) return group == es->backup_bgs[0] || group == es->backup_bgs[1];
    if (group == 1 || !ext4_has_ro(sb, RO_COMPAT_SPARSE_SUPER)) return true;

    return is_power_of(group, 3) || is_power_of(group, 5) || is_power_of(group, 7);
}

u64 ext4_group_start(struct super_block* sb, u32 group) {
    struct ext4_super* es = EXT4_SB(sb)->es;

    return es->first_data_block + (u64)group * es->blocks_per_group;
}

static u32 group_blocks(struct super_block* sb, u32 group) {
    struct ext4_sb* sbi = EXT4_SB(sb);

    return group + 1 < sbi->groups ? sbi->es->blocks_per_group : sbi->blocks_count - ext4_group_start(sb, group);
}

static u32 group_of(struct super_block* sb, u64 block, u32* bit) {
    struct ext4_super* es = EXT4_SB(sb)->es;

    *bit = (block - es->first_data_block) % es->blocks_per_group;

    return (block - es->first_data_block) / es->blocks_per_group;
}

u32 ext4_base_blocks(struct super_block* sb, u32 group) {
    struct ext4_sb* sbi = EXT4_SB(sb);
    struct ext4_super* es = sbi->es;
    bool has_super = ext4_group_has_super(sb, group);
    bool meta = ext4_has(sb, INCOMPAT_META_BG);

    if (!meta || group / sbi->descs_per_block < es->first_meta_bg)
        return has_super ? 1 + (meta ? es->first_meta_bg : sbi->group_buffer_count) + es->reserved_gdt_blocks : 0;

    u32 place = group % sbi->descs_per_block;

    return has_super + (place <= 1 || place == sbi->descs_per_block - 1);
}

// What belongs to the file system itself --------------------------------------

static void add_zone(struct ext4_sb* sbi, u64 start, u64 count) {
    struct ext4_zone* last = sbi->zone_count ? &sbi->zones[sbi->zone_count - 1] : NULL;

    if (!count) return;

    if (last && last->start + last->count == start)
        last->count += count;
    else
        sbi->zones[sbi->zone_count++] = (struct ext4_zone) { start, count };
}

static void sort_zones(struct ext4_zone* zones, u32 count) {
    for (u32 gap = count / 2; gap; gap /= 2) {
        for (u32 i = gap; i < count; i++) {
            struct ext4_zone zone = zones[i];
            u32 j = i;

            for (; j >= gap && zones[j - gap].start > zone.start; j -= gap)
                zones[j] = zones[j - gap];

            zones[j] = zone;
        }
    }
}

// Bitmaps and tables can be in other groups than their own
int ext4_find_zones(struct super_block* sb) {
    struct ext4_sb* sbi = EXT4_SB(sb);

    sbi->zones = kvzalloc(((u64)sbi->groups * 4 + 1) * sizeof(struct ext4_zone));

    if (!sbi->zones) return -ENOMEM;

    add_zone(sbi, 0, sbi->es->first_data_block);

    // One kind after the other, as those are often next to each other
    for (int kind = 0; kind < 4; kind++) {
        for (u32 i = 0; i < sbi->groups; i++) {
            struct ext4_group_desc* desc = ext4_group(sb, i, NULL);

            switch (kind) {
            case 0: add_zone(sbi, ext4_group_start(sb, i), ext4_base_blocks(sb, i)); break;
            case 1: add_zone(sbi, ext4_block_bitmap(sb, desc), 1); break;
            case 2: add_zone(sbi, ext4_inode_bitmap(sb, desc), 1); break;
            case 3: add_zone(sbi, ext4_inode_table(sb, desc), sbi->itable_blocks); break;
            }
        }
    }

    sort_zones(sbi->zones, sbi->zone_count);

    for (u32 i = 0; i < sbi->zone_count; i++)
        sbi->overhead += sbi->zones[i].count;

    return 0;
}

// Whether blocks belong to files, and not to one of the zones
bool ext4_is_data(struct super_block* sb, u64 block, u32 count) {
    struct ext4_sb* sbi = EXT4_SB(sb);
    u32 low = 0, high = sbi->zone_count;

    if (block >= sbi->blocks_count || count > sbi->blocks_count - block) return false;

    // The first zone that ends behind the start
    while (low < high) {
        u32 middle = (low + high) / 2;

        if (sbi->zones[middle].start + sbi->zones[middle].count <= block)
            low = middle + 1;
        else
            high = middle;
    }

    return low == sbi->zone_count || sbi->zones[low].start >= block + count;
}

// Bitmaps ---------------------------------------------------------------------

static void set_bits(u8* bitmap, u32 first, u32 count) {
    for (u32 i = first; i < first + count; i++)
        bitmap[i / 8] |= 1 << i % 8;
}

// The part of a zone that is in the group
static void set_zone(struct super_block* sb, u8* bitmap, u32 group, u64 start, u32 count) {
    u64 first = ext4_group_start(sb, group), end = first + group_blocks(sb, group);

    for (u64 block = start; block < start + count; block++) {
        if (block >= first && block < end)
            set_bits(bitmap, block - first, 1);
    }
}

// Of groups that were never used, mkfs does not write it
static void make_block_bitmap(struct super_block* sb, u32 group, u8* bitmap) {
    struct ext4_sb* sbi = EXT4_SB(sb);
    struct ext4_group_desc* desc = ext4_group(sb, group, NULL);
    u32 blocks = group_blocks(sb, group);

    memset(bitmap, 0, sb->blocksize);
    set_bits(bitmap, 0, ext4_base_blocks(sb, group));
    set_zone(sb, bitmap, group, ext4_block_bitmap(sb, desc), 1);
    set_zone(sb, bitmap, group, ext4_inode_bitmap(sb, desc), 1);
    set_zone(sb, bitmap, group, ext4_inode_table(sb, desc), sbi->itable_blocks);
    set_bits(bitmap, blocks, sb->blocksize * 8 - blocks);
}

int ext4_read_block_bitmap(struct super_block* sb, u32 group, struct buffer* b) {
    struct ext4_group_desc* desc = ext4_group(sb, group, NULL);
    int error = sb_bread(sb, ext4_block_bitmap(sb, desc), b);

    if (error) {
        ext4_err(sb, "cannot read the block bitmap of group %u", group);
        return error;
    }

    if ((desc->flags & BG_BLOCK_UNINIT) && ext4_has_ro(sb, RO_COMPAT_GDT_CSUM | RO_COMPAT_METADATA_CSUM)) {
        make_block_bitmap(sb, group, b->data);
        desc->flags &= ~BG_BLOCK_UNINIT;
        ext4_dirty_bitmap(sb, group, b, false);
    } else if (!ext4_check_bitmap(sb, group, b, false)) {
        ext4_err(sb, "the checksum of the block bitmap of group %u is wrong", group);
        brelse(b);
        return -EIO;
    }

    return 0;
}

static void set_pending(struct super_block* sb, u32 group, u32 bit, u32 count) {
    struct ext4_sb* sbi = EXT4_SB(sb);

    if (!sbi->pending[group])
        sbi->pending[group] = ext4_alloc_nofail(sb->blocksize);

    set_bits(sbi->pending[group], bit, count);
    sbi->pending_blocks += count;
}

// Called when the commit that frees them is on the disk
void ext4_release_pending(struct super_block* sb, u64 block, u32 count) {
    struct ext4_sb* sbi = EXT4_SB(sb);
    u32 bit, group = group_of(sb, block, &bit);

    mutex_lock(&sbi->lock);

    for (u32 i = bit; i < bit + count; i++)
        sbi->pending[group][i / 8] &= ~(1 << i % 8);

    sbi->pending_blocks -= count;
    mutex_unlock(&sbi->lock);
}

void ext4_free_blocks(struct super_block* sb, u64 block, u32 count) {
    struct ext4_sb* sbi = EXT4_SB(sb);
    struct ext4_super* es = sbi->es;

    if (!ext4_is_data(sb, block, count)) {
        ext4_err(sb, "freeing blocks that are not data: %llu, %u", block, count);
        return;
    }

    mutex_lock(&sbi->lock);

    while (count) {
        u32 bit, group = group_of(sb, block, &bit);
        u32 chunk = es->blocks_per_group - bit < count ? es->blocks_per_group - bit : count;
        struct ext4_group_desc* desc = ext4_group(sb, group, NULL);
        struct buffer bitmap;
        u32 freed = 0;

        if (ext4_read_block_bitmap(sb, group, &bitmap)) break;

        for (u32 i = bit; i < bit + chunk; i++) {
            if (bitmap.data[i / 8] & 1 << i % 8)
                freed++;
            else
                ext4_err(sb, "block %llu is free already", ext4_group_start(sb, group) + i);

            bitmap.data[i / 8] &= ~(1 << i % 8);
        }

        if (freed == chunk && ext4_defer_free(sb, block, chunk))
            set_pending(sb, group, bit, chunk);

        ext4_set_free_blocks(sb, desc, ext4_free_blocks_count(sb, desc) + freed);
        ext4_dirty_bitmap(sb, group, &bitmap, false);
        brelse(&bitmap);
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

// Used blocks, and those that have to wait for the commit
static const u8* unavailable(struct super_block* sb, u32 group, const struct buffer* bitmap) {
    struct ext4_sb* sbi = EXT4_SB(sb);
    const u64* pending = (const u64*)sbi->pending[group];
    const u64* used = (const u64*)bitmap->data;
    u64* both = (u64*)sbi->scratch;

    if (!pending) return bitmap->data;

    for (u32 i = 0; i < sb->blocksize / sizeof(u64); i++)
        both[i] = used[i] | pending[i];

    return sbi->scratch;
}

int ext4_new_blocks(struct inode* inode, u64 goal, u32* count, u64* first) {
    struct super_block* sb = inode->sb;
    struct ext4_sb* sbi = EXT4_SB(sb);
    struct ext4_super* es = sbi->es;
    bool privileged = capable(CAP_SYS_RESOURCE) || current->cred.fsuid == sbi->resuid ||
                      (sbi->resgid && in_group(sbi->resgid));

    if (goal <= es->first_data_block || goal >= sbi->blocks_count)
        goal = es->first_data_block + 1;

    u32 from, start = group_of(sb, goal, &from);
    int result = -ENOSPC;

    mutex_lock(&sbi->lock);

    if (!sbi->free_blocks || (!privileged && sbi->free_blocks <= sbi->r_blocks)) {
        mutex_unlock(&sbi->lock);
        return -ENOSPC;
    }

    // The first group once more at the end, for what is before the goal
    for (u32 i = 0; i <= sbi->groups && result == -ENOSPC; i++, from = 0) {
        u32 group = (start + i) % sbi->groups;
        struct ext4_group_desc* desc = ext4_group(sb, group, NULL);
        u32 free = ext4_free_blocks_count(sb, desc);
        struct buffer bitmap;

        if (!free) continue;

        if (ext4_read_block_bitmap(sb, group, &bitmap)) {
            result = -EIO;
            break;
        }

        const u8* taken = unavailable(sb, group, &bitmap);
        u32 end = group_blocks(sb, group);
        u32 bit = find_free(taken, from, end);
        u32 found = 0;

        if (bit < end) {
            while (found < *count && bit + found < end && !is_used(taken, bit + found))
                found++;

            // Taking these would destroy the file system
            if (!ext4_is_data(sb, ext4_group_start(sb, group) + bit, found)) {
                ext4_err(sb, "the block bitmap of group %u is wrong", group);
                result = -EIO;
                found = 0;
            }
        }

        if (found) {
            set_bits(bitmap.data, bit, found);
            ext4_set_free_blocks(sb, desc, found < free ? free - found : 0);
            ext4_dirty_bitmap(sb, group, &bitmap, false);
            sbi->free_blocks -= found < sbi->free_blocks ? found : sbi->free_blocks;
            *first = ext4_group_start(sb, group) + bit;
            *count = found;
            result = 0;
        }

        brelse(&bitmap);
    }

    mutex_unlock(&sbi->lock);

    return result;
}

#include "ext4.h"

// With metadata_csum, everything has a CRC32C that starts from a number which is
// different for each file system, and often for each file. Older ones may have a CRC16 of
// the group descriptors only.

void ext4_init_seed(struct super_block* sb) {
    struct ext4_sb* sbi = EXT4_SB(sb);

    sbi->csum_seed = ext4_has(sb, INCOMPAT_CSUM_SEED) ? sbi->es->checksum_seed : crc32c(~0U, sbi->es->uuid, 16);
}

void ext4_init_inode_seed(struct inode* inode) {
    u32 ino = inode->ino;

    EXT4_I(inode)->csum_seed = crc32c(crc32c(EXT4_SB(inode->sb)->csum_seed, &ino, 4), &inode->generation, 4);
}

static u32 super_sum(const struct ext4_super* es) {
    return crc32c(~0U, es, __builtin_offsetof(struct ext4_super, checksum));
}

bool ext4_check_super(const struct ext4_super* es) {
    return !es->rev_level || !(es->feature_ro_compat & RO_COMPAT_METADATA_CSUM) || es->checksum == super_sum(es);
}

void ext4_dirty_super(struct super_block* sb) {
    struct ext4_sb* sbi = EXT4_SB(sb);

    if (ext4_has_csum(sb))
        sbi->es->checksum = super_sum(sbi->es);

    ext4_dirty(sb, &sbi->super_buffer);
}

// Groups ----------------------------------------------------------------------

static u16 group_sum(struct super_block* sb, u32 group, const struct ext4_group_desc* desc) {
    struct ext4_sb* sbi = EXT4_SB(sb);
    const u32 offset = __builtin_offsetof(struct ext4_group_desc, checksum);
    const u8* rest = (const u8*)desc + offset + 2;
    u32 rest_size = sbi->desc_size - offset - 2;
    u16 zero = 0;

    if (ext4_has_csum(sb)) {
        u32 sum = crc32c(crc32c(sbi->csum_seed, &group, 4), desc, offset);

        return crc32c(crc32c(sum, &zero, 2), rest, rest_size);
    }

    u16 sum = crc16(crc16(crc16(~0, sbi->es->uuid, 16), &group, 4), desc, offset);

    return ext4_has(sb, INCOMPAT_64BIT) ? crc16(sum, rest, rest_size) : sum;
}

bool ext4_check_group(struct super_block* sb, u32 group) {
    const struct ext4_group_desc* desc = ext4_group(sb, group, NULL);

    return !ext4_has_ro(sb, RO_COMPAT_METADATA_CSUM | RO_COMPAT_GDT_CSUM) ||
           desc->checksum == group_sum(sb, group, desc);
}

void ext4_dirty_group(struct super_block* sb, u32 group) {
    struct buffer* b;
    struct ext4_group_desc* desc = ext4_group(sb, group, &b);

    if (ext4_has_ro(sb, RO_COMPAT_METADATA_CSUM | RO_COMPAT_GDT_CSUM))
        desc->checksum = group_sum(sb, group, desc);

    ext4_dirty(sb, b);
}

static u32 bitmap_sum(struct super_block* sb, const struct buffer* bitmap, bool inodes) {
    struct ext4_sb* sbi = EXT4_SB(sb);

    return crc32c(sbi->csum_seed, bitmap->data, (inodes ? sbi->es->inodes_per_group : sbi->es->blocks_per_group) / 8);
}

bool ext4_check_bitmap(struct super_block* sb, u32 group, const struct buffer* bitmap, bool inodes) {
    const struct ext4_group_desc* desc = ext4_group(sb, group, NULL);

    if (!ext4_has_csum(sb)) return true;

    u32 sum = bitmap_sum(sb, bitmap, inodes);

    if ((u16)sum != (inodes ? desc->inode_bitmap_csum : desc->block_bitmap_csum)) return false;

    return EXT4_SB(sb)->desc_size < sizeof(*desc) ||
           sum >> 16 == (inodes ? desc->inode_bitmap_csum_hi : desc->block_bitmap_csum_hi);
}

void ext4_dirty_bitmap(struct super_block* sb, u32 group, struct buffer* bitmap, bool inodes) {
    struct ext4_group_desc* desc = ext4_group(sb, group, NULL);

    if (ext4_has_csum(sb)) {
        u32 sum = bitmap_sum(sb, bitmap, inodes);

        *(inodes ? &desc->inode_bitmap_csum : &desc->block_bitmap_csum) = sum;

        if (EXT4_SB(sb)->desc_size >= sizeof(*desc))
            *(inodes ? &desc->inode_bitmap_csum_hi : &desc->block_bitmap_csum_hi) = sum >> 16;
    }

    ext4_dirty(sb, bitmap);
    ext4_dirty_group(sb, group);
}

// Inodes ----------------------------------------------------------------------

static bool has_high_sum(struct super_block* sb, const struct ext4_raw_inode* raw) {
    return EXT4_SB(sb)->inode_size > OLD_INODE_SIZE && raw->extra_isize >= 4;
}

static u32 inode_sum(struct inode* inode, const struct ext4_raw_inode* raw) {
    const u8* p = (const u8*)raw;
    const u32 low = __builtin_offsetof(struct ext4_raw_inode, checksum);
    const u32 high = __builtin_offsetof(struct ext4_raw_inode, checksum_hi);
    u32 size = EXT4_SB(inode->sb)->inode_size;
    u16 zero = 0;
    u32 sum = crc32c(EXT4_I(inode)->csum_seed, p, low);

    sum = crc32c(sum, &zero, 2);

    if (!has_high_sum(inode->sb, raw)) return (u16)crc32c(sum, p + low + 2, size - low - 2);

    sum = crc32c(sum, p + low + 2, high - low - 2);
    sum = crc32c(sum, &zero, 2);

    return crc32c(sum, p + high + 2, size - high - 2);
}

bool ext4_check_raw_inode(struct inode* inode, struct ext4_raw_inode* raw) {
    if (!ext4_has_csum(inode->sb)) return true;

    return inode_sum(inode, raw) == (raw->checksum | (has_high_sum(inode->sb, raw) ? (u32)raw->checksum_hi << 16 : 0));
}

void ext4_sum_raw_inode(struct inode* inode, struct ext4_raw_inode* raw) {
    if (!ext4_has_csum(inode->sb)) return;

    u32 sum = inode_sum(inode, raw);

    raw->checksum = sum;

    if (has_high_sum(inode->sb, raw))
        raw->checksum_hi = sum >> 16;
}

// Blocks of files -------------------------------------------------------------

// Behind the entries, of which the header says how many fit
static u32 extents_sum_offset(const struct buffer* b) {
    return 12 + ((const u16*)b->data)[2] * 12;
}

bool ext4_check_extents(struct inode* inode, const struct buffer* b) {
    u32 offset = extents_sum_offset(b);

    if (offset > inode->sb->blocksize - (ext4_has_csum(inode->sb) ? 4 : 0)) return false;

    return !ext4_has_csum(inode->sb) ||
           *(const u32*)(b->data + offset) == crc32c(EXT4_I(inode)->csum_seed, b->data, offset);
}

void ext4_dirty_extents(struct inode* inode, struct buffer* b) {
    u32 offset = extents_sum_offset(b);

    if (ext4_has_csum(inode->sb))
        *(u32*)(b->data + offset) = crc32c(EXT4_I(inode)->csum_seed, b->data, offset);

    ext4_dirty(inode->sb, b);
}

// Where the checksum of a block of a directory is, and what it should be
static u32* dir_sum(struct inode* dir, const struct buffer* b, u32* sum) {
    u32 size = dir->sb->blocksize;
    u32 seed = EXT4_I(dir)->csum_seed;
    int offset = EXT4_I(dir)->flags & EXT4_INDEX_FL ? ext4_index_offset(b->data, size) : 0;

    if (!offset) {
        struct ext4_dir_tail* tail = (struct ext4_dir_tail*)(b->data + size - sizeof(*tail));

        if (tail->inode || tail->rec_len != sizeof(*tail) || tail->file_type != DIR_TAIL_TYPE) return NULL;

        *sum = crc32c(seed, b->data, size - sizeof(*tail));
        return (u32*)(b->data + size - 4);
    }

    // Of an index, only what is in use counts
    const u16* numbers = (const u16*)(b->data + offset);    // limit, count
    u32 tail = offset + numbers[0] * 8;
    u32 zero = 0;

    if (tail > size - 8 || numbers[1] > numbers[0]) return NULL;

    *sum = crc32c(seed, b->data, offset + numbers[1] * 8);
    *sum = crc32c(crc32c(*sum, b->data + tail, 4), &zero, 4);

    return (u32*)(b->data + tail + 4);
}

bool ext4_check_dir_block(struct inode* dir, const struct buffer* b) {
    u32 sum;

    if (!ext4_has_csum(dir->sb)) return true;

    u32* stored = dir_sum(dir, b, &sum);

    return stored && *stored == sum;
}

void ext4_dirty_dir_block(struct inode* dir, struct buffer* b) {
    u32 sum;
    u32* stored = ext4_has_csum(dir->sb) ? dir_sum(dir, b, &sum) : NULL;

    if (stored)
        *stored = sum;

    ext4_dirty(dir->sb, b);
}

void ext4_dirty_xattrs(struct super_block* sb, struct buffer* b) {
    u32* stored = (u32*)(b->data + 16);

    if (ext4_has_csum(sb)) {
        *stored = 0;
        *stored = crc32c(crc32c(EXT4_SB(sb)->csum_seed, &b->block, 8), b->data, sb->blocksize);
    }

    ext4_dirty(sb, b);
}

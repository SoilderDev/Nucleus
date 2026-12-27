#include <nucleus/time/timer.h>
#include "ext2.h"

#define EXT2_XATTR_MAGIC 0xEA020000

// Blocks ----------------------------------------------------------------------

// Where the number of a block is stored: indexes into tables of numbers, the
// first of which is in the inode. Returns how many, or 0 if it is too far.
static int block_path(struct super_block* sb, u64 block, u32 path[4]) {
    u32 bits = sb->blkbits - 2;
    u64 per_table = 1ULL << bits;

    if (block < EXT2_NDIR_BLOCKS) {
        path[0] = block;
        return 1;
    }

    block -= EXT2_NDIR_BLOCKS;

    for (int depth = 1; depth <= 3; depth++) {
        if (block < 1ULL << bits * depth) {
            path[0] = EXT2_IND_BLOCK + depth - 1;

            for (int i = 1; i <= depth; i++)
                path[i] = block >> bits * (depth - i) & (per_table - 1);

            return depth + 1;
        }

        block -= 1ULL << bits * depth;
    }

    return 0;
}

static u32 choose_goal(struct inode* inode, u64 block, const u32* table, u32 index, u32 table_block) {
    struct ext2_inode* ei = EXT2_I(inode);
    struct ext2_super* es = EXT2_SB(inode->sb)->es;

    if (ei->last_phys && block == ei->last_block + 1) return ei->last_phys + 1;

    // After the block before, or after the table
    for (u32 i = index; i-- > 0;) {
        if (table[i]) return table[i] + 1;
    }

    if (table_block) return table_block + 1;

    return es->first_data_block + ei->group * es->blocks_per_group;
}

static void count_blocks(struct inode* inode, i64 count) {
    inode->blocks += count * (i64)(inode->sb->blocksize / SECTOR_SIZE);
    mark_inode_dirty(inode);
}

static int map_locked(struct inode* inode, u64 block, u32 max, bool create, struct block_map* map) {
    struct super_block* sb = inode->sb;
    struct ext2_inode* ei = EXT2_I(inode);
    u32 blocks_count = EXT2_SB(sb)->es->blocks_count;
    u32 path[4];
    int depth = block_path(sb, block, path);
    u32* table = ei->data;
    u32 length = EXT2_NDIR_BLOCKS;
    u32 table_block = 0;
    struct buffer b = { 0 };

    if (!depth) return -EFBIG;

    for (int level = 0; level < depth - 1; level++) {
        u32 next = table[path[level]];
        int error;

        if (!next && !create) {
            // Nothing in the whole rest of this table
            u64 rest = (1U << (sb->blkbits - 2)) - path[depth - 1];

            brelse(&b);
            map->phys = 0;
            map->count = rest < max ? rest : max;
            return 0;
        }

        if (next >= blocks_count) {
            brelse(&b);
            ext2_err(sb, "inode %llu has a bad block %u", inode->ino, next);
            return -EIO;
        }

        struct buffer below = { 0 };

        if (!next) {
            u32 one = 1;

            error = ext2_new_blocks(inode, choose_goal(inode, block, table, path[level], table_block), &one, &next);

            if (!error) {
                error = sb_getblk(sb, next, &below);

                if (error)
                    ext2_free_blocks(sb, next, 1);
            }

            if (!error) {
                table[path[level]] = next;
                count_blocks(inode, 1);

                if (b.page)
                    mark_buffer_dirty(sb, &b);

                ei->last_block = block - 1;
                ei->last_phys = next;
            }
        } else {
            error = sb_bread(sb, next, &below);
        }

        brelse(&b);

        if (error) return error;

        b = below;
        table = (u32*)b.data;
        table_block = next;
        length = sb->blocksize / sizeof(u32);
    }

    u32 index = path[depth - 1];
    u32 limit = length - index < max ? length - index : max;
    u32 count = 1;
    int error = 0;

    if (table[index]) {
        while (count < limit && table[index + count] == table[index] + count)
            count++;

        if (table[index] >= blocks_count || count > blocks_count - table[index]) {
            ext2_err(sb, "inode %llu has a bad block %u", inode->ino, table[index]);
            error = -EIO;
        }
    } else {
        while (count < limit && !table[index + count])
            count++;

        if (create) {
            u32 first;

            error = ext2_new_blocks(inode, choose_goal(inode, block, table, index, table_block), &count, &first);

            if (!error) {
                for (u32 i = 0; i < count; i++)
                    table[index + i] = first + i;

                count_blocks(inode, count);

                if (b.page)
                    mark_buffer_dirty(sb, &b);

                ei->last_block = block + count - 1;
                ei->last_phys = first + count - 1;
                map->created = true;
            }
        }
    }

    map->phys = table[index];
    map->count = count;
    brelse(&b);

    return error;
}

int ext2_map_blocks(struct inode* inode, u64 block, u32 max, bool create, struct block_map* map) {
    struct ext2_inode* ei = EXT2_I(inode);

    mutex_lock(&ei->lock);
    int error = map_locked(inode, block, max, create, map);
    mutex_unlock(&ei->lock);

    return error;
}

int ext2_bread(struct inode* inode, u64 block, bool create, struct buffer* b) {
    struct block_map map = { 0 };
    int error = ext2_map_blocks(inode, block, 1, create, &map);

    b->page = NULL;

    if (error) return error;

    if (!map.phys) {
        ext2_err(inode->sb, "directory %llu has a hole at block %llu", inode->ino, block);
        return -EIO;
    }

    return map.created ? sb_getblk(inode->sb, map.phys, b) : sb_bread(inode->sb, map.phys, b);
}

// Collects blocks that are next to each other, to free them at once
struct free_run {
    struct inode* inode;
    u32 first, count;
    bool metadata;                  // may have changes in the cache
};

static void free_collected(struct free_run* run) {
    if (!run->count) return;

    if (run->metadata)
        sb_forget(run->inode->sb, run->first, run->count);

    ext2_free_blocks(run->inode->sb, run->first, run->count);
    count_blocks(run->inode, -(i64)run->count);
    run->count = 0;
}

static void free_one(struct free_run* run, u32 block, bool metadata) {
    if (run->count && block == run->first + run->count && metadata == run->metadata) {
        run->count++;
        return;
    }

    free_collected(run);
    run->first = block;
    run->count = 1;
    run->metadata = metadata;
}

// Frees what is below an entry of a table, except for the first `keep` blocks
static void free_branch(struct free_run* run, u32* entry, int depth, u64 keep) {
    struct super_block* sb = run->inode->sb;
    u32 block = *entry;

    if (!block) return;

    if (depth) {
        u64 below = 1ULL << (sb->blkbits - 2) * (depth - 1);
        struct buffer b;

        if (sb_bread(sb, block, &b)) {
            ext2_err(sb, "cannot read block %u of inode %llu", block, run->inode->ino);
            return;
        }

        u32* table = (u32*)b.data;

        for (u32 i = keep / below; i < sb->blocksize / sizeof(u32); i++)
            free_branch(run, &table[i], depth - 1, i == keep / below ? keep % below : 0);

        if (keep)
            mark_buffer_dirty(sb, &b);

        brelse(&b);
    }

    if (keep) return;

    *entry = 0;
    free_one(run, block, depth || !S_ISREG(run->inode->mode));
}

static bool has_blocks(struct inode* inode) {
    if (S_ISREG(inode->mode) || S_ISDIR(inode->mode)) return true;

    // Short targets of links are where the block numbers would be
    return S_ISLNK(inode->mode) && inode->size >= EXT2_FAST_SYMLINK;
}

void ext2_trim(struct inode* inode) {
    struct super_block* sb = inode->sb;
    struct ext2_inode* ei = EXT2_I(inode);
    struct free_run run = { .inode = inode };
    u64 keep = inode->nlink ? (inode->size + sb->blocksize - 1) >> sb->blkbits : 0;

    if (!has_blocks(inode)) return;

    mutex_lock(&ei->lock);
    ei->last_phys = 0;

    for (u32 i = keep < EXT2_NDIR_BLOCKS ? keep : EXT2_NDIR_BLOCKS; i < EXT2_NDIR_BLOCKS; i++)
        free_branch(&run, &ei->data[i], 0, 0);

    u64 start = EXT2_NDIR_BLOCKS;

    for (int depth = 1; depth <= 3; depth++) {
        u64 span = 1ULL << (sb->blkbits - 2) * depth;

        if (keep < start + span)
            free_branch(&run, &ei->data[EXT2_IND_BLOCK + depth - 1], depth, keep > start ? keep - start : 0);

        start += span;
    }

    free_collected(&run);
    mutex_unlock(&ei->lock);
    mark_inode_dirty(inode);
}

// Inodes ----------------------------------------------------------------------

int ext2_setup_inode(struct inode* inode) {
    struct ext2_inode* ei = kzalloc(sizeof(*ei));
    if (!ei) return -ENOMEM;

    mutex_init(&ei->lock);
    inode->private_data = ei;
    inode->blocks = 0;

    if (S_ISREG(inode->mode)) {
        page_mapping_init(&ei->mapping, &generic_mapping_ops);
        ei->mapping.host = inode;
        inode->mapping = &ei->mapping;
    }

    return 0;
}

void ext2_set_operations(struct inode* inode) {
    if (S_ISREG(inode->mode)) {
        inode->i_op = &ext2_file_iops;
        inode->i_fop = &ext2_file_fops;
    } else if (S_ISDIR(inode->mode)) {
        inode->i_op = &ext2_dir_iops;
        inode->i_fop = &ext2_dir_fops;
    } else if (S_ISLNK(inode->mode)) {
        inode->i_op = &ext2_link_iops;
    } else {
        inode->i_op = &ext2_special_iops;
    }
}

void ext2_set_inode_flags(struct inode* inode) {
    static const struct {
        u32 ext2, vfs;
    } flags[] = {
        { EXT2_SYNC_FL, S_SYNC }, { EXT2_APPEND_FL, S_APPEND }, { EXT2_IMMUTABLE_FL, S_IMMUTABLE },
        { EXT2_NOATIME_FL, S_NOATIME },
    };

    inode->flags = 0;

    for (usize i = 0; i < sizeof(flags) / sizeof(flags[0]); i++) {
        if (EXT2_I(inode)->flags & flags[i].ext2)
            inode->flags |= flags[i].vfs;
    }
}

static int read_raw_inode(struct super_block* sb, u32 ino, struct buffer* b, struct ext2_raw_inode** out) {
    struct ext2_sb* sbi = EXT2_SB(sb);
    struct ext2_super* es = sbi->es;

    if ((ino != EXT2_ROOT_INO && ino < sbi->first_ino) || ino > es->inodes_count) {
        ext2_err(sb, "bad inode number %u", ino);
        return -EIO;
    }

    u32 offset = (ino - 1) % es->inodes_per_group * sbi->inode_size;
    u32 table = ext2_group(sb, (ino - 1) / es->inodes_per_group, NULL)->inode_table;
    int error = sb_bread(sb, table + (offset >> sb->blkbits), b);

    if (error) {
        ext2_err(sb, "cannot read inode %u", ino);
        return error;
    }

    *out = (struct ext2_raw_inode*)(b->data + offset % sb->blocksize);

    return 0;
}

static dev_t decode_old_dev(u32 dev) {
    return MKDEV(dev >> 8 & 0xFF, dev & 0xFF);
}

static dev_t decode_new_dev(u32 dev) {
    return MKDEV((dev & 0xFFF00) >> 8, (dev & 0xFF) | (dev >> 12 & 0xFFF00));
}

int ext2_iget(struct super_block* sb, u32 ino, struct inode** out) {
    struct ext2_raw_inode* raw;
    struct buffer b;

    *out = ilookup(sb, ino);

    if (*out) return 0;

    int error = read_raw_inode(sb, ino, &b, &raw);

    if (error) return error;

    // Deleted, but something still points to it
    if (!raw->links_count) {
        brelse(&b);
        return -ESTALE;
    }

    struct inode* inode = new_inode(sb, raw->mode);

    if (!inode || ext2_setup_inode(inode)) {
        brelse(&b);
        kfree(inode);
        return -ENOMEM;
    }

    struct ext2_inode* ei = EXT2_I(inode);

    inode->ino = ino;
    inode->uid = raw->uid | (u32)raw->uid_high << 16;
    inode->gid = raw->gid | (u32)raw->gid_high << 16;
    inode->nlink = raw->links_count;
    inode->size = raw->size;
    inode->atime = (i64)(i32)raw->atime * NSEC_PER_SEC;
    inode->mtime = (i64)(i32)raw->mtime * NSEC_PER_SEC;
    inode->ctime = (i64)(i32)raw->ctime * NSEC_PER_SEC;
    inode->blocks = raw->blocks;
    inode->generation = raw->generation;
    ei->flags = raw->flags;
    ei->file_acl = raw->file_acl;
    ei->group = (ino - 1) / EXT2_SB(sb)->es->inodes_per_group;
    memcpy(ei->data, raw->block, sizeof(ei->data));

    if (S_ISREG(inode->mode)) {
        inode->size |= (u64)raw->size_high << 32;
        inode->mapping->size = inode->size;
    } else if (S_ISCHR(inode->mode) || S_ISBLK(inode->mode)) {
        inode->rdev = ei->data[0] ? decode_old_dev(ei->data[0]) : decode_new_dev(ei->data[1]);
    }

    brelse(&b);

    bool bad = (S_ISREG(inode->mode) && inode->size > sb->max_bytes) ||
               (S_ISDIR(inode->mode) && (!inode->size || inode->size % sb->blocksize)) ||
               (S_ISLNK(inode->mode) && (!inode->size || inode->size > sb->blocksize));

    if (bad || !(inode->mode & S_IFMT)) {
        ext2_err(sb, "inode %u is damaged", ino);
        kfree(ei);
        kfree(inode);
        return -EIO;
    }

    ext2_set_inode_flags(inode);
    ext2_set_operations(inode);
    insert_inode_hash(inode, ino);
    *out = inode;

    return 0;
}

static u32 to_disk_time(i64 ns) {
    i64 seconds = ns / NSEC_PER_SEC - (ns % NSEC_PER_SEC < 0);

    return seconds > INT32_MAX ? INT32_MAX : seconds < INT32_MIN ? INT32_MIN : (i32)seconds;
}

static void store_inode(struct inode* inode, u32 dtime) {
    struct super_block* sb = inode->sb;
    struct ext2_inode* ei = EXT2_I(inode);
    struct ext2_super* es = EXT2_SB(sb)->es;
    struct ext2_raw_inode* raw;
    struct buffer b;

    if (read_raw_inode(sb, inode->ino, &b, &raw)) return;

    mutex_lock(&ei->lock);

    // What a file had here before is not of interest, and could be misunderstood
    if (raw->generation != inode->generation || !raw->links_count)
        memset(raw, 0, EXT2_SB(sb)->inode_size);

    raw->mode = inode->mode;
    raw->uid = inode->uid;
    raw->uid_high = inode->uid >> 16;
    raw->gid = inode->gid;
    raw->gid_high = inode->gid >> 16;
    raw->links_count = inode->nlink;
    raw->size = inode->size;
    raw->atime = to_disk_time(inode->atime);
    raw->mtime = to_disk_time(inode->mtime);
    raw->ctime = to_disk_time(inode->ctime);
    raw->dtime = dtime;
    raw->blocks = inode->blocks;
    raw->flags = ei->flags;
    raw->generation = inode->generation;
    raw->file_acl = ei->file_acl;

    if (S_ISREG(inode->mode)) {
        raw->size_high = inode->size >> 32;

        if (inode->size > INT32_MAX && !(es->feature_ro_compat & EXT2_FEATURE_RO_COMPAT_LARGE_FILE)) {
            es->feature_ro_compat |= EXT2_FEATURE_RO_COMPAT_LARGE_FILE;
            mark_buffer_dirty(sb, &EXT2_SB(sb)->super_buffer);
        }
    }

    if (S_ISCHR(inode->mode) || S_ISBLK(inode->mode)) {
        bool is_old = MAJOR(inode->rdev) < 256 && MINOR(inode->rdev) < 256;

        ei->data[0] = is_old ? encode_dev(inode->rdev) : 0;
        ei->data[1] = is_old ? 0 : encode_dev(inode->rdev);
    }

    memcpy(raw->block, ei->data, sizeof(ei->data));
    mutex_unlock(&ei->lock);
    mark_buffer_dirty(sb, &b);
    brelse(&b);
}

void ext2_write_inode(struct inode* inode) {
    store_inode(inode, 0);
}

// The block with extended attributes can belong to several files. They are not
// used here, but other systems may have written some.
static void release_attributes(struct inode* inode) {
    struct ext2_inode* ei = EXT2_I(inode);
    struct buffer b;

    if (!ei->file_acl) return;
    if (sb_bread(inode->sb, ei->file_acl, &b)) return;

    u32* header = (u32*)b.data;     // magic, users
    bool valid = header[0] == EXT2_XATTR_MAGIC;
    bool shared = header[1] > 1;

    if (valid && shared) {
        header[1]--;
        mark_buffer_dirty(inode->sb, &b);
    }

    brelse(&b);

    if (valid && !shared) {
        sb_forget(inode->sb, ei->file_acl, 1);
        ext2_free_blocks(inode->sb, ei->file_acl, 1);
    }

    ei->file_acl = 0;
}

void ext2_evict_inode(struct inode* inode) {
    if (!inode->nlink && !(inode->sb->flags & SB_RDONLY)) {
        ext2_trim(inode);
        release_attributes(inode);
        inode->size = 0;
        inode->blocks = 0;
        store_inode(inode, to_disk_time(ktime_get_real_ns()));
        ext2_free_inode(inode);
    }

    if (S_ISFIFO(inode->mode))
        pipe_free(inode);

    kfree(EXT2_I(inode));
}

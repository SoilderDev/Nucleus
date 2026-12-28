#include <nucleus/time/timer.h>
#include "ext4.h"

#define EXT4_XATTR_MAGIC 0xEA020000

// Blocks ----------------------------------------------------------------------

// Where the number of a block is stored: indexes into tables of numbers, the
// first of which is in the inode. Returns how many, or 0 if it is too far.
static int block_path(struct super_block* sb, u64 block, u32 path[4]) {
    u32 bits = sb->blkbits - 2;
    u64 per_table = 1ULL << bits;

    if (block < EXT4_NDIR_BLOCKS) {
        path[0] = block;
        return 1;
    }

    block -= EXT4_NDIR_BLOCKS;

    for (int depth = 1; depth <= 3; depth++) {
        if (block < 1ULL << bits * depth) {
            path[0] = EXT4_IND_BLOCK + depth - 1;

            for (int i = 1; i <= depth; i++)
                path[i] = block >> bits * (depth - i) & (per_table - 1);

            return depth + 1;
        }

        block -= 1ULL << bits * depth;
    }

    return 0;
}

static u64 choose_goal(struct inode* inode, u64 block, const u32* table, u32 index, u32 table_block) {
    struct ext4_inode* ei = EXT4_I(inode);

    if (ei->last_phys && block == ei->last_block + 1) return ei->last_phys + 1;

    // After the block before, or after the table
    for (u32 i = index; i-- > 0;) {
        if (table[i]) return table[i] + 1;
    }

    if (table_block) return table_block + 1;

    return ext4_group_start(inode->sb, ei->group);
}

void ext4_count_blocks(struct inode* inode, i64 count) {
    inode->blocks += count * (i64)(inode->sb->blocksize / SECTOR_SIZE);
}

int ext4_getblk(struct super_block* sb, u64 block, struct buffer* b) {
    int error = sb_bread(sb, block, b);

    if (!error)
        memset(b->data, 0, sb->blocksize);

    return error;
}

// Without extents, all numbers have 32 bits
static int new_blocks(struct inode* inode, u64 goal, u32* count, u32* first) {
    u64 found;
    int error = ext4_new_blocks(inode, goal, count, &found);

    if (error) return error;

    if (found + *count > UINT32_MAX) {
        ext4_free_blocks(inode->sb, found, *count);
        return -ENOSPC;
    }

    *first = found;

    return 0;
}

static int map_locked(struct inode* inode, u64 block, u32 max, bool create, struct block_map* map) {
    struct super_block* sb = inode->sb;
    struct ext4_inode* ei = EXT4_I(inode);
    u32 path[4];
    int depth = block_path(sb, block, path);
    u32* table = ei->data;
    u32 length = EXT4_NDIR_BLOCKS;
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

        if (next && !ext4_is_data(sb, next, 1)) {
            brelse(&b);
            ext4_err(sb, "inode %llu has a bad block %u", inode->ino, next);
            return -EIO;
        }

        struct buffer below = { 0 };

        if (!next) {
            u32 one = 1;

            error = new_blocks(inode, choose_goal(inode, block, table, path[level], table_block), &one, &next);

            if (!error) {
                error = ext4_getblk(sb, next, &below);

                if (error)
                    ext4_free_blocks(sb, next, 1);
            }

            if (!error) {
                table[path[level]] = next;
                ext4_count_blocks(inode, 1);

                ext4_dirty(sb, &below);

                if (b.page)
                    ext4_dirty(sb, &b);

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

        if (!ext4_is_data(sb, table[index], count)) {
            ext4_err(sb, "inode %llu has a bad block %u", inode->ino, table[index]);
            error = -EIO;
        }
    } else {
        while (count < limit && !table[index + count])
            count++;

        if (create) {
            u32 first;

            error = new_blocks(inode, choose_goal(inode, block, table, index, table_block), &count, &first);

            if (!error) {
                for (u32 i = 0; i < count; i++)
                    table[index + i] = first + i;

                ext4_count_blocks(inode, count);

                if (b.page)
                    ext4_dirty(sb, &b);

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

int ext4_map_blocks(struct inode* inode, u64 block, u32 max, bool create, struct block_map* map) {
    struct ext4_inode* ei = EXT4_I(inode);
    bool extents = ei->flags & EXT4_EXTENTS_FL;

    // A page of the file can be locked, so this must not wait for a commit
    if (create)
        ext4_start(inode->sb, false);

    mutex_lock(&ei->lock);

    int error = extents ? ext4_extents_map(inode, block, max, create, map) :
                map_locked(inode, block, max, create, map);

    if (create) {
        // They get there together: blocks that are behind the end would be an error
        if (!error && map->end > ei->disk_size)
            ei->disk_size = map->end;

        if (map->created && S_ISREG(inode->mode))
            ext4_order_data(inode);
    }

    mutex_unlock(&ei->lock);

    if (create) {
        // Even without a result, there may be a new table
        ext4_store_inode(inode);
        ext4_stop(inode->sb);
    }

    return error;
}

int ext4_bread(struct inode* inode, u64 block, bool create, struct buffer* b) {
    struct block_map map = { 0 };
    int error = ext4_map_blocks(inode, block, 1, create, &map);

    b->page = NULL;

    if (error) return error;

    if (!map.phys) {
        ext4_err(inode->sb, "directory %llu has a hole at block %llu", inode->ino, block);
        return -EIO;
    }

    return map.created ? ext4_getblk(inode->sb, map.phys, b) : sb_bread(inode->sb, map.phys, b);
}

void ext4_free_collected(struct ext4_free_run* run) {
    if (!run->count) return;

    if (run->metadata)
        ext4_forget(run->inode->sb, run->first, run->count);

    ext4_free_blocks(run->inode->sb, run->first, run->count);
    ext4_count_blocks(run->inode, -(i64)run->count);
    run->count = 0;
}

void ext4_free_range(struct ext4_free_run* run, u64 block, u32 count, bool metadata) {
    if (run->count && block == run->first + run->count && metadata == run->metadata &&
        run->count + count > run->count) {
        run->count += count;
        return;
    }

    ext4_free_collected(run);
    run->first = block;
    run->count = count;
    run->metadata = metadata;
}

// Frees what is below an entry of a table, except for the first `keep` blocks
static void free_branch(struct ext4_free_run* run, u32* entry, int depth, u64 keep) {
    struct super_block* sb = run->inode->sb;
    u32 block = *entry;

    if (!block) return;

    if (depth) {
        u64 below = 1ULL << (sb->blkbits - 2) * (depth - 1);
        struct buffer b;

        if (!ext4_is_data(sb, block, 1) || sb_bread(sb, block, &b)) {
            ext4_err(sb, "cannot read block %u of inode %llu", block, run->inode->ino);
            return;
        }

        u32* table = (u32*)b.data;

        for (u32 i = keep / below; i < sb->blocksize / sizeof(u32); i++)
            free_branch(run, &table[i], depth - 1, i == keep / below ? keep % below : 0);

        if (keep)
            ext4_dirty(sb, &b);

        brelse(&b);
    }

    if (keep) return;

    *entry = 0;
    ext4_free_range(run, block, 1, depth || !S_ISREG(run->inode->mode));
}

static bool has_blocks(struct inode* inode) {
    if (S_ISREG(inode->mode) || S_ISDIR(inode->mode)) return true;

    // Short targets of links are where the block numbers would be
    return S_ISLNK(inode->mode) && inode->size >= EXT4_FAST_SYMLINK;
}

static void trim_tables(struct ext4_free_run* run, u64 keep) {
    struct super_block* sb = run->inode->sb;
    struct ext4_inode* ei = EXT4_I(run->inode);
    u64 start = EXT4_NDIR_BLOCKS;

    for (u32 i = keep < EXT4_NDIR_BLOCKS ? keep : EXT4_NDIR_BLOCKS; i < EXT4_NDIR_BLOCKS; i++)
        free_branch(run, &ei->data[i], 0, 0);

    for (int depth = 1; depth <= 3; depth++) {
        u64 span = 1ULL << (sb->blkbits - 2) * depth;

        if (keep < start + span)
            free_branch(run, &ei->data[EXT4_IND_BLOCK + depth - 1], depth, keep > start ? keep - start : 0);

        start += span;
    }
}

void ext4_trim(struct inode* inode) {
    struct super_block* sb = inode->sb;
    struct ext4_inode* ei = EXT4_I(inode);
    struct ext4_free_run run = { .inode = inode };
    u64 keep = inode->nlink ? (inode->size + sb->blocksize - 1) >> sb->blkbits : 0;

    if (!has_blocks(inode)) return;

    ext4_start(sb, !(inode->state & I_FREEING));
    mutex_lock(&ei->lock);
    ei->last_phys = 0;

    if (ei->flags & EXT4_EXTENTS_FL)
        ext4_extents_trim(&run, keep);
    else
        trim_tables(&run, keep);

    ext4_free_collected(&run);
    ei->disk_size = inode->size;
    mutex_unlock(&ei->lock);
    ext4_store_inode(inode);
    ext4_stop(sb);
}

// Inodes ----------------------------------------------------------------------

int ext4_setup_inode(struct inode* inode) {
    struct ext4_inode* ei = kzalloc(sizeof(*ei));
    if (!ei) return -ENOMEM;

    mutex_init(&ei->lock);
    INIT_LIST_HEAD(&ei->orphan);
    ei->inode = inode;
    inode->private_data = ei;
    inode->blocks = 0;

    if (S_ISREG(inode->mode)) {
        page_mapping_init(&ei->mapping, &generic_mapping_ops);
        ei->mapping.host = inode;
        inode->mapping = &ei->mapping;
    }

    return 0;
}

void ext4_set_operations(struct inode* inode) {
    if (S_ISREG(inode->mode)) {
        inode->i_op = &ext4_file_iops;
        inode->i_fop = &ext4_file_fops;
    } else if (S_ISDIR(inode->mode)) {
        inode->i_op = &ext4_dir_iops;
        inode->i_fop = &ext4_dir_fops;
    } else if (S_ISLNK(inode->mode)) {
        inode->i_op = &ext4_link_iops;
    } else {
        inode->i_op = &ext4_special_iops;
    }
}

void ext4_set_inode_flags(struct inode* inode) {
    static const struct {
        u32 ext4, vfs;
    } flags[] = {
        { EXT4_SYNC_FL, S_SYNC }, { EXT4_APPEND_FL, S_APPEND }, { EXT4_IMMUTABLE_FL, S_IMMUTABLE },
        { EXT4_NOATIME_FL, S_NOATIME },
    };

    inode->flags = 0;

    for (usize i = 0; i < sizeof(flags) / sizeof(flags[0]); i++) {
        if (EXT4_I(inode)->flags & flags[i].ext4)
            inode->flags |= flags[i].vfs;
    }
}

static int read_raw_inode(struct super_block* sb, u32 ino, bool special, struct buffer* b,
                          struct ext4_raw_inode** out) {
    struct ext4_sb* sbi = EXT4_SB(sb);
    struct ext4_super* es = sbi->es;

    if (!ino || (ino != EXT4_ROOT_INO && ino < sbi->first_ino && !special) || ino > es->inodes_count) {
        ext4_err(sb, "bad inode number %u", ino);
        return -EIO;
    }

    u32 offset = (ino - 1) % es->inodes_per_group * sbi->inode_size;
    u64 table = ext4_inode_table(sb, ext4_group(sb, (ino - 1) / es->inodes_per_group, NULL));
    int error = sb_bread(sb, table + (offset >> sb->blkbits), b);

    if (error) {
        ext4_err(sb, "cannot read inode %u", ino);
        return error;
    }

    *out = (struct ext4_raw_inode*)(b->data + offset % sb->blocksize);

    return 0;
}

// Whether a field behind the first 128 bytes is there
#define HAS_FIELD(sb, raw, field)                                                       \
    (EXT4_SB(sb)->inode_size > OLD_INODE_SIZE && OLD_INODE_SIZE + (raw)->extra_isize >= \
     __builtin_offsetof(struct ext4_raw_inode, field) + sizeof((raw)->field))

static i64 decode_time(u32 seconds, u32 extra) {
    return ((i64)(i32)seconds + ((i64)(extra & 3) << 32)) * NSEC_PER_SEC + (extra >> 2);
}

static i64 whole_seconds(i64 ns) {
    return ns / NSEC_PER_SEC - (ns % NSEC_PER_SEC < 0);
}

// With `extra`, there are more bits for the rest
static u32 encode_time(i64 ns, bool extra) {
    i64 seconds = whole_seconds(ns);

    return extra ? seconds : seconds > INT32_MAX ? INT32_MAX : seconds < INT32_MIN ? INT32_MIN : seconds;
}

static u32 encode_extra(i64 ns) {
    i64 seconds = whole_seconds(ns);

    return ((seconds - (i32)seconds) >> 32 & 3) | (u32)(ns - seconds * NSEC_PER_SEC) << 2;
}

static dev_t decode_old_dev(u32 dev) {
    return MKDEV(dev >> 8 & 0xFF, dev & 0xFF);
}

static dev_t decode_new_dev(u32 dev) {
    return MKDEV((dev & 0xFFF00) >> 8, (dev & 0xFF) | (dev >> 12 & 0xFFF00));
}

int ext4_iget(struct super_block* sb, u32 ino, bool special, bool deleted, struct inode** out) {
    struct ext4_raw_inode* raw;
    struct buffer b;

    *out = ilookup(sb, ino);

    if (*out) return 0;

    int error = read_raw_inode(sb, ino, special, &b, &raw);

    if (error) return error;

    // Deleted, but something still points to it
    if (!raw->links_count && !deleted) {
        brelse(&b);
        return -ESTALE;
    }

    struct inode* inode = new_inode(sb, raw->mode);

    if (!inode || ext4_setup_inode(inode)) {
        brelse(&b);
        kfree(inode);
        return -ENOMEM;
    }

    struct ext4_inode* ei = EXT4_I(inode);

    inode->ino = ino;
    inode->uid = raw->uid | (u32)raw->uid_high << 16;
    inode->gid = raw->gid | (u32)raw->gid_high << 16;
    inode->nlink = raw->links_count;
    inode->size = raw->size;
    inode->atime = decode_time(raw->atime, HAS_FIELD(sb, raw, atime_extra) ? raw->atime_extra : 0);
    inode->mtime = decode_time(raw->mtime, HAS_FIELD(sb, raw, mtime_extra) ? raw->mtime_extra : 0);
    inode->ctime = decode_time(raw->ctime, HAS_FIELD(sb, raw, ctime_extra) ? raw->ctime_extra : 0);
    inode->blocks = raw->blocks;

    if (ext4_has_ro(sb, RO_COMPAT_HUGE_FILE)) {
        inode->blocks |= (u64)raw->blocks_high << 32;

        if (raw->flags & EXT4_HUGE_FILE_FL)
            inode->blocks <<= sb->blkbits - SECTOR_SHIFT;
    }

    inode->generation = raw->generation;
    ei->flags = raw->flags;
    ei->dtime = raw->dtime;
    ei->file_acl = raw->file_acl | (ext4_has(sb, INCOMPAT_64BIT) ? (u64)raw->file_acl_high << 32 : 0);
    ei->group = (ino - 1) / EXT4_SB(sb)->es->inodes_per_group;
    memcpy(ei->data, raw->block, sizeof(ei->data));

    if (S_ISREG(inode->mode)) {
        inode->size |= (u64)raw->size_high << 32;
        inode->mapping->size = inode->size;
        ei->disk_size = inode->size;
    } else if (S_ISCHR(inode->mode) || S_ISBLK(inode->mode)) {
        inode->rdev = ei->data[0] ? decode_old_dev(ei->data[0]) : decode_new_dev(ei->data[1]);
    }

    ext4_init_inode_seed(inode);

    bool wrong_sum = !ext4_check_raw_inode(inode, raw);

    brelse(&b);

    bool bad = wrong_sum || (S_ISREG(inode->mode) && inode->size > sb->max_bytes) ||
               (S_ISDIR(inode->mode) && inode->nlink && (!inode->size || inode->size % sb->blocksize)) ||
               (S_ISLNK(inode->mode) && inode->nlink && (!inode->size || inode->size > sb->blocksize));

    if (bad || !(inode->mode & S_IFMT)) {
        ext4_err(sb, "inode %u is damaged%s", ino, wrong_sum ? ": wrong checksum" : "");
        kfree(ei);
        kfree(inode);
        return -EIO;
    }

    ext4_set_inode_flags(inode);
    ext4_set_operations(inode);
    insert_inode_hash(inode, ino);
    *out = inode;

    return 0;
}

static void store_blocks(struct inode* inode, struct ext4_raw_inode* raw) {
    struct super_block* sb = inode->sb;
    struct ext4_inode* ei = EXT4_I(inode);
    u64 blocks = inode->blocks;

    ei->flags &= ~EXT4_HUGE_FILE_FL;

    if (ext4_has_ro(sb, RO_COMPAT_HUGE_FILE)) {
        if (blocks >> 48) {
            ei->flags |= EXT4_HUGE_FILE_FL;
            blocks >>= sb->blkbits - SECTOR_SHIFT;
        }

        raw->blocks_high = blocks >> 32;
    }

    raw->blocks = blocks;
}

#define STORE_TIME(sb, raw, field, ns) do {                     \
    bool extra_ = HAS_FIELD(sb, raw, field##_extra);            \
    (raw)->field = encode_time(ns, extra_);                     \
    if (extra_) (raw)->field##_extra = encode_extra(ns);        \
} while (0)

static void store_times(struct inode* inode, struct ext4_raw_inode* raw) {
    i64 created = EXT4_I(inode)->crtime;

    STORE_TIME(inode->sb, raw, atime, inode->atime);
    STORE_TIME(inode->sb, raw, mtime, inode->mtime);
    STORE_TIME(inode->sb, raw, ctime, inode->ctime);

    if (created && HAS_FIELD(inode->sb, raw, crtime_extra))
        STORE_TIME(inode->sb, raw, crtime, created);
}

// The size of a file that grows is only known here when its contents are in memory
static void store_size(struct inode* inode, struct ext4_raw_inode* raw) {
    struct super_block* sb = inode->sb;
    struct ext4_sb* sbi = EXT4_SB(sb);
    struct ext4_inode* ei = EXT4_I(inode);
    u64 size = inode->size;

    if (S_ISREG(inode->mode)) {
        size = __atomic_load_n(&inode->mapping->size, __ATOMIC_ACQUIRE);

        // It is being cut off. trim() stores the new size together with that.
        if (size < ei->disk_size)
            size = ei->disk_size;

        ei->disk_size = size;

        if (size > INT32_MAX && sbi->es->rev_level && !ext4_has_ro(sb, RO_COMPAT_LARGE_FILE)) {
            mutex_lock(&sbi->lock);
            sbi->es->feature_ro_compat |= RO_COMPAT_LARGE_FILE;
            ext4_dirty_super(sb);
            mutex_unlock(&sbi->lock);
        }
    }

    raw->size = size;

    if (S_ISREG(inode->mode) || S_ISDIR(inode->mode))
        raw->size_high = size >> 32;
}

void ext4_store_inode(struct inode* inode) {
    struct super_block* sb = inode->sb;
    struct ext4_sb* sbi = EXT4_SB(sb);
    struct ext4_inode* ei = EXT4_I(inode);
    struct ext4_raw_inode* raw;
    struct buffer b;

    if (read_raw_inode(sb, inode->ino, true, &b, &raw)) return;

    mutex_lock(&ei->lock);

    // What a file had here before is not of interest, and could be misunderstood
    if (ei->fresh) {
        memset(raw, 0, sbi->inode_size);
        ei->fresh = false;

        if (sbi->inode_size > OLD_INODE_SIZE)
            raw->extra_isize = sizeof(*raw) - OLD_INODE_SIZE;
    }

    if (S_ISCHR(inode->mode) || S_ISBLK(inode->mode)) {
        bool is_old = MAJOR(inode->rdev) < 256 && MINOR(inode->rdev) < 256;

        ei->data[0] = is_old ? encode_dev(inode->rdev) : 0;
        ei->data[1] = is_old ? 0 : encode_dev(inode->rdev);
    }

    // Of an orphan, this is the next one
    if (list_empty(&ei->orphan))
        raw->dtime = inode->nlink ? 0 : encode_time(ktime_get_real_ns(), false);

    raw->mode = inode->mode;
    raw->uid = inode->uid;
    raw->uid_high = inode->uid >> 16;
    raw->gid = inode->gid;
    raw->gid_high = inode->gid >> 16;
    raw->links_count = inode->nlink;
    raw->generation = inode->generation;
    raw->file_acl = ei->file_acl;

    if (ext4_has(sb, INCOMPAT_64BIT))
        raw->file_acl_high = ei->file_acl >> 32;

    store_size(inode, raw);
    store_times(inode, raw);
    store_blocks(inode, raw);
    raw->flags = ei->flags;
    memcpy(raw->block, ei->data, sizeof(ei->data));
    ext4_sum_raw_inode(inode, raw);
    mutex_unlock(&ei->lock);
    ext4_dirty(sb, &b);
    brelse(&b);
}

void ext4_set_dtime(struct inode* inode, u32 value) {
    struct ext4_raw_inode* raw;
    struct buffer b;

    if (read_raw_inode(inode->sb, inode->ino, false, &b, &raw)) return;

    mutex_lock(&EXT4_I(inode)->lock);
    raw->dtime = value;
    ext4_sum_raw_inode(inode, raw);
    mutex_unlock(&EXT4_I(inode)->lock);
    ext4_dirty(inode->sb, &b);
    brelse(&b);
}

void ext4_write_inode(struct inode* inode) {
    // Whoever commits may wait for an inode that is being freed
    ext4_start(inode->sb, !(inode->state & I_FREEING));
    ext4_store_inode(inode);
    ext4_stop(inode->sb);
}

int ext4_fsync(struct file* file) {
    struct inode* inode = file->inode;
    struct super_block* sb = inode->sb;

    if (!EXT4_SB(sb)->journal) return generic_file_fsync(file);

    int error = inode->mapping ? filemap_fsync(file, inode->mapping) : 0;

    write_inode_now(inode);

    int commit = ext4_commit(sb);
    // There may have been nothing to commit, but contents that are in the cache of the disk
    int flush = blkdev_issue_flush(sb->bdev);

    return error ? error : commit ? commit : flush;
}

// The block with extended attributes can belong to several files. They are not
// used here, but other systems may have written some.
static void release_attributes(struct inode* inode) {
    struct ext4_inode* ei = EXT4_I(inode);
    struct buffer b;

    if (!ei->file_acl) return;
    if (!ext4_is_data(inode->sb, ei->file_acl, 1) || sb_bread(inode->sb, ei->file_acl, &b)) return;

    u32* header = (u32*)b.data;     // magic, users
    bool valid = header[0] == EXT4_XATTR_MAGIC;
    bool shared = header[1] > 1;

    if (valid && shared) {
        header[1]--;
        ext4_dirty_xattrs(inode->sb, &b);
    }

    brelse(&b);

    if (valid && !shared) {
        ext4_forget(inode->sb, ei->file_acl, 1);
        ext4_free_blocks(inode->sb, ei->file_acl, 1);
    }

    ei->file_acl = 0;
}

void ext4_evict_inode(struct inode* inode) {
    struct super_block* sb = inode->sb;

    // All in one transaction, so that nothing is lost if it is interrupted
    if (!inode->nlink && !(sb->flags & SB_RDONLY)) {
        ext4_start(sb, false);
        ext4_trim(inode);
        release_attributes(inode);
        ext4_orphan_remove(inode);
        inode->size = 0;
        inode->blocks = 0;
        EXT4_I(inode)->disk_size = 0;

        if (inode->mapping)
            inode->mapping->size = 0;

        ext4_store_inode(inode);
        ext4_free_inode(inode);
        ext4_stop(sb);
    }

    // After an error, it is not taken off the disk any more
    if (!list_empty(&EXT4_I(inode)->orphan)) {
        mutex_lock(&EXT4_SB(sb)->orphan_lock);
        list_del(&EXT4_I(inode)->orphan);
        mutex_unlock(&EXT4_SB(sb)->orphan_lock);
    }

    if (S_ISFIFO(inode->mode))
        pipe_free(inode);

    kfree(EXT4_I(inode));
}

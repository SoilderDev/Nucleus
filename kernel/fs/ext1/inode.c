#include <nucleus/time/timer.h>
#include "ext1.h"

#define PER_TABLE (EXT1_BLOCK_SIZE / sizeof(u32))
#define TABLE_BITS 8

// Blocks ----------------------------------------------------------------------

// Where the number of a block is stored: indexes into tables of numbers, the first of
// which is in the inode. Returns how many, or 0 if it is too far.
static int block_path(u64 block, u32 path[4]) {
    if (block < EXT1_NDIR_BLOCKS) {
        path[0] = block;
        return 1;
    }

    block -= EXT1_NDIR_BLOCKS;

    for (int depth = 1; depth <= 3; depth++) {
        if (block < 1ULL << TABLE_BITS * depth) {
            path[0] = EXT1_NDIR_BLOCKS + depth - 1;

            for (int i = 1; i <= depth; i++)
                path[i] = block >> TABLE_BITS * (depth - i) & (PER_TABLE - 1);

            return depth + 1;
        }

        block -= 1ULL << TABLE_BITS * depth;
    }

    return 0;
}

static bool is_bad(struct inode* inode, u32 block) {
    struct ext1_super* es = EXT1_SB(inode->sb)->es;

    if (block >= es->first_data_block && block < es->blocks) return false;

    ext1_error(inode->sb, "inode %llu has the bad block %u", inode->ino, block);

    return true;
}

static int add_block(struct inode* inode, u32* entry, struct buffer* table) {
    int error = ext1_new_block(inode->sb, entry);

    if (error) return error;

    if (table->page)
        mark_buffer_dirty(inode->sb, table);

    inode->blocks += EXT1_BLOCK_SIZE / SECTOR_SIZE;
    mark_inode_dirty(inode);

    return 0;
}

static int map_locked(struct inode* inode, u64 block, u32 max, bool create, struct block_map* map) {
    struct super_block* sb = inode->sb;
    u32 path[4], length = EXT1_NDIR_BLOCKS;
    int depth = block_path(block, path);
    u32* table = EXT1_I(inode)->data;
    struct buffer b = { 0 };
    int error = 0;

    if (!depth) return -EFBIG;

    for (int level = 0; level < depth - 1; level++) {
        u32* next = &table[path[level]];
        struct buffer below;
        bool created = false;

        if (!*next && !create) {
            // Nothing in the whole rest of this table
            u32 rest = PER_TABLE - path[depth - 1];

            brelse(&b);
            map->phys = 0;
            map->count = rest < max ? rest : max;
            return 0;
        }

        if (!*next) {
            error = add_block(inode, next, &b);
            created = true;
        } else if (is_bad(inode, *next)) {
            error = -EIO;
        }

        if (!error)
            error = created ? sb_getblk(sb, *next, &below) : sb_bread(sb, *next, &below);

        if (!error && created)
            mark_buffer_dirty(sb, &below);

        brelse(&b);

        if (error) return error;

        b = below;
        table = (u32*)b.data;
        length = PER_TABLE;
    }

    u32* first = &table[path[depth - 1]];
    u32 limit = length - path[depth - 1] < max ? length - path[depth - 1] : max;

    map->count = 1;

    if (!*first && create) {
        // They come from the list one by one
        error = add_block(inode, first, &b);
        map->created = true;
    } else if (*first) {
        if (is_bad(inode, *first))
            error = -EIO;

        while (map->count < limit && first[map->count] == *first + map->count)
            map->count++;
    } else {
        while (map->count < limit && !first[map->count])
            map->count++;
    }

    map->phys = *first;
    brelse(&b);

    return error;
}

int ext1_map_blocks(struct inode* inode, u64 block, u32 max, bool create, struct block_map* map) {
    struct ext1_inode* ei = EXT1_I(inode);

    mutex_lock(&ei->lock);
    int error = map_locked(inode, block, max, create, map);
    mutex_unlock(&ei->lock);

    return error;
}

int ext1_bread(struct inode* inode, u64 block, bool create, struct buffer* b) {
    struct block_map map = { 0 };
    int error = ext1_map_blocks(inode, block, 1, create, &map);

    b->page = NULL;

    if (error) return error;

    if (!map.phys) {
        ext1_error(inode->sb, "inode %llu has a hole at block %llu", inode->ino, block);
        return -EIO;
    }

    return map.created ? sb_getblk(inode->sb, map.phys, b) : sb_bread(inode->sb, map.phys, b);
}

// Frees what is below an entry of a table, except for the first `keep` blocks
static void free_branch(struct inode* inode, u32* entry, int depth, u64 keep) {
    struct super_block* sb = inode->sb;
    struct buffer b;

    if (!*entry || is_bad(inode, *entry)) return;

    if (depth) {
        u64 below = 1ULL << TABLE_BITS * (depth - 1);

        if (sb_bread(sb, *entry, &b)) return;

        // From the end, so that the first ones are used again first
        for (u32 i = PER_TABLE; i-- > keep / below;)
            free_branch(inode, (u32*)b.data + i, depth - 1, i == keep / below ? keep % below : 0);

        if (keep)
            mark_buffer_dirty(sb, &b);

        brelse(&b);
    }

    if (keep) return;

    ext1_free_block(sb, *entry);
    inode->blocks -= EXT1_BLOCK_SIZE / SECTOR_SIZE;
    *entry = 0;
}

static bool has_blocks(struct inode* inode) {
    return S_ISREG(inode->mode) || S_ISDIR(inode->mode) || S_ISLNK(inode->mode);
}

void ext1_trim(struct inode* inode) {
    struct ext1_inode* ei = EXT1_I(inode);
    u64 keep = inode->nlink ? (inode->size + EXT1_BLOCK_SIZE - 1) / EXT1_BLOCK_SIZE : 0;
    u64 starts[] = { EXT1_NDIR_BLOCKS, EXT1_NDIR_BLOCKS + 256, EXT1_NDIR_BLOCKS + 256 + 65536 };

    if (!has_blocks(inode)) return;

    mutex_lock(&ei->lock);

    for (int depth = 3; depth; depth--) {
        u64 start = starts[depth - 1];

        if (keep < start + (1ULL << TABLE_BITS * depth))
            free_branch(inode, &ei->data[EXT1_NDIR_BLOCKS + depth - 1], depth, keep > start ? keep - start : 0);
    }

    for (u32 i = EXT1_NDIR_BLOCKS; i-- > keep;)
        free_branch(inode, &ei->data[i], 0, 0);

    mutex_unlock(&ei->lock);
    mark_inode_dirty(inode);
}

// The disk does not say how many there are
static u64 count_blocks(struct super_block* sb, u32 block, int depth) {
    u64 count = 1;
    struct buffer b;

    if (!block) return 0;
    if (!depth || block >= EXT1_SB(sb)->es->blocks || sb_bread(sb, block, &b)) return 1;

    for (u32 i = 0; i < PER_TABLE; i++)
        count += count_blocks(sb, ((u32*)b.data)[i], depth - 1);

    brelse(&b);

    return count;
}

// Inodes ----------------------------------------------------------------------

static int setup_inode(struct inode* inode) {
    struct ext1_inode* ei = kzalloc(sizeof(*ei));

    if (!ei) return -ENOMEM;

    mutex_init(&ei->lock);
    inode->private_data = ei;
    inode->blocks = 0;

    if (S_ISREG(inode->mode)) {
        page_mapping_init(&ei->mapping, &generic_mapping_ops);
        ei->mapping.host = inode;
        inode->mapping = &ei->mapping;
        inode->i_op = &ext1_file_iops;
        inode->i_fop = &generic_file_fops;
    } else if (S_ISDIR(inode->mode)) {
        inode->i_op = &ext1_dir_iops;
        inode->i_fop = &ext1_dir_fops;
    } else {
        inode->i_op = S_ISLNK(inode->mode) ? &ext1_link_iops : &ext1_special_iops;
    }

    return 0;
}

int ext1_iget(struct super_block* sb, u32 ino, struct inode** out) {
    struct ext1_raw_inode raw;
    struct buffer b;
    void* found;

    *out = ilookup(sb, ino);

    if (*out) return 0;

    int error = ext1_raw_inode(sb, ino, &b, &found);

    if (error) return error;

    memcpy(&raw, found, sizeof(raw));
    brelse(&b);

    if (!raw.nlinks || !(raw.mode & S_IFMT) || (S_ISDIR(raw.mode) && !raw.size) || raw.size > sb->max_bytes) {
        ext1_error(sb, "inode %u is damaged", ino);
        return -EIO;
    }

    struct inode* inode = new_inode(sb, raw.mode);

    if (!inode || setup_inode(inode)) {
        kfree(inode);
        return -ENOMEM;
    }

    struct ext1_inode* ei = EXT1_I(inode);

    inode->ino = ino;
    inode->uid = raw.uid;
    inode->gid = raw.gid;
    inode->nlink = raw.nlinks;
    inode->size = raw.size;
    inode->atime = inode->mtime = inode->ctime = (i64)raw.time * NSEC_PER_SEC;
    memcpy(ei->data, raw.blocks, sizeof(ei->data));

    if (S_ISCHR(inode->mode) || S_ISBLK(inode->mode))
        inode->rdev = MKDEV(ei->data[0] >> 8 & 0xFF, ei->data[0] & 0xFF);

    if (has_blocks(inode)) {
        u64 blocks = 0;

        for (int i = 0; i < 12; i++)
            blocks += count_blocks(sb, ei->data[i], i < EXT1_NDIR_BLOCKS ? 0 : i - EXT1_NDIR_BLOCKS + 1);

        inode->blocks = blocks * (EXT1_BLOCK_SIZE / SECTOR_SIZE);
    }

    if (inode->mapping)
        inode->mapping->size = inode->size;

    insert_inode_hash(inode, ino);
    *out = inode;

    return 0;
}

int ext1_new_inode(struct inode* dir, mode_t mode, struct inode** out) {
    struct super_block* sb = dir->sb;
    struct inode* inode = new_inode(sb, mode);
    u32 ino;

    if (!inode || setup_inode(inode)) {
        kfree(inode);
        return -ENOMEM;
    }

    int error = ext1_new_number(sb, &ino);

    if (error) {
        kfree(inode->private_data);
        kfree(inode);
        return error;
    }

    inode->ino = ino;
    inode->nlink = 1;
    inode_init_owner(inode, dir);
    insert_inode_hash(inode, ino);
    mark_inode_dirty(inode);
    *out = inode;

    return 0;
}

void ext1_write_inode(struct inode* inode) {
    struct ext1_inode* ei = EXT1_I(inode);
    struct ext1_raw_inode* raw;
    struct buffer b;

    if (ext1_raw_inode(inode->sb, inode->ino, &b, (void**)&raw)) return;

    mutex_lock(&ei->lock);

    if (S_ISCHR(inode->mode) || S_ISBLK(inode->mode))
        ei->data[0] = MAJOR(inode->rdev) << 8 | MINOR(inode->rdev);

    raw->mode = inode->mode;
    raw->uid = inode->uid > 0xFFFF ? 0xFFFE : inode->uid;
    raw->gid = inode->gid > 0xFFFF ? 0xFFFE : inode->gid;
    raw->nlinks = inode->nlink;
    raw->size = inode->size;
    // There is only room for one of them
    raw->time = inode->mtime < 0 ? 0 : inode->mtime / NSEC_PER_SEC;
    memcpy(raw->blocks, ei->data, sizeof(ei->data));
    mutex_unlock(&ei->lock);
    mark_buffer_dirty(inode->sb, &b);
    brelse(&b);
}

void ext1_evict_inode(struct inode* inode) {
    struct super_block* sb = inode->sb;
    struct ext1_raw_inode* raw;
    struct buffer b;

    if (!inode->nlink && !(sb->flags & SB_RDONLY)) {
        ext1_trim(inode);

        if (!ext1_raw_inode(sb, inode->ino, &b, (void**)&raw)) {
            memset(raw, 0, sizeof(*raw));
            mark_buffer_dirty(sb, &b);
            brelse(&b);
            ext1_free_number(sb, inode->ino);
        }
    }

    if (S_ISFIFO(inode->mode))
        pipe_free(inode);

    kfree(EXT1_I(inode));
}

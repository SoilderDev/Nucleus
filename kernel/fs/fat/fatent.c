#include "fat.h"

// The table has a number for each cluster: the next one of the same file, 0 for a
// free one, or a value for the last one.

// Keeps the sector that was read last, for going through many entries
struct cursor {
    struct super_block* sb;
    struct buffer b;
};

static u32 last_value(struct fat_sb* sbi) {
    return sbi->bits == 12 ? 0xFFF : sbi->bits == 16 ? 0xFFFF : 0x0FFFFFFF;
}

static int read_bytes(struct cursor* c, u32 copy, u64 offset, u8* out, u32 count) {
    struct fat_sb* sbi = FAT_SB(c->sb);

    for (u32 i = 0; i < count; i++, offset++) {
        u64 sector = sbi->fat_start + (u64)copy * sbi->fat_length + (offset >> c->sb->blkbits);

        if (!c->b.page || c->b.block != sector) {
            brelse(&c->b);

            int error = sb_bread(c->sb, sector, &c->b);
            if (error) return error;
        }

        out[i] = c->b.data[offset % c->sb->blocksize];
    }

    return 0;
}

static u64 entry_offset(struct fat_sb* sbi, u32 cluster) {
    return sbi->bits == 12 ? cluster + cluster / 2 : (u64)cluster * (sbi->bits / 8);
}

static int read_entry(struct cursor* c, u32 cluster, u32* out) {
    struct fat_sb* sbi = FAT_SB(c->sb);
    u32 value = 0;

    if (cluster < FAT_START || cluster >= sbi->max_cluster) {
        fat_error(c->sb, "bad cluster %u", cluster);
        return -EIO;
    }

    int error = read_bytes(c, 0, entry_offset(sbi, cluster), (u8*)&value, sbi->bits == 32 ? 4 : 2);

    if (error) return error;

    if (sbi->bits == 12)
        value = cluster & 1 ? value >> 4 : value & 0xFFF;
    else if (sbi->bits == 32)
        value &= 0x0FFFFFFF;

    if (value > last_value(sbi) - 8)
        value = FAT_EOF;
    else if (value == last_value(sbi) - 8)
        value = FAT_BAD;

    *out = value;

    return 0;
}

// Changes all copies of the table
static int write_entry(struct cursor* c, u32 cluster, u32 value) {
    struct super_block* sb = c->sb;
    struct fat_sb* sbi = FAT_SB(sb);
    u64 offset = entry_offset(sbi, cluster);
    u32 bytes = sbi->bits == 32 ? 4 : 2;
    u32 old = 0;

    if (value == FAT_EOF)
        value = last_value(sbi);

    int error = read_bytes(c, 0, offset, (u8*)&old, bytes);

    if (error) return error;

    if (sbi->bits == 12)
        value = cluster & 1 ? (old & 0xF) | value << 4 : (old & 0xF000) | value;
    else if (sbi->bits == 32)
        value |= old & 0xF0000000;

    for (u32 copy = 0; copy < sbi->fats; copy++) {
        for (u32 i = 0; i < bytes; i++) {
            u64 at = offset + i;
            u64 sector = sbi->fat_start + (u64)copy * sbi->fat_length + (at >> sb->blkbits);

            if (!c->b.page || c->b.block != sector) {
                brelse(&c->b);
                error = sb_bread(sb, sector, &c->b);

                if (error) return error;
            }

            c->b.data[at % sb->blocksize] = value >> i * 8;
            mark_buffer_dirty(sb, &c->b);
        }
    }

    return 0;
}

// The number can be wrong as long as it was not counted
static void change_free(struct fat_sb* sbi, i64 count) {
    if (sbi->free_clusters == UINT32_MAX) return;

    i64 now = (i64)sbi->free_clusters + count;
    i64 most = sbi->max_cluster - FAT_START;

    sbi->free_clusters = now < 0 ? 0 : now > most ? most : now;
}

int fat_count_free(struct super_block* sb) {
    struct fat_sb* sbi = FAT_SB(sb);
    struct cursor c = { .sb = sb };
    u32 count = 0;
    int error = 0;

    mutex_lock(&sbi->lock);

    for (u32 cluster = FAT_START; !sbi->free_known && !error && cluster < sbi->max_cluster; cluster++) {
        u32 value;

        error = read_entry(&c, cluster, &value);

        if (!error && !value)
            count++;
    }

    brelse(&c.b);

    if (!error && !sbi->free_known) {
        sbi->free_clusters = count;
        sbi->free_known = true;
    }

    mutex_unlock(&sbi->lock);

    return error;
}

// Files ---------------------------------------------------------------------------

void fat_forget_runs(struct inode* inode) {
    struct fat_inode* fi = FAT_I(inode);

    fi->run_count = 0;
    fi->complete = !fi->start;
}

static u32 known_clusters(struct fat_inode* fi) {
    struct fat_run* last = &fi->runs[fi->run_count - 1];

    return fi->run_count ? last->index + last->count : 0;
}

static int remember(struct fat_inode* fi, u32 cluster, u32 count) {
    struct fat_run* last = fi->run_count ? &fi->runs[fi->run_count - 1] : NULL;

    if (last && last->cluster + last->count == cluster) {
        last->count += count;
        return 0;
    }

    if (fi->run_count == fi->run_room) {
        u32 room = fi->run_room ? fi->run_room * 2 : 4;
        struct fat_run* runs = krealloc(fi->runs, room * sizeof(*runs));

        if (!runs) return -ENOMEM;

        fi->runs = runs;
        fi->run_room = room;
    }

    fi->runs[fi->run_count] = (struct fat_run) { known_clusters(fi), cluster, count };
    fi->run_count++;

    return 0;
}

// Follows the chain until cluster number `index` of the file is known, or the end
static int follow_chain(struct inode* inode, u32 index) {
    struct super_block* sb = inode->sb;
    struct fat_sb* sbi = FAT_SB(sb);
    struct fat_inode* fi = FAT_I(inode);
    struct cursor c = { .sb = sb };
    int error = 0;

    if (!fi->run_count && !fi->complete) {
        if (fi->start < FAT_START || fi->start >= sbi->max_cluster) {
            fat_error(sb, "a file starts at the bad cluster %u", fi->start);
            return -EIO;
        }

        error = remember(fi, fi->start, 1);
    }

    while (!error && !fi->complete && known_clusters(fi) <= index) {
        struct fat_run* last = &fi->runs[fi->run_count - 1];
        u32 next;

        error = read_entry(&c, last->cluster + last->count - 1, &next);

        if (error) break;

        if (next == FAT_EOF) {
            fi->complete = true;
        } else if (next < FAT_START || next >= sbi->max_cluster || known_clusters(fi) >= sbi->max_cluster) {
            fat_error(sb, "a file has the bad cluster %u or a loop", next);
            error = -EIO;
        } else {
            error = remember(fi, next, 1);
        }
    }

    brelse(&c.b);

    return error;
}

static struct fat_run* find_run(struct fat_inode* fi, u32 index) {
    u32 low = 0, high = fi->run_count;

    while (low < high) {
        u32 middle = (low + high) / 2;
        struct fat_run* run = &fi->runs[middle];

        if (index < run->index)
            high = middle;
        else if (index >= run->index + run->count)
            low = middle + 1;
        else
            return run;
    }

    return NULL;
}

int fat_count_clusters(struct inode* inode, u32* count) {
    struct fat_inode* fi = FAT_I(inode);

    mutex_lock(&fi->lock);

    int error = follow_chain(inode, UINT32_MAX - 1);

    *count = known_clusters(fi);
    mutex_unlock(&fi->lock);

    return error;
}

static void count_blocks(struct inode* inode) {
    inode->blocks = (u64)known_clusters(FAT_I(inode)) * FAT_SB(inode->sb)->cluster_size / SECTOR_SIZE;
}

// Adds clusters at the end of the chain, as many of them in a row as possible.
// The caller has the lock of the inode. All or nothing.
static int add_clusters(struct inode* inode, u32 count) {
    struct super_block* sb = inode->sb;
    struct fat_sb* sbi = FAT_SB(sb);
    struct fat_inode* fi = FAT_I(inode);
    struct cursor c = { .sb = sb };
    int error = follow_chain(inode, UINT32_MAX - 1);

    if (error) return error;

    u32 before = known_clusters(fi);
    struct fat_run* last_run = fi->run_count ? &fi->runs[fi->run_count - 1] : NULL;
    u32 last = last_run ? last_run->cluster + last_run->count - 1 : 0;
    u32 candidate = last ? last + 1 : sbi->next_free;
    u32 first_new = 0, link_from = last, added = 0;

    mutex_lock(&sbi->lock);

    if (sbi->free_known && sbi->free_clusters < count)
        error = -ENOSPC;

    for (u32 tried = FAT_START; !error && added < count; tried++, candidate++) {
        u32 value;

        if (tried == sbi->max_cluster) {
            // Not as many as the counter said
            sbi->free_clusters = 0;
            sbi->free_known = true;
            error = -ENOSPC;
            break;
        }

        if (candidate < FAT_START || candidate >= sbi->max_cluster)
            candidate = FAT_START;

        error = read_entry(&c, candidate, &value);

        if (error || value) continue;

        // Its own end first, so that the chain is always complete
        error = write_entry(&c, candidate, FAT_EOF);

        if (!error && link_from && link_from != last)
            error = write_entry(&c, link_from, candidate);

        if (!error)
            error = remember(fi, candidate, 1);

        if (error) break;

        if (!first_new)
            first_new = candidate;

        link_from = candidate;
        added++;
        change_free(sbi, -1);
    }

    if (!error && last)
        error = write_entry(&c, last, first_new);

    if (error) {
        // Give back what was found
        for (u32 i = before; i < before + added; i++)
            write_entry(&c, find_run(fi, i)->cluster + (i - find_run(fi, i)->index), 0);

        change_free(sbi, added);
    } else {
        sbi->next_free = link_from + 1;
    }

    brelse(&c.b);
    mutex_unlock(&sbi->lock);

    if (error) {
        fat_forget_runs(inode);
        return error;
    }

    if (!last) {
        fi->start = first_new;
        mark_inode_dirty(inode);
    }

    fi->complete = true;
    count_blocks(inode);

    return 0;
}

int fat_add_clusters(struct inode* inode, u32 count) {
    struct fat_inode* fi = FAT_I(inode);

    mutex_lock(&fi->lock);
    int error = add_clusters(inode, count);
    mutex_unlock(&fi->lock);

    return error;
}

int fat_map_blocks(struct inode* inode, u64 block, u32 max, bool create, struct block_map* map) {
    struct super_block* sb = inode->sb;
    struct fat_sb* sbi = FAT_SB(sb);
    struct fat_inode* fi = FAT_I(inode);
    u32 per_cluster = sbi->sectors_per_cluster;
    u32 index = block / per_cluster, offset = block % per_cluster;

    mutex_lock(&fi->lock);

    int error = follow_chain(inode, index);
    u32 known = error ? 0 : known_clusters(fi);

    if (!error && index >= known) {
        if (create) {
            u32 last = (block + max - 1) / per_cluster;

            error = add_clusters(inode, last - known + 1);

            // There may be room for a part of it
            if (error == -ENOSPC && last > index)
                error = add_clusters(inode, index - known + 1);
        } else {
            fat_error(sb, "a file has fewer clusters than its size says");
            error = -EIO;
        }
    }

    if (!error) {
        struct fat_run* run = find_run(fi, index);
        u32 blocks = (run->index + run->count - index) * per_cluster - offset;

        map->phys = fat_cluster_sector(sbi, run->cluster + (index - run->index)) + offset;
        map->count = blocks < max ? blocks : max;
        map->created = false;
    }

    mutex_unlock(&fi->lock);

    return error;
}

// Frees the clusters that the size does not need
void fat_trim(struct inode* inode) {
    struct super_block* sb = inode->sb;
    struct fat_sb* sbi = FAT_SB(sb);
    struct fat_inode* fi = FAT_I(inode);
    struct cursor c = { .sb = sb };
    u32 keep = inode->nlink ? (inode->size + sbi->cluster_size - 1) / sbi->cluster_size : 0;

    mutex_lock(&fi->lock);

    // With an error, what is known is freed and the rest is lost until fsck
    follow_chain(inode, UINT32_MAX - 1);

    u32 known = known_clusters(fi);

    if (known <= keep) {
        mutex_unlock(&fi->lock);
        return;
    }

    mutex_lock(&sbi->lock);

    if (keep) {
        struct fat_run* run = find_run(fi, keep - 1);

        write_entry(&c, run->cluster + (keep - 1 - run->index), FAT_EOF);
    }

    for (u32 i = 0; i < fi->run_count; i++) {
        struct fat_run* run = &fi->runs[i];
        u32 skip = keep > run->index ? keep - run->index : 0;

        if (skip >= run->count) continue;

        // The contents of directories can still have changes in the cache
        if (!S_ISREG(inode->mode))
            sb_forget(sb, fat_cluster_sector(sbi, run->cluster + skip), (run->count - skip) * sbi->sectors_per_cluster);

        for (u32 j = skip; j < run->count; j++) {
            if (!write_entry(&c, run->cluster + j, 0))
                change_free(sbi, 1);
        }
    }

    brelse(&c.b);
    mutex_unlock(&sbi->lock);

    while (fi->run_count && fi->runs[fi->run_count - 1].index >= keep)
        fi->run_count--;

    if (fi->run_count)
        fi->runs[fi->run_count - 1].count = keep - fi->runs[fi->run_count - 1].index;

    if (!keep)
        fi->start = 0;

    fi->complete = true;
    count_blocks(inode);
    mutex_unlock(&fi->lock);
    mark_inode_dirty(inode);
}

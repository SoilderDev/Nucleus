#include "exfat.h"

// The bitmap says which clusters are in use. The table (FAT) links the clusters of a file,
// but only if they do not simply follow each other.

struct cursor {
    struct super_block* sb;
    struct buffer b;
};

static int load(struct cursor* c, u64 block) {
    if (c->b.page && c->b.block == block) return 0;

    brelse(&c->b);
    c->b.page = NULL;

    return sb_bread(c->sb, block, &c->b);
}

static int find_link(struct cursor* c, u32 cluster, u32** out) {
    u64 offset = (u64)cluster * sizeof(u32);
    int error = load(c, EXFAT_SB(c->sb)->fat_start + (offset >> c->sb->blkbits));

    if (!error)
        *out = (u32*)(c->b.data + offset % c->sb->blocksize);

    return error;
}

static int write_link(struct cursor* c, u32 cluster, u32 value) {
    u32* link;
    int error = find_link(c, cluster, &link);

    if (error) return error;

    *link = value;
    mark_buffer_dirty(c->sb, &c->b);

    return 0;
}

// Chains ----------------------------------------------------------------------

static u32 known_clusters(const struct exfat_chain* chain) {
    const struct exfat_run* last = &chain->runs[chain->run_count - 1];

    return chain->run_count ? last->index + last->count : 0;
}

static int remember(struct exfat_chain* chain, u32 cluster, u32 count) {
    struct exfat_run* last = chain->run_count ? &chain->runs[chain->run_count - 1] : NULL;

    if (last && last->cluster + last->count == cluster) {
        last->count += count;
        return 0;
    }

    if (chain->run_count == chain->run_room) {
        u32 room = chain->run_room ? chain->run_room * 2 : 4;
        struct exfat_run* runs = krealloc(chain->runs, room * sizeof(*runs));

        if (!runs) return -ENOMEM;

        chain->runs = runs;
        chain->run_room = room;
    }

    chain->runs[chain->run_count] = (struct exfat_run) { known_clusters(chain), cluster, count };
    chain->run_count++;

    return 0;
}

static void forget_from(struct exfat_chain* chain, u32 keep) {
    while (chain->run_count && chain->runs[chain->run_count - 1].index >= keep)
        chain->run_count--;

    if (chain->run_count)
        chain->runs[chain->run_count - 1].count = keep - chain->runs[chain->run_count - 1].index;
}

int exfat_open_chain(struct super_block* sb, struct exfat_chain* chain, u32 start, bool contiguous, u64 size) {
    struct exfat_sb* sbi = EXFAT_SB(sb);
    u32 count = exfat_clusters_for(sbi, size);

    *chain = (struct exfat_chain) { .complete = true };

    if (!start && !size) return 0;

    if (start < FIRST_CLUSTER || start >= sbi->max_cluster || size > (u64)sbi->clusters << sbi->cluster_bits ||
        (contiguous && count > sbi->max_cluster - start)) {
        exfat_error(sb, "a file has the bad cluster %u or size %llu", start, size);
        return -EIO;
    }

    chain->start = start;
    chain->contiguous = contiguous;
    chain->complete = contiguous;

    return remember(chain, start, contiguous && count ? count : 1);
}

void exfat_close_chain(struct exfat_chain* chain) {
    kfree(chain->runs);
    memset(chain, 0, sizeof(*chain));
}

// Follows the links until cluster number `index` is known, or the end
static int follow(struct super_block* sb, struct exfat_chain* chain, u32 index) {
    struct exfat_sb* sbi = EXFAT_SB(sb);
    struct cursor c = { .sb = sb };
    int error = 0;

    while (!error && !chain->complete && known_clusters(chain) <= index) {
        struct exfat_run* last = &chain->runs[chain->run_count - 1];
        u32* link;

        error = find_link(&c, last->cluster + last->count - 1, &link);

        if (error) break;

        if (*link == FAT_EOF) {
            chain->complete = true;
        } else if (*link < FIRST_CLUSTER || *link >= sbi->max_cluster || known_clusters(chain) >= sbi->clusters) {
            exfat_error(sb, "a file has the bad cluster %u or a loop", *link);
            error = -EIO;
        } else {
            error = remember(chain, *link, 1);
        }
    }

    brelse(&c.b);

    return error;
}

int exfat_count_clusters(struct super_block* sb, struct exfat_chain* chain, u32* count) {
    int error = follow(sb, chain, UINT32_MAX);

    *count = known_clusters(chain);

    return error;
}

int exfat_find_cluster(struct super_block* sb, struct exfat_chain* chain, u32 index, u32* cluster, u32* count) {
    int error = follow(sb, chain, index);
    u32 low = 0, high = chain->run_count;

    if (error) return error;

    while (low < high) {
        u32 middle = (low + high) / 2;
        struct exfat_run* run = &chain->runs[middle];

        if (index < run->index) {
            high = middle;
        } else if (index >= run->index + run->count) {
            low = middle + 1;
        } else {
            *cluster = run->cluster + (index - run->index);
            *count = run->count - (index - run->index);
            return 0;
        }
    }

    return -ENOENT;
}

// The bitmap --------------------------------------------------------------------

// Loads the byte for a cluster. The number of clusters that are left in the block is in *left.
static int load_bits(struct cursor* c, u32 cluster, u32* left) {
    struct super_block* sb = c->sb;
    struct exfat_sb* sbi = EXFAT_SB(sb);
    u32 bit = cluster - FIRST_CLUSTER, offset = bit / 8;
    u32 found, count;
    int error = exfat_find_cluster(sb, &sbi->bitmap, offset >> sbi->cluster_bits, &found, &count);

    if (!error)
        error = load(c, exfat_cluster_block(sbi, found) + (offset % sbi->cluster_size >> sb->blkbits));

    *left = sb->blocksize * 8 - bit % (sb->blocksize * 8);

    if (*left > sbi->max_cluster - cluster)
        *left = sbi->max_cluster - cluster;

    return error;
}

static bool is_used(struct cursor* c, u32 cluster) {
    u32 bit = (cluster - FIRST_CLUSTER) % (c->sb->blocksize * 8);

    return c->b.data[bit / 8] & 1 << bit % 8;
}

static int set_bits(struct cursor* c, u32 cluster, u32 count, bool used) {
    struct exfat_sb* sbi = EXFAT_SB(c->sb);

    while (count) {
        u32 left;
        int error = load_bits(c, cluster, &left);

        if (error) return error;

        for (left = left < count ? left : count; left; left--, cluster++, count--) {
            u32 bit = (cluster - FIRST_CLUSTER) % (c->sb->blocksize * 8);

            if (is_used(c, cluster) == used) {
                exfat_error(c->sb, "cluster %u is %s already", cluster, used ? "in use" : "free");
                continue;
            }

            c->b.data[bit / 8] ^= 1 << bit % 8;
            sbi->free_clusters += used ? -1 : 1;
        }

        mark_buffer_dirty(c->sb, &c->b);
    }

    return 0;
}

// Finds up to `max` free clusters in a row, `start` if possible
static int find_free(struct cursor* c, u32 start, u32 max, u32* first, u32* count) {
    struct exfat_sb* sbi = EXFAT_SB(c->sb);
    u32 cluster = start < FIRST_CLUSTER || start >= sbi->max_cluster ? FIRST_CLUSTER : start;

    *count = 0;

    for (u32 seen = 0; seen < sbi->clusters + sbi->blocks_per_cluster;) {
        u32 left;
        int error = load_bits(c, cluster, &left);

        if (error) return error;

        seen += left;

        for (; left; left--, cluster++) {
            // Whole bytes that are in use
            if (!*count && left >= 8 && !((cluster - FIRST_CLUSTER) % 8) &&
                c->b.data[(cluster - FIRST_CLUSTER) / 8 % c->sb->blocksize] == 0xFF) {
                left -= 7;
                cluster += 7;
                continue;
            }

            if (is_used(c, cluster)) {
                if (*count) return 0;
                continue;
            }

            if (!(*count)++)
                *first = cluster;

            if (*count == max) return 0;
        }

        if (cluster == sbi->max_cluster) {
            if (*count) return 0;

            cluster = FIRST_CLUSTER;
        }
    }

    return *count ? 0 : -ENOSPC;
}

int exfat_count_free(struct super_block* sb) {
    struct exfat_sb* sbi = EXFAT_SB(sb);
    struct cursor c = { .sb = sb };
    int error = 0;

    sbi->free_clusters = 0;

    for (u32 cluster = FIRST_CLUSTER, left; !error && cluster < sbi->max_cluster; cluster += left) {
        error = load_bits(&c, cluster, &left);

        for (u32 i = 0; !error && i < left; i++)
            sbi->free_clusters += !is_used(&c, cluster + i);
    }

    brelse(&c.b);

    return error;
}

// Changing chains -----------------------------------------------------------------

// Links all clusters from number `index` of the file on
static int write_links(struct cursor* c, struct exfat_chain* chain, u32 index) {
    int error = 0;

    // From the end, so that no link leads to something unfinished
    for (u32 i = chain->run_count; !error && i-- && chain->runs[i].index + chain->runs[i].count > index;) {
        struct exfat_run* run = &chain->runs[i];
        u32 next = i + 1 < chain->run_count ? chain->runs[i + 1].cluster : FAT_EOF;
        u32 first = index > run->index ? run->cluster + (index - run->index) : run->cluster;

        for (u32 cluster = run->cluster + run->count; !error && cluster-- > first; next = cluster)
            error = write_link(c, cluster, next);
    }

    return error;
}

int exfat_add_clusters(struct super_block* sb, struct exfat_chain* chain, u32 count) {
    struct exfat_sb* sbi = EXFAT_SB(sb);
    struct cursor c = { .sb = sb };
    u32 before;
    int error = exfat_count_clusters(sb, chain, &before);

    if (error) return error;

    bool was_contiguous = chain->contiguous || !before;
    struct exfat_run* last = before ? &chain->runs[chain->run_count - 1] : NULL;

    mutex_lock(&sbi->lock);

    u32 hint = last ? last->cluster + last->count : sbi->next_free;

    if (sbi->free_clusters < count)
        error = -ENOSPC;

    for (u32 left = count; !error && left;) {
        u32 first, found;

        error = find_free(&c, hint, left, &first, &found);

        if (!error)
            error = remember(chain, first, found);

        if (error) break;

        error = set_bits(&c, first, found, true);
        left -= found;
        hint = first + found;
    }

    bool contiguous = was_contiguous && chain->run_count == 1;

    if (!error && !contiguous)
        error = write_links(&c, chain, was_contiguous ? 0 : before - 1);

    if (error) {
        for (u32 i = 0; i < chain->run_count; i++) {
            struct exfat_run* run = &chain->runs[i];
            u32 skip = before > run->index ? before - run->index : 0;

            if (skip < run->count)
                set_bits(&c, run->cluster + skip, run->count - skip, false);
        }

        forget_from(chain, before);

        if (!was_contiguous)
            write_links(&c, chain, before - 1);
    } else {
        sbi->next_free = hint;
        chain->contiguous = contiguous;
        chain->start = chain->runs[0].cluster;
    }

    mutex_unlock(&sbi->lock);
    brelse(&c.b);

    return error;
}

void exfat_cut_chain(struct super_block* sb, struct exfat_chain* chain, u32 keep, bool metadata) {
    struct exfat_sb* sbi = EXFAT_SB(sb);
    struct cursor c = { .sb = sb };
    u32 known;

    // With an error, what is known is freed and the rest is lost until fsck
    exfat_count_clusters(sb, chain, &known);

    if (known <= keep) return;

    mutex_lock(&sbi->lock);

    for (u32 i = 0; i < chain->run_count; i++) {
        struct exfat_run* run = &chain->runs[i];
        u32 skip = keep > run->index ? keep - run->index : 0;

        if (skip >= run->count) continue;

        // There can still be changes in the cache
        if (metadata) {
            u64 block = exfat_cluster_block(sbi, run->cluster + skip);

            for (u32 j = skip; j < run->count; j++, block += sbi->blocks_per_cluster)
                sb_forget(sb, block, sbi->blocks_per_cluster);
        }

        set_bits(&c, run->cluster + skip, run->count - skip, false);
    }

    forget_from(chain, keep);

    if (!keep) {
        chain->start = 0;
        chain->contiguous = false;
    } else if (!chain->contiguous) {
        write_links(&c, chain, keep - 1);
    }

    chain->complete = true;
    mutex_unlock(&sbi->lock);
    brelse(&c.b);
}

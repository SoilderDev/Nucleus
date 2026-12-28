#include "ext4.h"

// The blocks of a file as a tree of extents. Each says where a piece of the file is. The
// root is in the inode, all other nodes fill a block.

#define EXTENT_MAGIC    0xF30A
#define MAX_DEPTH       5
#define MAX_LENGTH      32768
#define ROOT_ENTRIES    4

struct extent_header {
    u16 magic, entries, max;
    u16 depth;                      // 0: a leaf
    u32 generation;
};

struct extent {
    u32 block;                      // in the file
    u16 length;                     // more than MAX_LENGTH: allocated, but reads as zeros
    u16 start_hi;
    u32 start_lo;
};

struct extent_index {
    u32 block;                      // the first one below
    u32 leaf_lo;
    u16 leaf_hi, unused;
};

_Static_assert(sizeof(struct extent_header) == 12 && sizeof(struct extent) == 12 && sizeof(struct extent_index) == 12,
               "bad extent layout");

// The way from the root to a block
struct step {
    struct buffer b;                // not of the root
    struct extent_header* header;
    int at;                         // the entry, or -1 if all are behind the block
};

struct extent_path {
    struct step steps[MAX_DEPTH + 1];
    int depth;                      // the leaf is steps[depth]
};

static struct extent* extents_of(struct extent_header* header) {
    return (struct extent*)(header + 1);
}

static struct extent_index* indexes_of(struct extent_header* header) {
    return (struct extent_index*)(header + 1);
}

static u64 extent_start(const struct extent* e) {
    return (u64)e->start_hi << 32 | e->start_lo;
}

static u64 index_leaf(const struct extent_index* index) {
    return (u64)index->leaf_hi << 32 | index->leaf_lo;
}

static bool is_unwritten(const struct extent* e) {
    return e->length > MAX_LENGTH;
}

static u32 extent_length(const struct extent* e) {
    return is_unwritten(e) ? e->length - MAX_LENGTH : e->length;
}

static void set_extent(struct extent* e, u32 block, u32 length, u64 start, bool unwritten) {
    e->block = block;
    e->length = length + (unwritten ? MAX_LENGTH : 0);
    e->start_hi = start >> 32;
    e->start_lo = start;
}

static void set_index(struct extent_index* index, u32 block, u64 leaf) {
    *index = (struct extent_index) { .block = block, .leaf_lo = leaf, .leaf_hi = leaf >> 32 };
}

static struct extent_header* root_of(struct inode* inode) {
    return (struct extent_header*)EXT4_I(inode)->data;
}

void ext4_extents_init(struct inode* inode) {
    struct extent_header* root = root_of(inode);

    memset(root, 0, sizeof(EXT4_I(inode)->data));
    root->magic = EXTENT_MAGIC;
    root->max = ROOT_ENTRIES;
    EXT4_I(inode)->flags |= EXT4_EXTENTS_FL;
}

static u32 max_entries(struct super_block* sb) {
    return (sb->blocksize - sizeof(struct extent_header) - (ext4_has_csum(sb) ? 4 : 0)) / sizeof(struct extent);
}

static int read_node(struct inode* inode, u64 block, int depth, struct buffer* b, struct extent_header** out) {
    struct super_block* sb = inode->sb;
    int error = block < EXT4_SB(sb)->blocks_count ? sb_bread(sb, block, b) : -EIO;
    struct extent_header* header = error ? NULL : (struct extent_header*)b->data;

    if (!error && (header->magic != EXTENT_MAGIC || header->depth != depth || !header->entries ||
                   header->entries > header->max || header->max > max_entries(sb) || !ext4_check_extents(inode, b))) {
        brelse(b);
        error = -EIO;
    }

    if (error)
        ext4_err(sb, "inode %llu has a bad block of extents at %llu", inode->ino, block);

    *out = header;

    return error;
}

static void dirty_step(struct inode* inode, struct extent_path* path, int level) {
    // The root is written with the inode
    if (level)
        ext4_dirty_extents(inode, &path->steps[level].b);
}

static void put_path(struct extent_path* path) {
    for (int i = 1; i <= path->depth; i++)
        brelse(&path->steps[i].b);
}

static int find_path(struct inode* inode, u32 block, struct extent_path* path) {
    struct extent_header* header = root_of(inode);

    memset(path, 0, sizeof(*path));

    if (header->magic != EXTENT_MAGIC || header->depth > MAX_DEPTH || header->entries > ROOT_ENTRIES ||
        header->max > ROOT_ENTRIES || (header->depth && !header->entries)) {
        ext4_err(inode->sb, "inode %llu has bad extents", inode->ino);
        return -EIO;
    }

    int depth = header->depth;

    for (int level = 0;; level++) {
        struct step* step = &path->steps[level];
        int low = 0, high = header->entries;

        step->header = header;

        // The last one that starts at the block or before. The number is at the same
        // place in both kinds of entries.
        while (low < high) {
            int middle = (low + high) / 2;

            if (extents_of(header)[middle].block <= block)
                low = middle + 1;
            else
                high = middle;
        }

        step->at = low - 1;

        if (level == depth) return 0;

        if (step->at < 0)
            step->at = 0;

        u64 next = index_leaf(&indexes_of(header)[step->at]);
        int error = read_node(inode, next, depth - level - 1, &path->steps[level + 1].b, &header);

        if (error) {
            put_path(path);
            return error;
        }

        path->depth = level + 1;
    }
}

// Where the next extent behind the path starts
static u64 next_start(const struct extent_path* path) {
    for (int level = path->depth; level >= 0; level--) {
        const struct step* step = &path->steps[level];

        if (step->at + 1 < step->header->entries) return extents_of(step->header)[step->at + 1].block;
    }

    return UINT32_MAX;
}

// Changing the tree -----------------------------------------------------------

static void insert_at(struct extent_header* header, int at, const void* entry) {
    struct extent* entries = extents_of(header);

    memmove(&entries[at + 1], &entries[at], (header->entries - at) * sizeof(*entries));
    memcpy(&entries[at], entry, sizeof(*entries));
    header->entries++;
}

// The first entry of a leaf starts somewhere else now, which those above have to know
static void update_starts(struct inode* inode, struct extent_path* path, int level, u32 block) {
    while (level-- > 0) {
        struct step* step = &path->steps[level];

        if (indexes_of(step->header)[step->at].block == block) return;

        indexes_of(step->header)[step->at].block = block;
        dirty_step(inode, path, level);

        if (step->at) return;
    }
}

static int new_node(struct inode* inode, int depth, struct buffer* b) {
    struct super_block* sb = inode->sb;
    u32 one = 1;
    u64 block;
    int error = ext4_new_blocks(inode, ext4_group_start(sb, EXT4_I(inode)->group), &one, &block);

    if (error) return error;

    error = ext4_getblk(sb, block, b);

    if (error) {
        ext4_free_blocks(sb, block, 1);
        return error;
    }

    ext4_count_blocks(inode, 1);
    *(struct extent_header*)b->data = (struct extent_header) {
        .magic = EXTENT_MAGIC, .max = max_entries(sb), .depth = depth,
    };

    return 0;
}

// One more level: everything in the root moves to a block
static int grow_tree(struct inode* inode) {
    struct extent_header* root = root_of(inode);
    struct buffer b;

    if (root->depth == MAX_DEPTH) return -EFBIG;

    int error = new_node(inode, root->depth, &b);

    if (error) return error;

    struct extent_header* node = (struct extent_header*)b.data;

    node->entries = root->entries;
    memcpy(extents_of(node), extents_of(root), root->entries * sizeof(struct extent));
    root->depth++;
    root->entries = 1;
    set_index(indexes_of(root), extents_of(node)->block, b.block);
    ext4_dirty_extents(inode, &b);
    brelse(&b);

    return 0;
}

// Moves a part of a full node to a new one behind it
static int split_node(struct inode* inode, struct extent_path* path, int level) {
    struct step* step = &path->steps[level];
    struct step* parent = &path->steps[level - 1];
    int count = step->header->entries;
    // Files mostly grow at the end. The nodes before stay full then.
    int keep = step->at == count - 1 ? count - 1 : count / 2;
    struct extent_index index;
    struct buffer b;
    int error = new_node(inode, step->header->depth, &b);

    if (error) return error;

    struct extent_header* node = (struct extent_header*)b.data;

    node->entries = count - keep;
    memcpy(extents_of(node), &extents_of(step->header)[keep], node->entries * sizeof(struct extent));
    step->header->entries = keep;
    set_index(&index, extents_of(node)->block, b.block);
    insert_at(parent->header, parent->at + 1, &index);
    ext4_dirty_extents(inode, &b);
    dirty_step(inode, path, level);
    dirty_step(inode, path, level - 1);
    brelse(&b);

    return 0;
}

// Finds the path again so that the leaf has room for some more extents
static int make_room(struct inode* inode, u32 block, int wanted, struct extent_path* path) {
    for (;;) {
        int error = find_path(inode, block, path);

        if (error) return error;

        struct extent_header* leaf = path->steps[path->depth].header;

        if (leaf->max - leaf->entries >= wanted) return 0;

        // The lowest one above it that has room
        int level = path->depth - 1;

        while (level >= 0 && path->steps[level].header->entries == path->steps[level].header->max)
            level--;

        error = level < 0 ? grow_tree(inode) : split_node(inode, path, level + 1);
        put_path(path);

        if (error) return error;
    }
}

static bool can_join(const struct extent* a, const struct extent* b) {
    u32 length = extent_length(a);

    return a->block + length == b->block && extent_start(a) + length == extent_start(b) &&
           is_unwritten(a) == is_unwritten(b) && length + extent_length(b) <= MAX_LENGTH - is_unwritten(a);
}

// Adds an extent behind the one of the path, to a leaf with room
static void add_extent(struct inode* inode, struct extent_path* path, const struct extent* new) {
    struct step* leaf = &path->steps[path->depth];
    struct extent* entries = extents_of(leaf->header);
    int at = leaf->at + 1;

    if (at && can_join(&entries[at - 1], new)) {
        entries[--at].length += extent_length(new);
    } else {
        insert_at(leaf->header, at, new);
        leaf->at = at;
    }

    if (at + 1 < leaf->header->entries && can_join(&entries[at], &entries[at + 1])) {
        entries[at].length += extent_length(&entries[at + 1]);
        leaf->header->entries--;
        memmove(&entries[at + 1], &entries[at + 2], (leaf->header->entries - at - 1) * sizeof(*entries));
    }

    if (!at)
        update_starts(inode, path, path->depth, entries[0].block);

    dirty_step(inode, path, path->depth);
}

// A part of an extent gets contents. Up to two parts stay as they are.
static int mark_written(struct inode* inode, u32 block, u32 count) {
    struct extent_path path;
    int error = make_room(inode, block, 2, &path);

    if (error) return error;

    struct step* leaf = &path.steps[path.depth];
    struct extent* e = &extents_of(leaf->header)[leaf->at];
    struct extent old = *e, part;
    u32 before = block - old.block, after = extent_length(&old) - before - count;

    if (before) {
        set_extent(e, old.block, before, extent_start(&old), true);
    } else {
        memmove(e, e + 1, (leaf->header->entries - leaf->at - 1) * sizeof(*e));
        leaf->header->entries--;
        leaf->at--;
    }

    set_extent(&part, block, count, extent_start(&old) + before, false);
    add_extent(inode, &path, &part);

    if (after) {
        set_extent(&part, block + count, after, extent_start(&old) + before + count, true);
        add_extent(inode, &path, &part);
    }

    put_path(&path);

    return 0;
}

static u64 choose_goal(struct inode* inode, const struct extent_path* path, u32 block) {
    const struct step* leaf = &path->steps[path->depth];

    if (leaf->at >= 0) {
        const struct extent* e = &extents_of(leaf->header)[leaf->at];

        return extent_start(e) + (block - e->block);
    }

    return ext4_group_start(inode->sb, EXT4_I(inode)->group);
}

int ext4_extents_map(struct inode* inode, u64 block, u32 max, bool create, struct block_map* map) {
    struct ext4_sb* sbi = EXT4_SB(inode->sb);
    struct extent_path path;

    if (block >= UINT32_MAX) return -EFBIG;

    int error = find_path(inode, block, &path);

    if (error) return error;

    struct step* leaf = &path.steps[path.depth];
    const struct extent* e = leaf->at < 0 ? NULL : &extents_of(leaf->header)[leaf->at];

    if (e && block < (u64)e->block + extent_length(e)) {
        u32 offset = block - e->block, left = extent_length(e) - offset;
        u64 start = extent_start(e);
        bool unwritten = is_unwritten(e);

        map->phys = start + offset;
        map->count = left < max ? left : max;

        if (start + offset + left > sbi->blocks_count || !start) {
            ext4_err(inode->sb, "inode %llu has a bad extent at %u", inode->ino, e->block);
            error = -EIO;
        }

        put_path(&path);

        if (error || !unwritten) return error;

        if (create) {
            map->created = true;
            return mark_written(inode, block, map->count);
        }

        map->phys = 0;
        return 0;
    }

    u64 gap = next_start(&path) - block;
    u64 goal = choose_goal(inode, &path, block);

    put_path(&path);
    map->phys = 0;
    map->count = gap < max ? gap : max;

    if (!create) return 0;

    u32 count = map->count < MAX_LENGTH ? map->count : MAX_LENGTH;

    // Before the room for the contents, so that nothing has to be undone
    error = make_room(inode, block, 1, &path);

    if (!error) {
        error = ext4_new_blocks(inode, goal, &count, &map->phys);

        if (!error) {
            struct extent new;

            set_extent(&new, block, count, map->phys, false);
            add_extent(inode, &path, &new);
            ext4_count_blocks(inode, count);
            map->count = count;
            map->created = true;
        }

        put_path(&path);
    }

    return error;
}

// Cutting off -----------------------------------------------------------------

static void trim_leaf(struct ext4_free_run* run, struct extent_header* header, u64 keep, bool metadata) {
    while (header->entries) {
        struct extent* e = &extents_of(header)[header->entries - 1];
        u32 length = extent_length(e);
        u32 stays = keep > e->block ? keep - e->block : 0;

        if (stays >= length) return;

        ext4_free_range(run, extent_start(e) + stays, length - stays, metadata);

        if (stays) {
            e->length -= length - stays;
            return;
        }

        header->entries--;
    }
}

static void trim_node(struct ext4_free_run* run, struct extent_header* header, u64 keep) {
    struct inode* inode = run->inode;

    if (!header->depth) {
        trim_leaf(run, header, keep, !S_ISREG(inode->mode));
        return;
    }

    while (header->entries) {
        struct extent_index* index = &indexes_of(header)[header->entries - 1];
        struct extent_header* below;
        struct buffer b;

        // What cannot be read stays in use, but the file does not refer to it any more
        if (read_node(inode, index_leaf(index), header->depth - 1, &b, &below)) {
            if (index->block < keep) return;

            header->entries--;
            continue;
        }

        u64 block = b.block;

        trim_node(run, below, keep);

        bool empty = !below->entries;

        if (!empty)
            ext4_dirty_extents(inode, &b);

        brelse(&b);

        if (!empty) return;

        header->entries--;
        ext4_free_range(run, block, 1, true);
    }
}

void ext4_extents_trim(struct ext4_free_run* run, u64 keep) {
    struct extent_header* root = root_of(run->inode);

    if (root->magic != EXTENT_MAGIC || root->depth > MAX_DEPTH || root->entries > ROOT_ENTRIES) return;

    trim_node(run, root, keep);

    if (!root->entries) {
        root->depth = 0;
        root->max = ROOT_ENTRIES;
    }
}

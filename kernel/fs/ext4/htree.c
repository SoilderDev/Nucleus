#include "ext4.h"

// Directories with an index: a tree that is sorted by the hashes of the names, as in Linux.
// Its blocks look like empty ones to a driver that does not know them. The root is in the
// first block, behind "." and "..".

#define ROOT_INFO    24
#define ROOT_ENTRIES 32
#define NODE_ENTRIES 8
#define MAX_LEVELS   2              // below the root, and one less without INCOMPAT_LARGEDIR
#define BLOCK_MASK   0x0FFFFFFF

enum { HASH_LEGACY, HASH_HALF_MD4, HASH_TEA };

struct root_info {
    u32 zero;
    u8 hash_version, info_length, levels, flags;
};

// The first one has no hash, but the number of entries instead
struct index_entry {
    union {
        u32 hash;
        struct {
            u16 limit, count;
        };
    };
    u32 block;
};

struct frame {
    struct buffer b;
    struct index_entry* entries;
    u32 at;
};

struct tree {
    struct frame frames[MAX_LEVELS + 1];
    int levels;                     // the lowest one is frames[levels]
    u32 hash;
};

// Hashes ----------------------------------------------------------------------

static void pack(cstr name, int length, u32* out, int count, bool is_signed) {
    u32 fill = length | length << 8;

    fill |= fill << 16;

    if (length > count * 4)
        length = count * 4;

    for (int word = 0; word < count; word++) {
        u32 value = fill;

        for (int i = word * 4; i < length && i < word * 4 + 4; i++)
            value = (is_signed ? (u32)(i32)(i8)name[i] : (u8)name[i]) + (value << 8);

        out[word] = value;
    }
}

static u32 rotate(u32 value, int bits) {
    return value << bits | value >> (32 - bits);
}

static void half_md4(u32 state[4], const u32 in[8]) {
    static const u8 order[3][8] = {
        { 0, 1, 2, 3, 4, 5, 6, 7 }, { 1, 3, 5, 7, 0, 2, 4, 6 }, { 3, 7, 2, 6, 1, 5, 0, 4 },
    };
    static const u8 shift[3][4] = { { 3, 7, 11, 19 }, { 3, 5, 9, 13 }, { 3, 9, 11, 15 } };
    static const u32 constant[3] = { 0, 0x5A827999, 0x6ED9EBA1 };
    u32 s[4];

    memcpy(s, state, sizeof(s));

    for (int round = 0; round < 3; round++) {
        for (int i = 0; i < 8; i++) {
            // Which of the four gets changed goes backwards
            u32* a = &s[-i & 3];
            u32 b = s[(1 - i) & 3], c = s[(2 - i) & 3], d = s[(3 - i) & 3];
            u32 mixed = round == 0 ? d ^ (b & (c ^ d)) : round == 1 ? (b & c) + ((b ^ c) & d) : b ^ c ^ d;

            *a = rotate(*a + mixed + in[order[round][i]] + constant[round], shift[round][i % 4]);
        }
    }

    for (int i = 0; i < 4; i++)
        state[i] += s[i];
}

static void tea(u32 state[4], const u32 in[4]) {
    u32 a = state[0], b = state[1], sum = 0;

    for (int i = 0; i < 16; i++) {
        sum += 0x9E3779B9;
        a += ((b << 4) + in[0]) ^ (b + sum) ^ ((b >> 5) + in[1]);
        b += ((a << 4) + in[2]) ^ (a + sum) ^ ((a >> 5) + in[3]);
    }

    state[0] += a;
    state[1] += b;
}

static u32 legacy_hash(cstr name, int length, bool is_signed) {
    u32 hash, last = 0x12A3FE2D, before = 0x37ABE8F9;

    for (int i = 0; i < length; i++) {
        hash = before + (last ^ (u32)((is_signed ? (i32)(i8)name[i] : (i32)(u8)name[i]) * 7152373));

        if (hash & 0x80000000)
            hash -= 0x7FFFFFFF;

        before = last;
        last = hash;
    }

    return last << 1;
}

static u32 hash_name(struct super_block* sb, u8 version, cstr name, int length) {
    struct ext4_super* es = EXT4_SB(sb)->es;
    bool is_signed = !(es->flags & EXT4_UNSIGNED_HASH);
    u32 state[4] = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476 };
    u32 in[8], hash;

    if (es->hash_seed[0] || es->hash_seed[1] || es->hash_seed[2] || es->hash_seed[3])
        memcpy(state, es->hash_seed, sizeof(state));

    if (version == HASH_LEGACY) {
        hash = legacy_hash(name, length, is_signed);
    } else if (version == HASH_HALF_MD4) {
        for (; length > 0; length -= 32, name += 32) {
            pack(name, length, in, 8, is_signed);
            half_md4(state, in);
        }

        hash = state[1];
    } else {
        for (; length > 0; length -= 16, name += 16) {
            pack(name, length, in, 4, is_signed);
            tea(state, in);
        }

        hash = state[0];
    }

    // The lowest bit is free for the index, and the highest number is a mark for its end
    hash &= ~1U;

    return hash == 0xFFFFFFFE ? 0xFFFFFFFC : hash;
}

// Going through the tree --------------------------------------------------------

static struct root_info* info_of(const struct buffer* root) {
    return (struct root_info*)(root->data + ROOT_INFO);
}

static struct index_entry* entries_of(u8* block, bool is_root) {
    return (struct index_entry*)(block + (is_root ? ROOT_ENTRIES : NODE_ENTRIES));
}

static u32 max_entries(struct super_block* sb, bool is_root) {
    return (sb->blocksize - (is_root ? ROOT_ENTRIES : NODE_ENTRIES) - (ext4_has_csum(sb) ? 8 : 0)) /
           sizeof(struct index_entry);
}

int ext4_index_offset(const u8* block, u32 size) {
    const struct ext4_dirent* first = (const struct ext4_dirent*)block;
    const struct ext4_dirent* second = (const struct ext4_dirent*)(block + 12);
    const struct root_info* info = (const struct root_info*)(block + ROOT_INFO);

    if (first->rec_len == size && !first->inode) return NODE_ENTRIES;

    return first->rec_len == 12 && second->rec_len == size - 12 && !info->zero && info->info_length == 8 ?
           ROOT_ENTRIES : 0;
}

static void close_tree(struct tree* t) {
    for (int i = 0; i <= t->levels; i++)
        brelse(&t->frames[i].b);
}

static int read_index(struct inode* dir, u32 block, struct frame* f) {
    struct super_block* sb = dir->sb;

    if (block >= dir->size >> sb->blkbits) return -EAGAIN;

    int error = ext4_bread(dir, block, false, &f->b);

    if (error) return error;

    f->entries = entries_of(f->b.data, !block);

    if (ext4_index_offset(f->b.data, sb->blocksize) != (block ? NODE_ENTRIES : ROOT_ENTRIES) ||
        f->entries->limit != max_entries(sb, !block) || !f->entries->count ||
        f->entries->count > f->entries->limit || !ext4_check_dir_block(dir, &f->b)) {
        ext4_err(sb, "directory %llu has a damaged index", dir->ino);
        brelse(&f->b);
        return -EAGAIN;
    }

    return 0;
}

// The last entry whose names have the hash, or a lower one
static u32 find_entry(const struct index_entry* entries, u32 hash) {
    u32 low = 1, high = entries->count;

    while (low < high) {
        u32 middle = (low + high) / 2;

        if (entries[middle].hash > hash)
            high = middle;
        else
            low = middle + 1;
    }

    return low - 1;
}

static u32 block_at(const struct frame* f) {
    return f->entries[f->at].block & BLOCK_MASK;
}

static int open_tree(struct inode* dir, cstr name, struct tree* t) {
    struct super_block* sb = dir->sb;
    int error = read_index(dir, 0, &t->frames[0]);

    t->levels = 0;

    if (error) return error;

    struct root_info* info = info_of(&t->frames[0].b);
    int levels = info->levels;

    if (info->hash_version > HASH_TEA || levels > MAX_LEVELS - !ext4_has(sb, INCOMPAT_LARGEDIR)) {
        close_tree(t);
        return -EAGAIN;
    }

    t->hash = hash_name(sb, info->hash_version, name, strlen(name));

    for (int i = 0;; i++) {
        struct frame* f = &t->frames[i];

        f->at = find_entry(f->entries, t->hash);

        if (i == levels) return 0;

        error = read_index(dir, block_at(f), &t->frames[i + 1]);

        if (error) {
            close_tree(t);
            return error;
        }

        t->levels = i + 1;
    }
}

// Names with the same hash can go on in the next block, which the lowest bit says. Returns 1
// if there is one.
static int next_leaf(struct inode* dir, struct tree* t) {
    int level = t->levels;

    while (t->frames[level].at + 1 >= t->frames[level].entries->count) {
        if (!level--) return 0;
    }

    struct frame* f = &t->frames[level];

    if ((f->entries[++f->at].hash & ~1U) != t->hash) return 0;

    for (; level < t->levels; level++) {
        brelse(&t->frames[level + 1].b);

        int error = read_index(dir, block_at(&t->frames[level]), &t->frames[level + 1]);

        if (error) return error;

        t->frames[level + 1].at = 0;
    }

    return 1;
}

int ext4_htree_find(struct ext4_cursor* c, cstr name, struct ext4_dirent** out) {
    struct inode* dir = c->dir;
    usize length = strlen(name);
    struct tree t;
    int result = open_tree(dir, name, &t);

    if (result) return result;

    do {
        u64 block = block_at(&t.frames[t.levels]);

        brelse(&c->b);
        *c = (struct ext4_cursor) { .dir = dir, .block = block };

        while ((result = ext4_current_entry(c, out)) == 1 && c->block == block) {
            if ((*out)->inode && (*out)->name_len == length && !memcmp((*out)->name, name, length)) {
                close_tree(&t);
                return 1;
            }

            ext4_advance(c, *out);
        }

        if (result < 0) break;

        result = next_leaf(dir, &t);
    } while (result == 1);

    brelse(&c->b);
    close_tree(&t);

    return result;
}

// Changing it -----------------------------------------------------------------

static void insert_index(struct index_entry* entries, u32 at, u32 hash, u32 block) {
    memmove(&entries[at + 1], &entries[at], (entries->count - at) * sizeof(*entries));
    entries[at].hash = hash;
    entries[at].block = block;
    entries->count++;
}

static void init_node(struct super_block* sb, u8* block) {
    memset(block, 0, sb->blocksize);
    ((struct ext4_dirent*)block)->rec_len = sb->blocksize;
    entries_of(block, false)->limit = max_entries(sb, false);
}

// Makes room for one more entry in the lowest index. -EAGAIN if the tree is full.
static int split_index(struct inode* dir, struct tree* t) {
    struct super_block* sb = dir->sb;
    int level = t->levels;

    while (level && t->frames[level - 1].entries->count == t->frames[level - 1].entries->limit)
        level--;

    struct frame* f = &t->frames[level];

    if (!level && t->levels == MAX_LEVELS - !ext4_has(sb, INCOMPAT_LARGEDIR)) return -EAGAIN;

    struct buffer b;
    u64 block;
    int error = ext4_append_dir_block(dir, &block, &b);

    if (error) return error;

    init_node(sb, b.data);

    struct index_entry* new = entries_of(b.data, false);
    u32 count = f->entries->count, moved;

    if (!level) {
        // One more level: the root keeps only one entry
        moved = count;
        memcpy(&new[1], &f->entries[1], (count - 1) * sizeof(*new));
        new->block = f->entries->block;
        new->count = count;
        f->entries->count = 1;
        f->entries->block = block;
        info_of(&f->b)->levels++;
    } else {
        struct frame* parent = &t->frames[level - 1];
        u32 hash = f->entries[count / 2].hash;

        moved = count - count / 2;
        memcpy(&new[1], &f->entries[count / 2 + 1], (moved - 1) * sizeof(*new));
        new->block = f->entries[count / 2].block;
        new->count = moved;
        f->entries->count = count - moved;
        insert_index(parent->entries, parent->at + 1, hash, block);
        ext4_dirty_dir_block(dir, &parent->b);
    }

    ext4_dirty_dir_block(dir, &f->b);
    ext4_dirty_dir_block(dir, &b);
    brelse(&b);

    return 0;
}

struct place {
    u32 hash;
    u16 offset, size;
};

static u32 hash_block(struct super_block* sb, u8 version, u8* block, struct place* places) {
    u32 count = 0;

    for (u32 offset = 0; offset < ext4_dir_room(sb);) {
        struct ext4_dirent* entry = (struct ext4_dirent*)(block + offset);

        if (entry->inode)
            places[count++] = (struct place) {
                hash_name(sb, version, entry->name, entry->name_len), offset, EXT4_DIR_REC_LEN(entry->name_len),
            };

        offset += entry->rec_len;
    }

    for (u32 i = 1; i < count; i++) {
        struct place place = places[i];
        u32 j = i;

        for (; j && places[j - 1].hash > place.hash; j--)
            places[j] = places[j - 1];

        places[j] = place;
    }

    return count;
}

// Writes entries without gaps. The last one gets the rest of the block.
static void write_entries(struct super_block* sb, u8* to, const u8* from, const struct place* places, u32 count) {
    u32 offset = 0;

    memset(to, 0, sb->blocksize);
    ((struct ext4_dirent*)to)->rec_len = ext4_dir_room(sb);

    for (u32 i = 0; i < count; i++) {
        struct ext4_dirent* entry = (struct ext4_dirent*)(to + offset);

        memcpy(entry, from + places[i].offset, places[i].size);
        entry->rec_len = i + 1 == count ? ext4_dir_room(sb) - offset : places[i].size;
        offset += places[i].size;
    }

    ext4_init_dir_tail(sb, to);
}

// Moves the names with the higher hashes to a new block
static int split_leaf(struct inode* dir, struct tree* t, struct buffer* leaf) {
    struct super_block* sb = dir->sb;
    struct frame* f = &t->frames[t->levels];
    u8 version = info_of(&t->frames[0].b)->hash_version;
    struct place* places = kcalloc(sb->blocksize / EXT4_DIR_REC_LEN(1), sizeof(*places));
    u8* copy = kmalloc(sb->blocksize);
    struct buffer b;
    u64 block;
    int error = places && copy ? ext4_append_dir_block(dir, &block, &b) : -ENOMEM;

    if (!error) {
        memcpy(copy, leaf->data, sb->blocksize);

        u32 count = hash_block(sb, version, copy, places), size = 0, stay = count;

        while (stay > 1 && size + places[stay - 1].size / 2 <= sb->blocksize / 2)
            size += places[--stay].size;

        u32 hash = places[stay].hash;
        bool continues = hash == places[stay - 1].hash;

        write_entries(sb, leaf->data, copy, places, stay);
        write_entries(sb, b.data, copy, places + stay, count - stay);
        insert_index(f->entries, f->at + 1, hash + continues, block);
        ext4_dirty_dir_block(dir, leaf);
        ext4_dirty_dir_block(dir, &b);
        ext4_dirty_dir_block(dir, &f->b);
        brelse(&b);
    }

    kfree(places);
    kfree(copy);

    return error;
}

int ext4_htree_add(struct inode* dir, cstr name, struct inode* inode) {
    for (;;) {
        struct ext4_dirent* entry;
        struct buffer leaf;
        struct tree t;
        int error = open_tree(dir, name, &t);

        if (error) return error;

        struct frame* f = &t.frames[t.levels];
        u64 block = block_at(f);
        struct ext4_cursor c = { .dir = dir, .block = block };

        // Checks all entries first
        while ((error = ext4_current_entry(&c, &entry)) == 1 && c.block == block)
            ext4_advance(&c, entry);

        brelse(&c.b);

        if (error >= 0)
            error = ext4_bread(dir, block, false, &leaf);

        if (error) {
            close_tree(&t);
            return error;
        }

        bool done = ext4_insert_entry(dir, leaf.data, name, inode);

        if (done)
            ext4_dirty_dir_block(dir, &leaf);
        else if (f->entries->count == f->entries->limit)
            error = split_index(dir, &t);
        else
            error = split_leaf(dir, &t, &leaf);

        brelse(&leaf);
        close_tree(&t);

        if (error || done) return error;
    }
}

int ext4_htree_create(struct inode* dir) {
    struct super_block* sb = dir->sb;
    struct ext4_super* es = EXT4_SB(sb)->es;
    struct ext4_cursor c = { .dir = dir };
    struct ext4_dirent* entry;
    struct buffer first, second;
    u64 block;
    int error;

    if (es->def_hash_version > HASH_TEA) return -EAGAIN;

    while ((error = ext4_current_entry(&c, &entry)) == 1)
        ext4_advance(&c, entry);

    brelse(&c.b);

    if (error) return error;

    struct place* places = kcalloc(sb->blocksize / EXT4_DIR_REC_LEN(1), sizeof(*places));

    error = places ? ext4_bread(dir, 0, false, &first) : -ENOMEM;

    if (!error) {
        struct ext4_dirent* dot = (struct ext4_dirent*)first.data;
        struct ext4_dirent* dotdot = (struct ext4_dirent*)(first.data + dot->rec_len);

        // Old systems can have left something else there
        if (dot->rec_len != 12 || dot->name_len != 1 || dot->name[0] != '.' || dotdot->name_len != 2 ||
            memcmp(dotdot->name, "..", 2))
            error = -EAGAIN;

        if (!error)
            error = ext4_append_dir_block(dir, &block, &second);

        if (!error) {
            u32 count = 0;

            for (u32 offset = 12 + dotdot->rec_len; offset < ext4_dir_room(sb);) {
                entry = (struct ext4_dirent*)(first.data + offset);

                if (entry->inode)
                    places[count++] = (struct place) { 0, offset, EXT4_DIR_REC_LEN(entry->name_len) };

                offset += entry->rec_len;
            }

            write_entries(sb, second.data, first.data, places, count);
            memset(first.data + ROOT_INFO, 0, sb->blocksize - ROOT_INFO);
            dotdot->rec_len = sb->blocksize - 12;
            *info_of(&first) = (struct root_info) { .hash_version = es->def_hash_version, .info_length = 8 };

            struct index_entry* entries = entries_of(first.data, true);

            entries->limit = max_entries(sb, true);
            entries->count = 1;
            entries->block = block;
            EXT4_I(dir)->flags |= EXT4_INDEX_FL;
            ext4_dirty_dir_block(dir, &first);
            ext4_dirty_dir_block(dir, &second);
            brelse(&second);
        }

        brelse(&first);
    }

    kfree(places);

    return error;
}

// The blocks of the index become empty ones for names
int ext4_htree_remove(struct inode* dir) {
    struct super_block* sb = dir->sb;

    for (u64 block = 0; block < dir->size >> sb->blkbits; block++) {
        struct buffer b;
        int error = ext4_bread(dir, block, false, &b);

        if (error) return error;

        int offset = ext4_index_offset(b.data, sb->blocksize);

        if (offset) {
            u32 start = offset == ROOT_ENTRIES ? 12 : 0;

            memset(b.data + (start ? ROOT_INFO : 0), 0, sb->blocksize - (start ? ROOT_INFO : 0));
            ((struct ext4_dirent*)(b.data + start))->rec_len = ext4_dir_room(sb) - start;
            ext4_init_dir_tail(sb, b.data);

            // The checksum is different without the flag
            EXT4_I(dir)->flags &= ~EXT4_INDEX_FL;
            ext4_dirty_dir_block(dir, &b);
            EXT4_I(dir)->flags |= EXT4_INDEX_FL;
        }

        brelse(&b);
    }

    EXT4_I(dir)->flags &= ~EXT4_INDEX_FL;
    EXT4_I(dir)->room_hint = 0;

    return 0;
}

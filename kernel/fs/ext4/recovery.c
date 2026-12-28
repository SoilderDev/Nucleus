#include "ext4.h"

// Reads the journal: where it is, and after a crash, what has to be written from it

static int check_journal(struct super_block* sb, struct jbd2_layout* l, u64 blocks) {
    const struct jbd2_super* js = l->super;
    u32 type = be32(js->header.type), incompat = be32(js->incompat);

    if (js->header.magic != be32(JBD2_MAGIC) || (type != JBD2_SUPER_V1 && type != JBD2_SUPER_V2) ||
        be32(js->blocksize) != sb->blocksize || be32(js->maxlen) > blocks || !js->first ||
        be32(js->first) >= be32(js->maxlen) || be32(js->start) >= be32(js->maxlen)) {
        pr_err("ext4: %s: the journal is damaged\n", sb->bdev->dev.name);
        return -EINVAL;
    }

    if (type == JBD2_SUPER_V2 && (incompat & ~0x3F)) {
        pr_err("ext4: %s: the journal has unknown features (%x)\n", sb->bdev->dev.name, incompat);
        return -EINVAL;
    }

    l->maxlen = be32(js->maxlen);
    l->first = be32(js->first);
    l->last = l->maxlen;
    l->csum_seed = crc32c(~0U, js->uuid, 16);

    if (jbd2_has(l, JBD2_INCOMPAT_FAST_COMMIT)) {
        u32 fast = js->fast_blocks ? be32(js->fast_blocks) : 256;

        if (fast < l->maxlen - l->first)
            l->last -= fast;
    }

    if (jbd2_has_csum(l)) {
        struct jbd2_super* copy = kmalloc(sizeof(*copy));

        if (!copy) return -ENOMEM;

        *copy = *js;
        copy->checksum = 0;

        bool good = crc32c(~0U, copy, sizeof(*copy)) == be32(js->checksum);

        kfree(copy);

        if (!good) {
            pr_err("ext4: %s: the checksum of the journal is wrong\n", sb->bdev->dev.name);
            return -EINVAL;
        }
    }

    // Too small to hold what one operation may change
    return l->last - l->first < 256 ? -EINVAL : 0;
}

static int find_runs(struct inode* inode, struct jbd2_layout* l, u32 blocks) {
    u32 room = 0;

    for (u32 block = 0; block < blocks;) {
        struct block_map map = { 0 };
        int error = ext4_map_blocks(inode, block, blocks - block, false, &map);

        if (error) return error;
        if (!map.phys) return -EINVAL;

        if (l->run_count == room) {
            struct jbd2_run* runs = kcalloc(room * 2 + 8, sizeof(*runs));

            if (!runs) return -ENOMEM;

            if (room)
                memcpy(runs, l->runs, room * sizeof(*runs));

            kfree(l->runs);
            l->runs = runs;
            room = room * 2 + 8;
        }

        l->runs[l->run_count++] = (struct jbd2_run) { map.phys, block, map.count };
        block += map.count;
    }

    return 0;
}

int jbd2_load(struct super_block* sb, struct jbd2_layout* l) {
    struct inode* inode;
    u32 ino = EXT4_SB(sb)->es->journal_inum;

    memset(l, 0, sizeof(*l));

    if (!ino) {
        pr_err("ext4: %s: a journal on another device is not supported\n", sb->bdev->dev.name);
        return -EINVAL;
    }

    int error = ext4_iget(sb, ino, true, false, &inode);

    if (error) return error;

    u64 blocks = inode->size >> sb->blkbits;

    l->super = kmalloc(sb->blocksize);
    error = !l->super ? -ENOMEM : !S_ISREG(inode->mode) || !blocks || blocks > UINT32_MAX ? -EINVAL :
            find_runs(inode, l, blocks);
    iput(inode);

    // Not through the cache, which knows nothing about what journal.c writes
    if (!error)
        error = blkdev_rw(sb->bdev, REQ_OP_READ, jbd2_phys(l, 0) << sb->blkbits, l->super, sb->blocksize);

    if (!error)
        error = check_journal(sb, l, blocks);

    if (error)
        jbd2_unload(l);

    return error;
}

void jbd2_unload(struct jbd2_layout* l) {
    kfree(l->runs);
    kfree(l->super);
    memset(l, 0, sizeof(*l));
}

u64 jbd2_phys(const struct jbd2_layout* l, u32 block) {
    u32 low = 0, high = l->run_count - 1;

    while (low < high) {
        u32 middle = (low + high + 1) / 2;

        if (l->runs[middle].start <= block)
            low = middle;
        else
            high = middle - 1;
    }

    return l->runs[low].phys + (block - l->runs[low].start);
}

bool jbd2_has(const struct jbd2_layout* l, u32 incompat) {
    return l->super->header.type == be32(JBD2_SUPER_V2) && (be32(l->super->incompat) & incompat);
}

bool jbd2_has_csum(const struct jbd2_layout* l) {
    return jbd2_has(l, JBD2_INCOMPAT_CSUM_V2 | JBD2_INCOMPAT_CSUM_V3);
}

u32 jbd2_tag_size(const struct jbd2_layout* l) {
    if (jbd2_has(l, JBD2_INCOMPAT_CSUM_V3)) return 16;

    return 8 + (jbd2_has(l, JBD2_INCOMPAT_CSUM_V2) ? 2 : 0) + (jbd2_has(l, JBD2_INCOMPAT_64BIT) ? 4 : 0);
}

int jbd2_write_super(struct super_block* sb, struct jbd2_layout* l) {
    l->super->checksum = 0;

    if (jbd2_has_csum(l))
        l->super->checksum = be32(crc32c(~0U, l->super, sizeof(*l->super)));

    // Those that it refers to have to be there already, and nothing may overtake it
    int error = blkdev_issue_flush(sb->bdev);

    if (!error)
        error = blkdev_rw(sb->bdev, REQ_OP_WRITE, jbd2_phys(l, 0) << sb->blkbits, l->super, sb->blocksize);

    return error ? error : blkdev_issue_flush(sb->bdev);
}

// Recovery --------------------------------------------------------------------

// A block that must not be written from this transaction or an older one
struct revoked {
    struct revoked* next;
    u64 block;
    u32 sequence;
};

#define REVOKED_BUCKETS 256

struct recovery {
    struct super_block* sb;
    struct jbd2_layout layout;
    u32 end;                        // the first transaction that is not complete
    struct revoked* revoked[REVOKED_BUCKETS];
    u32 written;
    u8* block;                      // for descriptors
    u8* data;
};

enum pass { PASS_SCAN, PASS_REVOKE, PASS_REPLAY };

static int read_log(struct recovery* r, u32 block, void* data) {
    return blkdev_rw(r->sb->bdev, REQ_OP_READ, jbd2_phys(&r->layout, block) << r->sb->blkbits, data, r->sb->blocksize);
}

static u32 advance(const struct jbd2_layout* l, u32 block, u32 count) {
    block += count;

    return block >= l->last ? block - l->last + l->first : block;
}

// The checksum is in the last bytes of the block
static bool check_tail(struct recovery* r, u8* block) {
    u32* tail = (u32*)(block + r->sb->blocksize - 4);

    if (!jbd2_has_csum(&r->layout)) return true;

    u32 stored = *tail;

    *tail = 0;

    bool good = crc32c(r->layout.csum_seed, block, r->sb->blocksize) == be32(stored);

    *tail = stored;

    return good;
}

static bool check_commit(struct recovery* r) {
    struct jbd2_commit* commit = (struct jbd2_commit*)r->block;

    if (!jbd2_has_csum(&r->layout)) return true;

    u32 stored = commit->checksum[0];

    commit->checksum[0] = 0;

    return crc32c(r->layout.csum_seed, r->block, r->sb->blocksize) == be32(stored);
}

struct tag {
    u64 block;
    u32 flags, sum;
};

// Reads the tag at *offset of a descriptor and goes to the next one. False at the end.
static bool next_tag(struct recovery* r, u32* offset, struct tag* tag) {
    const struct jbd2_layout* l = &r->layout;
    u32 size = jbd2_tag_size(l), room = r->sb->blocksize - (jbd2_has_csum(l) ? 4 : 0);

    if (*offset + size > room) return false;

    const u8* at = r->block + *offset;
    const u32* words = (const u32*)at;

    tag->block = be32(words[0]);

    if (jbd2_has(l, JBD2_INCOMPAT_CSUM_V3)) {
        tag->flags = be32(words[1]);
        tag->sum = be32(words[3]);
        tag->block |= jbd2_has(l, JBD2_INCOMPAT_64BIT) ? (u64)be32(words[2]) << 32 : 0;
    } else {
        tag->sum = be16(((const u16*)at)[2]);
        tag->flags = be16(((const u16*)at)[3]);
        tag->block |= jbd2_has(l, JBD2_INCOMPAT_64BIT) ? (u64)be32(words[2]) << 32 : 0;
    }

    *offset += size + (tag->flags & JBD2_FLAG_SAME_UUID ? 0 : 16);

    return true;
}

static int add_revoked(struct recovery* r, u64 block, u32 sequence) {
    struct revoked** bucket = &r->revoked[block % REVOKED_BUCKETS];
    struct revoked* entry = *bucket;

    while (entry && entry->block != block)
        entry = entry->next;

    if (!entry) {
        entry = kzalloc(sizeof(*entry));

        if (!entry) return -ENOMEM;

        entry->block = block;
        entry->sequence = sequence;
        entry->next = *bucket;
        *bucket = entry;
    }

    if ((i32)(sequence - entry->sequence) > 0)
        entry->sequence = sequence;

    return 0;
}

static bool is_revoked(struct recovery* r, u64 block, u32 sequence) {
    for (struct revoked* entry = r->revoked[block % REVOKED_BUCKETS]; entry; entry = entry->next) {
        if (entry->block == block) return (i32)(sequence - entry->sequence) <= 0;
    }

    return false;
}

static int read_revokes(struct recovery* r, u32 sequence) {
    bool wide = jbd2_has(&r->layout, JBD2_INCOMPAT_64BIT);
    u32 offset = sizeof(struct jbd2_header), size = be32(*(u32*)(r->block + offset));

    if (size > r->sb->blocksize || !check_tail(r, r->block)) return -EIO;

    for (offset += 4; offset + (wide ? 8 : 4) <= size; offset += wide ? 8 : 4) {
        const u32* number = (const u32*)(r->block + offset);
        u64 block = wide ? (u64)be32(number[0]) << 32 | be32(number[1]) : be32(number[0]);
        int error = add_revoked(r, block, sequence);

        if (error) return error;
    }

    return 0;
}

static int replay_block(struct recovery* r, u32 from, const struct tag* tag, u32 sequence) {
    struct buffer home;

    if (is_revoked(r, tag->block, sequence)) return 0;

    int error = read_log(r, from, r->data);

    if (error) return error;

    if (jbd2_has_csum(&r->layout)) {
        u32 number = be32(sequence);
        u32 sum = crc32c(crc32c(r->layout.csum_seed, &number, 4), r->data, r->sb->blocksize);

        if (jbd2_has(&r->layout, JBD2_INCOMPAT_CSUM_V3) ? sum != tag->sum : (u16)sum != tag->sum) {
            pr_err("ext4: %s: the copy of block %llu in the journal is damaged\n", r->sb->bdev->dev.name, tag->block);
            return -EIO;
        }
    }

    if (tag->flags & JBD2_FLAG_ESCAPE)
        *(u32*)r->data = be32(JBD2_MAGIC);

    error = sb_bread(r->sb, tag->block, &home);

    if (error) return error;

    memcpy(home.data, r->data, r->sb->blocksize);
    mark_buffer_dirty(r->sb, &home);
    brelse(&home);
    r->written++;

    return 0;
}

// Goes through the journal from its start. The first pass finds out where it ends.
static int run_pass(struct recovery* r, enum pass pass) {
    struct jbd2_layout* l = &r->layout;
    u32 at = be32(l->super->start), sequence = be32(l->super->sequence);
    u32 seen = 0;                   // blocks, as it could go round for ever

    while (pass == PASS_SCAN ? seen < l->last - l->first : sequence != r->end) {
        struct jbd2_header* header = (struct jbd2_header*)r->block;
        int error = read_log(r, at, r->block);

        if (error) return error;
        if (header->magic != be32(JBD2_MAGIC) || header->sequence != be32(sequence)) break;

        at = advance(l, at, 1);
        seen++;

        switch (be32(header->type)) {
        case JBD2_DESCRIPTOR: {
            u32 offset = sizeof(*header);
            struct tag tag;

            if (!check_tail(r, r->block)) {
                if (pass == PASS_SCAN) goto end;
                return -EIO;
            }

            while (next_tag(r, &offset, &tag)) {
                if (pass == PASS_REPLAY && (error = replay_block(r, at, &tag, sequence))) return error;

                at = advance(l, at, 1);
                seen++;

                if (tag.flags & JBD2_FLAG_LAST) break;
            }

            break;
        }

        case JBD2_REVOKE:
            if (pass == PASS_REVOKE && (error = read_revokes(r, sequence))) return error;
            break;

        case JBD2_COMMIT:
            if (pass == PASS_SCAN && !check_commit(r)) goto end;

            sequence++;
            break;

        default: goto end;
        }
    }

end:
    if (pass == PASS_SCAN)
        r->end = sequence;

    return 0;
}

static int replay(struct recovery* r) {
    struct super_block* sb = r->sb;
    int error = run_pass(r, PASS_SCAN);

    if (!error)
        error = run_pass(r, PASS_REVOKE);

    if (!error)
        error = run_pass(r, PASS_REPLAY);

    if (!error)
        error = filemap_write_and_wait(&sb->bdev->mapping, 0, UINT64_MAX);

    if (error) return error;

    // There may be parts of a transaction with the next number
    r->layout.super->start = 0;
    r->layout.super->sequence = be32(r->end + 1);

    return jbd2_write_super(sb, &r->layout);
}

int ext4_journal_recover(struct super_block* sb) {
    struct ext4_sb* sbi = EXT4_SB(sb);
    struct recovery* r = kzalloc(sizeof(*r));
    cstr name = sb->bdev->dev.name;

    if (!r) return -ENOMEM;

    if (bdev_read_only(sb->bdev)) {
        pr_err("ext4: %s: has to be recovered, but the device is read-only. Try the option \"noload\".\n", name);
        kfree(r);
        return -EROFS;
    }

    r->sb = sb;
    r->block = kmalloc(sb->blocksize);
    r->data = kmalloc(sb->blocksize);

    int error = r->block && r->data ? jbd2_load(sb, &r->layout) : -ENOMEM;

    if (!error && r->layout.super->start) {
        if (jbd2_has(&r->layout, JBD2_INCOMPAT_FAST_COMMIT)) {
            pr_err("ext4: %s: has fast commits in its journal, run e2fsck\n", name);
            error = -EINVAL;
        } else {
            error = replay(r);
        }
    }

    if (!error) {
        // This was the state when the journal was started, and may be in the superblock again
        sbi->es->feature_incompat &= ~INCOMPAT_RECOVER;
        ext4_init_seed(sb);
        ext4_dirty_super(sb);
        error = filemap_write_and_wait(&sb->bdev->mapping, 0, UINT64_MAX);
    }

    if (error)
        pr_err("ext4: %s: cannot recover from the journal: error %d\n", name, -error);
    else
        pr_notice("ext4: %s: recovery complete, %u blocks written\n", name, r->written);

    for (u32 i = 0; i < REVOKED_BUCKETS; i++) {
        while (r->revoked[i]) {
            struct revoked* entry = r->revoked[i];

            r->revoked[i] = entry->next;
            kfree(entry);
        }
    }

    jbd2_unload(&r->layout);
    kfree(r->block);
    kfree(r->data);
    kfree(r);

    return error;
}

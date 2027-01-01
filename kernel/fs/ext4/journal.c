#include <nucleus/mem/vmalloc.h>
#include <nucleus/time/timer.h>
#include <nucleus/util/completion.h>
#include <nucleus/util/wait.h>
#include "ext4.h"

extern u64 hhdm_offset;

// Changes of metadata are collected in a transaction, for some seconds or until somebody
// wants to be sure that they are on the disk. A thread then writes the transaction to the
// journal in one piece ("commit"). The blocks get to their real places later
// ("checkpoint"), which empties the journal. After a crash, recovery.c does that.
//
// Until then, the disk has old contents at those places. So the pages of the blocks stay
// in memory, but they are not marked as dirty, which would have them written too early.

#define BUCKETS 1024
#define MAX_TRANSACTION 2048        // blocks
#define MAX_LOGGED 8192             // blocks that wait for a checkpoint
#define IDLE_TIME (30 * TIMER_HZ)   // until a checkpoint without need
#define REVOKES_PER_CHUNK 510

struct journal_block {
    struct journal_block* next;     // in the bucket
    struct buffer buffer;           // the current contents, with a reference
    void* room;                     // for the next copy, if it is in the running transaction
    bool committing;
    void* logged;                   // the last copy in the journal, if not at its real place yet
    struct list_head node;          // in the running transaction
    struct list_head logged_node;
};

struct revoke_chunk {
    struct revoke_chunk* next;
    u32 count;
    u64 blocks[REVOKES_PER_CHUNK];
};

struct freed_blocks {
    struct freed_blocks* next;
    u64 block;
    u32 count;
};

struct ordered_inode {
    struct ordered_inode* next;
    u64 ino;
};

// A block as it was at the end of a transaction
struct frozen {
    struct journal_block* jb;
    u64 block;
    void* data;
};

struct transaction {
    u32 tid;
    u64 started;                    // tick of the first change
    struct list_head blocks;
    u32 count;
    struct revoke_chunk* revokes;   // recovery must not write these blocks from older transactions
    u32 revoke_count;
    struct freed_blocks* freed;
    struct ordered_inode* ordered;
    struct frozen* frozen;          // `count` of them, once it is being committed
};

struct journal {
    struct super_block* sb;
    struct jbd2_layout layout;

    spinlock_t lock;                // everything up to `buckets`
    struct transaction* running;
    u32 handles;                    // that are open now
    bool locked;                    // no new ones, the contents are being copied
    u32 requested, committed;       // numbers of transactions
    bool aborted;
    bool stopping, stopped;
    struct journal_block* buckets[BUCKETS];

    wait_queue_head_t wait;         // for all of the above
    wait_queue_head_t thread_wait;

    // Only for the thread
    struct list_head logged;
    u32 logged_count;
    u32 head;                       // where the next transaction goes
    u32 used;                       // blocks from the start of the oldest one
    u64 last_commit;                // tick
};

static struct journal* journal_of(struct super_block* sb) {
    return EXT4_SB(sb)->journal;
}

static bool is_aborted(struct journal* j) {
    return __atomic_load_n(&j->aborted, __ATOMIC_ACQUIRE);
}

static u32 capacity(const struct journal* j) {
    return j->layout.last - j->layout.first;
}

static u32 transaction_limit(const struct journal* j) {
    return capacity(j) / 4 < MAX_TRANSACTION ? capacity(j) / 4 : MAX_TRANSACTION;
}

static bool reached(u32 tid, u32 wanted) {
    return (i32)(tid - wanted) >= 0;
}

// Nothing more gets to the disk, so that it stays as it was after the last commit
static void abort_journal(struct journal* j, cstr reason) {
    if (__atomic_exchange_n(&j->aborted, true, __ATOMIC_ACQ_REL)) return;

    pr_crit("ext4: %s: %s: the journal is stopped, now read-only\n", j->sb->bdev->dev.name, reason);
    j->sb->flags |= SB_RDONLY;
    EXT4_SB(j->sb)->mount_state |= EXT4_ERROR_FS;
    wake_up_all(&j->wait);
}

// Handles ---------------------------------------------------------------------

static bool can_start(struct journal* j, bool may_wait) {
    return !j->locked && (!may_wait || j->running->count < transaction_limit(j) || j->aborted);
}

static bool start_is_possible(struct journal* j, bool may_wait) {
    u64 flags = lock_acquire_irqsave(&j->lock);
    bool possible = can_start(j, may_wait);

    lock_release_irqrestore(&j->lock, flags);

    return possible;
}

static bool try_start(struct journal* j, bool may_wait) {
    u64 flags = lock_acquire_irqsave(&j->lock);
    bool ok = can_start(j, may_wait);

    if (ok)
        j->handles++;

    lock_release_irqrestore(&j->lock, flags);

    return ok;
}

void ext4_start(struct super_block* sb, bool may_wait) {
    struct journal* j = journal_of(sb);

    if (!j) return;

    if (current->journal != j) {
        // Not in one step, as wait_event() can look at its condition more than once
        while (!try_start(j, may_wait))
            wait_event(j->wait, start_is_possible(j, may_wait));

        current->journal = j;
    }

    current->journal_depth++;
}

void ext4_stop(struct super_block* sb) {
    struct journal* j = journal_of(sb);

    if (!j || --current->journal_depth) return;

    current->journal = NULL;

    // With the lock, as the journal can be gone after that
    u64 flags = lock_acquire_irqsave(&j->lock);

    if (!--j->handles && j->locked)
        wake_up_all(&j->wait);

    if (j->running->count >= transaction_limit(j) / 2)
        wake_up_all(&j->thread_wait);

    lock_release_irqrestore(&j->lock, flags);
}

// Blocks ----------------------------------------------------------------------

static struct journal_block** bucket_of(struct journal* j, u64 block) {
    return &j->buckets[(block * 0x9E3779B97F4A7C15ULL >> 32) % BUCKETS];
}

static struct journal_block* find_block(struct journal* j, u64 block) {
    struct journal_block* jb = *bucket_of(j, block);

    while (jb && jb->buffer.block != block)
        jb = jb->next;

    return jb;
}

static void touch(struct transaction* t) {
    if (!t->started)
        t->started = timer_ticks();
}

void ext4_dirty(struct super_block* sb, struct buffer* b) {
    struct journal* j = journal_of(sb);

    if (!j) {
        mark_buffer_dirty(sb, b);
        return;
    }

    if (current->journal != j)
        pr_err("ext4: %s: block %llu is changed without a handle\n", sb->bdev->dev.name, b->block);

    u64 flags = lock_acquire_irqsave(&j->lock);
    struct journal_block* jb = find_block(j, b->block);
    bool known = jb, running = jb && jb->room;

    lock_release_irqrestore(&j->lock, flags);

    if (running) return;

    void* room = ext4_alloc_nofail(sb->blocksize);
    struct journal_block* new = known ? NULL : ext4_alloc_nofail(sizeof(*new));

    for (;;) {
        flags = lock_acquire_irqsave(&j->lock);
        jb = find_block(j, b->block);

        if (jb || new) break;

        // A commit just let go of it
        lock_release_irqrestore(&j->lock, flags);
        new = ext4_alloc_nofail(sizeof(*new));
    }

    if (!jb) {
        jb = new;
        new = NULL;
        jb->buffer = *b;
        jb->next = *bucket_of(j, b->block);
        *bucket_of(j, b->block) = jb;
        INIT_LIST_HEAD(&jb->node);
        INIT_LIST_HEAD(&jb->logged_node);
        get_cache_page(b->page);
    }

    if (!jb->room) {
        jb->room = room;
        room = NULL;
        list_add_tail(&jb->node, &j->running->blocks);
        j->running->count++;
        touch(j->running);
    }

    lock_release_irqrestore(&j->lock, flags);
    kfree(room);
    kfree(new);
}

// With the lock. Returns what has to be freed after that, if nobody needs it any more.
static struct journal_block* drop_unused(struct journal* j, struct journal_block* jb) {
    if (jb->room || jb->committing || jb->logged) return NULL;

    struct journal_block** link = bucket_of(j, jb->buffer.block);

    while (*link != jb)
        link = &(*link)->next;

    *link = jb->next;

    return jb;
}

static void free_block(struct journal_block* jb) {
    if (!jb) return;

    brelse(&jb->buffer);
    kfree(jb);
}

void ext4_forget(struct super_block* sb, u64 block, u32 count) {
    struct journal* j = journal_of(sb);

    if (!j) {
        sb_forget(sb, block, count);
        return;
    }

    for (u64 i = block; i < block + count; i++) {
        struct revoke_chunk* new = NULL;
        struct journal_block* unused = NULL;
        void* room = NULL;
        u64 flags;

        for (;;) {
            flags = lock_acquire_irqsave(&j->lock);

            struct revoke_chunk* chunk = j->running->revokes;

            if (new || (chunk && chunk->count < REVOKES_PER_CHUNK)) break;

            lock_release_irqrestore(&j->lock, flags);
            new = ext4_alloc_nofail(sizeof(*new));
        }

        struct transaction* t = j->running;
        struct journal_block* jb = find_block(j, i);

        if (jb && jb->room) {
            room = jb->room;
            jb->room = NULL;
            list_del(&jb->node);
            INIT_LIST_HEAD(&jb->node);
            t->count--;
            unused = drop_unused(j, jb);
        }

        if (!t->revokes || t->revokes->count == REVOKES_PER_CHUNK) {
            new->next = t->revokes;
            t->revokes = new;
            new = NULL;
        }

        t->revokes->blocks[t->revokes->count++] = i;
        t->revoke_count++;
        touch(t);
        lock_release_irqrestore(&j->lock, flags);
        kfree(room);
        kfree(new);
        free_block(unused);
    }
}

bool ext4_defer_free(struct super_block* sb, u64 block, u32 count) {
    struct journal* j = journal_of(sb);

    if (!j) return false;

    struct freed_blocks* new = ext4_alloc_nofail(sizeof(*new));

    new->block = block;
    new->count = count;

    u64 flags = lock_acquire_irqsave(&j->lock);

    new->next = j->running->freed;
    j->running->freed = new;
    touch(j->running);
    lock_release_irqrestore(&j->lock, flags);

    return true;
}

// Called with the lock of the inode held
void ext4_order_data(struct inode* inode) {
    struct journal* j = journal_of(inode->sb);
    struct ext4_inode* ei = EXT4_I(inode);

    if (!j || EXT4_SB(inode->sb)->writeback_data) return;

    // It cannot change while there is a handle
    u32 tid = j->running->tid;

    if (ei->ordered_tid == tid) return;

    struct ordered_inode* new = ext4_alloc_nofail(sizeof(*new));

    new->ino = inode->ino;
    ei->ordered_tid = tid;

    u64 flags = lock_acquire_irqsave(&j->lock);

    new->next = j->running->ordered;
    j->running->ordered = new;
    touch(j->running);
    lock_release_irqrestore(&j->lock, flags);
}

// Writing ---------------------------------------------------------------------

struct writer {
    struct super_block* sb;
    struct bio* bio;
    u32 pending;                    // bios, and one for the writer itself
    int error;
    struct completion done;
};

static void put_writer(struct writer* w) {
    if (!__atomic_sub_fetch(&w->pending, 1, __ATOMIC_ACQ_REL))
        complete(&w->done);
}

static void end_write(struct bio* bio) {
    struct writer* w = bio->private_data;

    if (bio->status)
        __atomic_store_n(&w->error, bio->status, __ATOMIC_RELAXED);

    bio_put(bio);
    put_writer(w);
}

static void start_writer(struct writer* w, struct super_block* sb) {
    *w = (struct writer) { .sb = sb, .pending = 1 };
    init_completion(&w->done);
}

static void send(struct writer* w) {
    if (!w->bio) return;

    __atomic_add_fetch(&w->pending, 1, __ATOMIC_RELAXED);
    submit_bio(w->bio);
    w->bio = NULL;
}

static void write_block(struct writer* w, u64 block, const void* data) {
    struct super_block* sb = w->sb;
    u64 sector = block << (sb->blkbits - SECTOR_SHIFT);
    u64 phys = (u64)data - hhdm_offset;

    for (;;) {
        if (w->bio && w->bio->sector + bio_sectors(w->bio) == sector && bio_add_page(w->bio, phys, sb->blocksize))
            return;

        send(w);

        while (!(w->bio = bio_alloc(sb->bdev, BIO_MAX_VECS, REQ_OP_WRITE)))
            timer_sleep_ms(10);

        w->bio->sector = sector;
        w->bio->private_data = w;
        w->bio->end_io = end_write;
    }
}

static int finish_writer(struct writer* w) {
    send(w);

    put_writer(w);
    wait_for_completion(&w->done);

    return w->error;
}

// The super block says that recovery starts here, with this transaction
static int set_tail(struct journal* j, u32 start, u32 tid) {
    j->layout.super->start = be32(start);
    j->layout.super->sequence = be32(tid);

    return jbd2_write_super(j->sb, &j->layout);
}

static void sort_blocks(struct journal_block** blocks, u32 count) {
    for (u32 gap = count / 2; gap; gap /= 2) {
        for (u32 i = gap; i < count; i++) {
            struct journal_block* jb = blocks[i];
            u32 k = i;

            for (; k >= gap && blocks[k - gap]->buffer.block > jb->buffer.block; k -= gap)
                blocks[k] = blocks[k - gap];

            blocks[k] = jb;
        }
    }
}

static void forget_logged(struct journal* j, struct journal_block* jb) {
    u64 flags = lock_acquire_irqsave(&j->lock);
    void* copy = jb->logged;

    jb->logged = NULL;
    list_del(&jb->logged_node);
    INIT_LIST_HEAD(&jb->logged_node);

    struct journal_block* unused = drop_unused(j, jb);

    lock_release_irqrestore(&j->lock, flags);
    j->logged_count--;
    kfree(copy);
    free_block(unused);
}

// Writes all blocks of the journal to their real places. It is empty after that, and
// `tid` goes to its head.
static int checkpoint(struct journal* j, u32 tid) {
    struct journal_block** blocks = kmalloc_array(j->logged_count + 1, sizeof(*blocks));
    struct journal_block* jb;
    struct journal_block* next;
    struct writer w;
    u32 count = 0;

    start_writer(&w, j->sb);

    // What was copied for the commit, as the current contents may belong to the next one
    list_for_each_entry(jb, &j->logged, logged_node) {
        if (blocks)
            blocks[count++] = jb;
        else
            write_block(&w, jb->buffer.block, jb->logged);
    }

    sort_blocks(blocks, count);

    for (u32 i = 0; i < count; i++)
        write_block(&w, blocks[i]->buffer.block, blocks[i]->logged);

    kfree(blocks);

    int error = finish_writer(&w);

    if (!error)
        error = blkdev_issue_flush(j->sb->bdev);

    if (!error)
        error = set_tail(j, j->head, tid);

    if (error) return error;

    j->used = 0;

    list_for_each_entry_safe(jb, next, &j->logged, logged_node)
        forget_logged(j, jb);

    return 0;
}

// Committing ------------------------------------------------------------------

// The blocks of a transaction in the journal
struct log {
    struct journal* j;
    struct transaction* t;
    struct writer w;
    void* temporary;};

static void* temporary_block(struct log* log) {
    u32 size = log->j->sb->blocksize;
    void* block = ext4_alloc_nofail(size);
    void** entry = ext4_alloc_nofail(2 * sizeof(void*));

    entry[0] = log->temporary;
    entry[1] = block;
    log->temporary = entry;

    return block;
}

static void free_temporary(struct log* log) {
    while (log->temporary) {
        void** entry = log->temporary;

        log->temporary = entry[0];
        kfree(entry[1]);
        kfree(entry);
    }
}

static void add_to_log(struct log* log, const void* data) {
    struct journal* j = log->j;

    write_block(&log->w, jbd2_phys(&j->layout, j->head), data);
    j->used++;

    if (++j->head == j->layout.last)
        j->head = j->layout.first;
}

static struct jbd2_header* new_block(struct log* log, u32 type) {
    struct jbd2_header* header = temporary_block(log);

    *header = (struct jbd2_header) { be32(JBD2_MAGIC), be32(type), be32(log->t->tid) };

    return header;
}

static u32 tail_size(const struct journal* j) {
    return jbd2_has_csum(&j->layout) ? 4 : 0;
}

static void sum_block(struct journal* j, void* block) {
    u32 size = j->sb->blocksize;

    if (tail_size(j))
        *(u32*)((u8*)block + size - 4) = be32(crc32c(j->layout.csum_seed, block, size));
}

static u32 tags_per_block(const struct journal* j) {
    // The first tag is followed by the UUID of the file system
    return (j->sb->blocksize - sizeof(struct jbd2_header) - 16 - tail_size(j)) / jbd2_tag_size(&j->layout);
}

static u32 revokes_per_block(const struct journal* j) {
    return (j->sb->blocksize - sizeof(struct jbd2_header) - 4 - tail_size(j)) /
           (jbd2_has(&j->layout, JBD2_INCOMPAT_64BIT) ? 8 : 4);
}

static u32 divide_up(u32 a, u32 b) {
    return (a + b - 1) / b;
}

static u32 log_size(const struct journal* j, const struct transaction* t) {
    return t->count + divide_up(t->count, tags_per_block(j)) + divide_up(t->revoke_count, revokes_per_block(j)) + 1;
}

// Says where a block belongs
static void put_tag(struct log* log, u8* tag, u64 block, const void* data, u32 flags) {
    struct jbd2_layout* l = &log->j->layout;
    u32* words = (u32*)tag;
    u32 sum = 0;

    if (jbd2_has_csum(l)) {
        u32 sequence = be32(log->t->tid);

        sum = crc32c(crc32c(l->csum_seed, &sequence, 4), data, log->j->sb->blocksize);
    }

    words[0] = be32(block);

    if (jbd2_has(l, JBD2_INCOMPAT_CSUM_V3)) {
        words[1] = be32(flags);
        words[2] = be32(block >> 32);
        words[3] = be32(sum);
    } else {
        ((u16*)tag)[2] = be16(sum);
        ((u16*)tag)[3] = be16(flags);

        if (jbd2_has(l, JBD2_INCOMPAT_64BIT))
            words[2] = be32(block >> 32);
    }
}

static void log_blocks(struct log* log) {
    struct journal* j = log->j;
    u32 per_block = tags_per_block(j), size = jbd2_tag_size(&j->layout);
    struct frozen* frozen = log->t->frozen;
    u32 total = log->t->count;

    for (u32 first = 0; first < total; first += per_block) {
        u32 count = total - first < per_block ? total - first : per_block;
        const void** data = ext4_alloc_nofail(per_block * sizeof(void*));
        struct jbd2_header* header = new_block(log, JBD2_DESCRIPTOR);
        u8* tag = (u8*)(header + 1);

        for (u32 i = 0; i < count; i++) {
            const struct frozen* f = &frozen[first + i];
            u32 flags = (i ? JBD2_FLAG_SAME_UUID : 0) | (i + 1 == count ? JBD2_FLAG_LAST : 0);

            data[i] = f->data;

            // It must not look like one of the journal itself
            if (*(u32*)f->data == be32(JBD2_MAGIC)) {
                u32* copy = temporary_block(log);

                memcpy(copy, f->data, j->sb->blocksize);
                *copy = 0;
                data[i] = copy;
                flags |= JBD2_FLAG_ESCAPE;
            }

            put_tag(log, tag, f->block, data[i], flags);
            tag += size;

            if (!i) {
                memcpy(tag, j->layout.super->uuid, 16);
                tag += 16;
            }
        }

        sum_block(j, header);
        add_to_log(log, header);

        for (u32 i = 0; i < count; i++)
            add_to_log(log, data[i]);

        kfree(data);
    }
}

static void log_revokes(struct log* log) {
    struct journal* j = log->j;
    bool wide = jbd2_has(&j->layout, JBD2_INCOMPAT_64BIT);
    struct jbd2_header* header = NULL;
    u32 count = 0;

    for (struct revoke_chunk* chunk = log->t->revokes; chunk; chunk = chunk->next) {
        for (u32 i = 0; i < chunk->count; i++) {
            if (!header) {
                header = new_block(log, JBD2_REVOKE);
                count = 0;
            }

            u32* size = (u32*)(header + 1);

            if (wide)
                ((u64*)(size + 1))[count++] = be64(chunk->blocks[i]);
            else
                size[1 + count++] = be32(chunk->blocks[i]);

            *size = be32(sizeof(*header) + 4 + count * (wide ? 8 : 4));

            if (count == revokes_per_block(j) || (!chunk->next && i + 1 == chunk->count)) {
                sum_block(j, header);
                add_to_log(log, header);
                header = NULL;
            }
        }
    }
}

static int log_commit(struct log* log) {
    struct journal* j = log->j;
    struct jbd2_commit* commit = (struct jbd2_commit*)new_block(log, JBD2_COMMIT);
    i64 now = ktime_get_real_ns();

    commit->seconds = be64(now / NSEC_PER_SEC);
    commit->nanoseconds = be32(now % NSEC_PER_SEC);

    if (tail_size(j))
        commit->checksum[0] = be32(crc32c(j->layout.csum_seed, commit, j->sb->blocksize));

    start_writer(&log->w, j->sb);
    add_to_log(log, commit);

    return finish_writer(&log->w);
}

static int write_log(struct journal* j, struct transaction* t) {
    struct log log = { .j = j, .t = t };

    start_writer(&log.w, j->sb);
    log_blocks(&log);
    log_revokes(&log);

    int error = finish_writer(&log.w);

    // The commit block makes it valid, so everything else has to be there before. This is
    // also for the contents of files.
    if (!error)
        error = blkdev_issue_flush(j->sb->bdev);

    if (!error)
        error = log_commit(&log);

    if (!error)
        error = blkdev_issue_flush(j->sb->bdev);

    free_temporary(&log);

    return error;
}

// New files must not show what the disk had at their blocks before
static void write_ordered(struct journal* j, struct transaction* t) {
    for (struct ordered_inode* o = t->ordered; o && !is_aborted(j); o = o->next) {
        // If it is not in memory any more, it has been written
        struct inode* inode = ilookup_writer(j->sb, o->ino);

        if (inode && inode->mapping)
            filemap_write_and_wait(inode->mapping, 0, UINT64_MAX);

        iput_writer(inode);
    }
}

static bool no_handles(struct journal* j) {
    return !__atomic_load_n(&j->handles, __ATOMIC_ACQUIRE);
}

static void* alloc_array(usize size) {
    void* memory;

    while (!(memory = kvzalloc(size)))
        timer_sleep_ms(10);

    return memory;
}

// Copies the running transaction and starts the next one. Returns NULL if nothing has
// changed: a number that is missing would be the end for recovery.
static struct transaction* freeze(struct journal* j) {
    struct transaction* next = ext4_alloc_nofail(sizeof(*next));
    struct journal_block* jb;
    struct journal_block* after;
    u32 i = 0;

    INIT_LIST_HEAD(&next->blocks);

    u64 flags = lock_acquire_irqsave(&j->lock);
    j->locked = true;
    lock_release_irqrestore(&j->lock, flags);
    wait_event(j->wait, no_handles(j));

    // Nobody else changes anything now
    struct transaction* t = j->running;

    if (t->started) {
        t->frozen = alloc_array((t->count + 1) * sizeof(*t->frozen));

        list_for_each_entry(jb, &t->blocks, node) {
            memcpy(jb->room, jb->buffer.data, j->sb->blocksize);
            t->frozen[i++] = (struct frozen) { jb, jb->buffer.block, jb->room };
        }
    }

    flags = lock_acquire_irqsave(&j->lock);

    list_for_each_entry_safe(jb, after, &t->blocks, node) {
        jb->room = NULL;
        jb->committing = true;
        list_del(&jb->node);
        INIT_LIST_HEAD(&jb->node);
    }

    if (t->started) {
        next->tid = t->tid + 1;
        j->running = next;
        next = NULL;
    } else {
        t = NULL;
    }

    j->locked = false;
    wake_up_all(&j->wait);
    lock_release_irqrestore(&j->lock, flags);
    kfree(next);

    return t;
}

// The copies replace those of older transactions
static void keep_copies(struct journal* j, struct transaction* t, bool failed) {
    for (u32 i = 0; i < t->count; i++) {
        struct journal_block* jb = t->frozen[i].jb;
        struct journal_block* unused = NULL;
        u64 flags = lock_acquire_irqsave(&j->lock);
        void* old = failed ? t->frozen[i].data : jb->logged;

        jb->committing = false;

        if (failed) {
            unused = drop_unused(j, jb);
        } else {
            if (!jb->logged) {
                list_add_tail(&jb->logged_node, &j->logged);
                j->logged_count++;
            }

            jb->logged = t->frozen[i].data;
        }

        lock_release_irqrestore(&j->lock, flags);
        kfree(old);
        free_block(unused);
    }

    kvfree(t->frozen);
}

static void free_transaction(struct journal* j, struct transaction* t) {
    struct super_block* sb = j->sb;

    while (t->revokes) {
        struct revoke_chunk* chunk = t->revokes;

        // They may have other contents soon, which an old copy must not replace
        for (u32 i = 0; i < chunk->count; i++) {
            u64 flags = lock_acquire_irqsave(&j->lock);
            struct journal_block* jb = find_block(j, chunk->blocks[i]);
            bool logged = jb && jb->logged;

            lock_release_irqrestore(&j->lock, flags);

            if (logged)
                forget_logged(j, jb);
        }

        t->revokes = chunk->next;
        kfree(chunk);
    }

    while (t->freed) {
        struct freed_blocks* freed = t->freed;

        ext4_release_pending(sb, freed->block, freed->count);
        t->freed = freed->next;
        kfree(freed);
    }

    while (t->ordered) {
        struct ordered_inode* o = t->ordered;

        t->ordered = o->next;
        kfree(o);
    }

    kfree(t);
}

static bool is_empty(const struct transaction* t) {
    return !t->started;
}

static void commit(struct journal* j) {
    struct transaction* t = freeze(j);

    if (!t) return;

    write_ordered(j, t);

    if (!is_aborted(j)) {
        u32 needed = log_size(j, t);
        int error = 0;

        if (needed + j->used > capacity(j) || j->logged_count > MAX_LOGGED)
            error = checkpoint(j, t->tid);

        if (needed > capacity(j))
            abort_journal(j, "a transaction is too large");
        else if (error || write_log(j, t))
            abort_journal(j, "cannot write");
    }

    u32 tid = t->tid;

    keep_copies(j, t, is_aborted(j));
    free_transaction(j, t);
    j->last_commit = timer_ticks();

    u64 flags = lock_acquire_irqsave(&j->lock);
    j->committed = tid;
    wake_up_all(&j->wait);
    lock_release_irqrestore(&j->lock, flags);
}

// The thread --------------------------------------------------------------------

static bool must_commit(struct journal* j) {
    u64 flags = lock_acquire_irqsave(&j->lock);
    const struct transaction* t = j->running;
    u64 age = t->started ? timer_ticks() - t->started : 0;
    bool result = j->stopping || !reached(j->committed, j->requested) || t->count >= transaction_limit(j) / 2 ||
                  age >= EXT4_SB(j->sb)->commit_interval * (u64)TIMER_HZ;

    lock_release_irqrestore(&j->lock, flags);

    return result;
}

static int journal_thread(void* arg) {
    struct journal* j = arg;

    for (;;) {
        (void)wait_event_interruptible_deadline(j->thread_wait, must_commit(j), timer_ticks() + TIMER_HZ);

        if (must_commit(j))
            commit(j);
        else if (j->logged_count && !is_aborted(j) && timer_ticks() - j->last_commit > IDLE_TIME &&
                 checkpoint(j, j->running->tid))
            abort_journal(j, "cannot write");

        if (__atomic_load_n(&j->stopping, __ATOMIC_ACQUIRE)) break;
    }

    // Nobody has a handle any more, and what was changed before has been committed
    if (!is_aborted(j) && (checkpoint(j, j->running->tid) || set_tail(j, 0, j->running->tid)))
        abort_journal(j, "cannot write");

    u64 flags = lock_acquire_irqsave(&j->lock);
    j->stopped = true;
    wake_up_all(&j->wait);
    lock_release_irqrestore(&j->lock, flags);

    return 0;
}

static bool is_committed(struct journal* j, u32 tid) {
    u64 flags = lock_acquire_irqsave(&j->lock);
    bool result = reached(j->committed, tid) || j->aborted;

    lock_release_irqrestore(&j->lock, flags);

    return result;
}

int ext4_commit(struct super_block* sb) {
    struct journal* j = journal_of(sb);

    if (!j) return 0;

    u64 flags = lock_acquire_irqsave(&j->lock);
    // If nothing has changed since, the last one is enough
    u32 tid = j->running->tid - is_empty(j->running);

    if (!reached(j->requested, tid))
        j->requested = tid;

    lock_release_irqrestore(&j->lock, flags);
    wake_up_all(&j->thread_wait);
    wait_event(j->wait, is_committed(j, tid));

    return is_aborted(j) ? -EIO : 0;
}

// Opening and closing ---------------------------------------------------------

static int set_recover_flag(struct super_block* sb, bool set) {
    struct ext4_sb* sbi = EXT4_SB(sb);

    if (set)
        sbi->es->feature_incompat |= INCOMPAT_RECOVER;
    else
        sbi->es->feature_incompat &= ~INCOMPAT_RECOVER;

    // This is not a part of a transaction
    ext4_dirty_super(sb);

    int error = filemap_write_and_wait(&sb->bdev->mapping, 0, UINT64_MAX);
    int flush = blkdev_issue_flush(sb->bdev);

    return error ? error : flush;
}

// What the journal needs for this file system. Linux does the same.
static void choose_features(struct super_block* sb, struct jbd2_layout* l) {
    struct jbd2_super* js = l->super;
    u32 incompat = be32(js->incompat) & ~(JBD2_INCOMPAT_ASYNC | JBD2_INCOMPAT_CSUM_V2 | JBD2_INCOMPAT_CSUM_V3 |
                                          JBD2_INCOMPAT_FAST_COMMIT);

    l->last = l->maxlen;

    incompat |= JBD2_INCOMPAT_REVOKE;

    if (ext4_has(sb, INCOMPAT_64BIT))
        incompat |= JBD2_INCOMPAT_64BIT;

    if (ext4_has_csum(sb)) {
        incompat |= JBD2_INCOMPAT_CSUM_V3;
        js->checksum_type = JBD2_CHECKSUM_CRC32C;
    }

    js->header.type = be32(JBD2_SUPER_V2);
    js->compat &= ~be32(JBD2_COMPAT_CHECKSUM);
    js->incompat = be32(incompat);
}

int ext4_journal_open(struct super_block* sb) {
    struct ext4_sb* sbi = EXT4_SB(sb);

    if (!ext4_has_compat(sb, COMPAT_HAS_JOURNAL)) return 0;

    struct journal* j = kzalloc(sizeof(*j));
    struct transaction* t = kzalloc(sizeof(*t));
    char name[TASK_COMM_LEN];
    int error = j && t ? jbd2_load(sb, &j->layout) : -ENOMEM;

    if (error) {
        kfree(j);
        kfree(t);
        return error;
    }

    j->sb = sb;
    j->running = t;
    j->head = j->layout.first;
    t->tid = be32(j->layout.super->sequence);
    j->committed = j->requested = t->tid - 1;
    j->last_commit = timer_ticks();
    INIT_LIST_HEAD(&t->blocks);
    INIT_LIST_HEAD(&j->logged);
    init_waitqueue_head(&j->wait);
    init_waitqueue_head(&j->thread_wait);
    choose_features(sb, &j->layout);
    error = set_tail(j, j->head, t->tid);

    if (!error)
        error = set_recover_flag(sb, true);

    if (!error) {
        snprintf(name, sizeof(name), "jbd2/%s", sb->bdev->dev.name);
        sbi->journal = j;

        pid_t pid = kernel_thread(journal_thread, j, name, -1);

        error = pid < 0 ? pid : 0;
    }

    if (error) {
        sbi->journal = NULL;
        jbd2_unload(&j->layout);
        kfree(j);
        kfree(t);
    }

    return error;
}

static bool has_stopped(struct journal* j) {
    u64 flags = lock_acquire_irqsave(&j->lock);
    bool stopped = j->stopped;

    lock_release_irqrestore(&j->lock, flags);

    return stopped;
}

void ext4_journal_close(struct super_block* sb) {
    struct ext4_sb* sbi = EXT4_SB(sb);
    struct journal* j = sbi->journal;
    struct journal_block* jb;
    struct journal_block* next;

    if (!j) return;

    __atomic_store_n(&j->stopping, true, __ATOMIC_RELEASE);
    wake_up_all(&j->thread_wait);
    wait_event(j->wait, has_stopped(j));

    // Only left if it was aborted
    list_for_each_entry_safe(jb, next, &j->logged, logged_node)
        forget_logged(j, jb);

    sbi->journal = NULL;

    // The next mount replays the journal otherwise
    if (!is_aborted(j) && set_recover_flag(sb, false))
        pr_err("ext4: %s: cannot write the superblock\n", sb->bdev->dev.name);

    free_transaction(j, j->running);
    jbd2_unload(&j->layout);
    kfree(j);
}

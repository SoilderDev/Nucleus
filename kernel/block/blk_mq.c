#include "internal.h"

// The scheduler works like mq-deadline: requests go out by sector in one
// direction, reads before writes, and nobody waits much longer than this
#define READ_EXPIRE    (TIMER_HZ / 2)
#define WRITE_EXPIRE   (5 * TIMER_HZ)
#define WRITES_STARVED 2

void blk_mq_init_tag_set(struct blk_mq_tag_set* set) {
    lock_init(&set->lock);
    INIT_LIST_HEAD(&set->queues);
    set->in_flight = 0;
    set->running = false;
    set->again = false;

    if (!set->queue_depth)
        set->queue_depth = 1;

    if (!set->timeout)
        set->timeout = 30 * TIMER_HZ;
}

struct gendisk* blk_mq_alloc_disk(struct blk_mq_tag_set* set, void* queuedata) {
    struct request_queue* q = kzalloc(sizeof(*q));
    struct gendisk* disk = q ? alloc_disk() : NULL;

    if (!disk) {
        kfree(q);
        return NULL;
    }

    q->set = set;
    q->queuedata = queuedata;
    q->disk = disk;
    disk->queue = q;
    INIT_LIST_HEAD(&q->flushes);

    for (int i = 0; i < 2; i++) {
        INIT_LIST_HEAD(&q->sorted[i]);
        INIT_LIST_HEAD(&q->fifo[i]);
    }

    u64 flags = lock_acquire_irqsave(&set->lock);
    list_add_tail(&q->node, &set->queues);
    lock_release_irqrestore(&set->lock, flags);

    return disk;
}

void blk_mq_quiesce(struct request_queue* q) {
    u64 flags = lock_acquire_irqsave(&q->set->lock);
    list_del(&q->node);
    INIT_LIST_HEAD(&q->node);
    lock_release_irqrestore(&q->set->lock, flags);
}

static void request_timeout(struct timer_list* timer) {
    struct request* rq = container_of(timer, struct request, timer);

    rq->queue->set->ops->timeout(rq);
}

static struct request* make_request(struct request_queue* q, struct bio* bio) {
    struct request* rq = kzalloc(sizeof(*rq));
    if (!rq) return NULL;

    rq->queue = q;
    rq->op = bio->op;
    rq->sector = bio->disk_sector;
    rq->nr_sectors = bio_sectors(bio);
    rq->nr_segments = bio->vcnt;
    rq->bio = rq->last_bio = bio;
    rq->deadline = timer_ticks() + (bio->op == REQ_OP_READ ? READ_EXPIRE : WRITE_EXPIRE);
    timer_setup(&rq->timer, request_timeout);

    return rq;
}

static bool may_merge(struct request_queue* q, struct request* rq, u32 sectors, u32 segments) {
    return !rq->nomerge && rq->nr_sectors + sectors <= q->disk->limits.max_sectors &&
           rq->nr_segments + segments <= q->disk->limits.max_segments;
}

static bool fits_behind(struct request_queue* q, struct bio* first, struct bio* second) {
    return limits_allow_gap(&q->disk->limits, &first->vecs[first->vcnt - 1], second->vecs[0].phys);
}

// Adds a bio to a waiting request for the sectors before or behind it
static bool try_merge(struct request_queue* q, struct bio* bio) {
    struct request* rq;
    u32 sectors = bio_sectors(bio);

    if (bio->op == REQ_OP_FLUSH) return false;

    list_for_each_entry(rq, &q->sorted[bio->op], node) {
        bool behind = rq->sector + rq->nr_sectors == bio->disk_sector;
        bool before = bio->disk_sector + sectors == rq->sector;

        if ((!behind && !before) || !may_merge(q, rq, sectors, bio->vcnt)) continue;
        if (behind ? !fits_behind(q, rq->last_bio, bio) : !fits_behind(q, bio, rq->bio)) continue;

        if (behind) {
            rq->last_bio->next = bio;
            rq->last_bio = bio;
        } else {
            bio->next = rq->bio;
            rq->bio = bio;
            rq->sector = bio->disk_sector;
        }

        rq->nr_sectors += sectors;
        rq->nr_segments += bio->vcnt;

        return true;
    }

    return false;
}

static void insert_request(struct request_queue* q, struct request* rq) {
    if (rq->op == REQ_OP_FLUSH) {
        list_add_tail(&rq->node, &q->flushes);
        INIT_LIST_HEAD(&rq->fifo);
        return;
    }

    struct request* next;
    struct list_head* at = &q->sorted[rq->op];

    list_for_each_entry(next, &q->sorted[rq->op], node) {
        if (next->sector > rq->sector) {
            at = &next->node;
            break;
        }
    }

    list_add_tail(&rq->node, at);
    list_add_tail(&rq->fifo, &q->fifo[rq->op]);
}

static struct request* choose_request(struct request_queue* q) {
    if (!list_empty(&q->flushes))
        return list_entry(q->flushes.next, struct request, node);

    bool reads = !list_empty(&q->sorted[REQ_OP_READ]);
    bool writes = !list_empty(&q->sorted[REQ_OP_WRITE]);

    if (!reads && !writes) return NULL;

    enum req_op op = reads && (!writes || q->starved < WRITES_STARVED) ? REQ_OP_READ : REQ_OP_WRITE;
    struct request* oldest = list_entry(q->fifo[op].next, struct request, fifo);
    struct request* rq;

    q->starved = op == REQ_OP_READ && writes ? q->starved + 1 : 0;

    if (timer_ticks() >= oldest->deadline) return oldest;

    // Go on behind the last one, and start again at the front after the end
    list_for_each_entry(rq, &q->sorted[op], node) {
        if (rq->sector >= q->position) return rq;
    }

    return list_entry(q->sorted[op].next, struct request, node);
}

// The next request of any queue, each queue in its turn
static struct request* next_request(struct blk_mq_tag_set* set) {
    struct request_queue* q;

    list_for_each_entry(q, &set->queues, node) {
        struct request* rq = choose_request(q);

        if (!rq) continue;

        list_del(&rq->node);
        list_del(&rq->fifo);

        if (rq->op != REQ_OP_FLUSH)
            q->position = rq->sector + rq->nr_sectors;

        list_del(&q->node);
        list_add_tail(&q->node, &set->queues);

        return rq;
    }

    return NULL;
}

// Gives requests to the driver while it has room. Drivers can end a request at
// once, which leads back here, so only the outermost call does the work.
static void run_queues(struct blk_mq_tag_set* set) {
    u64 flags = lock_acquire_irqsave(&set->lock);

    if (set->running) {
        set->again = true;
        lock_release_irqrestore(&set->lock, flags);
        return;
    }

    set->running = true;

    do {
        struct request* rq;

        set->again = false;

        while (set->in_flight < set->queue_depth && (rq = next_request(set))) {
            set->in_flight++;
            lock_release_irqrestore(&set->lock, flags);
            mod_timer(&rq->timer, timer_ticks() + set->timeout);
            set->ops->queue_rq(rq);
            flags = lock_acquire_irqsave(&set->lock);
        }
    } while (set->again);

    set->running = false;
    lock_release_irqrestore(&set->lock, flags);
}

void blk_mq_submit_bio(struct bio* bio) {
    struct request_queue* q = bio->bdev->disk->queue;
    struct request* rq = make_request(q, bio);

    if (!rq) {
        bio_endio(bio, -ENOMEM);
        return;
    }

    u64 flags = lock_acquire_irqsave(&q->set->lock);
    bool merged = try_merge(q, bio);

    if (!merged)
        insert_request(q, rq);

    lock_release_irqrestore(&q->set->lock, flags);

    if (merged) {
        kfree(rq);
        stats_merge(bio);
    }

    run_queues(q->set);
}

void blk_mq_end_request(struct request* rq, int status) {
    struct request_queue* q = rq->queue;
    struct blk_mq_tag_set* set = q->set;
    struct bio* bio = rq->bio;
    // One bad sector must not make its neighbours fail, so then try them alone
    bool split = status && bio->next;

    del_timer_sync(&rq->timer);

    // Once the last bio has ended, the disk can go away
    u64 flags = lock_acquire_irqsave(&set->lock);
    set->in_flight--;
    lock_release_irqrestore(&set->lock, flags);

    while (bio) {
        struct bio* next = bio->next;
        struct request* single = NULL;

        bio->next = NULL;

        if (split)
            single = make_request(q, bio);

        if (single) {
            single->nomerge = true;
            flags = lock_acquire_irqsave(&set->lock);
            insert_request(q, single);
            lock_release_irqrestore(&set->lock, flags);
        } else {
            bio_endio(bio, status);
        }

        bio = next;
    }

    kfree(rq);
    run_queues(set);
}

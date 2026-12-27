#ifndef _BLK_MQ_H
#define _BLK_MQ_H

#include <nucleus/block/blkdev.h>
#include <nucleus/time/timer.h>

// Request queues: bios for neighbouring sectors become one request, and requests
// reach the driver in an order that keeps a disk head from jumping.

struct blk_mq_tag_set;

struct request {
    struct request_queue* queue;
    enum req_op op;
    sector_t sector;                // on the disk
    u32 nr_sectors;
    u32 nr_segments;
    struct bio* bio;
    struct bio* last_bio;
    bool nomerge;
    u32 retries;                    // for the driver
    u64 deadline;                   // tick at which it goes first
    struct timer_list timer;
    struct list_head node;          // by sector
    struct list_head fifo;          // by age
};

struct blk_mq_ops {
    // Starts a request. Can be called in an interrupt, and is never called again
    // for the same set before it returns. At most queue_depth requests run at a
    // time.
    void (*queue_rq)(struct request* rq);
    // It takes too long. Called in the timer interrupt: only take note, and
    // recover or give up elsewhere. The driver still has to end the request.
    void (*timeout)(struct request* rq);
};

// What queues have in common that share a piece of hardware, such as two disks
// on one cable
struct blk_mq_tag_set {
    const struct blk_mq_ops* ops;
    u32 queue_depth;
    u32 timeout;                    // in ticks
    void* driver_data;

    spinlock_t lock;
    struct list_head queues;
    u32 in_flight;
    bool running;
    bool again;
};

struct request_queue {
    struct blk_mq_tag_set* set;
    void* queuedata;
    struct gendisk* disk;
    struct list_head sorted[2];     // by direction
    struct list_head fifo[2];
    struct list_head flushes;
    sector_t position;              // behind the last request
    u32 starved;                    // how often reads went before writes
    struct list_head node;
};

void blk_mq_init_tag_set(struct blk_mq_tag_set* set);

// A disk with a request queue
struct gendisk* blk_mq_alloc_disk(struct blk_mq_tag_set* set, void* queuedata);

// Ends a request in any context, but not with a lock held that queue_rq() or
// timeout() take
void blk_mq_end_request(struct request* rq, int status);

// Used by the block layer
void blk_mq_submit_bio(struct bio* bio);
void blk_mq_quiesce(struct request_queue* q);

// Walks through the memory of a request
struct req_iterator {
    struct bio* bio;
    u32 index;
};

static inline struct bio_vec* rq_next_segment(struct req_iterator* iter) {
    while (iter->bio && iter->index == iter->bio->vcnt) {
        iter->bio = iter->bio->next;
        iter->index = 0;
    }

    return iter->bio ? &iter->bio->vecs[iter->index++] : NULL;
}

#define rq_for_each_segment(vec, rq, iter) \
    for ((iter) = (struct req_iterator) { (rq)->bio, 0 }; ((vec) = rq_next_segment(&(iter)));)

#endif // _BLK_MQ_H

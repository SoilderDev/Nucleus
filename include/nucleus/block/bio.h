#ifndef _BIO_H
#define _BIO_H

#include <nucleus/kernel.h>
#include <nucleus/errno.h>

// Block devices count in sectors of 512 bytes, whatever the hardware uses
#define SECTOR_SHIFT 9
#define SECTOR_SIZE  (1U << SECTOR_SHIFT)

#define BIO_MAX_VECS 256

typedef u64 sector_t;

enum req_op {
    REQ_OP_READ,
    REQ_OP_WRITE,
    REQ_OP_FLUSH,       // empties the write cache of the device
};

struct block_device;

// A piece of a page
struct bio_vec {
    u64 phys;
    u32 len;
};

// A transfer between consecutive sectors and any pages
struct bio {
    struct bio* next;               // in the same request
    struct block_device* bdev;
    enum req_op op;
    int status;                     // 0 or an error, for end_io
    sector_t sector;                // relative to bdev
    sector_t disk_sector;           // relative to the whole disk
    u32 size;                       // in bytes
    u32 vcnt, max_vecs;
    u64 started;                    // tick
    void (*end_io)(struct bio* bio); // in any context
    void* private_data;
    struct bio_vec vecs[];
};

static inline u32 bio_sectors(const struct bio* bio) {
    return bio->size >> SECTOR_SHIFT;
}

struct bio* bio_alloc(struct block_device* bdev, u32 max_vecs, enum req_op op);
void bio_put(struct bio* bio);

// Returns false if the page does not fit, or if the device cannot take more in
// one transfer. Submit what there is then, and go on with a new bio.
bool bio_add_page(struct bio* bio, u64 phys, u32 len);

// Starts a transfer. end_io() is called when it is done or has failed.
void submit_bio(struct bio* bio);
// Waits instead, and returns the status
int submit_bio_wait(struct bio* bio);

// For drivers that handle bios themselves
void bio_endio(struct bio* bio, int status);

#endif // _BIO_H

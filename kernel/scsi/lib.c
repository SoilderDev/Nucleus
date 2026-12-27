#include <nucleus/time/timer.h>
#include "internal.h"

// Running commands, and finding out from the answer what to do

#define SENSE_TIMEOUT  5000         // ms
#define BECOMING_READY 30000        // a drive may have to look at a new disc
#define RETRY_DELAY    100

extern u64 hhdm_offset;

int scsi_sense(const struct scsi_cmnd* cmd, u8* asc, u8* ascq) {
    const u8* s = cmd->sense;
    u8 format = s[0] & 0x7F;
    bool fixed = format == 0x70 || format == 0x71;

    if (asc) *asc = 0;
    if (ascq) *ascq = 0;

    if (cmd->sense_len < 4 || (!fixed && format != 0x72 && format != 0x73)) return -1;

    if (!fixed) {
        if (asc) *asc = s[2];
        if (ascq) *ascq = s[3];
    } else if (cmd->sense_len >= 14) {
        if (asc) *asc = s[12];
        if (ascq) *ascq = s[13];
    }

    return fixed ? s[2] & 0xF : s[1] & 0xF;
}

void scsi_copy_data(struct scsi_cmnd* cmd, void* buffer, u32 length) {
    bool writing = cmd->direction == SCSI_WRITE;
    u8* at = buffer;

    if (length > cmd->length)
        length = cmd->length;

    if (!cmd->rq) {
        if (writing)
            memcpy(at, cmd->buffer, length);
        else
            memcpy(cmd->buffer, at, length);

        return;
    }

    struct req_iterator iter;
    struct bio_vec* vec;

    rq_for_each_segment(vec, cmd->rq, iter) {
        void* data = (void*)(vec->phys + hhdm_offset);
        u32 part = vec->len < length ? vec->len : length;

        if (writing)
            memcpy(at, data, part);
        else
            memcpy(data, at, part);

        at += part;
        length -= part;
    }
}

// Asks what was wrong with the last command. With host->lock.
static void request_sense(struct scsi_cmnd* cmd) {
    struct scsi_cmnd ask = {
        .device = cmd->device, .cdb = { REQUEST_SENSE, 0, 0, 0, 18 }, .cdb_len = 6, .direction = SCSI_READ,
        .buffer = cmd->sense, .length = 18, .timeout = SENSE_TIMEOUT,
    };

    memset(cmd->sense, 0, sizeof(cmd->sense));

    if (!cmd->device->host->ops->transfer(&ask) && ask.status == SAM_GOOD)
        cmd->sense_len = ask.transferred;
}

static int run_once(struct scsi_cmnd* cmd) {
    struct scsi_device* sdev = cmd->device;
    struct scsi_host* host = sdev->host;
    int result = -ENODEV;
    u8 asc;

    mutex_lock(&host->lock);
    cmd->status = SAM_GOOD;
    cmd->transferred = cmd->sense_len = 0;

    if (!__atomic_load_n(&host->gone, __ATOMIC_SEQ_CST))
        result = host->ops->transfer(cmd);

    if (!result && cmd->status == SAM_CHECK_CONDITION) {
        if (!cmd->sense_len)
            request_sense(cmd);

        int key = scsi_sense(cmd, &asc, NULL);

        // It is another medium now, or none. The device says so only once.
        if (sdev->removable && ((key == UNIT_ATTENTION && asc == 0x28) || (key == NOT_READY && asc == 0x3A)))
            sdev->changed = true;
    }

    mutex_unlock(&host->lock);

    return result;
}

enum verdict { DONE, RETRY, WAIT, FAILED };

static enum verdict judge(struct scsi_cmnd* cmd, int* error) {
    u8 asc, ascq;

    if (cmd->status == SAM_GOOD) return DONE;
    if (cmd->status == SAM_BUSY || cmd->status == SAM_TASK_SET_FULL) return WAIT;

    *error = -EIO;

    if (cmd->status != SAM_CHECK_CONDITION) return RETRY;

    switch (scsi_sense(cmd, &asc, &ascq)) {
    case NO_SENSE:
    case RECOVERED_ERROR:
        return DONE;
    case NOT_READY:
        if (asc == 0x3A) {
            *error = -ENOMEDIUM;
            return FAILED;
        }

        // On its way: spinning up, looking at the disc
        if (asc == 0x04 && (ascq == 0x01 || ascq == 0x07 || ascq == 0x0A)) return WAIT;

        return FAILED;
    case UNIT_ATTENTION:
        // Data for the old medium must not get to the new one
        return asc == 0x28 && cmd->rq ? FAILED : WAIT;
    case ILLEGAL_REQUEST:
        *error = -EREMOTEIO;
        return FAILED;
    case DATA_PROTECT:
        return FAILED;
    default:
        return RETRY;
    }
}

int scsi_execute(struct scsi_cmnd* cmd) {
    u64 end = timer_ticks() + BECOMING_READY * (u64)TIMER_HZ / 1000;

    for (u32 failed = 0;;) {
        int error = run_once(cmd);
        enum verdict verdict = error ? RETRY : judge(cmd, &error);

        // Reading less than asked for is only fine for descriptions
        if (verdict == DONE && cmd->rq && cmd->transferred < cmd->length) {
            verdict = RETRY;
            error = -EIO;
        }

        if (verdict == DONE) return 0;
        if (error == -ENODEV || verdict == FAILED) return error;

        if (verdict == WAIT) {
            // It has only told some news, and is ready
            bool news = scsi_sense(cmd, NULL, NULL) == UNIT_ATTENTION;

            if ((cmd->nowait && !news) || timer_ticks() >= end || fatal_signal_pending(current)) return -EBUSY;

            timer_sleep_ms(news ? 1 : RETRY_DELAY);
        } else if (failed++ >= cmd->retries) {
            return error;
        }
    }
}

int scsi_command(struct scsi_device* sdev, const u8* cdb, u32 cdb_len, enum scsi_direction direction, void* buffer,
                 u32 length, u32 timeout, u32* transferred) {
    struct scsi_cmnd cmd = {
        .device = sdev, .cdb_len = cdb_len, .direction = direction, .buffer = buffer, .length = length,
        .timeout = timeout, .retries = 2,
    };

    memcpy(cmd.cdb, cdb, cdb_len);

    int result = scsi_execute(&cmd);

    if (transferred)
        *transferred = cmd.transferred;

    return result;
}

// Requests ------------------------------------------------------------------------------

static void scsi_queue_rq(struct request* rq) {
    struct scsi_host* host = rq->queue->set->driver_data;
    u64 flags = lock_acquire_irqsave(&host->queue_lock);

    list_add_tail(&rq->node, &host->queue);
    lock_release_irqrestore(&host->queue_lock, flags);
    wake_up_all(&host->wait);
}

static void scsi_timeout(struct request* rq) {
    (void)rq;                       // never, see scsi_alloc_host()
}

const struct blk_mq_ops scsi_mq_ops = { .queue_rq = scsi_queue_rq, .timeout = scsi_timeout };

static struct request* next_request(struct scsi_host* host) {
    struct request* rq = NULL;
    u64 flags = lock_acquire_irqsave(&host->queue_lock);

    if (!list_empty(&host->queue)) {
        rq = list_entry(host->queue.next, struct request, node);
        list_del(&rq->node);
    }

    lock_release_irqrestore(&host->queue_lock, flags);

    return rq;
}

static int run_request(struct request* rq) {
    struct scsi_device* sdev = rq->queue->queuedata;
    struct scsi_cmnd* cmd = kzalloc(sizeof(*cmd));

    if (!cmd) return -ENOMEM;

    cmd->device = sdev;
    cmd->rq = rq;
    cmd->length = rq->nr_sectors * SECTOR_SIZE;
    cmd->direction = rq->op == REQ_OP_READ ? SCSI_READ : rq->op == REQ_OP_WRITE ? SCSI_WRITE : SCSI_NONE;

    // Until the disk has been closed by all, who may think that it is the old medium
    int result = __atomic_load_n(&sdev->changed, __ATOMIC_ACQUIRE) ? -ENOMEDIUM : sdev->prepare(sdev, rq, cmd);

    if (!result)
        result = scsi_execute(cmd);

    if (result == -EREMOTEIO && rq->op == REQ_OP_FLUSH) {
        // It does not know the command, so it has no cache
        rq->queue->disk->write_cache = false;
        result = 0;
    }

    if (result && result != -ENODEV) {
        u8 asc, ascq;
        int key = scsi_sense(cmd, &asc, &ascq);

        pr_err("%s: I/O error, sector %llu: %d, sense %d %02x/%02x\n", rq->queue->disk->disk_name, rq->sector, result,
               key, asc, ascq);
        result = -EIO;
    }

    kfree(cmd);

    return result;
}

int scsi_queue_thread(void* arg) {
    struct scsi_host* host = arg;

    while (!__atomic_load_n(&host->stopping, __ATOMIC_SEQ_CST)) {
        struct request* rq = next_request(host);

        if (rq)
            blk_mq_end_request(rq, run_request(rq));
        else
            wait_event(host->wait, !list_empty(&host->queue) || __atomic_load_n(&host->stopping, __ATOMIC_SEQ_CST));
    }

    complete(&host->stopped);

    return 0;
}

// Media ---------------------------------------------------------------------------------

int scsi_read_capacity(struct scsi_device* sdev, u64* blocks, u32* block_size) {
    u8 cdb[SCSI_MAX_CDB] = { READ_CAPACITY_10 };
    u8* data = kzalloc(32);
    u32 length;

    if (!data) return -ENOMEM;

    int result = scsi_command(sdev, cdb, 10, SCSI_READ, data, 8, 10000, &length);

    if (!result && length < 8)
        result = -EIO;

    // The number of the last block, and more than 32 bits do not fit
    *blocks = (u64)get_be32(data) + 1;
    *block_size = get_be32(data + 4);

    if (!result && *blocks > UINT32_MAX) {
        cdb[0] = SERVICE_ACTION_IN_16;
        cdb[1] = SAI_READ_CAPACITY_16;
        cdb[13] = 32;
        result = scsi_command(sdev, cdb, 16, SCSI_READ, data, 32, 10000, &length);

        if (!result && length < 12)
            result = -EIO;

        *blocks = get_be64(data) + 1;
        *block_size = get_be32(data + 8);
    }

    kfree(data);

    return result;
}

int scsi_test_medium(struct scsi_device* sdev) {
    static const u8 cdb[6] = { TEST_UNIT_READY };

    return scsi_command(sdev, cdb, sizeof(cdb), SCSI_NONE, NULL, 0, 10000, NULL);
}

int scsi_start_stop(struct scsi_device* sdev, bool start, bool load_eject) {
    u8 cdb[6] = { START_STOP, 0, 0, 0, (start ? 1 : 0) | (load_eject ? 2 : 0) };

    return scsi_command(sdev, cdb, sizeof(cdb), SCSI_NONE, NULL, 0, 60000, NULL);
}

int scsi_lock_medium(struct scsi_device* sdev, bool lock) {
    u8 cdb[6] = { ALLOW_MEDIUM_REMOVAL, 0, 0, 0, lock };

    return scsi_command(sdev, cdb, sizeof(cdb), SCSI_NONE, NULL, 0, 10000, NULL);
}

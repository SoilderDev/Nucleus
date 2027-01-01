#include <nucleus/init.h>
#include <nucleus/irq/irq.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/proc/sched.h>
#include "nvme.h"

// NVMe controllers on PCI Express: queues, transfers and recovery.
//
// A queue is a pair of rings in memory. We write commands into one and tell the controller
// with a register, the "doorbell". It writes answers into the other, in any order. There is
// one queue for commands to the controller itself (admin) and one for all transfers.
//
// If a transfer takes too long, a thread looks whether only the interrupt got lost.
// Otherwise it resets the controller and sends everything again that had no answer.

// Registers [3.1.3]
#define REG_CAP  0x00
#define REG_VS   0x08
#define REG_CC   0x14
#define REG_CSTS 0x1C
#define REG_AQA  0x24
#define REG_ASQ  0x28
#define REG_ACQ  0x30
#define REG_DOORBELLS 0x1000

#define CAP_ENTRIES(cap) (((cap) & 0xFFFF) + 1)
#define CAP_TIMEOUT(cap) (((cap) >> 24 & 0xFF) * 500)
#define CAP_STRIDE(cap)  (4U << ((cap) >> 32 & 0xF))
#define CAP_MPSMIN(cap)  ((cap) >> 48 & 0xF)

#define CC_ENABLE        0x000001U
#define CC_SHUTDOWN      0x004000U
#define CC_SHUTDOWN_MASK 0x00C000U
#define CC_ENTRY_SIZES   0x460000U  // 64 and 16 bytes

#define CSTS_READY       0x1U
#define CSTS_FATAL       0x2U
#define CSTS_SHUTDOWN    0xCU
#define CSTS_SHUT_DOWN   0x8U
#define GONE             0xFFFFFFFFU

#define FEATURE_QUEUES 0x07
#define FEATURE_EVENTS 0x0B
#define EVENTS_WANTED  0x11F        // health warnings and changes of the namespaces

#define ADMIN_ENTRIES 32
#define IO_ENTRIES    128
#define ADMIN_ID      0
#define EVENT_ID      1

#define ADMIN_TIMEOUT 60000         // ms
#define IO_TIMEOUT    30000
#define MAX_RETRIES   4
#define RETRY_DELAY   100
#define SHUTDOWN_MIN  10000
#define SHUTDOWN_MAX  60000
#define DELETE_TIMEOUT 5000
#define BATCH         16

static u32 read32(struct nvme* nvme, u32 at) {
    return *(volatile u32*)(nvme->regs + at);
}

static void write32(struct nvme* nvme, u32 at, u32 value) {
    *(volatile u32*)(nvme->regs + at) = value;
}

// Some controllers cannot do 64 bits at once
static u64 read64(struct nvme* nvme, u32 at) {
    u32 low = read32(nvme, at);

    return low | (u64)read32(nvme, at + 4) << 32;
}

static void write64(struct nvme* nvme, u32 at, u64 value) {
    write32(nvme, at, value);
    write32(nvme, at + 4, value >> 32);
}

static bool wait_status(struct nvme* nvme, u32 mask, u32 value, u32 ms) {
    u64 end = timer_ticks() + ms;

    for (;;) {
        bool late = timer_ticks() > end;
        u32 status = read32(nvme, REG_CSTS);

        if (status == GONE) return false;
        if ((status & mask) == value) return true;
        if (late || (value == CSTS_READY && (status & CSTS_FATAL))) return false;

        timer_sleep_ms(1);
    }
}

// Queues ----------------------------------------------------------------------

static bool alloc_queue(struct nvme_queue* q, u16 number, u16 entries) {
    lock_init(&q->lock);
    q->number = number;
    q->entries = entries;
    q->commands = dma_alloc_coherent(entries * sizeof(*q->commands), DMA_BIT_MASK(64), &q->commands_dma);
    q->answers = dma_alloc_coherent(entries * sizeof(*q->answers), DMA_BIT_MASK(64), &q->answers_dma);

    return q->commands && q->answers;
}

static void start_queue(struct nvme_queue* q) {
    u64 flags = lock_acquire_irqsave(&q->lock);

    memset((void*)q->answers, 0, q->entries * sizeof(*q->answers));
    q->head = q->tail = 0;
    q->phase = 1;
    q->live = true;
    lock_release_irqrestore(&q->lock, flags);
}

static void ring(struct nvme* nvme, struct nvme_queue* q, bool answers, u16 value) {
    // Memory first. x86 keeps the order of writes, so this is only for the compiler.
    __atomic_thread_fence(__ATOMIC_RELEASE);
    write32(nvme, REG_DOORBELLS + (q->number * 2 + answers) * nvme->doorbell_step, value);
}

// With q->lock. There is always room, because there are fewer slots than entries.
static void send(struct nvme* nvme, struct nvme_queue* q, const struct nvme_command* cmd) {
    q->commands[q->tail] = *cmd;
    q->tail = q->tail + 1 == q->entries ? 0 : q->tail + 1;
    ring(nvme, q, false, q->tail);
}

// Takes new answers, up to BATCH. With q->lock.
static u32 take_answers(struct nvme* nvme, struct nvme_queue* q, struct nvme_answer* out) {
    u32 count = 0;

    while (q->live && count < BATCH) {
        volatile struct nvme_answer* answer = &q->answers[q->head];

        // The rest is only valid if this is
        if ((__atomic_load_n(&answer->status, __ATOMIC_ACQUIRE) & 1) != q->phase) break;

        out[count] = (struct nvme_answer) {
            .result = answer->result, .id = answer->id, .status = answer->status >> 1,
        };
        count++;

        if (++q->head == q->entries) {
            q->head = 0;
            q->phase ^= 1;
        }
    }

    if (count)
        ring(nvme, q, true, q->head);

    return count;
}

// Commands for the controller --------------------------------------------------

static u32 poll_admin(struct nvme* nvme) {
    struct nvme_answer answers[BATCH];
    bool done = false;
    u64 flags = lock_acquire_irqsave(&nvme->admin.lock);
    u32 count = take_answers(nvme, &nvme->admin, answers);

    for (u32 i = 0; i < count; i++) {
        if (answers[i].id == EVENT_ID) {
            // Without a status, it was a bad idea to ask
            if (!answers[i].status) {
                nvme->event_info = answers[i].result;
                nvme_wake(&nvme->scan_wait, &nvme->event);
            }
        } else if (nvme->admin_pending) {
            nvme->admin_pending = false;
            nvme->admin_status = answers[i].status;
            nvme->admin_result = answers[i].result;
            done = true;
        }
    }

    lock_release_irqrestore(&nvme->admin.lock, flags);

    if (done)
        complete(&nvme->admin_done);

    return count;
}

int nvme_admin_locked(struct nvme* nvme, struct nvme_command* cmd, u32* result, u32 timeout_ms) {
    struct nvme_queue* q = &nvme->admin;

    init_completion(&nvme->admin_done);
    cmd->id = ADMIN_ID;

    u64 flags = lock_acquire_irqsave(&q->lock);
    bool live = q->live;

    if (live) {
        nvme->admin_pending = true;
        send(nvme, q, cmd);
    }

    lock_release_irqrestore(&q->lock, flags);

    if (!live) return -ENODEV;

    if (!wait_for_completion_timeout(&nvme->admin_done, timeout_ms ? timeout_ms : ADMIN_TIMEOUT)) {
        if (poll_admin(nvme))
            pr_warn("nvme nvme%d: an interrupt is missing\n", nvme->number);

        flags = lock_acquire_irqsave(&q->lock);
        bool pending = nvme->admin_pending;
        nvme->admin_pending = false;
        lock_release_irqrestore(&q->lock, flags);

        if (pending) {
            pr_err("nvme nvme%d: no answer to command 0x%x\n", nvme->number, cmd->opcode);
            return -ETIMEDOUT;
        }

        wait_for_completion(&nvme->admin_done);
    }

    if (result)
        *result = nvme->admin_result;

    return nvme->admin_status;
}

void nvme_ask_event(struct nvme* nvme) {
    struct nvme_command cmd = { .opcode = NVME_ASYNC_EVENT, .id = EVENT_ID };
    u64 flags = lock_acquire_irqsave(&nvme->admin.lock);

    if (nvme->admin.live)
        send(nvme, &nvme->admin, &cmd);

    lock_release_irqrestore(&nvme->admin.lock, flags);
}

// Transfers --------------------------------------------------------------------

// The memory is a list of pages. The first entry can begin inside of its page, and all but
// the last go up to the end. The block layer takes care of that (virt_boundary_mask).
static bool map_memory(struct nvme_slot* slot, struct request* rq) {
    struct req_iterator iter;
    struct bio_vec* vec;
    u32 count = 0;
    u64 end = 0;

    rq_for_each_segment(vec, rq, iter) {
        u64 phys = vec->phys;
        u32 left = vec->len;

        while (left) {
            u32 part = NVME_PAGE - phys % NVME_PAGE;

            if (part > left)
                part = left;

            // The rest of a page that is already there needs no entry
            if (phys != end || !(phys % NVME_PAGE)) {
                if (count && ((phys | end) % NVME_PAGE || count > NVME_MAX_PAGES)) return false;

                if (count)
                    slot->pages[count - 1] = phys;
                else
                    slot->cmd.prp1 = phys;

                count++;
            }

            phys += part;
            left -= part;
            end = phys;
        }
    }

    slot->cmd.prp2 = count == 2 ? slot->pages[0] : count > 2 ? slot->pages_dma : 0;

    return count > 0;
}

// With io.lock
static void send_slot(struct nvme* nvme, struct nvme_slot* slot) {
    slot->state = SLOT_SENT;
    slot->sent = timer_ticks();
    send(nvme, &nvme->io, &slot->cmd);
}

// With io.lock
static struct request* free_slot(struct nvme* nvme, struct nvme_slot* slot) {
    struct request* rq = slot->rq;

    slot->state = SLOT_FREE;
    slot->rq = NULL;
    nvme->free[nvme->free_count++] = slot - nvme->slots;

    return rq;
}

static void nvme_queue_rq(struct request* rq) {
    struct nvme* nvme = rq->queue->set->driver_data;
    struct nvme_ns* ns = rq->queue->queuedata;
    u64 flags = lock_acquire_irqsave(&nvme->io.lock);
    bool ok = nvme->state != NVME_DEAD && nvme->free_count;

    if (ok) {
        struct nvme_slot* slot = &nvme->slots[nvme->free[--nvme->free_count]];

        slot->state = SLOT_HELD;
        slot->rq = rq;
        slot->cmd = (struct nvme_command) { .opcode = NVME_FLUSH, .id = slot - nvme->slots, .nsid = ns->nsid };

        if (rq->op != REQ_OP_FLUSH) {
            u64 block = rq->sector >> (ns->shift - SECTOR_SHIFT);

            slot->cmd.opcode = rq->op == REQ_OP_WRITE ? NVME_WRITE : NVME_READ;
            slot->cmd.cdw10 = block;
            slot->cmd.cdw11 = block >> 32;
            slot->cmd.cdw12 = (rq->nr_sectors >> (ns->shift - SECTOR_SHIFT)) - 1;
            ok = map_memory(slot, rq);
        }

        if (!ok)
            free_slot(nvme, slot);
        else if (nvme->state == NVME_LIVE)
            send_slot(nvme, slot);
    }

    lock_release_irqrestore(&nvme->io.lock, flags);

    if (!ok)
        blk_mq_end_request(rq, -EIO);
}

static void nvme_timeout(struct request* rq) {
    struct nvme* nvme = rq->queue->set->driver_data;

    nvme_wake(&nvme->wait, &nvme->check);
}

const struct blk_mq_ops nvme_mq_ops = { .queue_rq = nvme_queue_rq, .timeout = nvme_timeout };

// The SSD has already tried its best to read a bad block
static bool may_retry(u16 status, struct request* rq) {
    return status && !(status & NVME_NO_RETRY) && !NVME_IS_MEDIA(status) && rq->retries < MAX_RETRIES;
}

static u32 poll_io(struct nvme* nvme) {
    struct nvme_answer answers[BATCH];
    struct request* done[BATCH];
    u64 flags = lock_acquire_irqsave(&nvme->io.lock);
    u32 count = take_answers(nvme, &nvme->io, answers);

    for (u32 i = 0; i < count; i++) {
        struct nvme_slot* slot = answers[i].id < nvme->tags.queue_depth ? &nvme->slots[answers[i].id] : NULL;

        done[i] = NULL;

        if (!slot || slot->state != SLOT_SENT) {
            pr_err("nvme nvme%d: answer to unknown command %d\n", nvme->number, answers[i].id);
            continue;
        }

        if (may_retry(answers[i].status, slot->rq)) {
            slot->rq->retries++;
            slot->state = SLOT_HELD;
            nvme_wake(&nvme->wait, &nvme->retry);
            continue;
        }

        done[i] = free_slot(nvme, slot);
    }

    lock_release_irqrestore(&nvme->io.lock, flags);

    for (u32 i = 0; i < count; i++) {
        if (!done[i]) continue;

        if (answers[i].status)
            pr_err("%s: I/O error, sector %llu: status 0x%x\n", done[i]->queue->disk->disk_name, done[i]->sector,
                   NVME_STATUS(answers[i].status));

        blk_mq_end_request(done[i], answers[i].status ? -EIO : 0);
    }

    return count;
}

static void nvme_interrupt(interrupt_frame_t* frame, void* ctx) {
    struct nvme* nvme = ctx;

    (void)frame;

    while (poll_admin(nvme) == BATCH);
    while (poll_io(nvme) == BATCH);
}

// Sends what had to wait
static void send_held(struct nvme* nvme) {
    u64 flags = lock_acquire_irqsave(&nvme->io.lock);

    for (u32 i = 0; i < nvme->tags.queue_depth && nvme->state == NVME_LIVE; i++) {
        struct nvme_slot* slot = &nvme->slots[i];

        if (slot->state != SLOT_HELD) continue;

        mod_timer(&slot->rq->timer, timer_ticks() + nvme->tags.timeout);
        send_slot(nvme, slot);
    }

    lock_release_irqrestore(&nvme->io.lock, flags);
}

// Gives up those that were sent too often, or all of them
static void fail_held(struct nvme* nvme, bool all) {
    for (u32 i = 0; i < nvme->tags.queue_depth; i++) {
        struct nvme_slot* slot = &nvme->slots[i];
        struct request* rq = NULL;
        u64 flags = lock_acquire_irqsave(&nvme->io.lock);

        if (slot->state == SLOT_HELD && (all || slot->rq->retries > MAX_RETRIES))
            rq = free_slot(nvme, slot);

        lock_release_irqrestore(&nvme->io.lock, flags);

        if (!rq) continue;

        pr_err("%s: I/O error, sector %llu: the controller does not answer\n", rq->queue->disk->disk_name, rq->sector);
        blk_mq_end_request(rq, -EIO);
    }
}

// Starting and stopping --------------------------------------------------------

// The admin_lock is held in all of these

static void set_state(struct nvme* nvme, enum nvme_state state) {
    u64 flags = lock_acquire_irqsave(&nvme->io.lock);

    __atomic_store_n(&nvme->state, state, __ATOMIC_RELEASE);
    lock_release_irqrestore(&nvme->io.lock, flags);
}

static void stop_queue(struct nvme_queue* q) {
    u64 flags = lock_acquire_irqsave(&q->lock);

    q->live = false;
    lock_release_irqrestore(&q->lock, flags);
}

// Afterwards, the controller does not touch memory any more
static bool stop_controller(struct nvme* nvme) {
    set_state(nvme, NVME_RESETTING);

    u32 config = read32(nvme, REG_CC);
    bool stopped = false;

    if (config != GONE) {
        write32(nvme, REG_CC, config & ~(CC_ENABLE | CC_SHUTDOWN_MASK));
        stopped = wait_status(nvme, CSTS_READY, 0, nvme->ready_ms);
    }

    if (!stopped)
        pci_clear_master(nvme->pdev);

    // Some commands may have been finished
    while (poll_admin(nvme) == BATCH);
    while (poll_io(nvme) == BATCH);
    stop_queue(&nvme->admin);

    u64 flags = lock_acquire_irqsave(&nvme->io.lock);

    nvme->io.live = false;

    for (u32 i = 0; i < nvme->tags.queue_depth; i++) {
        struct nvme_slot* slot = &nvme->slots[i];

        if (slot->state != SLOT_SENT) continue;

        slot->state = SLOT_HELD;
        slot->rq->retries++;
    }

    lock_release_irqrestore(&nvme->io.lock, flags);

    return stopped;
}

static int create_queues(struct nvme* nvme) {
    struct nvme_queue* q = &nvme->io;
    u32 size = (u32)(q->entries - 1) << 16;
    struct nvme_command number = { .opcode = NVME_SET_FEATURES, .cdw10 = FEATURE_QUEUES };
    struct nvme_command answers = {
        .opcode = NVME_CREATE_CQ, .prp1 = q->answers_dma, .cdw10 = size | q->number,
        .cdw11 = 3,                 // in one piece, with interrupt 0
    };
    struct nvme_command commands = {
        .opcode = NVME_CREATE_SQ, .prp1 = q->commands_dma, .cdw10 = size | q->number,
        .cdw11 = (u32)q->number << 16 | 1,
    };

    int result = nvme_admin_locked(nvme, &number, NULL, 0);

    if (!result) {
        start_queue(q);
        result = nvme_admin_locked(nvme, &answers, NULL, 0);
    }

    return result ? result : nvme_admin_locked(nvme, &commands, NULL, 0);
}

static int start_controller(struct nvme* nvme) {
    pci_set_master(nvme->pdev);
    write32(nvme, REG_AQA, (ADMIN_ENTRIES - 1) << 16 | (ADMIN_ENTRIES - 1));
    write64(nvme, REG_ASQ, nvme->admin.commands_dma);
    write64(nvme, REG_ACQ, nvme->admin.answers_dma);
    start_queue(&nvme->admin);
    write32(nvme, REG_CC, CC_ENTRY_SIZES | CC_ENABLE);

    if (!wait_status(nvme, CSTS_READY, CSTS_READY, nvme->ready_ms)) {
        pr_err("nvme nvme%d: does not start, status 0x%x\n", nvme->number, read32(nvme, REG_CSTS));
        return -ENODEV;
    }

    int result = nvme_identify_controller(nvme);

    if (!result)
        result = create_queues(nvme);

    if (!result && nvme->namespace_events) {
        struct nvme_command events = {
            .opcode = NVME_SET_FEATURES, .cdw10 = FEATURE_EVENTS, .cdw11 = EVENTS_WANTED,
        };

        // It also works without them
        if (nvme_admin_locked(nvme, &events, NULL, 0) < 0) return -ETIMEDOUT;
    }

    if (!result)
        nvme_ask_event(nvme);
    else
        pr_err("nvme nvme%d: cannot be set up: %s0x%x\n", nvme->number, result < 0 ? "-" : "status ",
               result < 0 ? -result : result);

    return result;
}

static void reset_controller(struct nvme* nvme) {
    mutex_lock(&nvme->admin_lock);
    __atomic_store_n(&nvme->reset, false, __ATOMIC_RELEASE);

    enum nvme_state state = nvme_state(nvme);

    if (state == NVME_STOPPED || state == NVME_DEAD) {
        mutex_unlock(&nvme->admin_lock);
        return;
    }

    int error = -ENODEV;

    for (int i = 0; i < 2 && error; i++) {
        if (stop_controller(nvme))
            error = start_controller(nvme);
    }

    if (error) {
        pr_crit("nvme nvme%d: the controller does not work, removing it\n", nvme->number);
        stop_controller(nvme);
    }

    set_state(nvme, error ? NVME_DEAD : NVME_LIVE);
    mutex_unlock(&nvme->admin_lock);
    fail_held(nvme, error);
    send_held(nvme);
    nvme_wake(&nvme->scan_wait, &nvme->scan);
}

int nvme_admin(struct nvme* nvme, struct nvme_command* cmd, u32* result, u32 timeout_ms) {
    mutex_lock(&nvme->admin_lock);

    int status = nvme_state(nvme) == NVME_LIVE ? nvme_admin_locked(nvme, cmd, result, timeout_ms) : -ENODEV;

    if (status == -ETIMEDOUT) {
        // The caller frees the memory, so the controller must not use it any more
        stop_controller(nvme);
        nvme_wake(&nvme->wait, &nvme->reset);
    }

    mutex_unlock(&nvme->admin_lock);

    return status;
}

// Some request had no answer for too long
static void check_requests(struct nvme* nvme) {
    if (nvme_state(nvme) != NVME_LIVE) return;

    u32 found = 0, late = 0, count;

    do {
        count = poll_io(nvme);
        found += count;
    } while (count == BATCH);

    if (found)
        pr_warn("nvme nvme%d: an interrupt is missing\n", nvme->number);

    u64 flags = lock_acquire_irqsave(&nvme->io.lock);

    for (u32 i = 0; i < nvme->tags.queue_depth; i++) {
        struct nvme_slot* slot = &nvme->slots[i];

        // The timer was started a little earlier
        if (slot->state == SLOT_SENT && timer_ticks() - slot->sent + 100 >= nvme->tags.timeout)
            late++;
    }

    lock_release_irqrestore(&nvme->io.lock, flags);

    if (!late) return;

    pr_err("nvme nvme%d: %u requests without an answer, status 0x%x, resetting\n", nvme->number, late,
           read32(nvme, REG_CSTS));
    reset_controller(nvme);
}

static int nvme_thread(void* arg) {
    struct nvme* nvme = arg;

    for (;;) {
        if (wait_event_interruptible(nvme->wait, nvme_asked(&nvme->check) || nvme_asked(&nvme->reset) ||
                                     nvme_asked(&nvme->retry))) continue;

        if (nvme_take(&nvme->check))
            check_requests(nvme);

        if (nvme_asked(&nvme->reset))
            reset_controller(nvme);

        if (nvme_take(&nvme->retry)) {
            timer_sleep_ms(RETRY_DELAY);
            send_held(nvme);
        }
    }

    return 0;
}

static void delete_queues(struct nvme* nvme) {
    struct nvme_command commands = { .opcode = NVME_DELETE_SQ, .cdw10 = nvme->io.number };
    struct nvme_command answers = { .opcode = NVME_DELETE_CQ, .cdw10 = nvme->io.number };

    // It has to be in this order. If it fails, the rest is still worth a try.
    if (nvme_admin_locked(nvme, &commands, NULL, DELETE_TIMEOUT) ||
        nvme_admin_locked(nvme, &answers, NULL, DELETE_TIMEOUT))
        pr_warn("nvme nvme%d: cannot delete the queues\n", nvme->number);
}

// SSDs keep tables in memory. If the power goes off without a warning, the next start takes
// longer, and some lose data. All writes are done and flushed already. [3.6.1]
static void nvme_shutdown(struct pci_dev* pdev) {
    struct nvme* nvme = dev_get_drvdata(&pdev->dev);

    if (!nvme) return;

    mutex_lock(&nvme->admin_lock);

    if (nvme_state(nvme) == NVME_LIVE) {
        bool busy = true;

        set_state(nvme, NVME_STOPPED);

        for (int i = 0; i < 2000 && busy; i++) {
            u64 flags = lock_acquire_irqsave(&nvme->io.lock);

            busy = false;

            for (u32 slot = 0; slot < nvme->tags.queue_depth; slot++)
                busy |= nvme->slots[slot].state == SLOT_SENT;

            lock_release_irqrestore(&nvme->io.lock, flags);

            if (busy)
                timer_sleep_ms(1);
        }

        if (busy)
            pr_warn("nvme nvme%d: requests are still running\n", nvme->number);

        delete_queues(nvme);

        u32 limit = nvme->shutdown_ms < SHUTDOWN_MIN ? SHUTDOWN_MIN :
                    nvme->shutdown_ms > SHUTDOWN_MAX ? SHUTDOWN_MAX : nvme->shutdown_ms;

        write32(nvme, REG_CC, (read32(nvme, REG_CC) & ~CC_SHUTDOWN_MASK) | CC_SHUTDOWN);

        if (wait_status(nvme, CSTS_SHUTDOWN, CSTS_SHUT_DOWN, limit))
            pr_info("nvme nvme%d: shut down\n", nvme->number);
        else
            pr_warn("nvme nvme%d: does not shut down, status 0x%x\n", nvme->number, read32(nvme, REG_CSTS));
    }

    mutex_unlock(&nvme->admin_lock);
}

// Finding controllers -----------------------------------------------------------

static bool alloc_memory(struct nvme* nvme, u32 entries) {
    u32 depth = entries - 1;

    nvme->slots = kzalloc(depth * sizeof(*nvme->slots));
    nvme->free = kzalloc(depth);
    nvme->pool = dma_pool_create(NVME_MAX_PAGES * sizeof(u64), NVME_MAX_PAGES * sizeof(u64), DMA_BIT_MASK(64));

    if (!alloc_queue(&nvme->admin, 0, ADMIN_ENTRIES) || !alloc_queue(&nvme->io, 1, entries) || !nvme->slots ||
        !nvme->free || !nvme->pool) return false;

    for (u32 i = 0; i < depth; i++) {
        nvme->slots[i].pages = dma_pool_zalloc(nvme->pool, &nvme->slots[i].pages_dma);
        if (!nvme->slots[i].pages) return false;

        nvme->free[nvme->free_count++] = depth - 1 - i;
    }

    nvme->tags = (struct blk_mq_tag_set) {
        .ops = &nvme_mq_ops, .queue_depth = depth, .timeout = IO_TIMEOUT, .driver_data = nvme,
    };
    blk_mq_init_tag_set(&nvme->tags);

    return true;
}

static void free_nvme(struct nvme* nvme) {
    if (nvme->slots && nvme->pool) {
        for (u32 i = 0; i < nvme->free_count; i++)
            dma_pool_free(nvme->pool, nvme->slots[nvme->free[i]].pages);
    }

    if (nvme->pool)
        dma_pool_destroy(nvme->pool);

    dma_free_coherent(nvme->admin.commands, ADMIN_ENTRIES * sizeof(struct nvme_command));
    dma_free_coherent((void*)nvme->admin.answers, ADMIN_ENTRIES * sizeof(struct nvme_answer));
    dma_free_coherent(nvme->io.commands, nvme->io.entries * sizeof(struct nvme_command));
    dma_free_coherent((void*)nvme->io.answers, nvme->io.entries * sizeof(struct nvme_answer));
    kfree(nvme->slots);
    kfree(nvme->free);

    if (nvme->regs)
        iounmap((void*)nvme->regs);

    kfree(nvme);
}

static int nvme_probe(struct pci_dev* pdev) {
    static int controllers;
    struct pci_area* area = &pdev->areas[0];

    if (!(area->flags & IORESOURCE_MEM)) return -ENODEV;

    struct nvme* nvme = kzalloc(sizeof(*nvme));
    if (!nvme) return -ENOMEM;

    pci_enable_device(pdev);
    nvme->pdev = pdev;
    nvme->regs = ioremap(area->start, area->end - area->start + 1);

    if (!nvme->regs) {
        free_nvme(nvme);
        return -ENOMEM;
    }

    u64 cap = read64(nvme, REG_CAP);
    u32 entries = CAP_ENTRIES(cap) < IO_ENTRIES ? CAP_ENTRIES(cap) : IO_ENTRIES;

    if (cap == ~0ULL || CAP_MPSMIN(cap) || entries < 2) {
        pr_err("nvme %s: not usable, capabilities 0x%llx\n", pdev->dev.name, cap);
        free_nvme(nvme);
        return -ENODEV;
    }

    nvme->number = controllers++;
    nvme->version = read32(nvme, REG_VS);
    nvme->ready_ms = CAP_TIMEOUT(cap) + 1000;
    nvme->doorbell_step = CAP_STRIDE(cap);
    mutex_init(&nvme->admin_lock);
    init_waitqueue_head(&nvme->wait);
    init_waitqueue_head(&nvme->scan_wait);
    init_waitqueue_head(&nvme->ready_wait);
    INIT_LIST_HEAD(&nvme->disks);

    if (!alloc_memory(nvme, entries)) {
        free_nvme(nvme);
        return -ENOMEM;
    }

    // The firmware may have used it, and must have no more commands when we get interrupts
    if (!stop_controller(nvme)) {
        pr_err("nvme %s: cannot be stopped\n", pdev->dev.name);
        free_nvme(nvme);
        return -EIO;
    }

    if (pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_ALL_TYPES) < 1) {
        pr_err("nvme %s: cannot set up the interrupt\n", pdev->dev.name);
        free_nvme(nvme);
        return -EIO;
    }

    // From here on it stays, because there is no way to take the interrupt back
    if (!irq_register(pci_irq_vector(pdev, 0), nvme_interrupt, nvme, "nvme") ||
        nvme_add_controller(nvme) || kernel_thread(nvme_thread, nvme, "nvme", -1) < 0 ||
        kernel_thread(nvme_scan_thread, nvme, "nvme-scan", -1) < 0) {
        pr_err("nvme %s: cannot set up the driver\n", pdev->dev.name);
        return -EIO;
    }

    dev_set_drvdata(&pdev->dev, nvme);
    nvme_wake(&nvme->wait, &nvme->reset);

    // So that init finds the disks, but a broken one does not keep the system from starting
    wait_event_interruptible_deadline(nvme->ready_wait, nvme_asked(&nvme->ready), timer_ticks() + 10 * TIMER_HZ);

    return 0;
}

static const struct pci_device_id nvme_ids[] = {
    { PCI_ANY_ID, PCI_ANY_ID, 0x010802, 0xFFFFFF }, { 0 }
};

static struct pci_driver nvme_driver = {
    .name = "nvme", .id_table = nvme_ids, .probe = nvme_probe, .shutdown = nvme_shutdown,
};

static int nvme_init(void) {
    return pci_register_driver(&nvme_driver);
}

device_initcall(nvme_init);

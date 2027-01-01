#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/arch/io.h>
#include <nucleus/dev/pci.h>
#include <nucleus/irq/irq.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>
#include <nucleus/util/wait.h>
#include "ata.h"

// ATA disks and CD drives on IDE controllers. A controller has two channels with
// two devices each, and a channel does one thing at a time. Data is moved by the
// controller (bus master DMA), or by the CPU if that does not work.
//
// CD drives get SCSI commands in packets (ATAPI). For each, the thread that sends it
// takes the whole channel, and asks for the state without interrupts.

// Registers, relative to the first port
#define REG_DATA    0
#define REG_ERROR   1
#define REG_FEATURE 1
#define REG_COUNT   2
#define REG_LBA_LOW 3
#define REG_LBA_MID 4
#define REG_LBA_HIGH 5
#define REG_DEVICE  6
#define REG_STATUS  7
#define REG_COMMAND 7

#define DEVICE_BASE 0xA0
#define DEVICE_SLAVE 0x10

#define CONTROL_NIEN 0x02       // no interrupts
#define CONTROL_SRST 0x04       // resets both devices

// Bus master registers
#define BM_COMMAND 0
#define BM_STATUS  2
#define BM_TABLE   4

#define BM_START   0x01
#define BM_TO_MEMORY 0x08
#define BM_ERROR   0x02
#define BM_IRQ     0x04
#define BM_SIMPLEX 0x80         // only one channel at a time

#define PRD_END    0x80000000U
#define PRD_BYTES  PAGE_SIZE
#define PRD_BOUNDARY 0x10000    // a piece must not cross a multiple of this

#define LOW_MEMORY (1ULL << 32)
#define BOUNCE_BYTES (ATA_MAX_SECTORS_48 * SECTOR_SIZE)

#define PACKET_BYTES     (ATAPI_MAX_SECTORS * SECTOR_SIZE)
#define PACKET_LIMIT     0xF800 // bytes that a drive may transfer at a time
#define PACKET_SPIN_US   100    // before other tasks may run

// Why a drive wants to transfer something, in the register for the number of sectors
#define REASON_COMMAND   1
#define REASON_TO_HOST   2

#define READY_TIMEOUT_MS 50     // before a command, when nothing should be going on
#define RESET_TIMEOUT_MS 10000  // a disk may have to start its motor
#define MAX_RETRIES      3
#define IRQ_SETTLE_MS    2

extern u64 hhdm_offset;

struct ata_port;

struct ata_device {
    struct ata_port* port;
    struct ata_disk info;       // number 0: master, 1: slave
    bool present;
    u32 packet_length;          // not 0: a CD drive
    bool offline;               // has stopped to answer
    bool dma;
    u32 multiple;               // sectors per interrupt without DMA
};

struct ata_port {
    int id;                     // as in "ata1"
    u16 command, control, bus_master;
    u8 irq;
    struct blk_mq_tag_set set;
    struct ata_device devices[2];
    struct scsi_host* host;
    mutex_t disks_lock;         // for adding and removing disks

    spinlock_t lock;
    struct request* rq;         // the running one
    bool using_dma;
    bool bounced;               // goes through low memory
    struct req_iterator iter;   // CPU transfers: what comes next
    struct bio_vec* vec;
    u32 offset;
    u32 left;                   // sectors

    // The thread takes over after errors
    bool recovering;
    bool timed_out;
    u8 status, error;
    wait_queue_head_t wait;

    // A thread wants the channel for a packet, or has it. A request waits meanwhile.
    bool packet_waiting;
    bool packet_running;
    bool stopped;               // the system goes down, and nobody gets it any more
    struct request* held;
    wait_queue_head_t idle;
    u16* packet;                // data

    u32* prd;                   // list of memory areas for the controller
    u64 prd_phys;
    u64 bounce;
};

static u8 read_status(struct ata_port* port) {
    // Does not acknowledge the interrupt
    return inb(port->control);
}

// Devices need 400 ns before their status is right
static void settle(struct ata_port* port) {
    for (int i = 0; i < 4; i++)
        read_status(port);
}

static bool wait_status(struct ata_port* port, u8 mask, u8 value, u32 ms) {
    // Interrupts can be off, and then the clock stands still
    for (u32 us = 0; us < ms * 1000; us++) {
        if ((read_status(port) & mask) == value) return true;

        udelay(1);
    }

    return false;
}

static void select_device(struct ata_device* dev, u8 bits) {
    outb(dev->port->command + REG_DEVICE, DEVICE_BASE | bits | (dev->info.number ? DEVICE_SLAVE : 0));
    settle(dev->port);
}

// Transfers ---------------------------------------------------------------------

static bool above_4g(struct request* rq) {
    struct req_iterator iter;
    struct bio_vec* vec;

    rq_for_each_segment(vec, rq, iter) {
        if (vec->phys + vec->len > LOW_MEMORY) return true;
    }

    return false;
}

static void copy_bounce(struct ata_port* port, bool to_bounce) {
    u8* bounce = (u8*)(port->bounce + hhdm_offset);
    struct req_iterator iter;
    struct bio_vec* vec;

    rq_for_each_segment(vec, port->rq, iter) {
        void* data = (void*)(vec->phys + hhdm_offset);

        if (to_bounce)
            memcpy(bounce, data, vec->len);
        else
            memcpy(data, bounce, vec->len);

        bounce += vec->len;
    }
}

static u32 add_prd(struct ata_port* port, u32 count, u64 phys, u32 length) {
    while (length) {
        u32 chunk = PRD_BOUNDARY - phys % PRD_BOUNDARY;

        if (chunk > length)
            chunk = length;

        port->prd[count * 2] = phys;
        port->prd[count * 2 + 1] = chunk & 0xFFFF;  // 0 stands for 64 KiB
        count++;
        phys += chunk;
        length -= chunk;
    }

    return count;
}

// Tells the controller where the data is
static bool prepare_dma(struct ata_port* port) {
    struct request* rq = port->rq;
    struct req_iterator iter;
    struct bio_vec* vec;
    u32 count = 0;

    port->bounced = above_4g(rq);

    if (port->bounced && !port->bounce) return false;

    if (port->bounced) {
        if (rq->op == REQ_OP_WRITE)
            copy_bounce(port, true);

        count = add_prd(port, 0, port->bounce, rq->nr_sectors * SECTOR_SIZE);
    } else {
        rq_for_each_segment(vec, rq, iter)
            count = add_prd(port, count, vec->phys, vec->len);
    }

    port->prd[count * 2 - 1] |= PRD_END;
    outb(port->bus_master + BM_COMMAND, 0);
    outl(port->bus_master + BM_TABLE, port->prd_phys);
    outb(port->bus_master + BM_STATUS, BM_ERROR | BM_IRQ);  // clears them

    return true;
}

// Moves one sector with the CPU
static void move_sector(struct ata_port* port) {
    if (!port->vec || port->offset == port->vec->len) {
        port->vec = rq_next_segment(&port->iter);
        port->offset = 0;
    }

    void* data = (void*)(port->vec->phys + hhdm_offset + port->offset);

    if (port->rq->op == REQ_OP_WRITE)
        outsw(port->command + REG_DATA, data, SECTOR_SIZE / 2);
    else
        insw(port->command + REG_DATA, data, SECTOR_SIZE / 2);

    port->offset += SECTOR_SIZE;
    port->left--;
}

// Moves as much as the device transfers for one interrupt
static void move_block(struct ata_port* port) {
    struct ata_device* dev = port->rq->queue->queuedata;

    for (u32 i = 0; i < dev->multiple && port->left; i++)
        move_sector(port);
}

// Lets the thread deal with a problem. The lock is held.
static void start_recovery(struct ata_port* port, bool timed_out) {
    port->status = read_status(port);
    port->error = inb(port->command + REG_ERROR);
    port->timed_out = timed_out;
    __atomic_store_n(&port->recovering, true, __ATOMIC_RELEASE);
    wake_up_all(&port->wait);
}

static void load_address(struct ata_device* dev, u64 sector, u32 count, bool ext) {
    u16 base = dev->port->command;

    if (ext) {
        // Each register holds two bytes, the upper one first
        outb(base + REG_COUNT, count >> 8);
        outb(base + REG_LBA_LOW, sector >> 24);
        outb(base + REG_LBA_MID, sector >> 32);
        outb(base + REG_LBA_HIGH, sector >> 40);
    }

    outb(base + REG_COUNT, count);
    outb(base + REG_LBA_LOW, sector);
    outb(base + REG_LBA_MID, sector >> 8);
    outb(base + REG_LBA_HIGH, sector >> 16);
}

// Starts port->rq. The lock is held.
static bool start_request(struct ata_port* port) {
    struct request* rq = port->rq;
    struct ata_device* dev = rq->queue->queuedata;
    bool writing = rq->op == REQ_OP_WRITE;
    u16 base = port->command;

    if (!wait_status(port, ATA_STATUS_BSY | ATA_STATUS_DRQ, 0, READY_TIMEOUT_MS)) return false;

    if (rq->op == REQ_OP_FLUSH) {
        port->using_dma = false;
        port->left = 0;
        select_device(dev, 0);

        if (!wait_status(port, ATA_STATUS_BSY | ATA_STATUS_DRQ, 0, READY_TIMEOUT_MS)) return false;

        outb(base + REG_COMMAND, dev->info.lba48 ? ATA_CMD_FLUSH_EXT : ATA_CMD_FLUSH);
        return true;
    }

    // The older commands need fewer slow register accesses
    bool ext = ata_needs_ext(&dev->info, rq);

    port->using_dma = dev->dma && prepare_dma(port);
    port->iter = (struct req_iterator) { rq->bio, 0 };
    port->vec = NULL;
    port->offset = 0;
    port->left = rq->nr_sectors;

    select_device(dev, ATA_DEVICE_LBA | (ext ? 0 : rq->sector >> 24 & 0x0F));

    if (!wait_status(port, ATA_STATUS_BSY | ATA_STATUS_DRQ, 0, READY_TIMEOUT_MS)) return false;

    load_address(dev, rq->sector, rq->nr_sectors, ext);

    if (port->using_dma) {
        u8 direction = writing ? 0 : BM_TO_MEMORY;

        outb(port->bus_master + BM_COMMAND, direction);
        outb(base + REG_COMMAND, writing ? (ext ? ATA_CMD_WRITE_DMA_EXT : ATA_CMD_WRITE_DMA)
                                         : (ext ? ATA_CMD_READ_DMA_EXT : ATA_CMD_READ_DMA));
        outb(port->bus_master + BM_COMMAND, direction | BM_START);

        return true;
    }

    if (dev->multiple > 1)
        outb(base + REG_COMMAND, writing ? (ext ? ATA_CMD_WRITE_MULTIPLE_EXT : ATA_CMD_WRITE_MULTIPLE)
                                         : (ext ? ATA_CMD_READ_MULTIPLE_EXT : ATA_CMD_READ_MULTIPLE));
    else
        outb(base + REG_COMMAND, writing ? (ext ? ATA_CMD_WRITE_PIO_EXT : ATA_CMD_WRITE_PIO)
                                         : (ext ? ATA_CMD_READ_PIO_EXT : ATA_CMD_READ_PIO));

    // There is no interrupt before the first block of a write
    if (writing) {
        settle(port);

        if (!wait_status(port, ATA_STATUS_BSY, 0, READY_TIMEOUT_MS)) return false;
        if ((read_status(port) & (ATA_STATUS_DRQ | ATA_STATUS_ERR | ATA_STATUS_DF)) != ATA_STATUS_DRQ) return false;

        move_block(port);
    }

    return true;
}

static void ata_queue_rq(struct request* rq) {
    struct ata_device* dev = rq->queue->queuedata;
    struct ata_port* port = dev->port;

    if (dev->offline) {
        blk_mq_end_request(rq, -EIO);
        return;
    }

    u64 flags = lock_acquire_irqsave(&port->lock);

    if (port->packet_waiting) {
        port->held = rq;
    } else {
        port->rq = rq;

        if (!start_request(port))
            start_recovery(port, false);
    }

    lock_release_irqrestore(&port->lock, flags);
}

static void ata_timeout(struct request* rq) {
    struct ata_port* port = rq->queue->set->driver_data;
    u64 flags = lock_acquire_irqsave(&port->lock);

    if (port->rq == rq && !port->recovering)
        start_recovery(port, true);

    lock_release_irqrestore(&port->lock, flags);
}

static const struct blk_mq_ops ata_mq_ops = {
    .queue_rq = ata_queue_rq,
    .timeout = ata_timeout,
};

// Goes on with the running request. Returns whether it is done. The lock is held.
static bool handle_interrupt(struct ata_port* port) {
    struct request* rq = port->rq;

    if (port->using_dma) {
        u8 master = inb(port->bus_master + BM_STATUS);

        if (!(master & BM_IRQ)) return false;       // not from this channel

        outb(port->bus_master + BM_COMMAND, 0);

        u8 status = inb(port->command + REG_STATUS);

        outb(port->bus_master + BM_STATUS, BM_ERROR | BM_IRQ);

        if ((master & BM_ERROR) || (status & (ATA_STATUS_BSY | ATA_STATUS_DRQ | ATA_STATUS_ERR | ATA_STATUS_DF))) {
            start_recovery(port, false);
            return false;
        }

        if (port->bounced && rq->op == REQ_OP_READ)
            copy_bounce(port, false);

        return true;
    }

    if (read_status(port) & ATA_STATUS_BSY) return false;

    u8 status = inb(port->command + REG_STATUS);    // acknowledges it

    if (status & (ATA_STATUS_ERR | ATA_STATUS_DF)) {
        start_recovery(port, false);
        return false;
    }

    if (!port->left) return !(status & ATA_STATUS_DRQ);
    if (!(status & ATA_STATUS_DRQ)) return false;

    move_block(port);

    // After the last block of a write, the device tells when it is done
    return rq->op == REQ_OP_READ && !port->left;
}

static void ata_interrupt(interrupt_frame_t* frame, void* ctx) {
    struct ata_port* port = ctx;
    struct request* done = NULL;

    (void)frame;

    u64 flags = lock_acquire_irqsave(&port->lock);

    if (!port->rq || port->recovering) {
        inb(port->command + REG_STATUS);
    } else if (handle_interrupt(port)) {
        done = port->rq;
        port->rq = NULL;
    }

    lock_release_irqrestore(&port->lock, flags);

    if (done) {
        wake_up_all(&port->idle);
        blk_mq_end_request(done, 0);
    }
}

// Error recovery ------------------------------------------------------------------

static bool wait_ready(struct ata_device* dev) {
    for (u32 waited = 0; waited < RESET_TIMEOUT_MS; waited += 10) {
        select_device(dev, 0);

        u8 status = read_status(dev->port);

        if (status == 0xFF) return false;           // nothing is connected
        if (!(status & (ATA_STATUS_BSY | ATA_STATUS_DRQ)) && (status & ATA_STATUS_DRDY)) return true;

        timer_sleep_ms(10);
    }

    return false;
}

// Interrupts are off. A reset can undo this setting.
static void set_multiple(struct ata_device* dev) {
    u16 base = dev->port->command;
    u32 count = dev->info.id[47] & 0xFF;

    dev->multiple = 1;

    if (count < 2) return;

    select_device(dev, 0);
    outb(base + REG_COUNT, count);
    outb(base + REG_COMMAND, ATA_CMD_SET_MULTIPLE);
    settle(dev->port);

    if (wait_status(dev->port, ATA_STATUS_BSY, 0, READY_TIMEOUT_MS) && !(read_status(dev->port) & ATA_STATUS_ERR))
        dev->multiple = count;

    inb(base + REG_STATUS);
}

static void reset_port(struct ata_port* port) {
    if (port->bus_master)
        outb(port->bus_master + BM_COMMAND, 0);

    outb(port->control, CONTROL_SRST | CONTROL_NIEN);
    timer_sleep_ms(1);
    outb(port->control, CONTROL_NIEN);
    timer_sleep_ms(IRQ_SETTLE_MS);
}

static void recover(struct ata_port* port) {
    struct request* rq = port->rq;
    struct ata_device* dev = rq->queue->queuedata;
    bool dma = port->using_dma;

    del_timer_sync(&rq->timer);
    pr_err("ata%d.%02d: %s %s, sector %llu: status 0x%02x, error 0x%02x\n", port->id, dev->info.number,
           ata_op_name(rq->op), port->timed_out ? "timed out" : "failed", rq->sector, port->status, port->error);

    bool final = !port->timed_out && ata_error_is_final(port->status, port->error);

    reset_port(port);

    for (int i = 0; i < 2; i++) {
        struct ata_device* other = &port->devices[i];

        if (other->present && !other->offline && !wait_ready(other)) {
            pr_crit("ata%d.%02d: does not answer any more, disabled\n", port->id, i);
            other->offline = true;
        } else if (other->present && !other->offline) {
            set_multiple(other);
        }
    }

    outb(port->control, 0);
    rq->retries++;

    if (dma && !final && rq->retries == MAX_RETRIES - 1) {
        pr_warn("ata%d.%02d: DMA does not work, using PIO\n", port->id, dev->info.number);
        dev->dma = false;
    }

    // One more attempt can still help for a sector that is hard to read
    bool give_up = dev->offline || rq->retries > (final ? 1 : MAX_RETRIES);
    u64 flags = lock_acquire_irqsave(&port->lock);

    port->recovering = false;

    if (give_up) {
        port->rq = NULL;
    } else {
        mod_timer(&rq->timer, timer_ticks() + port->set.timeout);

        if (!start_request(port))
            start_recovery(port, false);
    }

    lock_release_irqrestore(&port->lock, flags);

    if (give_up) {
        wake_up_all(&port->idle);
        pr_err("%s: I/O error, sector %llu\n", dev->info.disk->disk_name, rq->sector);
        blk_mq_end_request(rq, -EIO);
    }
}

static int recovery_thread(void* arg) {
    struct ata_port* port = arg;

    for (;;) {
        if (!wait_event_interruptible(port->wait, __atomic_load_n(&port->recovering, __ATOMIC_ACQUIRE)))
            recover(port);
    }

    return 0;
}

// CD drives -------------------------------------------------------------------------

static bool try_take_channel(struct ata_port* port) {
    u64 flags = lock_acquire_irqsave(&port->lock);
    bool free = !port->rq && !port->recovering;

    port->packet_waiting = true;
    port->packet_running = free;
    lock_release_irqrestore(&port->lock, flags);

    return free;
}

static void give_channel_back(struct ata_port* port) {
    u64 flags = lock_acquire_irqsave(&port->lock);
    struct request* rq = port->held;

    port->packet_waiting = port->packet_running = false;
    port->held = NULL;
    outb(port->control, 0);

    if (rq) {
        port->rq = rq;
        mod_timer(&rq->timer, timer_ticks() + port->set.timeout);

        if (!start_request(port))
            start_recovery(port, false);
    }

    lock_release_irqrestore(&port->lock, flags);
}

// Waits until the device is not busy, and returns its status
static bool wait_packet(struct ata_port* port, u64 end, u8* status) {
    for (int i = 0;; i++) {
        *status = read_status(port);

        if (!(*status & ATA_STATUS_BSY)) return true;
        if (timer_ticks() >= end) return false;

        if (i < PACKET_SPIN_US)
            udelay(1);
        else
            timer_sleep_ms(1);
    }
}

// Moves what the device wants now. What does not fit is lost, or zeros.
static void move_packet_data(struct ata_port* port, bool to_host, u32 length, u32* moved) {
    u32 count = inb(port->command + REG_LBA_MID) | inb(port->command + REG_LBA_HIGH) << 8;
    u32 fits = length - *moved < count ? length - *moved : count;
    u16* data = port->packet + *moved / 2;

    if (to_host)
        insw(port->command + REG_DATA, data, (fits + 1) / 2);
    else
        outsw(port->command + REG_DATA, data, (fits + 1) / 2);

    for (u32 i = (fits + 1) / 2; i < (count + 1) / 2; i++) {
        if (to_host)
            inw(port->command + REG_DATA);
        else
            outw(port->command + REG_DATA, 0);
    }

    *moved += fits;
}

// Returns 0 if there is a status, which is that of the ATA device
static int run_packet(struct ata_device* dev, struct scsi_cmnd* cmd, u8* status) {
    struct ata_port* port = dev->port;
    u16 base = port->command;
    u64 end = timer_ticks() + cmd->timeout * (u64)TIMER_HZ / 1000;
    u16 packet[SCSI_MAX_CDB / 2] = { 0 };
    u32 limit = cmd->length && cmd->length < PACKET_LIMIT ? (cmd->length + 1) & ~1U : PACKET_LIMIT;

    outb(port->control, CONTROL_NIEN);
    select_device(dev, 0);

    if (!wait_status(port, ATA_STATUS_BSY | ATA_STATUS_DRQ, 0, READY_TIMEOUT_MS)) return -EIO;

    outb(base + REG_FEATURE, 0);
    outb(base + REG_COUNT, 0);
    outb(base + REG_LBA_LOW, 0);
    outb(base + REG_LBA_MID, limit);
    outb(base + REG_LBA_HIGH, limit >> 8);
    outb(base + REG_COMMAND, ATA_CMD_PACKET);
    settle(port);

    if (!wait_packet(port, end, status)) return -EIO;
    if ((*status & (ATA_STATUS_DRQ | ATA_STATUS_ERR)) != ATA_STATUS_DRQ) return *status & ATA_STATUS_ERR ? 0 : -EIO;

    memcpy(packet, cmd->cdb, cmd->cdb_len);
    outsw(base + REG_DATA, packet, dev->packet_length / 2);

    for (;;) {
        settle(port);

        if (!wait_packet(port, end, status)) return -EIO;
        if ((*status & (ATA_STATUS_ERR | ATA_STATUS_DF)) || !(*status & ATA_STATUS_DRQ)) return 0;

        u8 reason = inb(base + REG_COUNT);
        bool to_host = reason & REASON_TO_HOST;

        if ((reason & REASON_COMMAND) || to_host != (cmd->direction == SCSI_READ)) return -EIO;

        move_packet_data(port, to_host, cmd->length, &cmd->transferred);
    }
}

static int ide_transfer(struct scsi_cmnd* cmd) {
    struct ata_port* port = cmd->device->host->priv;
    struct ata_device* dev = &port->devices[cmd->device->id & 1];
    u8 status = 0;

    if (!dev->packet_length || cmd->device->lun) return -ENODEV;
    if (cmd->length > PACKET_BYTES || cmd->cdb_len > dev->packet_length) return -EINVAL;
    if (cmd->direction == SCSI_WRITE)
        scsi_copy_data(cmd, port->packet, cmd->length);

    wait_event(port->idle, try_take_channel(port));

    int result = run_packet(dev, cmd, &status);

    if (result) {
        pr_err("ata%d.%02d: packet command 0x%02x failed: status 0x%02x\n", port->id, dev->info.number, cmd->cdb[0],
               read_status(port));

        // Only this device, as a disk may have something in its cache
        select_device(dev, 0);
        outb(port->command + REG_COMMAND, ATA_CMD_DEVICE_RESET);
        settle(port);
        wait_packet(port, timer_ticks() + RESET_TIMEOUT_MS, &status);
    }

    inb(port->command + REG_STATUS);
    give_channel_back(port);

    if (result) return result;
    if (cmd->direction == SCSI_READ)
        scsi_copy_data(cmd, port->packet, cmd->transferred);

    cmd->status = status & (ATA_STATUS_ERR | ATA_STATUS_DF) ? SAM_CHECK_CONDITION : SAM_GOOD;

    return 0;
}

// Devices ---------------------------------------------------------------------------

static bool read_id(struct ata_device* dev, u8 command) {
    struct ata_port* port = dev->port;

    outb(port->command + REG_COMMAND, command);
    settle(port);

    if (!wait_status(port, ATA_STATUS_BSY, 0, RESET_TIMEOUT_MS)) return false;
    if ((read_status(port) & (ATA_STATUS_DRQ | ATA_STATUS_ERR)) != ATA_STATUS_DRQ) return false;

    insw(port->command + REG_DATA, dev->info.id, ATA_ID_WORDS);
    inb(port->command + REG_STATUS);

    return true;
}

static bool has_signature(struct ata_port* port) {
    return inb(port->command + REG_LBA_MID) == 0x14 && inb(port->command + REG_LBA_HIGH) == 0xEB;
}

// After a reset, CD drives have a status of 0, as if there were nothing. They have to be
// recognized before a command is sent, as both devices share these registers.
static void find_drives(struct ata_port* port) {
    for (int i = 0; i < 2; i++) {
        select_device(&port->devices[i], 0);

        if (read_status(port) != 0xFF && wait_status(port, ATA_STATUS_BSY, 0, RESET_TIMEOUT_MS) && has_signature(port))
            port->devices[i].packet_length = 12;    // for now
    }
}

// Returns whether it is a disk. CD drives get their packet_length.
static bool identify(struct ata_device* dev) {
    struct ata_port* port = dev->port;
    u16 base = port->command;

    select_device(dev, 0);

    // Without a device, the bus reads as all ones or zeros
    u8 status = read_status(port);

    if (status == 0xFF || (!status && !dev->packet_length)) return false;
    if (!wait_status(port, ATA_STATUS_BSY, 0, RESET_TIMEOUT_MS)) return false;

    outb(base + REG_COUNT, 0);
    outb(base + REG_LBA_LOW, 0);
    outb(base + REG_LBA_MID, 0);
    outb(base + REG_LBA_HIGH, 0);
    outb(base + REG_COMMAND, ATA_CMD_IDENTIFY);
    settle(port);

    if (!read_status(port)) return false;
    if (!wait_status(port, ATA_STATUS_BSY, 0, RESET_TIMEOUT_MS)) return false;

    // CD drives refuse the command and leave their signature again
    if (has_signature(port)) {
        inb(base + REG_STATUS);
        dev->packet_length = read_id(dev, ATA_CMD_IDENTIFY_PACKET) ? atapi_packet_length(dev->info.id) : 0;

        return false;
    }

    dev->packet_length = 0;

    if ((read_status(port) & (ATA_STATUS_DRQ | ATA_STATUS_ERR)) != ATA_STATUS_DRQ) return false;

    insw(base + REG_DATA, dev->info.id, ATA_ID_WORDS);
    inb(base + REG_STATUS);

    return ata_is_disk(&dev->info);
}

static void add_disk_of(struct ata_device* dev) {
    struct ata_port* port = dev->port;
    const u16* id = dev->info.id;
    u8 modes = id[53] & 4 ? id[88] >> 8 : 0;        // the UDMA mode that is active
    char mode[16] = "PIO";

    // The firmware has set the timing. Without a mode there is none.
    dev->dma = port->bus_master && port->prd && (id[49] & 0x0100) && (modes || (id[63] & 0x0700));

    if (dev->dma && modes)
        snprintf(mode, sizeof(mode), "UDMA mode %d", 31 - __builtin_clz(modes));
    else if (dev->dma)
        snprintf(mode, sizeof(mode), "DMA");

    ata_add_disk(&dev->info, port->host, &port->set, dev, mode, 0);
}

// Controllers ---------------------------------------------------------------------

static void alloc_dma_memory(struct ata_port* port) {
    u64 prd = (u64)pmm_alloc();

    if (!prd) return;

    if (prd + PRD_BYTES > LOW_MEMORY) {
        pmm_free((void*)prd);
        return;
    }

    port->prd_phys = prd;
    port->prd = (u32*)(prd + hhdm_offset);

    if ((u64)pmm_get_end_of_memory() <= LOW_MEMORY) return;

    // The controller cannot reach all memory. Without this, the CPU does it.
    port->bounce = (u64)pmm_alloc_pages(BOUNCE_BYTES / PAGE_SIZE);

    if (port->bounce && port->bounce + BOUNCE_BYTES > LOW_MEMORY) {
        pmm_free_pages((void*)port->bounce, BOUNCE_BYTES / PAGE_SIZE);
        port->bounce = 0;
    }
}

static void add_disks(struct ata_port* port) {
    mutex_lock(&port->disks_lock);

    for (int i = 0; i < 2; i++) {
        if (port->devices[i].present && !port->devices[i].info.disk)
            add_disk_of(&port->devices[i]);
    }

    mutex_unlock(&port->disks_lock);
}

// Devices cannot be changed here, so this only finds what was removed by hand
static void ide_scan(struct scsi_host* host) {
    struct ata_port* port = host->priv;

    add_disks(port);

    if (port->packet)
        scsi_scan(host);
}

static void ide_remove(struct scsi_device* sdev) {
    struct ata_port* port = sdev->host->priv;

    if (!sdev->emulated) {
        scsi_remove_device(sdev);
        return;
    }

    mutex_lock(&port->disks_lock);

    for (int i = 0; i < 2; i++) {
        struct ata_disk* info = &port->devices[i].info;

        if (info->sdev != sdev) continue;

        blkdev_issue_flush(info->disk->part0);
        ata_remove_disk(info);
    }

    mutex_unlock(&port->disks_lock);
}

// All writes are done and the cache is empty. This also works for controllers that are not on
// the PCI bus.
static void ide_shutdown(struct scsi_device* sdev) {
    struct ata_port* port = sdev->host->priv;

    if (!port->stopped) {
        wait_event(port->idle, try_take_channel(port));
        port->stopped = true;
    }

    for (int i = 0; i < 2; i++) {
        struct ata_device* dev = &port->devices[i];

        if (dev->info.sdev != sdev || dev->offline || system_state != SYSTEM_POWER_OFF) continue;

        pr_info("ata%d.%02d: stopping the disk\n", port->id, i);
        outb(port->control, CONTROL_NIEN);
        select_device(dev, 0);
        outb(port->command + REG_COMMAND, ATA_CMD_STANDBY_NOW);
        settle(port);

        if (!wait_status(port, ATA_STATUS_BSY, 0, RESET_TIMEOUT_MS) || (read_status(port) & ATA_STATUS_ERR))
            pr_warn("ata%d.%02d: does not stop: status 0x%02x\n", port->id, i, read_status(port));

        inb(port->command + REG_STATUS);
    }
}

static const struct scsi_host_ops ide_host_ops = {
    .name = "ata_ide",
    .transfer = ide_transfer,
    .scan = ide_scan,
    .remove = ide_remove,
    .shutdown = ide_shutdown,
};

static void probe_port(struct device* controller, u16 command, u16 control, u16 bus_master, u8 irq) {
    struct ata_port* port = kzalloc(sizeof(*port));
    if (!port) return;

    port->id = ata_new_port();
    port->command = command;
    port->control = control;
    port->bus_master = bus_master;
    port->irq = irq;
    lock_init(&port->lock);
    init_waitqueue_head(&port->wait);
    init_waitqueue_head(&port->idle);
    mutex_init(&port->disks_lock);

    for (int i = 0; i < 2; i++)
        port->devices[i] = (struct ata_device) { .port = port, .info = { .port = port->id, .number = i } };

    if (inb(control) != 0xFF) {
        reset_port(port);
        find_drives(port);

        for (int i = 0; i < 2; i++)
            port->devices[i].present = identify(&port->devices[i]);

        for (int i = 0; i < 2; i++) {
            if (port->devices[i].present)
                set_multiple(&port->devices[i]);
        }
    }

    bool drives = port->devices[0].packet_length || port->devices[1].packet_length;

    if (!port->devices[0].present && !port->devices[1].present && !drives) {
        kfree(port);
        return;
    }

    if (drives && !(port->packet = kmalloc(PACKET_BYTES)))
        pr_err("ata%d: no memory for the CD drive\n", port->id);

    if (bus_master)
        alloc_dma_memory(port);

    port->set.ops = &ata_mq_ops;
    port->set.queue_depth = 1;
    port->set.timeout = ATA_REQUEST_TIMEOUT;
    port->set.driver_data = port;
    blk_mq_init_tag_set(&port->set);

    if (kernel_thread(recovery_thread, port, "ata_eh", -1) < 0 ||
        !irq_register(irq, ata_interrupt, port, "ata_ide")) {
        pr_err("ata%d: cannot set up interrupt %u\n", port->id, irq);
        return;
    }

    outb(control, 0);

    port->host = ata_add_host(controller, port->id, &ide_host_ops, port);

    if (!port->host) return;

    port->host->max_id = 1;
    add_disks(port);

    if (port->packet)
        scsi_scan(port->host);
}

static bool ports_taken = false;    // only one controller can have the traditional ones

static void probe_ports(struct device* controller, u16 bus_master, const bool* usable) {
    static const u16 commands[2] = { 0x1F0, 0x170 };
    static const u16 controls[2] = { 0x3F6, 0x376 };
    static const u8 irqs[2] = { 14, 15 };

    ports_taken = true;

    for (int i = 0; i < 2; i++) {
        u16 master = bus_master ? bus_master + i * 8 : 0;

        if (master && i && (inb(bus_master + BM_STATUS) & BM_SIMPLEX))
            master = 0;

        if (usable[i])
            probe_port(controller, commands[i], controls[i], master, irqs[i]);
        else
            pr_warn("ata: channel %d is in native mode, not supported\n", i);
    }
}

static int ata_pci_probe(struct pci_dev* pdev) {
    struct pci_address at = pdev->address;
    bool usable[2] = { true, true };
    u8 interface = pdev->class;

    if (ports_taken) return -ENODEV;

    // Channels can also have any ports and interrupt. Many can be switched back to
    // the traditional ones, which are the only ones known here.
    for (int i = 0; i < 2; i++) {
        u8 native = 1 << i * 2, switchable = 2 << i * 2;

        if ((interface & native) && (interface & switchable))
            interface &= ~native;
        else if (interface & native)
            usable[i] = false;
    }

    if ((u8)pdev->class != interface) {
        pdev->class = (pdev->class & 0xFFFF00) | interface;
        pci_write32(at, PCI_CLASS, pdev->class << 8 | pdev->revision);
    }

    u32 command = pci_read32(at, PCI_COMMAND) & 0xFFFF;

    // Writing zeros to the upper half changes nothing there
    pci_write32(at, PCI_COMMAND, command | PCI_COMMAND_IO | PCI_COMMAND_MASTER);
    probe_ports(&pdev->dev, interface & 0x80 ? pci_io_bar(at, 4) : 0, usable);

    return 0;
}

static const struct pci_device_id ata_pci_ids[] = {
    { PCI_ANY_ID, PCI_ANY_ID, PCI_CLASS_IDE << 8, 0xFFFF00 }, { 0 }
};

static struct pci_driver ata_pci_driver = { .name = "ata_ide", .id_table = ata_pci_ids, .probe = ata_pci_probe };

static int ata_ide_init(void) {
    int result = pci_register_driver(&ata_pci_driver);

    // Old machines have the ports without anything on the PCI bus
    if (!ports_taken)
        probe_ports(NULL, 0, (bool[2]) { true, true });

    return result;
}

device_initcall(ata_ide_init);

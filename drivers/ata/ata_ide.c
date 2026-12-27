#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/uaccess.h>
#include <nucleus/arch/io.h>
#include <nucleus/block/blk_mq.h>
#include <nucleus/dev/pci.h>
#include <nucleus/irq/irq.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>
#include <nucleus/util/wait.h>
#include "ata.h"

// ATA disks on IDE controllers. A controller has two channels with two disks
// each, and a channel does one thing at a time. Data is moved by the controller
// (bus master DMA), or by the CPU if that does not work.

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

#define STATUS_ERR  0x01
#define STATUS_DRQ  0x08        // wants to transfer data
#define STATUS_DF   0x20        // the device is broken
#define STATUS_DRDY 0x40
#define STATUS_BSY  0x80

#define ERROR_ABRT  0x04        // command refused
#define ERROR_IDNF  0x10        // no such sector
#define ERROR_UNC   0x40        // cannot be read
#define ERROR_ICRC  0x80        // damaged on the cable

#define DEVICE_BASE 0xA0
#define DEVICE_LBA  0x40
#define DEVICE_SLAVE 0x10

#define CONTROL_NIEN 0x02       // no interrupts
#define CONTROL_SRST 0x04       // resets both devices

#define CMD_READ_PIO      0x20
#define CMD_READ_PIO_EXT  0x24
#define CMD_READ_DMA_EXT  0x25
#define CMD_READ_MULTIPLE_EXT 0x29
#define CMD_WRITE_PIO     0x30
#define CMD_WRITE_PIO_EXT 0x34
#define CMD_WRITE_DMA_EXT 0x35
#define CMD_WRITE_MULTIPLE_EXT 0x39
#define CMD_READ_MULTIPLE 0xC4
#define CMD_WRITE_MULTIPLE 0xC5
#define CMD_SET_MULTIPLE  0xC6
#define CMD_READ_DMA      0xC8
#define CMD_WRITE_DMA     0xCA
#define CMD_FLUSH         0xE7
#define CMD_FLUSH_EXT     0xEA
#define CMD_IDENTIFY      0xEC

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

#define ID_WORDS 256
#define MAX_SECTORS_28 256
#define MAX_SECTORS_48 2048
#define LIMIT_28 (1ULL << 28)
#define LOW_MEMORY (1ULL << 32)
#define BOUNCE_BYTES (MAX_SECTORS_48 * SECTOR_SIZE)

#define READY_TIMEOUT_MS 50     // before a command, when nothing should be going on
#define RESET_TIMEOUT_MS 10000  // a disk may have to start its motor
#define REQUEST_TIMEOUT  (30 * TIMER_HZ)
#define MAX_RETRIES      3
#define IRQ_SETTLE_MS    2

#define SD_MINORS 16
#define HDIO_GET_IDENTITY 0x030D
#define SCSI_IOCTL_GET_IDLUN 0x5382
#define SCSI_IOCTL_GET_BUS_NUMBER 0x5386

extern u64 hhdm_offset;

struct ata_port;

struct ata_device {
    struct ata_port* port;
    int number;                 // 0: master, 1: slave
    bool present;
    bool offline;               // has stopped to answer
    bool lba48;
    bool dma;
    u32 multiple;               // sectors per interrupt without DMA
    u16 id[ID_WORDS];
    struct gendisk* disk;
};

struct ata_port {
    int id;                     // as in "ata1"
    u16 command, control, bus_master;
    u8 irq;
    struct blk_mq_tag_set set;
    struct ata_device devices[2];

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

    u32* prd;                   // list of memory areas for the controller
    u64 prd_phys;
    u64 bounce;
};

static int next_port = 1;
static int next_disk = 0;
static int sd_major = -1;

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
    outb(dev->port->command + REG_DEVICE, DEVICE_BASE | bits | (dev->number ? DEVICE_SLAVE : 0));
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

    if (!wait_status(port, STATUS_BSY | STATUS_DRQ, 0, READY_TIMEOUT_MS)) return false;

    if (rq->op == REQ_OP_FLUSH) {
        port->using_dma = false;
        port->left = 0;
        select_device(dev, 0);

        if (!wait_status(port, STATUS_BSY | STATUS_DRQ, 0, READY_TIMEOUT_MS)) return false;

        outb(base + REG_COMMAND, dev->lba48 ? CMD_FLUSH_EXT : CMD_FLUSH);
        return true;
    }

    // The older commands need fewer slow register accesses
    bool ext = dev->lba48 && (rq->sector + rq->nr_sectors > LIMIT_28 || rq->nr_sectors > MAX_SECTORS_28);

    port->using_dma = dev->dma && prepare_dma(port);
    port->iter = (struct req_iterator) { rq->bio, 0 };
    port->vec = NULL;
    port->offset = 0;
    port->left = rq->nr_sectors;

    select_device(dev, DEVICE_LBA | (ext ? 0 : rq->sector >> 24 & 0x0F));

    if (!wait_status(port, STATUS_BSY | STATUS_DRQ, 0, READY_TIMEOUT_MS)) return false;

    load_address(dev, rq->sector, rq->nr_sectors, ext);

    if (port->using_dma) {
        u8 direction = writing ? 0 : BM_TO_MEMORY;

        outb(port->bus_master + BM_COMMAND, direction);
        outb(base + REG_COMMAND, writing ? (ext ? CMD_WRITE_DMA_EXT : CMD_WRITE_DMA)
                                         : (ext ? CMD_READ_DMA_EXT : CMD_READ_DMA));
        outb(port->bus_master + BM_COMMAND, direction | BM_START);

        return true;
    }

    if (dev->multiple > 1)
        outb(base + REG_COMMAND, writing ? (ext ? CMD_WRITE_MULTIPLE_EXT : CMD_WRITE_MULTIPLE)
                                         : (ext ? CMD_READ_MULTIPLE_EXT : CMD_READ_MULTIPLE));
    else
        outb(base + REG_COMMAND, writing ? (ext ? CMD_WRITE_PIO_EXT : CMD_WRITE_PIO)
                                         : (ext ? CMD_READ_PIO_EXT : CMD_READ_PIO));

    // There is no interrupt before the first block of a write
    if (writing) {
        settle(port);

        if (!wait_status(port, STATUS_BSY, 0, READY_TIMEOUT_MS)) return false;
        if ((read_status(port) & (STATUS_DRQ | STATUS_ERR | STATUS_DF)) != STATUS_DRQ) return false;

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

    port->rq = rq;

    if (!start_request(port))
        start_recovery(port, false);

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

        if ((master & BM_ERROR) || (status & (STATUS_BSY | STATUS_DRQ | STATUS_ERR | STATUS_DF))) {
            start_recovery(port, false);
            return false;
        }

        if (port->bounced && rq->op == REQ_OP_READ)
            copy_bounce(port, false);

        return true;
    }

    if (read_status(port) & STATUS_BSY) return false;

    u8 status = inb(port->command + REG_STATUS);    // acknowledges it

    if (status & (STATUS_ERR | STATUS_DF)) {
        start_recovery(port, false);
        return false;
    }

    if (!port->left) return !(status & STATUS_DRQ);
    if (!(status & STATUS_DRQ)) return false;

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

    if (done)
        blk_mq_end_request(done, 0);
}

// Error recovery ------------------------------------------------------------------

static bool wait_ready(struct ata_device* dev) {
    for (u32 waited = 0; waited < RESET_TIMEOUT_MS; waited += 10) {
        select_device(dev, 0);

        u8 status = read_status(dev->port);

        if (status == 0xFF) return false;           // nothing is connected
        if (!(status & (STATUS_BSY | STATUS_DRQ)) && (status & STATUS_DRDY)) return true;

        timer_sleep_ms(10);
    }

    return false;
}

// Interrupts are off. A reset can undo this setting.
static void set_multiple(struct ata_device* dev) {
    u16 base = dev->port->command;
    u32 count = dev->id[47] & 0xFF;

    dev->multiple = 1;

    if (count < 2) return;

    select_device(dev, 0);
    outb(base + REG_COUNT, count);
    outb(base + REG_COMMAND, CMD_SET_MULTIPLE);
    settle(dev->port);

    if (wait_status(dev->port, STATUS_BSY, 0, READY_TIMEOUT_MS) && !(read_status(dev->port) & STATUS_ERR))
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
    pr_err("ata%d.%02d: %s %s, sector %llu: status 0x%02x, error 0x%02x\n", port->id, dev->number,
           rq->op == REQ_OP_READ ? "read" : rq->op == REQ_OP_WRITE ? "write" : "flush",
           port->timed_out ? "timed out" : "failed", rq->sector, port->status, port->error);

    // The device itself says that this sector is the problem
    bool answered = !port->timed_out && (port->status & STATUS_ERR);
    bool final = answered && (port->error & (ERROR_UNC | ERROR_IDNF | ERROR_ABRT)) && !(port->error & ERROR_ICRC);

    reset_port(port);

    for (int i = 0; i < 2; i++) {
        struct ata_device* other = &port->devices[i];

        if (other->present && !other->offline && !wait_ready(other)) {
            pr_err("ata%d.%02d: does not answer any more, disabled\n", port->id, i);
            other->offline = true;
        } else if (other->present && !other->offline) {
            set_multiple(other);
        }
    }

    outb(port->control, 0);
    rq->retries++;

    if (dma && !final && rq->retries == MAX_RETRIES - 1) {
        pr_warn("ata%d.%02d: DMA does not work, using PIO\n", port->id, dev->number);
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
        pr_err("%s: I/O error, sector %llu\n", dev->disk->disk_name, rq->sector);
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

// Disks ---------------------------------------------------------------------------

static int ata_getgeo(struct gendisk* disk, struct hd_geometry* geo) {
    u64 cylinders = disk->part0->nr_sectors / (255 * 63);

    geo->heads = 255;
    geo->sectors = 63;
    geo->cylinders = cylinders < 0xFFFF ? cylinders : 0xFFFF;

    return 0;
}

static int ata_ioctl(struct block_device* bdev, u32 mode, u32 cmd, void* arg) {
    struct ata_device* dev = bdev->disk->private_data;

    (void)mode;

    if (cmd == HDIO_GET_IDENTITY) return copy_to_user(arg, dev->id, sizeof(dev->id)) ? -EFAULT : 0;

    // Linux shows ATA disks as SCSI disks, and some programs ask for the address
    if (cmd == SCSI_IOCTL_GET_IDLUN) {
        u32 address[2] = { dev->number | (u32)(dev->port->id - 1) << 24, dev->port->id };

        return copy_to_user(arg, address, sizeof(address)) ? -EFAULT : 0;
    }

    if (cmd == SCSI_IOCTL_GET_BUS_NUMBER) return put_user(dev->port->id - 1, (int*)arg) ? -EFAULT : 0;

    return -ENOTTY;
}

static const struct block_device_operations ata_fops = {
    .ioctl = ata_ioctl,
    .getgeo = ata_getgeo,
};

// Text in the identification has its bytes swapped and is filled with blanks
static void id_string(const u16* words, int count, char* out) {
    int length = 0;

    for (int i = 0; i < count; i++) {
        out[length++] = words[i] >> 8;
        out[length++] = words[i];
    }

    while (length && (out[length - 1] == ' ' || !out[length - 1]))
        length--;

    out[length] = '\0';
}

static bool identify(struct ata_device* dev) {
    struct ata_port* port = dev->port;
    u16 base = port->command;

    select_device(dev, 0);

    // Without a device, the bus reads as all ones or zeros
    u8 status = read_status(port);

    if (status == 0xFF || !status) return false;
    if (!wait_status(port, STATUS_BSY, 0, RESET_TIMEOUT_MS)) return false;

    outb(base + REG_COUNT, 0);
    outb(base + REG_LBA_LOW, 0);
    outb(base + REG_LBA_MID, 0);
    outb(base + REG_LBA_HIGH, 0);
    outb(base + REG_COMMAND, CMD_IDENTIFY);
    settle(port);

    if (!read_status(port)) return false;
    if (!wait_status(port, STATUS_BSY, 0, RESET_TIMEOUT_MS)) return false;

    // CD-ROM drives refuse the command and leave a signature
    if (inb(base + REG_LBA_MID) == 0x14 && inb(base + REG_LBA_HIGH) == 0xEB) {
        pr_info("ata%d.%02d: ATAPI device, not supported\n", port->id, dev->number);
        inb(base + REG_STATUS);
        return false;
    }

    if ((read_status(port) & (STATUS_DRQ | STATUS_ERR)) != STATUS_DRQ) return false;

    insw(base + REG_DATA, dev->id, ID_WORDS);
    inb(base + REG_STATUS);

    // An ATA disk that can count its sectors
    return !(dev->id[0] & 0x8000) && (dev->id[49] & 0x0200);
}

static void disk_name(int number, char* out, usize size) {
    char letters[8];
    int count = 0;

    // sda to sdz, then sdaa
    for (number++; number > 0; number /= 26)
        letters[count++] = 'a' + --number % 26;

    usize pos = snprintf(out, size, "sd");

    while (count && pos + 1 < size)
        out[pos++] = letters[--count];

    out[pos] = '\0';
}

static int add_ata_disk(struct ata_device* dev, struct device* host) {
    struct ata_port* port = dev->port;
    const u16* id = dev->id;
    char model[41], revision[9];
    u64 sectors = id[60] | (u32)id[61] << 16;
    u8 modes = id[53] & 4 ? id[88] >> 8 : 0;        // the UDMA mode that is active

    dev->lba48 = (id[83] & 0xC400) == 0x4400;

    if (dev->lba48)
        sectors = id[100] | (u64)id[101] << 16 | (u64)id[102] << 32 | (u64)id[103] << 48;

    // The firmware has set the timing. Without a mode there is none.
    dev->dma = port->bus_master && port->prd && (id[49] & 0x0100) && (modes || (id[63] & 0x0700));

    if (!sectors) return -ENODEV;

    struct gendisk* disk = blk_mq_alloc_disk(&port->set, dev);
    if (!disk) return -ENOMEM;

    dev->disk = disk;
    disk->major = sd_major;
    disk->first_minor = next_disk * SD_MINORS;
    disk->minors = SD_MINORS;
    disk->fops = &ata_fops;
    disk->private_data = dev;
    disk->write_cache = id[85] & 0x20;
    disk->rotational = id[217] != 1;
    disk->limits.max_sectors = dev->lba48 ? MAX_SECTORS_48 : MAX_SECTORS_28;

    // Word 106 is only valid with these bits
    if ((id[106] & 0xE000) == 0x6000)
        disk->limits.physical_block_size = SECTOR_SIZE << (id[106] & 0xF);

    disk_name(next_disk, disk->disk_name, sizeof(disk->disk_name));
    set_capacity(disk, sectors);
    id_string(id + 27, 20, model);
    id_string(id + 23, 4, revision);

    char mode[16] = "PIO";

    if (dev->dma && modes)
        snprintf(mode, sizeof(mode), "UDMA mode %d", 31 - __builtin_clz(modes));
    else if (dev->dma)
        snprintf(mode, sizeof(mode), "DMA");

    pr_info("ata%d.%02d: %s, %s%s\n", port->id, dev->number, model, mode, dev->lba48 ? ", LBA48" : "");
    pr_info("%s: %llu 512-byte logical blocks, %llu MiB\n", disk->disk_name, sectors, sectors / 2048);

    if ((id[106] & 0xD000) == 0x5000) {
        pr_warn("%s: logical blocks of this size are not supported\n", disk->disk_name);
        put_disk(disk);
        return -EINVAL;
    }

    int result = device_add_disk(ata_add_scsi_device(host, port->id, dev->number, model, revision), disk);

    if (result < 0)
        put_disk(disk);
    else
        next_disk++;

    return result;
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

static void probe_port(struct device* controller, u16 command, u16 control, u16 bus_master, u8 irq) {
    struct ata_port* port = kzalloc(sizeof(*port));
    if (!port) return;

    port->id = next_port++;
    port->command = command;
    port->control = control;
    port->bus_master = bus_master;
    port->irq = irq;
    lock_init(&port->lock);
    init_waitqueue_head(&port->wait);

    for (int i = 0; i < 2; i++)
        port->devices[i] = (struct ata_device) { .port = port, .number = i };

    if (inb(control) != 0xFF) {
        reset_port(port);

        for (int i = 0; i < 2; i++)
            port->devices[i].present = identify(&port->devices[i]);

        for (int i = 0; i < 2; i++) {
            if (port->devices[i].present)
                set_multiple(&port->devices[i]);
        }
    }

    if (!port->devices[0].present && !port->devices[1].present) {
        kfree(port);
        return;
    }

    if (bus_master)
        alloc_dma_memory(port);

    port->set.ops = &ata_mq_ops;
    port->set.queue_depth = 1;
    port->set.timeout = REQUEST_TIMEOUT;
    port->set.driver_data = port;
    blk_mq_init_tag_set(&port->set);

    if (kernel_thread(recovery_thread, port, "ata_eh", -1) < 0 ||
        !irq_register(irq, ata_interrupt, port, "ata_ide")) {
        pr_err("ata%d: cannot set up interrupt %u\n", port->id, irq);
        return;
    }

    outb(control, 0);

    struct device* host = ata_add_host(controller, port->id);

    for (int i = 0; i < 2; i++) {
        if (port->devices[i].present)
            add_ata_disk(&port->devices[i], host);
    }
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
    sd_major = register_blkdev(SCSI_DISK0_MAJOR, "sd") < 0 ? 0 : SCSI_DISK0_MAJOR;

    int result = pci_register_driver(&ata_pci_driver);

    // Old machines have the ports without anything on the PCI bus
    if (!ports_taken)
        probe_ports(NULL, 0, (bool[2]) { true, true });

    return result;
}

device_initcall(ata_ide_init);

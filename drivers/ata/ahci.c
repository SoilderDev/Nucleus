#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/dev/pci.h>
#include <nucleus/irq/irq.h>
#include <nucleus/mem/dma.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/proc/sched.h>
#include <nucleus/util/wait.h>
#include "ata.h"

// SATA disks and CD drives on AHCI controllers. The numbers in brackets are chapters of the AHCI
// specification.
//
// Each port has one device and a list of 32 slots for commands in memory. The driver fills
// a slot and sets its bit in a register, and the controller clears it when the command is
// done.
//
// If the disk supports it (NCQ), it gets many commands and chooses their order. It cannot
// mix them with others, such as FLUSH, so those wait in a list until all are done.
//
// After an error, nobody knows which commands are finished. A thread then resets the disk
// and repeats them one by one, which also shows which one is the problem.
//
// The same thread takes care of devices that are plugged in or pulled out, which the
// controller reports as a change of the connection. A disk with the same serial number that
// comes back at once goes on as if nothing had happened.
//
// CD drives get SCSI commands in packets (ATAPI), one at a time and without interrupts.

// Registers of the controller [3.1]
#define HOST_CAP    0x00
#define HOST_GHC    0x04
#define HOST_IS     0x08
#define HOST_PI     0x0C            // ports that exist
#define HOST_VS     0x10
#define HOST_CAP2   0x24
#define HOST_BOHC   0x28
#define HOST_PORTS  0x100
#define PORT_SIZE   0x80

#define CAP_SLOTS(c) (((c) >> 8 & 0x1F) + 1)
#define CAP_NCQ     0x40000000U
#define CAP_64BIT   0x80000000U
#define CAP2_BOH    0x00000001U
#define GHC_RESET   0x00000001U
#define GHC_IRQ     0x00000002U
#define GHC_AHCI    0x80000000U
#define BOHC_BIOS   0x01U
#define BOHC_OS     0x02U
#define BOHC_BUSY   0x10U

// Registers of a port [3.3]
#define PORT_CLB    0x00            // list of commands
#define PORT_FB     0x08            // what the disk sends
#define PORT_IS     0x10
#define PORT_IE     0x14
#define PORT_CMD    0x18
#define PORT_TFD    0x20            // status and error of the disk
#define PORT_SIG    0x24
#define PORT_SSTS   0x28
#define PORT_SCTL   0x2C
#define PORT_SERR   0x30
#define PORT_SACT   0x34            // queued commands
#define PORT_CI     0x38            // commands

#define CMD_START   0x00000001U
#define CMD_SPIN_UP 0x00000002U
#define CMD_POWER   0x00000004U
#define CMD_RECEIVE 0x00000010U
#define CMD_RECEIVING 0x00004000U
#define CMD_RUNNING 0x00008000U
#define CMD_ATAPI   0x01000000U
#define CMD_ACTIVE  0x10000000U

#define LINK_MASK   0xF
#define LINK_UP     3
#define LINK_RESET  0x1
#define LINK_NO_SLEEP 0x300         // it would report changes of the link

#define IRQ_LINK    0x00400040U     // PRCS, PCS
#define SERR_LINK   0x04010000U     // the reasons for these two
#define IRQ_ERRORS  0x78000010U     // TFES, HBFS, HBDS, IFS, UFS
#define IRQ_DONE    0x0000000FU     // the disk has sent something

#define SIG_ATAPI   0xEB140101U
#define SIG_MULTIPLIER 0x96690101U

// Commands in memory [4.2]
#define FIS_COMMAND 0x27            // register, host to device
#define FIS_DWORDS  5
#define HEADER_ATAPI 0x20U
#define HEADER_WRITE 0x40U

#define MAX_PORTS   32
#define MAX_SLOTS   32
#define MAX_PIECES  248             // so that a table is one page

#define HANDOFF_MS  2000
#define ENGINE_MS   500
#define LINK_MS     1000            // for a disk that shows signs of life
#define EMPTY_MS    200
#define SETTLE_MS   200             // while a plug is moved, the connection comes and goes
#define LINK_TRIES  5
#define READY_MS    10000           // a disk may have to start its motor
#define SHUTDOWN_MS 10000
#define COMMAND_MS  10000
#define REQUEST_MS  30000
#define MAX_TRIES   4
#define MAX_NCQ_ERRORS 3
#define LOW_MEMORY  (1ULL << 32)
#define PACKET_BYTES (ATAPI_MAX_SECTORS * SECTOR_SIZE)
#define PACKET_LIMIT 0xF800         // bytes at a time without DMA
#define BOUNCE_BYTES (ATA_MAX_SECTORS_48 * SECTOR_SIZE)

extern u64 hhdm_offset;

struct ahci_header {
    u32 options;                    // length of the FIS, direction, number of pieces
    volatile u32 transferred;
    u64 table;
    u32 reserved[4];
};

struct ahci_piece {
    u64 phys;
    u32 reserved;
    u32 bytes;                      // minus one
};

struct ahci_table {
    u8 fis[64];
    u8 atapi[64];
    struct ahci_piece pieces[MAX_PIECES];
};

// One page for each port
struct ahci_memory {
    struct ahci_header headers[MAX_SLOTS];  // at a multiple of 1024
    u8 received[256];
    u8 unused[768];
    u16 id[ATA_ID_WORDS];
};

struct ahci;

enum port_kind { PORT_EMPTY, PORT_DISK, PORT_ATAPI };

struct ahci_port {
    struct ahci* ahci;
    volatile u8* regs;
    enum port_kind kind;
    struct ata_disk info;
    mutex_t disk_lock;              // for removing the disk
    struct scsi_host* host;         // its lock protects the port while there is no disk
    u64 reset_at;
    bool connected;                 // after the last reset
    void* packet;                   // data of ATAPI commands
    u64 packet_dma;
    struct ahci_memory* memory;
    u64 memory_dma;
    struct ahci_table* tables[MAX_SLOTS];
    u8 status, error;               // of the last command that has failed
    struct blk_mq_tag_set set;
    void* bounce;                   // for controllers that cannot reach all memory
    u64 bounce_dma;

    spinlock_t lock;
    struct request* running[MAX_SLOTS];
    u32 active;                     // slots in use
    bool queued;                    // these are NCQ commands
    bool ncq;                       // use them
    int ncq_errors;
    struct list_head waiting;       // for others to finish
    bool offline;                   // has stopped to answer
    bool stopping;                  // the system goes down: nothing new is started

    // For the thread, which clears them when it is done
    bool link_changed;
    bool rescan;                    // look for a device
    bool eject;                     // the disk is not needed any more
    wait_queue_head_t done;

    // It takes over after errors
    bool recovering;
    bool timed_out;
    u32 events, link_errors;
    wait_queue_head_t wait;
};

struct ahci {
    struct pci_dev* pdev;
    volatile u8* regs;
    u32 caps;
    int slots;
    u64 mask;                       // of the memory it can reach
    struct ahci_port* ports[MAX_PORTS];
};

static u32 host_read(struct ahci* ahci, u32 at) {
    return *(volatile u32*)(ahci->regs + at);
}

static void host_write(struct ahci* ahci, u32 at, u32 value) {
    *(volatile u32*)(ahci->regs + at) = value;
}

static u32 port_read(struct ahci_port* port, u32 at) {
    return *(volatile u32*)(port->regs + at);
}

static void port_write(struct ahci_port* port, u32 at, u32 value) {
    *(volatile u32*)(port->regs + at) = value;
}

static bool wait_for(volatile u8* reg, u32 mask, u32 value, u32 ms) {
    for (u32 waited = 0;; waited++) {
        if ((*(volatile u32*)reg & mask) == value) return true;
        if (waited >= ms) return false;

        timer_sleep_ms(1);
    }
}

// Ports. These functions sleep. ------------------------------------------------------------

static bool stop_port(struct ahci_port* port) {
    port_write(port, PORT_CMD, port_read(port, PORT_CMD) & ~CMD_START);

    bool stopped = wait_for(port->regs + PORT_CMD, CMD_RUNNING, 0, ENGINE_MS);

    port_write(port, PORT_CMD, port_read(port, PORT_CMD) & ~CMD_RECEIVE);

    return wait_for(port->regs + PORT_CMD, CMD_RECEIVING, 0, ENGINE_MS) && stopped;
}

// Resets the disk and the connection to it [10.4.2]
static void begin_reset(struct ahci_port* port) {
    port_write(port, PORT_IE, 0);
    stop_port(port);
    port_write(port, PORT_CLB, port->memory_dma);
    port_write(port, PORT_CLB + 4, port->memory_dma >> 32);

    u64 received = port->memory_dma + __builtin_offsetof(struct ahci_memory, received);

    port_write(port, PORT_FB, received);
    port_write(port, PORT_FB + 4, received >> 32);

    // The first thing the disk sends is its signature, so there must be a place for it
    u32 command = port_read(port, PORT_CMD) & ~CMD_ATAPI;

    port_write(port, PORT_CMD, command | CMD_POWER | CMD_SPIN_UP | CMD_ACTIVE | CMD_RECEIVE);
    port_write(port, PORT_SCTL, LINK_NO_SLEEP | LINK_RESET);
    timer_sleep_ms(2);
    port_write(port, PORT_SCTL, LINK_NO_SLEEP);
    port->reset_at = timer_ticks();
}

static bool finish_reset(struct ahci_port* port) {
    port->connected = false;

    for (;;) {
        u32 link = port_read(port, PORT_SSTS) & LINK_MASK;

        if (link == LINK_UP) break;
        if (timer_ticks() - port->reset_at >= (link ? LINK_MS : EMPTY_MS)) return false;

        timer_sleep_ms(1);
    }

    port->connected = true;
    port_write(port, PORT_SERR, ~0U);
    port_write(port, PORT_IS, ~0U);

    if (!wait_for(port->regs + PORT_TFD, ATA_STATUS_BSY | ATA_STATUS_DRQ, 0, READY_MS)) return false;

    port_write(port, PORT_CMD, port_read(port, PORT_CMD) | CMD_START);

    return true;
}

static bool reset_port(struct ahci_port* port) {
    begin_reset(port);

    return finish_reset(port);
}

// Fills a slot with a command. The pieces are already in its table.
static void set_command(struct ahci_port* port, int slot, u8 command, u8 device, u64 sector, u32 count, u32 features,
                        bool write, u32 pieces) {
    struct ahci_header* header = &port->memory->headers[slot];
    u8* fis = port->tables[slot]->fis;

    memset(fis, 0, FIS_DWORDS * 4);
    fis[0] = FIS_COMMAND;
    fis[1] = 0x80;                  // a command, not a reset
    fis[2] = command;
    fis[3] = features;
    fis[4] = sector;
    fis[5] = sector >> 8;
    fis[6] = sector >> 16;
    fis[7] = device;
    fis[8] = sector >> 24;
    fis[9] = sector >> 32;
    fis[10] = sector >> 40;
    fis[11] = features >> 8;
    fis[12] = count;
    fis[13] = count >> 8;

    header->options = FIS_DWORDS | (write ? HEADER_WRITE : 0) | pieces << 16;
    header->transferred = 0;
}

static void set_piece(struct ahci_port* port, int slot, u32 index, u64 phys, u32 bytes) {
    port->tables[slot]->pieces[index] = (struct ahci_piece) { .phys = phys, .bytes = bytes - 1 };
}

// Runs the command in slot 0, when nothing else is going on and without interrupts. After
// an error, the port has to be reset.
static bool run_polled(struct ahci_port* port, u32 ms) {
    port_write(port, PORT_IS, ~0U);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    port_write(port, PORT_CI, 1);

    u64 end = timer_ticks() + ms;
    bool done = false, failed = false;

    for (int i = 0; !done && !failed && timer_ticks() < end; i++) {
        failed = port_read(port, PORT_IS) & IRQ_ERRORS;
        done = !(port_read(port, PORT_CI) & 1);

        // Often it takes only microseconds
        if (!done && !failed && i < 100)
            udelay(5);
        else if (!done && !failed)
            timer_sleep_ms(1);
    }

    u32 task = port_read(port, PORT_TFD);

    port->status = task;
    port->error = task >> 8;

    return done && !failed && !(task & (ATA_STATUS_ERR | ATA_STATUS_DF));
}

// Leaves the answer in port->memory->id
static bool read_id(struct ahci_port* port, bool atapi) {
    set_piece(port, 0, 0, port->memory_dma + __builtin_offsetof(struct ahci_memory, id), sizeof(port->memory->id));
    set_command(port, 0, atapi ? ATA_CMD_IDENTIFY_PACKET : ATA_CMD_IDENTIFY, 0, 0, 0, 0, false, 1);

    return run_polled(port, COMMAND_MS);
}

// Finds out what the port has after a reset
static enum port_kind identify(struct ahci_port* port) {
    bool atapi = port_read(port, PORT_SIG) == SIG_ATAPI;

    if (port_read(port, PORT_SIG) == SIG_MULTIPLIER) {
        pr_info("ata%d: port multiplier, not supported\n", port->info.port);
        return PORT_EMPTY;
    }

    for (int i = 0; i < 3; i++) {
        if (read_id(port, atapi)) {
            memcpy(port->info.id, port->memory->id, sizeof(port->info.id));

            if (atapi) return atapi_packet_length(port->info.id) ? PORT_ATAPI : PORT_EMPTY;

            return ata_is_disk(&port->info) ? PORT_DISK : PORT_EMPTY;
        }

        if (!reset_port(port)) break;

        atapi = port_read(port, PORT_SIG) == SIG_ATAPI;
    }

    pr_err("ata%d: does not say what it is: status 0x%02x, error 0x%02x\n", port->info.port, port->status, port->error);

    return PORT_EMPTY;
}

static bool alloc_tables(struct ahci_port* port, int count) {
    for (int i = 0; i < count; i++) {
        u64 dma;

        if (port->tables[i]) continue;

        port->tables[i] = dma_alloc_coherent(sizeof(struct ahci_table), port->ahci->mask, &dma);

        if (!port->tables[i]) return false;

        port->memory->headers[i].table = dma;
    }

    return true;
}

static void free_port(struct ahci_port* port) {
    dma_free_coherent(port->tables[0], sizeof(struct ahci_table));
    dma_free_coherent(port->memory, sizeof(struct ahci_memory));
    kfree(port);
}

static struct ahci_port* alloc_port(struct ahci* ahci, int index) {
    struct ahci_port* port = kzalloc(sizeof(*port));
    if (!port) return NULL;

    lock_init(&port->lock);
    INIT_LIST_HEAD(&port->waiting);
    init_waitqueue_head(&port->wait);
    init_waitqueue_head(&port->done);
    mutex_init(&port->disk_lock);
    port->ahci = ahci;
    port->regs = ahci->regs + HOST_PORTS + index * PORT_SIZE;
    port->memory = dma_alloc_coherent(sizeof(struct ahci_memory), ahci->mask, &port->memory_dma);

    // The other slots are for disks
    if (port->memory && alloc_tables(port, 1)) return port;

    free_port(port);

    return NULL;
}

// Requests ------------------------------------------------------------------------------------

static void copy_bounce(struct ahci_port* port, struct request* rq) {
    u8* bounce = port->bounce;
    struct req_iterator iter;
    struct bio_vec* vec;

    rq_for_each_segment(vec, rq, iter) {
        void* data = (void*)(vec->phys + hhdm_offset);

        if (rq->op == REQ_OP_WRITE)
            memcpy(bounce, data, vec->len);
        else
            memcpy(data, bounce, vec->len);

        bounce += vec->len;
    }
}

static void fill_slot(struct ahci_port* port, int slot, struct request* rq, bool queued) {
    bool writing = rq->op == REQ_OP_WRITE;
    struct req_iterator iter;
    struct bio_vec* vec;
    u32 pieces = 0;

    if (rq->op == REQ_OP_FLUSH) {
        set_command(port, slot, port->info.lba48 ? ATA_CMD_FLUSH_EXT : ATA_CMD_FLUSH, 0, 0, 0, 0, false, 0);
        return;
    }

    if (port->bounce) {
        if (writing)
            copy_bounce(port, rq);

        set_piece(port, slot, pieces++, port->bounce_dma, rq->nr_sectors * SECTOR_SIZE);
    } else {
        rq_for_each_segment(vec, rq, iter)
            set_piece(port, slot, pieces++, vec->phys, vec->len);
    }

    if (queued) {
        // The number of sectors is where others have the features, and the slot is there
        set_command(port, slot, writing ? ATA_CMD_WRITE_FPDMA : ATA_CMD_READ_FPDMA, ATA_DEVICE_LBA, rq->sector,
                    slot << 3, rq->nr_sectors, writing, pieces);
    } else if (ata_needs_ext(&port->info, rq)) {
        set_command(port, slot, writing ? ATA_CMD_WRITE_DMA_EXT : ATA_CMD_READ_DMA_EXT, ATA_DEVICE_LBA, rq->sector,
                    rq->nr_sectors, 0, writing, pieces);
    } else {
        // The upper 4 bits of the address are with the device
        set_command(port, slot, writing ? ATA_CMD_WRITE_DMA : ATA_CMD_READ_DMA,
                    ATA_DEVICE_LBA | (rq->sector >> 24 & 0xF), rq->sector & 0xFFFFFF, rq->nr_sectors & 0xFF, 0,
                    writing, pieces);
    }
}

// Starts what can run now. The lock is held.
static void start_waiting(struct ahci_port* port) {
    while (!list_empty(&port->waiting) && !port->recovering && !port->stopping) {
        struct request* rq = list_entry(port->waiting.next, struct request, node);
        bool queued = port->ncq && rq->op != REQ_OP_FLUSH;

        if (port->active && !(queued && port->queued)) return;

        // There is one, because the queue is not deeper
        int slot = __builtin_ctz(~port->active);

        list_del(&rq->node);
        port->running[slot] = rq;
        port->active |= 1U << slot;
        port->queued = queued;
        fill_slot(port, slot, rq, queued);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);

        if (queued)
            port_write(port, PORT_SACT, 1U << slot);

        port_write(port, PORT_CI, 1U << slot);
    }
}

// Lets the thread deal with a problem. The lock is held.
static void start_recovery(struct ahci_port* port, u32 events, bool timed_out) {
    u32 task = port_read(port, PORT_TFD);

    port_write(port, PORT_IE, 0);
    port->status = task;
    port->error = task >> 8;
    port->events = events;
    port->link_errors = port_read(port, PORT_SERR);
    port->timed_out = timed_out;
    __atomic_store_n(&port->recovering, true, __ATOMIC_RELEASE);
    wake_up_all(&port->wait);
}

static void ahci_queue_rq(struct request* rq) {
    struct ahci_port* port = rq->queue->queuedata;
    u64 flags = lock_acquire_irqsave(&port->lock);
    bool offline = port->offline;

    if (!offline) {
        list_add_tail(&rq->node, &port->waiting);
        start_waiting(port);
    }

    lock_release_irqrestore(&port->lock, flags);

    if (offline)
        blk_mq_end_request(rq, -EIO);
}

static void ahci_timeout(struct request* rq) {
    struct ahci_port* port = rq->queue->queuedata;
    u64 flags = lock_acquire_irqsave(&port->lock);

    if (!port->recovering && (port->active || (!port->stopping && !list_empty(&port->waiting))))
        start_recovery(port, 0, true);

    lock_release_irqrestore(&port->lock, flags);
}

static const struct blk_mq_ops ahci_mq_ops = {
    .queue_rq = ahci_queue_rq,
    .timeout = ahci_timeout,
};

static void port_interrupt(struct ahci_port* port) {
    struct request* done[MAX_SLOTS];
    int count = 0;
    u64 flags = lock_acquire_irqsave(&port->lock);

    if (port->kind != PORT_DISK || !port_read(port, PORT_IE)) {
        // Without a disk, only this is of interest. Everything else is for those who wait
        // for a command.
        if (port_read(port, PORT_IS) & port_read(port, PORT_IE) & IRQ_LINK) {
            port_write(port, PORT_IE, 0);
            __atomic_store_n(&port->link_changed, true, __ATOMIC_RELEASE);
            wake_up_all(&port->wait);
        }
    } else if (!port->recovering) {
        // The thread looks at the events itself
        u32 events = port_read(port, PORT_IS);

        port_write(port, PORT_IS, events);

        // A bit is only cleared after success, also if another command has failed
        u32 finished = port->active & ~(port_read(port, PORT_CI) | port_read(port, PORT_SACT));

        // Without NCQ, that is not so sure
        if ((events & IRQ_ERRORS) && !port->queued)
            finished = 0;

        port->active &= ~finished;

        for (; finished; finished &= finished - 1) {
            struct request* rq = port->running[__builtin_ctz(finished)];

            if (port->bounce && rq->op == REQ_OP_READ)
                copy_bounce(port, rq);

            done[count++] = rq;
        }

        if (events & (IRQ_ERRORS | IRQ_LINK))
            start_recovery(port, events, false);
        else
            start_waiting(port);
    }

    lock_release_irqrestore(&port->lock, flags);

    for (int i = 0; i < count; i++)
        blk_mq_end_request(done[i], 0);
}

static void ahci_interrupt(interrupt_frame_t* frame, void* ctx) {
    struct ahci* ahci = ctx;
    u32 ports = host_read(ahci, HOST_IS);

    (void)frame;

    for (u32 left = ports; left; left &= left - 1) {
        struct ahci_port* port = ahci->ports[__builtin_ctz(left)];

        if (port)
            port_interrupt(port);
    }

    // Only now, because it stays set while a port has something to say
    if (ports)
        host_write(ahci, HOST_IS, ports);
}

// Error recovery ------------------------------------------------------------------------------

// Resets the disk. Somebody may have put another one there, which must not be written to.
static bool restore_disk(struct ahci_port* port) {
    bool ready = false;

    // Longer if the plug is loose
    for (int i = 0; i < LINK_TRIES && !ready && (i < 2 || !port->connected); i++)
        ready = reset_port(port);

    if (!ready) return false;
    if (!read_id(port, false) && !(reset_port(port) && read_id(port, false))) return false;

    // Serial number and model
    return !memcmp(port->memory->id + 10, port->info.id + 10, 20) &&
           !memcmp(port->memory->id + 27, port->info.id + 27, 40);
}

// Tries a request alone, until it works or there is no hope
static int repeat(struct ahci_port* port, struct request* rq) {
    for (int i = 0; i < MAX_TRIES && !port->offline; i++) {
        fill_slot(port, 0, rq, false);

        if (run_polled(port, REQUEST_MS)) {
            if (port->bounce && rq->op == REQ_OP_READ)
                copy_bounce(port, rq);

            return 0;
        }

        pr_err("ata%d.00: %s failed, sector %llu: status 0x%02x, error 0x%02x\n", port->info.port,
               ata_op_name(rq->op), rq->sector, port->status, port->error);

        bool final = ata_error_is_final(port->status, port->error);

        port->offline = !restore_disk(port);

        // One more attempt can still help for a sector that is hard to read
        if (final && i) break;
    }

    pr_err("%s: I/O error, sector %llu\n", port->info.disk->disk_name, rq->sector);

    return -EIO;
}

static void recover(struct ahci_port* port) {
    struct list_head waiting;
    u64 flags = lock_acquire_irqsave(&port->lock);
    u32 active = port->active;
    bool failed = false;
    int count = 0;

    for (u32 left = active; left; left &= left - 1)
        count++;

    port->active = 0;
    lock_release_irqrestore(&port->lock, flags);
    pr_err("ata%d.00: %s, commands: %d, events 0x%x, status 0x%02x, error 0x%02x, link errors 0x%x\n",
           port->info.port, port->timed_out ? "timeout" : port->events & IRQ_LINK ? "connection lost" : "error",
           count, port->events, port->status, port->error, port->link_errors);
    port->offline = !restore_disk(port);

    for (u32 left = active; left; left &= left - 1) {
        struct request* rq = port->running[__builtin_ctz(left)];

        del_timer_sync(&rq->timer);

        int result = repeat(port, rq);

        failed |= result != 0;
        blk_mq_end_request(rq, result);
    }

    // If all work alone, NCQ may be the problem
    if (active && port->queued && !failed && !(port->events & IRQ_LINK) && port->ncq &&
        ++port->ncq_errors == MAX_NCQ_ERRORS) {
        pr_warn("ata%d.00: too many errors, using one command at a time\n", port->info.port);
        port->ncq = false;
    }

    if (port->offline)
        stop_port(port);

    INIT_LIST_HEAD(&waiting);
    flags = lock_acquire_irqsave(&port->lock);
    port->recovering = false;

    struct request* rq;
    struct request* next;

    list_for_each_entry_safe(rq, next, &port->waiting, node) {
        if (port->offline) {
            list_del(&rq->node);
            list_add_tail(&rq->node, &waiting);
        } else {
            mod_timer(&rq->timer, timer_ticks() + port->set.timeout);
        }
    }

    if (!port->offline) {
        port_write(port, PORT_IE, IRQ_ERRORS | IRQ_LINK | IRQ_DONE);
        start_waiting(port);
    }

    lock_release_irqrestore(&port->lock, flags);

    while (!list_empty(&waiting)) {
        rq = list_entry(waiting.next, struct request, node);
        list_del(&rq->node);
        blk_mq_end_request(rq, -EIO);
    }
}

// CD drives ----------------------------------------------------------------------------------

// Goes on after a command that the drive has refused. It keeps its state, unlike with a reset.
static void restart_port(struct ahci_port* port) {
    port_write(port, PORT_CMD, port_read(port, PORT_CMD) & ~CMD_START);

    if (!wait_for(port->regs + PORT_CMD, CMD_RUNNING, 0, ENGINE_MS) ||
        (port_read(port, PORT_TFD) & (ATA_STATUS_BSY | ATA_STATUS_DRQ))) {
        reset_port(port);
        return;
    }

    // Changes of the connection stay, for the thread
    port_write(port, PORT_SERR, port_read(port, PORT_SERR) & ~SERR_LINK);
    port_write(port, PORT_CMD, port_read(port, PORT_CMD) | CMD_START);
}

static int ahci_transfer(struct scsi_cmnd* cmd) {
    struct ahci_port* port = cmd->device->host->priv;
    const u16* id = port->info.id;
    // DMA with odd lengths confuses some drives
    bool dma = cmd->length && !(cmd->length & 15);
    u32 features = dma ? ATAPI_FEATURE_DMA : 0, limit = 0;

    if (port->kind != PORT_ATAPI || cmd->device->id) return -ENODEV;
    if (cmd->length > PACKET_BYTES || cmd->cdb_len > atapi_packet_length(id)) return -EINVAL;
    if (dma && cmd->direction == SCSI_READ && (id[62] & 0x8000))
        features |= ATAPI_FEATURE_TO_HOST;
    if (!dma)
        limit = cmd->length && cmd->length < PACKET_LIMIT ? (cmd->length + 1) & ~1U : PACKET_LIMIT;
    if (cmd->direction == SCSI_WRITE)
        scsi_copy_data(cmd, port->packet, cmd->length);
    if (cmd->length)
        set_piece(port, 0, 0, port->packet_dma, (cmd->length + 1) & ~1U);

    // Where disks have the address, there is the limit
    set_command(port, 0, ATA_CMD_PACKET, 0, limit << 8, 0, features, cmd->direction == SCSI_WRITE, cmd->length ? 1 : 0);
    port->memory->headers[0].options |= HEADER_ATAPI;
    memset(port->tables[0]->atapi, 0, sizeof(port->tables[0]->atapi));
    memcpy(port->tables[0]->atapi, cmd->cdb, cmd->cdb_len);

    bool ok = run_polled(port, cmd->timeout);
    u32 moved = port->memory->headers[0].transferred;

    // Some controllers only count with DMA
    if (ok && !moved)
        moved = cmd->length;

    cmd->transferred = moved < cmd->length ? moved : cmd->length;

    if (cmd->direction == SCSI_READ)
        scsi_copy_data(cmd, port->packet, cmd->transferred);

    if (ok) return 0;

    if (!(port->status & (ATA_STATUS_BSY | ATA_STATUS_DRQ)) && (port->status & ATA_STATUS_ERR)) {
        cmd->status = SAM_CHECK_CONDITION;
        restart_port(port);
        return 0;
    }

    pr_err("ata%d.00: packet command 0x%02x failed: status 0x%02x, error 0x%02x\n", port->info.port, cmd->cdb[0],
           port->status, port->error);

    return reset_port(port) ? -EIO : -ENODEV;
}

// Changing devices ---------------------------------------------------------------------------

static void set_irqs(struct ahci_port* port) {
    // Without a device, the last reset has left these
    if (!port->connected) {
        port_write(port, PORT_SERR, ~0U);
        port_write(port, PORT_IS, ~0U);
    }

    port_write(port, PORT_IE, port->kind == PORT_DISK ? IRQ_ERRORS | IRQ_LINK | IRQ_DONE : IRQ_LINK);

    // It may have been plugged in before that
    if (!port->connected && (port_read(port, PORT_SSTS) & LINK_MASK) == LINK_UP)
        __atomic_store_n(&port->link_changed, true, __ATOMIC_RELEASE);
}

static bool start_disk(struct ahci_port* port) {
    static const cstr speeds[] = { "", " 1.5 Gb/s", " 3 Gb/s", " 6 Gb/s" };
    struct ahci* ahci = port->ahci;
    const u16* id = port->info.id;
    u32 speed = port_read(port, PORT_SSTS) >> 4 & 0xF;
    char mode[40];
    int depth = 1;

    if (!(ahci->caps & CAP_64BIT) && (u64)pmm_get_end_of_memory() > LOW_MEMORY && !port->bounce) {
        port->bounce = dma_alloc_coherent(BOUNCE_BYTES, ahci->mask, &port->bounce_dma);
        if (!port->bounce) return false;
    }

    port->offline = port->ncq = false;
    port->ncq_errors = 0;

    // Word 76 is only valid if it is not all ones, and there is only one bounce buffer
    if ((ahci->caps & CAP_NCQ) && port->info.lba48 && !port->bounce && id[76] != 0xFFFF && (id[76] & 0x100)) {
        port->ncq = true;
        depth = (id[75] & 0x1F) + 1;

        if (depth > ahci->slots)
            depth = ahci->slots;
    }

    if (!alloc_tables(port, depth)) return false;

    snprintf(mode, sizeof(mode), "SATA%s, %d command%s", speed < 4 ? speeds[speed] : "", depth, depth > 1 ? "s" : "");
    port->set.queue_depth = depth;
    set_irqs(port);

    return !ata_add_disk(&port->info, port->host, &port->set, port, mode, MAX_PIECES);
}

// Makes the device that was found usable
static void start_device(struct ahci_port* port) {
    bool ok = true;

    if (port->kind == PORT_DISK) {
        ok = start_disk(port);
    } else if (port->kind == PORT_ATAPI) {
        if (!port->packet)
            port->packet = dma_alloc_coherent(PACKET_BYTES, port->ahci->mask, &port->packet_dma);

        ok = port->packet;
    }

    if (!ok) {
        pr_err("ata%d: the device cannot be used\n", port->info.port);
        port_write(port, PORT_IE, 0);
        port->kind = PORT_EMPTY;
    }

    if (port->kind != PORT_DISK)
        set_irqs(port);
}

// Looks for a device where there was none
static void attach(struct ahci_port* port) {
    mutex_lock(&port->host->lock);
    port_write(port, PORT_IE, 0);
    port->kind = reset_port(port) ? identify(port) : PORT_EMPTY;
    mutex_unlock(&port->host->lock);
    start_device(port);

    if (port->kind == PORT_ATAPI)
        scsi_scan(port->host);
}

static void remove_disk(struct ahci_port* port) {
    mutex_lock(&port->disk_lock);
    ata_remove_disk(&port->info);
    mutex_unlock(&port->disk_lock);
}

// No program can use the disk any more, but it is still there
static void put_to_rest(struct ahci_port* port) {
    if (port->kind != PORT_DISK || port->info.disk) return;

    port_write(port, PORT_IE, 0);
    port->kind = PORT_EMPTY;
    set_command(port, 0, ATA_CMD_STANDBY_NOW, 0, 0, 0, 0, false, 0);

    if (!run_polled(port, COMMAND_MS))
        reset_port(port);

    set_irqs(port);
}

static void remove_drive(struct ahci_port* port) {
    for (;;) {
        struct scsi_device* sdev = NULL;

        mutex_lock(&port->host->devices_lock);

        if (!list_empty(&port->host->devices)) {
            sdev = list_entry(port->host->devices.next, struct scsi_device, node);
            get_device(&sdev->dev);
        }

        mutex_unlock(&port->host->devices_lock);

        if (!sdev) return;

        pr_info("ata%d.00: the drive is gone\n", port->info.port);
        scsi_remove_device(sdev);
        put_device(&sdev->dev);
    }
}

// There was a change on a port without a disk
static void check_link(struct ahci_port* port) {
    timer_sleep_ms(SETTLE_MS);

    if (port->kind == PORT_ATAPI) {
        mutex_lock(&port->host->lock);
        port_write(port, PORT_IE, 0);

        bool same = reset_port(port) && port_read(port, PORT_SIG) == SIG_ATAPI && read_id(port, true) &&
                    !memcmp(port->memory->id + 10, port->info.id + 10, 20) &&
                    !memcmp(port->memory->id + 27, port->info.id + 27, 40);

        if (!same)
            port->kind = PORT_EMPTY;

        mutex_unlock(&port->host->lock);

        if (same) {
            set_irqs(port);
            return;
        }

        remove_drive(port);
    }

    attach(port);
}

static bool has_work(struct ahci_port* port) {
    return __atomic_load_n(&port->recovering, __ATOMIC_ACQUIRE) || __atomic_load_n(&port->link_changed, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&port->rescan, __ATOMIC_ACQUIRE) || __atomic_load_n(&port->eject, __ATOMIC_ACQUIRE);
}

static int port_thread(void* arg) {
    struct ahci_port* port = arg;

    for (;;) {
        if (wait_event_interruptible(port->wait, has_work(port))) continue;

        if (__atomic_load_n(&port->recovering, __ATOMIC_ACQUIRE)) {
            recover(port);

            // It is gone, or there is another one
            if (port->offline && !port->stopping) {
                remove_disk(port);
                attach(port);
            }
        }

        if (__atomic_exchange_n(&port->link_changed, false, __ATOMIC_ACQ_REL) && port->kind != PORT_DISK)
            check_link(port);

        if (__atomic_load_n(&port->eject, __ATOMIC_ACQUIRE)) {
            put_to_rest(port);
            __atomic_store_n(&port->eject, false, __ATOMIC_RELEASE);
        }

        if (__atomic_load_n(&port->rescan, __ATOMIC_ACQUIRE)) {
            if (port->kind == PORT_EMPTY)
                attach(port);
            else if (port->kind == PORT_ATAPI)
                scsi_scan(port->host);

            __atomic_store_n(&port->rescan, false, __ATOMIC_RELEASE);
        }

        wake_up_all(&port->done);
    }

    return 0;
}

static void ask_thread(struct ahci_port* port, bool* what) {
    __atomic_store_n(what, true, __ATOMIC_RELEASE);
    wake_up_all(&port->wait);
    wait_event(port->done, !__atomic_load_n(what, __ATOMIC_ACQUIRE));
}

static void ahci_scan(struct scsi_host* host) {
    struct ahci_port* port = host->priv;

    ask_thread(port, &port->rescan);
}

static void ahci_remove(struct scsi_device* sdev) {
    struct ahci_port* port = sdev->host->priv;

    if (!sdev->emulated) {
        scsi_remove_device(sdev);
        return;
    }

    // Not in the thread, which may have to deal with errors meanwhile
    mutex_lock(&port->disk_lock);

    if (port->info.sdev == sdev) {
        blkdev_issue_flush(port->info.disk->part0);
        ata_remove_disk(&port->info);
    }

    mutex_unlock(&port->disk_lock);
    ask_thread(port, &port->eject);
}

static const struct scsi_host_ops ahci_host_ops = {
    .name = "ahci",
    .transfer = ahci_transfer,
    .scan = ahci_scan,
    .remove = ahci_remove,
};

// Controllers --------------------------------------------------------------------------------

// Until now, the firmware may have used the disks [10.6]
static void take_from_firmware(struct ahci* ahci) {
    if (host_read(ahci, HOST_VS) < 0x10200 || !(host_read(ahci, HOST_CAP2) & CAP2_BOH)) return;

    host_write(ahci, HOST_BOHC, host_read(ahci, HOST_BOHC) | BOHC_OS);
    timer_sleep_ms(25);

    u32 limit = host_read(ahci, HOST_BOHC) & BOHC_BUSY ? HANDOFF_MS : ENGINE_MS;

    if (!wait_for(ahci->regs + HOST_BOHC, BOHC_BIOS, 0, limit))
        pr_warn("ahci %s: the firmware does not let go\n", ahci->pdev->dev.name);
}

static bool reset_controller(struct ahci* ahci) {
    host_write(ahci, HOST_GHC, GHC_AHCI);

    u32 ports = host_read(ahci, HOST_PI);

    host_write(ahci, HOST_GHC, GHC_AHCI | GHC_RESET);

    if (!wait_for(ahci->regs + HOST_GHC, GHC_RESET, 0, 1000)) return false;

    host_write(ahci, HOST_GHC, GHC_AHCI);

    // The firmware has set it, and some forget it
    if (!host_read(ahci, HOST_PI))
        host_write(ahci, HOST_PI, ports);

    ahci->caps = host_read(ahci, HOST_CAP);
    ahci->slots = CAP_SLOTS(ahci->caps);
    ahci->mask = ahci->caps & CAP_64BIT ? DMA_BIT_MASK(64) : DMA_BIT_MASK(32);

    return true;
}

static void find_devices(struct ahci* ahci) {
    u32 ports = host_read(ahci, HOST_PI);

    // All at once, because each can take a moment
    for (int i = 0; i < MAX_PORTS; i++) {
        if (!(ports >> i & 1)) continue;

        ahci->ports[i] = alloc_port(ahci, i);

        if (ahci->ports[i])
            begin_reset(ahci->ports[i]);
    }

    for (int i = 0; i < MAX_PORTS; i++) {
        struct ahci_port* port = ahci->ports[i];

        if (!port) continue;

        port->info.port = ata_new_port();
        port->kind = finish_reset(port) ? identify(port) : PORT_EMPTY;
    }
}

static void start_port(struct ahci_port* port) {
    port->set.ops = &ahci_mq_ops;
    port->set.queue_depth = 1;
    port->set.timeout = ATA_REQUEST_TIMEOUT;
    port->set.driver_data = port;
    blk_mq_init_tag_set(&port->set);
    port->host = ata_add_host(&port->ahci->pdev->dev, port->info.port, &ahci_host_ops, port);

    if (!port->host || kernel_thread(port_thread, port, "ata_eh", -1) < 0) {
        pr_err("ata%d: no memory for the port\n", port->info.port);
        return;
    }

    start_device(port);

    if (port->kind == PORT_ATAPI)
        scsi_scan(port->host);
}

static int ahci_probe(struct pci_dev* pdev) {
    struct pci_area* area = &pdev->areas[5];

    if (!(area->flags & IORESOURCE_MEM)) return -ENODEV;

    struct ahci* ahci = kzalloc(sizeof(*ahci));
    if (!ahci) return -ENOMEM;

    pci_enable_device(pdev);
    pci_set_master(pdev);
    ahci->pdev = pdev;
    ahci->regs = ioremap(area->start, area->end - area->start + 1);

    if (!ahci->regs) {
        kfree(ahci);
        return -ENOMEM;
    }

    take_from_firmware(ahci);

    if (!reset_controller(ahci)) {
        pr_err("ahci %s: cannot be reset\n", pdev->dev.name);
        iounmap((void*)ahci->regs);
        kfree(ahci);
        return -EIO;
    }

    u32 version = host_read(ahci, HOST_VS);

    pr_info("ahci %s: AHCI %d.%d, %d commands%s, ports 0x%x\n", pdev->dev.name, version >> 16, version >> 8 & 0xFF,
            ahci->slots, ahci->caps & CAP_NCQ ? ", NCQ" : "", host_read(ahci, HOST_PI));
    find_devices(ahci);

    if (pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_ALL_TYPES) < 1 ||
        !irq_register(pci_irq_vector(pdev, 0), ahci_interrupt, ahci, "ahci")) {
        pr_err("ahci %s: cannot set up the interrupt\n", pdev->dev.name);
        return -EIO;
    }

    dev_set_drvdata(&pdev->dev, ahci);
    host_write(ahci, HOST_IS, ~0U);
    host_write(ahci, HOST_GHC, GHC_AHCI | GHC_IRQ);

    for (int i = 0; i < MAX_PORTS; i++) {
        if (ahci->ports[i])
            start_port(ahci->ports[i]);
    }

    return 0;
}

static bool is_idle(struct ahci_port* port) {
    u64 flags = lock_acquire_irqsave(&port->lock);
    bool idle = !port->active && !port->recovering;

    // Nothing may disturb us from here on
    if (idle)
        port_write(port, PORT_IE, 0);

    lock_release_irqrestore(&port->lock, flags);

    return idle;
}

// All writes are done and the caches are empty. What may still run are reads.
static void shut_down_port(struct ahci_port* port) {
    u64 end = timer_ticks() + SHUTDOWN_MS;

    // Never released, so that CD drives get no more commands
    mutex_lock(&port->host->lock);

    u64 flags = lock_acquire_irqsave(&port->lock);
    port->stopping = true;
    lock_release_irqrestore(&port->lock, flags);

    bool idle;

    while (!(idle = is_idle(port)) && timer_ticks() < end)
        timer_sleep_ms(1);

    if (idle && port->kind == PORT_DISK && !port->offline && system_state == SYSTEM_POWER_OFF) {
        pr_info("ata%d.00: stopping the disk\n", port->info.port);
        set_command(port, 0, ATA_CMD_STANDBY_NOW, 0, 0, 0, 0, false, 0);

        if (!run_polled(port, COMMAND_MS))
            pr_warn("ata%d.00: does not stop: status 0x%02x, error 0x%02x\n", port->info.port, port->status,
                    port->error);
    }

    if (!stop_port(port))
        pr_warn("ata%d: the port does not stop\n", port->info.port);
}

static void ahci_shutdown(struct pci_dev* pdev) {
    struct ahci* ahci = dev_get_drvdata(&pdev->dev);

    for (int i = 0; ahci && i < MAX_PORTS; i++) {
        if (ahci->ports[i] && ahci->ports[i]->host)
            shut_down_port(ahci->ports[i]);
    }

    if (ahci)
        host_write(ahci, HOST_GHC, GHC_AHCI);
}

static const struct pci_device_id ahci_ids[] = {
    { PCI_ANY_ID, PCI_ANY_ID, 0x010601, 0xFFFFFF }, { 0 }
};

static struct pci_driver ahci_driver = {
    .name = "ahci", .id_table = ahci_ids, .probe = ahci_probe,
    .shutdown = ahci_shutdown,
};

static int ahci_init(void) {
    return pci_register_driver(&ahci_driver);
}

device_initcall(ahci_init);

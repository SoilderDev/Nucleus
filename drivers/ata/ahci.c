#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/dev/pci.h>
#include <nucleus/irq/irq.h>
#include <nucleus/mem/dma.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/proc/sched.h>
#include <nucleus/util/wait.h>
#include "ata.h"

// SATA disks on AHCI controllers. The numbers in brackets are chapters of the AHCI
// specification.
//
// Each port has one disk and a list of 32 slots for commands in memory. The driver fills
// a slot and sets its bit in a register, and the controller clears it when the command is
// done.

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
#define IRQ_ERRORS  0x78000010U     // TFES, HBFS, HBDS, IFS, UFS
#define IRQ_DONE    0x0000000FU     // the disk has sent something

#define SIG_ATAPI   0xEB140101U
#define SIG_MULTIPLIER 0x96690101U

// Commands in memory [4.2]
#define FIS_COMMAND 0x27            // register, host to device
#define FIS_DWORDS  5
#define HEADER_WRITE 0x40U

#define MAX_PORTS   32
#define MAX_SLOTS   32
#define MAX_PIECES  248             // so that a table is one page

#define HANDOFF_MS  2000
#define ENGINE_MS   500
#define LINK_MS     1000            // for a disk that shows signs of life
#define EMPTY_MS    200
#define READY_MS    10000           // a disk may have to start its motor
#define COMMAND_MS  10000
#define LOW_MEMORY  (1ULL << 32)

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

struct ahci_port {
    struct ahci* ahci;
    volatile u8* regs;
    struct ata_disk info;
    struct ahci_memory* memory;
    u64 memory_dma;
    struct ahci_table* tables[MAX_SLOTS];
    u8 status, error;               // of the last command that has failed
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
}

static bool finish_reset(struct ahci_port* port) {
    timer_sleep_ms(2);
    port_write(port, PORT_SCTL, LINK_NO_SLEEP);

    for (u32 waited = 0;; waited++) {
        u32 link = port_read(port, PORT_SSTS) & LINK_MASK;

        if (link == LINK_UP) break;
        if (waited >= (link ? LINK_MS : EMPTY_MS)) return false;

        timer_sleep_ms(1);
    }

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

static bool identify(struct ahci_port* port) {
    u32 signature = port_read(port, PORT_SIG);

    if (signature == SIG_ATAPI || signature == SIG_MULTIPLIER) {
        pr_info("ata%d: %s, not supported\n", port->info.port,
                signature == SIG_ATAPI ? "ATAPI device" : "port multiplier");
        return false;
    }

    for (int i = 0; i < 3; i++) {
        set_piece(port, 0, 0, port->memory_dma + __builtin_offsetof(struct ahci_memory, id), sizeof(port->info.id));
        set_command(port, 0, ATA_CMD_IDENTIFY, 0, 0, 0, 0, false, 1);

        if (run_polled(port, COMMAND_MS)) {
            memcpy(port->info.id, port->memory->id, sizeof(port->info.id));
            return ata_is_disk(&port->info);
        }

        if (!reset_port(port)) break;
    }

    pr_err("ata%d: does not say what it is: status 0x%02x, error 0x%02x\n", port->info.port, port->status, port->error);

    return false;
}

static void free_port(struct ahci_port* port) {
    if (!port) return;

    for (int i = 0; i < MAX_SLOTS; i++)
        dma_free_coherent(port->tables[i], sizeof(struct ahci_table));

    dma_free_coherent(port->memory, sizeof(struct ahci_memory));
    kfree(port);
}

static struct ahci_port* alloc_port(struct ahci* ahci, int index) {
    struct ahci_port* port = kzalloc(sizeof(*port));
    if (!port) return NULL;

    port->ahci = ahci;
    port->regs = ahci->regs + HOST_PORTS + index * PORT_SIZE;
    port->memory = dma_alloc_coherent(sizeof(struct ahci_memory), ahci->mask, &port->memory_dma);

    bool ok = port->memory;

    for (int i = 0; ok && i < ahci->slots; i++) {
        u64 dma;

        port->tables[i] = dma_alloc_coherent(sizeof(struct ahci_table), ahci->mask, &dma);

        if (port->tables[i])
            port->memory->headers[i].table = dma;
        else
            ok = false;
    }

    if (ok) return port;

    free_port(port);

    return NULL;
}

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

static void find_disks(struct ahci* ahci) {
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

        if (finish_reset(port) && identify(port)) {
            pr_info("ata%d: disk\n", port->info.port);
            continue;
        }

        ahci->ports[i] = NULL;

        // Otherwise the controller may still write to its memory
        if (stop_port(port))
            free_port(port);
    }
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
    find_disks(ahci);

    return 0;
}

static const struct pci_device_id ahci_ids[] = {
    { PCI_ANY_ID, PCI_ANY_ID, 0x010601, 0xFFFFFF }, { 0 }
};

static struct pci_driver ahci_driver = { .name = "ahci", .id_table = ahci_ids, .probe = ahci_probe };

static int ahci_init(void) {
    return pci_register_driver(&ahci_driver);
}

device_initcall(ahci_init);

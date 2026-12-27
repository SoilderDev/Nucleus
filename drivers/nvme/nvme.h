#ifndef _NVME_H
#define _NVME_H

#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/block/blk_mq.h>
#include <nucleus/dev/device.h>
#include <nucleus/dev/pci.h>
#include <nucleus/mem/dma.h>
#include <nucleus/mem/slab.h>
#include <nucleus/util/completion.h>
#include <nucleus/util/mutex.h>

// The numbers in brackets are chapters of the NVM Express Base Specification 2.0

#define NVME_PAGE        4096
#define NVME_MAX_BYTES   (512 * 1024)       // of one transfer
#define NVME_MAX_PAGES   (NVME_MAX_BYTES / NVME_PAGE)
#define NVME_ALL         0xFFFFFFFFU        // instead of a namespace

// A command and its answer [3.3.3]
struct nvme_command {
    u8 opcode;
    u8 flags;
    u16 id;
    u32 nsid;
    u32 cdw2, cdw3;
    u64 metadata;
    u64 prp1, prp2;                 // the memory
    u32 cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
};

struct nvme_answer {
    u32 result;
    u32 result_high;
    u16 sq_head;
    u16 sq_id;
    u16 id;
    u16 status;                     // the lowest bit changes with every round
};

_Static_assert(sizeof(struct nvme_command) == 64 && sizeof(struct nvme_answer) == 16, "bad layout");

// Commands for the controller [5]
#define NVME_DELETE_SQ    0x00
#define NVME_CREATE_SQ    0x01
#define NVME_GET_LOG      0x02
#define NVME_DELETE_CQ    0x04
#define NVME_CREATE_CQ    0x05
#define NVME_IDENTIFY     0x06
#define NVME_SET_FEATURES 0x09
#define NVME_ASYNC_EVENT  0x0C
#define NVME_NS_MANAGE    0x0D
#define NVME_NS_ATTACH    0x15
#define NVME_FORMAT       0x80

// Commands for a namespace
#define NVME_FLUSH        0x00
#define NVME_WRITE        0x01
#define NVME_READ         0x02

// What to identify
#define NVME_ID_NAMESPACE  0
#define NVME_ID_CONTROLLER 1
#define NVME_ID_LIST       2        // of the namespaces
#define NVME_ID_NAMES      3        // of a namespace

// The status without its lowest bit [3.3.3.2.1]
#define NVME_STATUS(s)      ((s) & 0x7FF)
#define NVME_BAD_NAMESPACE  0x00B
#define NVME_NO_RETRY       0x4000
#define NVME_IS_MEDIA(s)    (((s) & 0x700) == 0x200)

#define NVME_VERSION(major, minor) ((major) << 16 | (minor) << 8)

enum nvme_state {
    NVME_RESETTING,                 // requests wait
    NVME_LIVE,
    NVME_STOPPED,                   // the system goes down
    NVME_DEAD,                      // requests fail
};

struct nvme_queue {
    spinlock_t lock;
    u16 number;
    u16 entries;
    bool live;
    struct nvme_command* commands;
    volatile struct nvme_answer* answers;
    u64 commands_dma, answers_dma;
    u16 tail;                       // next free command
    u16 head;                       // next answer
    u8 phase;                       // what the lowest bit of a new answer is
};

enum nvme_slot_state { SLOT_FREE, SLOT_HELD, SLOT_SENT };

// Its number is the id of the command
struct nvme_slot {
    enum nvme_slot_state state;
    struct request* rq;
    u64 sent;                       // tick
    struct nvme_command cmd;
    u64* pages;
    u64 pages_dma;
};

struct nvme {
    struct pci_dev* pdev;
    volatile u8* regs;
    int number;
    struct device* dev;             // /dev/nvme0
    u32 ready_ms;                   // it can take that long to start or stop
    u32 doorbell_step;
    enum nvme_state state;          // written with io.lock
    struct nvme_queue admin, io;

    // One command for the controller at a time. The lock is also held while it is reset.
    mutex_t admin_lock;
    bool admin_pending;             // with admin.lock, like the next two
    u16 admin_status;
    u32 admin_result;
    struct completion admin_done;

    // With io.lock
    struct nvme_slot* slots;
    u8* free;
    u32 free_count;
    struct dma_pool* pool;
    struct blk_mq_tag_set tags;

    // What the threads have to do
    wait_queue_head_t wait, scan_wait;
    bool check, reset, retry;
    bool scan, event;
    u32 event_info;
    bool ready;                     // looked for namespaces at least once
    wait_queue_head_t ready_wait;

    // What it says about itself
    char serial[21], model[41], firmware[9];
    u16 vendor, cntlid;
    u32 version;
    u32 namespaces;                 // highest number
    u32 max_sectors;
    u32 shutdown_ms;                // it can take that long to save its tables
    bool write_cache;
    bool namespace_events;

    struct list_head disks;         // only used by the thread that looks for them
};

struct nvme_ns {
    struct nvme* nvme;
    u32 nsid;
    u32 instance;                   // the number in the name of the disk
    u8 shift;                       // of the block size
    u8 eui64[8], nguid[16], uuid[16];
    struct gendisk* disk;
    struct list_head node;
};

static inline enum nvme_state nvme_state(struct nvme* nvme) {
    return __atomic_load_n(&nvme->state, __ATOMIC_ACQUIRE);
}

static inline void nvme_wake(wait_queue_head_t* wait, bool* what) {
    __atomic_store_n(what, true, __ATOMIC_RELEASE);
    wake_up_all(wait);
}

static inline bool nvme_asked(bool* what) {
    return __atomic_load_n(what, __ATOMIC_ACQUIRE);
}

static inline bool nvme_take(bool* what) {
    return __atomic_exchange_n(what, false, __ATOMIC_ACQ_REL);
}

// pci.c. Runs a command for the controller. Returns 0, the status, or an error. The
// second one is for nvme_identify_controller(), which is part of the start.
int nvme_admin(struct nvme* nvme, struct nvme_command* cmd, u32* result, u32 timeout_ms);
int nvme_admin_locked(struct nvme* nvme, struct nvme_command* cmd, u32* result, u32 timeout_ms);
void nvme_ask_event(struct nvme* nvme);     // to be told when something changes
extern const struct blk_mq_ops nvme_mq_ops;

// core.c
int nvme_identify_controller(struct nvme* nvme);
int nvme_scan_thread(void* arg);

// ctrl.c
int nvme_add_controller(struct nvme* nvme);
int nvme_ioctl(struct nvme* nvme, u32 cmd, void* arg);
void nvme_add_disk_files(struct gendisk* disk);

#endif // _NVME_H

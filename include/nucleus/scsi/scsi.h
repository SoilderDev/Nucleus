#ifndef _SCSI_H
#define _SCSI_H

#include <nucleus/block/blk_mq.h>
#include <nucleus/dev/device.h>
#include <nucleus/util/completion.h>

// SCSI: the language of USB disks, CD drives and many others. A host is what carries the
// commands, such as a USB device or an ATA port. Behind it are devices, which get a driver
// by their type: sd for disks and sr for CD drives.

// Commands
#define TEST_UNIT_READY      0x00
#define REQUEST_SENSE        0x03
#define INQUIRY              0x12
#define MODE_SENSE_6         0x1A
#define START_STOP           0x1B
#define ALLOW_MEDIUM_REMOVAL 0x1E
#define READ_CAPACITY_10     0x25
#define READ_10              0x28
#define WRITE_10             0x2A
#define SYNCHRONIZE_CACHE    0x35
#define READ_TOC             0x43
#define GET_CONFIGURATION    0x46
#define GET_EVENT_STATUS     0x4A
#define READ_16              0x88
#define WRITE_16             0x8A
#define SERVICE_ACTION_IN_16 0x9E
#define SET_CD_SPEED         0xBB
#define SAI_READ_CAPACITY_16 0x10

#define SCSI_MAX_CDB   16
#define SCSI_SENSE_LEN 96

// Status
#define SAM_GOOD            0x00
#define SAM_CHECK_CONDITION 0x02    // the sense data say more
#define SAM_BUSY            0x08
#define SAM_TASK_SET_FULL   0x28

// Sense keys
#define NO_SENSE        0
#define RECOVERED_ERROR 1
#define NOT_READY       2
#define MEDIUM_ERROR    3
#define HARDWARE_ERROR  4
#define ILLEGAL_REQUEST 5
#define UNIT_ATTENTION  6
#define DATA_PROTECT    7
#define ABORTED_COMMAND 11

// Types of devices
#define TYPE_DISK    0
#define TYPE_WORM    4
#define TYPE_ROM     5
#define TYPE_MOD     7
#define TYPE_RBC     14
#define TYPE_NO_LUN  0x7F

enum scsi_direction { SCSI_NONE, SCSI_READ, SCSI_WRITE };

struct scsi_device;
struct scsi_host;

struct scsi_cmnd {
    struct scsi_device* device;
    u8 cdb[SCSI_MAX_CDB];
    u32 cdb_len;
    enum scsi_direction direction;
    void* buffer;                   // kernel memory, or the data of
    struct request* rq;             // this request
    u32 length;                     // of the data
    u32 timeout;                    // in ms
    u32 retries;
    bool nowait;                    // do not wait for a device that is not ready yet

    // Results
    u8 status;
    u32 transferred;
    u8 sense[SCSI_SENSE_LEN];
    u32 sense_len;                  // 0: the host did not ask for them
};

struct scsi_host_ops {
    cstr name;                      // of the driver
    // Carries out a command, one at a time, and may sleep. Returns 0 if the device gave
    // a status. Otherwise nothing of the command may go on, and the device must be ready
    // for the next one if possible. -ENODEV: it is gone. NULL for hosts of devices that
    // are not real SCSI devices.
    int (*transfer)(struct scsi_cmnd* cmd);
    // Optional: a program wants to know whether there is something new
    void (*scan)(struct scsi_host* host);
    // Optional: a program wants to have a device removed. The driver calls
    // scsi_remove_device() when it does not need it any more.
    void (*remove)(struct scsi_device* sdev);
    // Optional: the system goes down, see system_state. Only for disks from
    // scsi_add_emulated(), for hosts without a driver that could do it.
    void (*shutdown)(struct scsi_device* sdev);
};

struct scsi_host {
    struct device dev;
    struct device* class_dev;
    const struct scsi_host_ops* ops;
    void* priv;                     // of the driver
    int number;
    u32 max_id, max_lun;            // the highest numbers to try
    u32 max_sectors;                // in one command
    u32 scan_delay;                 // ms, for devices that are not awake yet
    mutex_t lock;                   // held during a command
    bool gone;

    mutex_t devices_lock;           // for adding and removing devices
    struct list_head devices;

    // Requests from the block layer, for the thread
    struct blk_mq_tag_set set;
    spinlock_t queue_lock;
    struct list_head queue;
    wait_queue_head_t wait;
    bool stopping;
    bool threaded;
    struct completion stopped;
    struct completion scanned;
    bool scanning;
};

struct scsi_device {
    struct device dev;
    struct scsi_host* host;
    struct list_head node;          // in host->devices
    u32 id, lun;
    u8 type;
    u8 level;                       // version of the standard
    bool removable;                 // the medium
    bool changed;                   // it has been changed, protected by host->lock
    bool emulated;
    int queue_depth;
    char vendor[9], model[17], rev[5];

    // Set by the driver of the device: turns a request into a command
    int (*prepare)(struct scsi_device* sdev, struct request* rq, struct scsi_cmnd* cmd);
};

struct scsi_driver {
    struct device_driver driver;
    bool (*match)(u8 type);
};

static inline struct scsi_device* to_scsi_device(struct device* dev) {
    return container_of(dev, struct scsi_device, dev);
}

static inline struct scsi_host* to_scsi_host(struct device* dev) {
    return container_of(dev, struct scsi_host, dev);
}

// Hosts ---------------------------------------------------------------------------------

// The controller keeps one reference, which it drops with put_device(&host->dev). Set
// what is needed of max_id, max_lun, max_sectors and scan_delay before adding it.
struct scsi_host* scsi_alloc_host(const struct scsi_host_ops* ops, void* priv);
int scsi_add_host(struct scsi_host* host, struct device* parent);
// Looks for devices in the background
void scsi_scan_host(struct scsi_host* host);
void scsi_scan(struct scsi_host* host);         // now
// Commands fail from the start, and transfer() is not called any more at the end
void scsi_remove_host(struct scsi_host* host);

// Copies the data of a command to or from a buffer, whichever its direction says
void scsi_copy_data(struct scsi_cmnd* cmd, void* buffer, u32 length);

// Devices -------------------------------------------------------------------------------

// A disk that only looks like a SCSI device in /sys, as ATA disks do on Linux
struct scsi_device* scsi_add_emulated(struct scsi_host* host, u32 id, cstr vendor, cstr model, cstr rev,
                                      int queue_depth);
void scsi_remove_device(struct scsi_device* sdev);

int scsi_register_driver(struct scsi_driver* driver);

// Commands ------------------------------------------------------------------------------

// Runs a command and repeats it if that can help. Returns 0, or an error: -ENOMEDIUM,
// -EIO, -ENODEV, -EBUSY if it is not ready, or -EREMOTEIO if the device does not know the
// command.
int scsi_execute(struct scsi_cmnd* cmd);
int scsi_command(struct scsi_device* sdev, const u8* cdb, u32 cdb_len, enum scsi_direction direction, void* buffer,
                 u32 length, u32 timeout, u32* transferred);
// The key, or -1 without sense data. The other two can be NULL.
int scsi_sense(const struct scsi_cmnd* cmd, u8* asc, u8* ascq);

int scsi_read_capacity(struct scsi_device* sdev, u64* blocks, u32* block_size);
// Whether there is a medium: 0, -ENOMEDIUM or another error. Sets sdev->changed.
int scsi_test_medium(struct scsi_device* sdev);
int scsi_start_stop(struct scsi_device* sdev, bool start, bool load_eject);
int scsi_lock_medium(struct scsi_device* sdev, bool lock);
int scsi_ioctl(struct scsi_device* sdev, u32 cmd, void* arg);   // -ENOTTY: not known

// Disks: /dev/sda and so on. The names are shared by all drivers.
int scsi_disk_get_index(void);
void scsi_disk_put_index(int index);
void scsi_disk_set_name(struct gendisk* disk, int index);

static inline u32 get_be32(const u8* p) {
    return (u32)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

static inline void put_be32(u8* p, u32 value) {
    p[0] = value >> 24;
    p[1] = value >> 16;
    p[2] = value >> 8;
    p[3] = value;
}

static inline u16 get_be16(const u8* p) {
    return p[0] << 8 | p[1];
}

static inline void put_be16(u8* p, u16 value) {
    p[0] = value >> 8;
    p[1] = value;
}

static inline u64 get_be64(const u8* p) {
    return (u64)get_be32(p) << 32 | get_be32(p + 4);
}

static inline void put_be64(u8* p, u64 value) {
    put_be32(p, value >> 32);
    put_be32(p + 4, value);
}

#endif // _SCSI_H

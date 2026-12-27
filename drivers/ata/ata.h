#ifndef _ATA_H
#define _ATA_H

#include <nucleus/block/blk_mq.h>
#include <nucleus/dev/device.h>
#include <nucleus/scsi/scsi.h>

// What the drivers for ATA controllers have in common

// Commands. "EXT" ones have addresses with 48 bits instead of 28, "FPDMA" ones can be
// queued in the disk.
#define ATA_CMD_READ_PIO           0x20
#define ATA_CMD_READ_PIO_EXT       0x24
#define ATA_CMD_READ_DMA_EXT       0x25
#define ATA_CMD_READ_MULTIPLE_EXT  0x29
#define ATA_CMD_WRITE_PIO          0x30
#define ATA_CMD_WRITE_PIO_EXT      0x34
#define ATA_CMD_WRITE_DMA_EXT      0x35
#define ATA_CMD_WRITE_MULTIPLE_EXT 0x39
#define ATA_CMD_READ_FPDMA         0x60
#define ATA_CMD_WRITE_FPDMA        0x61
#define ATA_CMD_READ_MULTIPLE      0xC4
#define ATA_CMD_WRITE_MULTIPLE     0xC5
#define ATA_CMD_SET_MULTIPLE       0xC6
#define ATA_CMD_READ_DMA           0xC8
#define ATA_CMD_WRITE_DMA          0xCA
#define ATA_CMD_FLUSH              0xE7
#define ATA_CMD_FLUSH_EXT          0xEA
#define ATA_CMD_STANDBY_NOW        0xE0
#define ATA_CMD_IDENTIFY           0xEC
// For ATAPI devices, which get SCSI commands in packets
#define ATA_CMD_DEVICE_RESET       0x08
#define ATA_CMD_PACKET             0xA0
#define ATA_CMD_IDENTIFY_PACKET    0xA1

#define ATAPI_FEATURE_DMA     1
#define ATAPI_FEATURE_TO_HOST 4         // for adapters that need to know the direction

#define ATA_STATUS_ERR  0x01
#define ATA_STATUS_DRQ  0x08        // wants to transfer data
#define ATA_STATUS_DF   0x20        // the device is broken
#define ATA_STATUS_DRDY 0x40
#define ATA_STATUS_BSY  0x80

#define ATA_ERROR_ABRT  0x04        // command refused
#define ATA_ERROR_IDNF  0x10        // no such sector
#define ATA_ERROR_UNC   0x40        // cannot be read
#define ATA_ERROR_ICRC  0x80        // damaged on the cable

#define ATA_DEVICE_LBA  0x40

#define ATA_ID_WORDS       256
#define ATA_MAX_SECTORS_28 256
#define ATA_MAX_SECTORS_48 2048
#define ATAPI_MAX_SECTORS  240
#define ATA_LIMIT_28       (1ULL << 28)

#define ATA_REQUEST_TIMEOUT (30 * TIMER_HZ)

struct ata_disk {
    int port;                       // as in "ata1"
    int number;                     // on this port
    u16 id[ATA_ID_WORDS];           // the answer to IDENTIFY
    bool lba48;
    struct gendisk* disk;           // NULL before ata_add_disk()
    struct scsi_device* sdev;
};

// ata_disk.c
int ata_new_port(void);             // the number for the next one
bool ata_is_disk(struct ata_disk* disk);    // says the identification, also sets lba48
bool ata_needs_ext(const struct ata_disk* disk, const struct request* rq);
// The device itself says that this sector is the problem
bool ata_error_is_final(u8 status, u8 error);
cstr ata_op_name(enum req_op op);
// Creates /dev/sdX. `mode` is for the log, `queuedata` for the queue. No request may
// have more pieces than max_segments, unless that is 0.
int ata_add_disk(struct ata_disk* disk, struct scsi_host* host, struct blk_mq_tag_set* set, void* queuedata, cstr mode,
                 u32 max_segments);
// The disk is gone, or shall be. Requests have to fail by themselves then.
void ata_remove_disk(struct ata_disk* disk);
// The length of packets, or 0 if the identification is not of an ATAPI device
u32 atapi_packet_length(const u16* id);

// ata_scsi.c: the SCSI host in /sys that a port appears as. `port` is the number in
// "ata1". Without a controller it is in /sys/devices. Returns NULL on errors.
struct scsi_host* ata_add_host(struct device* controller, int port, const struct scsi_host_ops* ops, void* priv);

#endif // _ATA_H

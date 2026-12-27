#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/mem/slab.h>
#include <nucleus/scsi/scsi.h>
#include <nucleus/usb/usb.h>

// Mass storage with the bulk-only transport. A SCSI command goes to the device in a
// wrapper, then the data are transferred, and at the end the device sends a status. The
// SCSI layer does the rest.

#define SUBCLASS_ATAPI  2           // CD drives
#define SUBCLASS_FLOPPY 5           // removable media
#define SUBCLASS_SCSI   6
#define PROTOCOL_BULK   0x50

#define REQUEST_RESET   0xFF
#define REQUEST_MAX_LUN 0xFE

#define COMMAND_SIGNATURE 0x43425355    // "USBC"
#define STATUS_SIGNATURE  0x53425355    // "USBS"
#define COMMAND_BYTES 31
#define STATUS_BYTES  13

#define STATUS_FAILED 1
#define STATUS_PHASE  2             // the device has lost track

#define CONTROL_TIMEOUT 5000        // ms
#define SCAN_DELAY      1000
#define SECTORS         240         // the most that is known to work with old devices
#define SECTORS_FAST    1024        // USB 3
#define ATAPI_CDB       12

struct command_wrapper {
    u32 signature;
    u32 tag;
    u32 length;
    u8 flags;                       // 0x80: from the device
    u8 lun;
    u8 cdb_len;
    u8 cdb[16];
    u8 unused;
};

_Static_assert(__builtin_offsetof(struct command_wrapper, unused) == COMMAND_BYTES, "bad wrapper layout");

struct status_wrapper {
    u32 signature;
    u32 tag;
    u32 residue;
    u8 status;
    u8 unused[3];
};

_Static_assert(__builtin_offsetof(struct status_wrapper, unused) == STATUS_BYTES, "bad status layout");

struct usb_storage {
    struct usb_device* dev;
    struct usb_interface* intf;
    struct scsi_host* host;
    u32 in, out;                    // pipes
    u8 subclass;
    u32 tag;
    struct command_wrapper* command;
    struct status_wrapper* status;
    // Data goes through here in one piece, as the memory of a request is in many, which may
    // not end where packets do
    void* buffer;
};

// Gets both sides back to where they expect a new command
static int recover(struct usb_storage* us) {
    u8 number = us->intf->cur_altsetting->desc.bInterfaceNumber;
    int result = usb_control_msg(us->dev, usb_sndctrlpipe(us->dev, 0), REQUEST_RESET,
                                 USB_TYPE_CLASS | USB_RECIP_INTERFACE, 0, number, NULL, 0, CONTROL_TIMEOUT);

    if (result >= 0)
        result = usb_clear_halt(us->dev, us->in);
    if (result >= 0)
        result = usb_clear_halt(us->dev, us->out);

    if (result < 0 && result != -ENODEV && !__atomic_load_n(&us->host->gone, __ATOMIC_SEQ_CST)) {
        pr_warn("usb-storage %s: does not answer, resetting it\n", us->intf->dev.name);
        result = usb_reset_device(us->dev);
    }

    return result == -ENODEV || result == -ESHUTDOWN ? -ENODEV : -EIO;
}

static int read_status(struct usb_storage* us, u32 timeout) {
    int length = 0, result = -EIO;

    for (int i = 0; i < 2; i++) {
        result = usb_bulk_msg(us->dev, us->in, us->status, STATUS_BYTES, &length, timeout);

        if (result == -EPIPE)
            usb_clear_halt(us->dev, us->in);
        else if (result || length)
            break;
    }

    if (result) return result;

    const struct status_wrapper* status = us->status;

    if (length < STATUS_BYTES || status->signature != STATUS_SIGNATURE || status->tag != us->tag ||
        status->status >= STATUS_PHASE) return -EPROTO;

    return 0;
}

static int storage_transfer(struct scsi_cmnd* cmd) {
    struct usb_storage* us = cmd->device->host->priv;
    struct command_wrapper* command = us->command;
    int moved = 0;

    if (cmd->length > us->host->max_sectors * SECTOR_SIZE) return -EINVAL;

    memset(command, 0, sizeof(*command));
    command->signature = COMMAND_SIGNATURE;
    command->tag = ++us->tag;
    command->length = cmd->length;
    command->flags = cmd->direction == SCSI_READ ? 0x80 : 0;
    command->lun = cmd->device->lun;
    command->cdb_len = us->subclass == SUBCLASS_SCSI || cmd->cdb_len > ATAPI_CDB ? cmd->cdb_len : ATAPI_CDB;
    memcpy(command->cdb, cmd->cdb, cmd->cdb_len);

    int result = usb_bulk_msg(us->dev, us->out, command, COMMAND_BYTES, NULL, cmd->timeout);
    if (result) return recover(us);

    if (cmd->length) {
        u32 pipe = cmd->direction == SCSI_WRITE ? us->out : us->in;

        if (cmd->direction == SCSI_WRITE)
            scsi_copy_data(cmd, us->buffer, cmd->length);

        result = usb_bulk_msg(us->dev, pipe, us->buffer, cmd->length, &moved, cmd->timeout);

        // It has no more data, but there is still a status
        if (result == -EPIPE)
            result = usb_clear_halt(us->dev, pipe);
        if (result < 0) return recover(us);
    }

    if (read_status(us, cmd->timeout)) return recover(us);

    u32 residue = us->status->residue;
    u32 valid = residue < cmd->length ? cmd->length - residue : 0;

    cmd->transferred = valid < (u32)moved ? valid : (u32)moved;
    cmd->status = us->status->status == STATUS_FAILED ? SAM_CHECK_CONDITION : SAM_GOOD;

    if (cmd->direction == SCSI_READ)
        scsi_copy_data(cmd, us->buffer, moved);

    return 0;
}

static const struct scsi_host_ops storage_ops = { .name = "usb-storage", .transfer = storage_transfer };

static u32 get_max_lun(struct usb_storage* us) {
    u8 number = us->intf->cur_altsetting->desc.bInterfaceNumber;
    u8* data = us->buffer;

    // Devices with only one may refuse the question
    int result = usb_control_msg(us->dev, usb_rcvctrlpipe(us->dev, 0), REQUEST_MAX_LUN,
                                 USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE, 0, number, data, 1,
                                 CONTROL_TIMEOUT);

    return result == 1 && data[0] < 16 ? data[0] : 0;
}

static void free_storage(struct usb_storage* us) {
    if (us->host)
        put_device(&us->host->dev);

    kfree(us->command);
    kfree(us->status);
    kfree(us->buffer);
    kfree(us);
}

static int storage_probe(struct usb_interface* intf, const struct usb_device_id* id) {
    struct usb_device* dev = interface_to_usbdev(intf);
    struct usb_endpoint_descriptor* in;
    struct usb_endpoint_descriptor* out;

    (void)id;

    if (usb_find_common_endpoints(intf->cur_altsetting, &in, &out, NULL, NULL)) return -ENODEV;

    struct usb_storage* us = kzalloc(sizeof(*us));
    if (!us) return -ENOMEM;

    u32 sectors = dev->speed >= USB_SPEED_SUPER ? SECTORS_FAST : SECTORS;

    us->dev = dev;
    us->intf = intf;
    us->in = usb_rcvbulkpipe(dev, usb_endpoint_num(in));
    us->out = usb_sndbulkpipe(dev, usb_endpoint_num(out));
    us->subclass = intf->cur_altsetting->desc.bInterfaceSubClass;
    us->command = kzalloc(sizeof(*us->command));
    us->status = kzalloc(sizeof(*us->status));
    us->buffer = kmalloc(sectors * SECTOR_SIZE);
    us->host = us->command && us->status && us->buffer ? scsi_alloc_host(&storage_ops, us) : NULL;

    if (!us->host) {
        free_storage(us);
        return -ENOMEM;
    }

    us->host->max_lun = get_max_lun(us);
    us->host->max_sectors = sectors;
    us->host->scan_delay = SCAN_DELAY;
    usb_set_intfdata(intf, us);

    int result = scsi_add_host(us->host, &intf->dev);

    if (result) {
        free_storage(us);
        return result;
    }

    scsi_scan_host(us->host);

    return 0;
}

static void storage_disconnect(struct usb_interface* intf) {
    struct usb_storage* us = usb_get_intfdata(intf);

    scsi_remove_host(us->host);
    free_storage(us);
}

// A command that is running fails if somebody resets the device, and is repeated
static int storage_reset(struct usb_interface* intf) {
    (void)intf;

    return 0;
}

static const struct usb_device_id storage_ids[] = {
    { USB_INTERFACE_INFO(USB_CLASS_MASS_STORAGE, SUBCLASS_SCSI, PROTOCOL_BULK) },
    { USB_INTERFACE_INFO(USB_CLASS_MASS_STORAGE, SUBCLASS_ATAPI, PROTOCOL_BULK) },
    { USB_INTERFACE_INFO(USB_CLASS_MASS_STORAGE, SUBCLASS_FLOPPY, PROTOCOL_BULK) },
    { 0 },
};

static struct usb_driver storage_driver = {
    .name = "usb-storage",
    .probe = storage_probe,
    .disconnect = storage_disconnect,
    .pre_reset = storage_reset,
    .post_reset = storage_reset,
    .id_table = storage_ids,
};

static int storage_init(void) {
    return usb_register(&storage_driver);
}

device_initcall(storage_init);

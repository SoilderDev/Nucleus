#include <nucleus/uaccess.h>
#include "internal.h"

// What programs can ask of every device

#define CDROMEJECT        0x5309
#define CDROMCLOSETRAY    0x5319
#define SCSI_IOCTL_GET_IDLUN      0x5382
#define SCSI_IOCTL_DOORLOCK       0x5380
#define SCSI_IOCTL_DOORUNLOCK     0x5381
#define SCSI_IOCTL_GET_BUS_NUMBER 0x5386

int scsi_ioctl(struct scsi_device* sdev, u32 cmd, void* arg) {
    switch (cmd) {
    case SCSI_IOCTL_GET_IDLUN: {
        u32 address[2] = { sdev->id | sdev->lun << 8 | (u32)sdev->host->number << 24, sdev->host->number + 1 };

        return copy_to_user(arg, address, sizeof(address)) ? -EFAULT : 0;
    }
    case SCSI_IOCTL_GET_BUS_NUMBER:
        return put_user(sdev->host->number, (int*)arg) ? -EFAULT : 0;
    }

    if (sdev->emulated) return -ENOTTY;

    switch (cmd) {
    case CDROMEJECT:
        return scsi_start_stop(sdev, false, true);
    case CDROMCLOSETRAY:
        return scsi_start_stop(sdev, true, true);
    case SCSI_IOCTL_DOORLOCK:
    case SCSI_IOCTL_DOORUNLOCK:
        return scsi_lock_medium(sdev, cmd == SCSI_IOCTL_DOORLOCK);
    default:
        return -ENOTTY;
    }
}

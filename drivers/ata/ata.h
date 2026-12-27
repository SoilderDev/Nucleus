#ifndef _ATA_H
#define _ATA_H

#include <nucleus/dev/device.h>

// ata_scsi.c: the devices in /sys that a disk belongs to. `port` is the number in
// "ata1". Without a controller they are in /sys/devices. Return NULL on errors.
struct device* ata_add_host(struct device* controller, int port);
struct device* ata_add_scsi_device(struct device* host, int port, int number, cstr model, cstr revision);

#endif // _ATA_H

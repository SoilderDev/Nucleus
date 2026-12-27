#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/mem/slab.h>
#include "ata.h"

// Linux shows ATA disks as SCSI disks, and programs such as lsblk look for them that
// way: CONTROLLER/ata1/host0/target0:0:0/0:0:0:0/block/sda

static void release_ata(struct device* dev) {
    kfree(dev);
}

struct scsi_host* ata_add_host(struct device* controller, int port, const struct scsi_host_ops* ops, void* priv) {
    struct device* ata = kzalloc(sizeof(*ata));
    struct scsi_host* host = scsi_alloc_host(ops, priv);

    if (ata && host) {
        snprintf(ata->name, sizeof(ata->name), "ata%d", port);
        ata->parent = controller;
        ata->release = release_ata;
        host->max_sectors = ATAPI_MAX_SECTORS;

        if (!device_register(ata)) {
            if (!scsi_add_host(host, ata)) return host;

            device_unregister(ata);
        } else {
            ata->parent = NULL;
            put_device(ata);
        }
    } else {
        kfree(ata);
    }

    if (host)
        put_device(&host->dev);

    return NULL;
}

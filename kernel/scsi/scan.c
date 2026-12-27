#include <nucleus/time/timer.h>
#include "internal.h"

// Finding devices

#define INQUIRY_LENGTH  36          // what all devices can answer
#define INQUIRY_TIMEOUT 10000

// Text is filled up with blanks
static void copy_text(char* out, const u8* text, int length) {
    memcpy(out, text, length);
    out[length] = '\0';

    for (int i = 0; i < length; i++) {
        if (out[i] < ' ' || out[i] > '~')
            out[i] = ' ';
    }

    while (length && out[length - 1] == ' ')
        out[--length] = '\0';
}

static struct scsi_device* find_device(struct scsi_host* host, u32 id, u32 lun) {
    struct scsi_device* sdev;

    list_for_each_entry(sdev, &host->devices, node) {
        if (sdev->id == id && sdev->lun == lun) return sdev;
    }

    return NULL;
}

static void probe_lun(struct scsi_host* host, u32 id, u32 lun) {
    static const u8 cdb[6] = { INQUIRY, 0, 0, 0, INQUIRY_LENGTH };
    struct scsi_device* sdev = scsi_alloc_device(host, id, lun);
    u8* data = kzalloc(INQUIRY_LENGTH);
    u32 length = 0;

    if (sdev && data && !scsi_command(sdev, cdb, sizeof(cdb), SCSI_READ, data, INQUIRY_LENGTH, INQUIRY_TIMEOUT,
                                      &length) && length >= 5 && data[0] != TYPE_NO_LUN && !(data[0] >> 5)) {
        sdev->type = data[0] & 0x1F;
        sdev->removable = data[1] & 0x80;
        // Counted from 1 in /sys, as version 1 had two variants
        sdev->level = (data[2] & 7) >= 2 || ((data[2] & 7) == 1 && (data[3] & 15) == 1) ? (data[2] & 7) + 1 :
                      data[2] & 7;
        copy_text(sdev->vendor, data + 8, 8);
        copy_text(sdev->model, data + 16, 16);
        copy_text(sdev->rev, data + 32, 4);
        pr_info("scsi %s: %s %s %s, type %d%s\n", sdev->dev.name, sdev->vendor, sdev->model, sdev->rev, sdev->type,
                sdev->removable ? ", removable" : "");
        scsi_publish_device(sdev);
    } else {
        kfree(sdev);
    }

    kfree(data);
}

void scsi_scan(struct scsi_host* host) {
    mutex_lock(&host->devices_lock);

    for (u32 id = 0; id <= host->max_id; id++) {
        for (u32 lun = 0; lun <= host->max_lun && !__atomic_load_n(&host->gone, __ATOMIC_SEQ_CST); lun++) {
            if (!find_device(host, id, lun))
                probe_lun(host, id, lun);
        }
    }

    mutex_unlock(&host->devices_lock);
}

static int scan_thread(void* arg) {
    struct scsi_host* host = arg;

    // In short steps, as it can be gone before that
    for (u32 waited = 0; waited < host->scan_delay && !__atomic_load_n(&host->gone, __ATOMIC_SEQ_CST); waited += 20)
        timer_sleep_ms(20);

    scsi_scan(host);
    complete(&host->scanned);

    return 0;
}

void scsi_scan_host(struct scsi_host* host) {
    host->scanning = true;

    if (kernel_thread(scan_thread, host, "scsi_scan", -1) >= 0) return;

    host->scanning = false;
    pr_err("scsi host%d: no memory to look for devices\n", host->number);
}

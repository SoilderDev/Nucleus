#ifndef _SCSI_INTERNAL_H
#define _SCSI_INTERNAL_H

#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>
#include <nucleus/scsi/scsi.h>

// hosts.c
struct scsi_device* scsi_alloc_device(struct scsi_host* host, u32 id, u32 lun);
int scsi_publish_device(struct scsi_device* sdev);      // with devices_lock

// scan.c
void scsi_scan(struct scsi_host* host);

// lib.c
extern const struct blk_mq_ops scsi_mq_ops;
int scsi_queue_thread(void* host);

#endif // _SCSI_INTERNAL_H

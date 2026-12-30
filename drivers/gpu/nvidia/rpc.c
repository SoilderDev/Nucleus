#include "nv.h"

#include <nucleus/mem/pmm.h>
#include <nucleus/string.h>
#include <nucleus/time/timer.h>

// Messages to the firmware and back. Each queue is a ring of pages, and a message has up to 16
// of them. Requests are answered in their order, with other messages in between.

#define SIGNATURE   0x43505256      // "VRPC"
#define HEADER_SIZE sizeof(GSP_MSG_QUEUE_ELEMENT)
#define MAX_PAGES   16
#define DOORBELL    0xC00

#define DEVICE    0xDE1D0000
#define SUBDEVICE 0x5D1D0000

#define NV_ERR_NOT_READY     0x55
#define NV_ERR_TIMEOUT_RETRY 0x66

static u8* entry(struct nv_queue* queue, u32 index) {
    return queue->entries + (usize)(index % queue->count) * PAGE_SIZE;
}

// Of all pages. With this in the header, it is 0.
static u32 checksum(const u8* data, usize size) {
    u64 sum = 0;

    for (usize i = 0; i < size; i += 8)
        sum ^= *(const u64*)(data + i);

    return (u32)(sum >> 32) ^ (u32)sum;
}

static int send(struct nv* nv, u32 function, const void* head, usize head_size, const void* data, usize size) {
    GSP_MSG_QUEUE_ELEMENT* message = nv->message;
    struct nv_queue* queue = &nv->cmdq;
    usize total = HEADER_SIZE + head_size + size;
    u32 pages = nv_align(total, PAGE_SIZE) / PAGE_SIZE, write = *queue->write;

    if (pages > MAX_PAGES) return -E2BIG;

    memset(message, 0, (usize)pages * PAGE_SIZE);
    message->seqNum = queue->sequence++;
    message->elemCount = pages;
    message->rpc.header_version = 0x03000000;
    message->rpc.signature = SIGNATURE;
    message->rpc.length = sizeof(message->rpc) + head_size + size;
    message->rpc.function = function;
    message->rpc.rpc_result = message->rpc.rpc_result_private = ~0U;
    memcpy((u8*)message + HEADER_SIZE, head, head_size);

    if (size)
        memcpy((u8*)message + HEADER_SIZE + head_size, data, size);

    message->checkSum = checksum((u8*)message, (usize)pages * PAGE_SIZE);

    for (u32 waited = 0; (*queue->read + queue->count - write - 1) % queue->count < pages; waited++) {
        if (waited == 2000) {
            nv_err(nv, "the firmware does not read its messages\n");
            return -ETIMEDOUT;
        }

        timer_sleep_ms(1);
    }

    for (u32 i = 0; i < pages; i++)
        memcpy(entry(queue, write + i), (u8*)message + (usize)i * PAGE_SIZE, PAGE_SIZE);

    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    *queue->write = (write + pages) % queue->count;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    nv_flcn_wr32(&nv->gsp, DOORBELL, 0);

    return 0;
}

int nv_rpc_send(struct nv* nv, u32 function, const void* data, usize size) {
    return send(nv, function, data, size, NULL, 0);
}

// Takes the next message, if there is one. Its header comes back, with the data behind it.
static rpc_message_header_v* receive(struct nv* nv) {
    struct nv_queue* queue = &nv->msgq;
    u32 read = *queue->read, used = (*queue->write + queue->count - read) % queue->count;

    if (!used) return NULL;

    __atomic_thread_fence(__ATOMIC_ACQUIRE);

    const GSP_MSG_QUEUE_ELEMENT* first = (const GSP_MSG_QUEUE_ELEMENT*)entry(queue, read);
    u32 length = first->rpc.length;
    usize total = HEADER_SIZE - sizeof(first->rpc) + (usize)length;
    u32 pages = nv_align(total, PAGE_SIZE) / PAGE_SIZE;

    // This cannot be a message, and it is not known where the next one is
    if (length < sizeof(first->rpc) || pages > MAX_PAGES || first->rpc.signature != SIGNATURE) {
        nv_err(nv, "a message is damaged (%x, %x)\n", length, first->rpc.signature);
        *queue->read = (read + used) % queue->count;
        return NULL;
    }

    if (used < pages) return NULL;

    for (u32 i = 0; i < pages; i++)
        memcpy((u8*)nv->message + (usize)i * PAGE_SIZE, entry(queue, read + i), PAGE_SIZE);

    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    *queue->read = (read + pages) % queue->count;
    nv->heard = true;

    return &((GSP_MSG_QUEUE_ELEMENT*)nv->message)->rpc;
}

// It also sends errors for small things, so they are only printed if it cannot start
static void keep_event(struct nv* nv, u32 function, const void* data, usize size) {
    struct nv_start_log* log = nv->start_log;

    if (!log) return;

    if (log->num_events < NV_MAX_EVENTS)
        log->events[log->num_events++] = function;

    // The end of the last part is missing if it is not used
    if (function == NV_VGPU_MSG_EVENT_GSP_POST_NOCAT_RECORD && log->num_records < NV_MAX_RECORDS)
        memcpy(&log->records[log->num_records++], data, size < sizeof(log->records[0]) ? size : sizeof(log->records[0]));
}

static void print_hex(struct nv* nv, u32 index, const u8* data, u32 size) {
    char line[2 * 32 + 1];

    for (u32 at = 0; at < size; at += 32) {
        for (u32 i = 0; i < 32 && at + i < size; i++)
            snprintf(line + 2 * i, 3, "%02x", data[at + i]);

        nv_info(nv, "record %u, %03x: %s\n", index, at, line);
    }
}

// Only NVIDIA knows what is in the data of a record, but parts of it can be recognized
void nv_rpc_print_start(struct nv* nv) {
    struct nv_start_log* log = nv->start_log;

    if (!log) return;

    for (u32 i = 0; i < log->num_events; i++)
        nv_info(nv, "message %u was %x\n", i, log->events[i]);

    for (u32 i = 0; i < log->num_records; i++) {
        NV2080CtrlNocatJournalInsertRecord* record = &log->records[i];
        u32 size = record->diagBufferLen;

        record->source[sizeof(record->source) - 1] = '\0';
        record->faultingEngine[sizeof(record->faultingEngine) - 1] = '\0';
        nv_err(nv, "the firmware says: type %u, code %llx, \"%s\" \"%s\", bugcheck %x, subsystem %x\n", record->recType,
               record->errorCode, record->source, record->faultingEngine, record->bugcheck, record->subsystem);
        nv_info(nv, "record %u: flags %x, time %llu, reason %x, %u bytes\n", i, record->flags, record->timestamp,
                record->tdrReason, size);
        print_hex(nv, i, record->diagBuffer, size < sizeof(record->diagBuffer) ? size : sizeof(record->diagBuffer));
    }
}

static int handle_event(struct nv* nv, rpc_message_header_v* rpc) {
    void* data = rpc + 1;
    usize size = rpc->length - sizeof(*rpc);

    keep_event(nv, rpc->function, data, size);

    if (rpc->function == NV_VGPU_MSG_EVENT_GSP_RUN_CPU_SEQUENCER)
        return nv_gsp_sequencer(nv, data, size);

    if (rpc->function == NV_VGPU_MSG_EVENT_POST_EVENT)
        nv->monitors_changed = true;

    if (rpc->function == NV_VGPU_MSG_EVENT_RC_TRIGGERED && size >= sizeof(rpc_rc_triggered_v17_02)) {
        const rpc_rc_triggered_v17_02* error = data;

        nv_err(nv, "channel %u has failed: error %u, memory at 0x%x%08x\n", error->chid, error->exceptType,
               error->mmuFaultAddrHi, error->mmuFaultAddrLo);
        nv_chan_failed(nv, error->chid);
    }

    if (rpc->function == NV_VGPU_MSG_EVENT_OS_ERROR_LOG && size >= sizeof(rpc_os_error_log_v17_00)) {
        rpc_os_error_log_v17_00* log = data;

        log->errString[sizeof(log->errString) - 1] = '\0';
        nv_err(nv, "the firmware says: Xid %u %s\n", log->exceptType, log->errString);
    }

    return 0;
}

static int wait_for(struct nv* nv, u32 function, void* answer, usize size, u32 ms) {
    u64 end = ktime_get_ns() + (u64)ms * 1000000;

    for (u32 i = 0;; i++) {
        bool late = ktime_get_ns() > end;
        rpc_message_header_v* rpc = receive(nv);

        if (!rpc) {
            if (late || !function) break;

            if (i < 200)
                udelay(5);
            else
                timer_sleep_ms(1);

            continue;
        }

        i = 0;

        if (rpc->function != function) {
            int error = handle_event(nv, rpc);

            if (error) return error;

            continue;
        }

        if (rpc->rpc_result) {
            nv_err(nv, "request 0x%x has failed: 0x%x\n", function, rpc->rpc_result);
            return -EIO;
        }

        usize length = rpc->length - sizeof(*rpc);

        if (length < size) {
            nv_err(nv, "the answer to request 0x%x is too short: %zu, not %zu\n", function, length, size);
            return -EIO;
        }

        if (size)
            memcpy(answer, rpc + 1, size);

        return 0;
    }

    if (!function) return 0;

    nv_err(nv, "there is no answer to request 0x%x\n", function);

    return -ETIMEDOUT;
}

int nv_rpc_wait(struct nv* nv, u32 function, void* answer, usize size, u32 ms) {
    mutex_lock(&nv->lock);

    int error = wait_for(nv, function, answer, size, ms);

    mutex_unlock(&nv->lock);

    return error;
}

static int call(struct nv* nv, u32 function, void* head, usize head_size, void* data, usize size) {
    if (!nv->running) return -EIO;

    int error = send(nv, function, head, head_size, data, size);

    // Training a link can take a few seconds. The data comes back only if there was no error.
    if (!error)
        error = wait_for(nv, function, head, head_size, 10000);
    // It is not known any more which answer belongs to which request
    if (error == -ETIMEDOUT)
        nv->running = false;

    return error;
}

int nv_rpc_call(struct nv* nv, u32 function, void* data, usize size) {
    mutex_lock(&nv->lock);

    int error = call(nv, function, data, size, NULL, 0);

    mutex_unlock(&nv->lock);

    return error;
}

bool nv_rpc_unload(struct nv* nv) {
    rpc_unloading_guest_driver_v1F_07 rpc = { 0 };

    if (!nv->running && !nv->heard) return false;

    mutex_lock(&nv->lock);

    int error = send(nv, NV_VGPU_MSG_FUNCTION_UNLOADING_GUEST_DRIVER, &rpc, sizeof(rpc), NULL, 0);

    if (!error)
        error = wait_for(nv, NV_VGPU_MSG_FUNCTION_UNLOADING_GUEST_DRIVER, NULL, 0, nv->running ? 10000 : 2000);

    nv->running = nv->heard = false;
    mutex_unlock(&nv->lock);

    return !error;
}

static int to_errno(u32 status) {
    return !status ? 0 : status == NV_ERR_NOT_READY || status == NV_ERR_TIMEOUT_RETRY ? -EAGAIN : -EIO;
}

int nv_rm_alloc(struct nv* nv, u32 client, u32 parent, u32 handle, u32 class, const void* params, usize size) {
    rpc_gsp_rm_alloc_v03_00 rpc = {
        .hClient = client, .hParent = parent, .hObject = handle, .hClass = class, .paramsSize = size,
    };

    mutex_lock(&nv->lock);

    int error = call(nv, NV_VGPU_MSG_FUNCTION_GSP_RM_ALLOC, &rpc, sizeof(rpc), (void*)params, size);

    mutex_unlock(&nv->lock);

    if (!error && rpc.status)
        nv_err(nv, "an object of class %x cannot be made: %x\n", class, rpc.status);

    return error ? error : to_errno(rpc.status);
}

void nv_rm_free(struct nv* nv, u32 client, u32 handle) {
    rpc_free_v03_00 rpc = { .params = { .hRoot = client, .hObjectOld = handle } };

    nv_rpc_call(nv, NV_VGPU_MSG_FUNCTION_FREE, &rpc, sizeof(rpc));
}

int nv_rm_make_client(struct nv* nv, u32 client) {
    NV0000_ALLOC_PARAMETERS root = { .hClient = client, .processID = ~0U };
    NV0080_ALLOC_PARAMETERS device = { .hClientShare = client };
    NV2080_ALLOC_PARAMETERS subdevice = { 0 };
    int error = nv_rm_alloc(nv, client, client, client, NV01_ROOT, &root, sizeof(root));

    if (!error)
        error = nv_rm_alloc(nv, client, client, DEVICE, NV01_DEVICE_0, &device, sizeof(device));
    if (!error)
        error = nv_rm_alloc(nv, client, DEVICE, SUBDEVICE, NV20_SUBDEVICE_0, &subdevice, sizeof(subdevice));

    return error;
}

int nv_rm_try_control(struct nv* nv, u32 client, u32 object, u32 command, void* params, usize size, u32* status) {
    rpc_gsp_rm_control_v03_00 rpc = { .hClient = client, .hObject = object, .cmd = command, .paramsSize = size };

    mutex_lock(&nv->lock);

    int error = call(nv, NV_VGPU_MSG_FUNCTION_GSP_RM_CONTROL, &rpc, sizeof(rpc), params, size);

    if (!error) {
        const rpc_message_header_v* answer = &((GSP_MSG_QUEUE_ELEMENT*)nv->message)->rpc;

        // It is still in the buffer
        if (answer->length >= sizeof(*answer) + sizeof(rpc) + size)
            memcpy(params, (const u8*)(answer + 1) + sizeof(rpc), size);
        else if (!rpc.status)
            error = -EIO;
    }

    mutex_unlock(&nv->lock);
    *status = error ? 0 : rpc.status;

    return error ? error : to_errno(rpc.status);
}

int nv_rm_control(struct nv* nv, u32 client, u32 object, u32 command, void* params, usize size) {
    u32 status;
    int error = nv_rm_try_control(nv, client, object, command, params, size, &status);

    if (error == -EIO && status)
        nv_err(nv, "command %x has failed: %x\n", command, status);

    return error;
}

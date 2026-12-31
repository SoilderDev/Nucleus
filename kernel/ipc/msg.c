#include <nucleus/fs/seq_file.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/syscall.h>
#include "internal.h"

// Queues of messages, each with a type

#define MSG_NOERROR 010000
#define MSG_EXCEPT  020000
#define MSG_COPY    040000

#define MSG_STAT     11
#define MSG_INFO     12
#define MSG_STAT_ANY 13

struct message {
    struct list_head node;
    i64 type;
    usize size;
    u8 text[];
};

struct msg_queue {
    struct ipc_object object;       // first
    struct list_head messages;
    u64 bytes, count, max_bytes;
    i64 stime, rtime;
    pid_t lspid, lrpid;
};

struct msqid64_ds {
    struct ipc64_perm perm;
    i64 stime, rtime, ctime;
    u64 cbytes, qnum, qbytes;
    pid_t lspid, lrpid;
    u64 unused[2];
};

struct msginfo {
    int msgpool, msgmap, msgmax, msgmnb, msgmni, msgssz, msgtql;
    u16 msgseg;
};

// Of the type in front of a message in the program
#define LONG_SIZE (in_ia32_syscall() ? sizeof(u32) : sizeof(u64))

static void free_queue(struct ipc_object* object) {
    struct msg_queue* q = (struct msg_queue*)object;

    while (!list_empty(&q->messages)) {
        struct message* m = list_entry(q->messages.next, struct message, node);

        list_del(&m->node);
        kvfree(m);
    }

    kfree(q);
}

SYSCALL_DEFINE2(msgget, int, key, int, flags) {
    int result;

    mutex_lock(&ipc_mutex);

    struct ipc_object* object = ipc_find_key(IPC_MSG, key);

    if (!object && key && !(flags & IPC_CREAT)) {
        result = -ENOENT;
    } else if (!object) {
        struct msg_queue* q = kzalloc(sizeof(*q));

        result = -ENOMEM;

        if (q) {
            q->object.free = free_queue;
            q->max_bytes = MSGMNB;
            INIT_LIST_HEAD(&q->messages);
            result = ipc_add(&q->object, IPC_MSG, key, flags, MSGMNI);
        }

        if (result < 0)
            kfree(q);
    } else if ((flags & IPC_CREAT) && (flags & IPC_EXCL)) {
        result = -EEXIST;
    } else {
        result = ipc_allowed(object, flags & 0777) ? object->id : -EACCES;
    }

    mutex_unlock(&ipc_mutex);

    return result;
}

SYSCALL_DEFINE4(msgsnd, int, id, const void*, buf, u64, size, int, flags) {
    i64 type;
    int error;

    if (size > MSGMAX || id < 0) return -EINVAL;
    if (get_user_longs(&type, buf, 1)) return -EFAULT;
    if (type < 1) return -EINVAL;

    struct message* m = kvmalloc(sizeof(*m) + size);
    if (!m) return -ENOMEM;

    INIT_LIST_HEAD(&m->node);
    m->type = type;
    m->size = size;

    if (copy_from_user(m->text, (const u8*)buf + LONG_SIZE, size)) {
        kvfree(m);
        return -EFAULT;
    }

    mutex_lock(&ipc_mutex);

    struct msg_queue* q = (struct msg_queue*)ipc_get(IPC_MSG, id, false, 0222, &error);

    while (q) {
        if (q->bytes + size <= q->max_bytes && q->count < q->max_bytes) {
            list_add_tail(&m->node, &q->messages);
            q->bytes += size;
            q->count++;
            q->lspid = current->tgid;
            q->stime = ipc_now();
            ipc_changed(&q->object);
            m = NULL;
            break;
        }

        error = flags & IPC_NOWAIT ? -EAGAIN : ipc_wait(&q->object, 0);

        if (!(flags & IPC_NOWAIT)) {
            bool removed = q->object.removed;

            ipc_put(&q->object);

            if (removed)
                error = -EIDRM;
        }

        if (error) break;
    }

    mutex_unlock(&ipc_mutex);
    kvfree(m);

    return error;
}

// The one that is wanted, or NULL
static struct message* find_message(struct msg_queue* q, i64 type, int flags) {
    struct message* found = NULL;
    struct message* m;
    i64 index = 0;

    list_for_each_entry(m, &q->messages, node) {
        if (flags & MSG_COPY) {
            if (index++ == type) return m;
        } else if (type >= 0) {
            if (!type || (m->type == type) != !!(flags & MSG_EXCEPT)) return m;
        } else if (m->type <= -type && (!found || m->type < found->type)) {
            found = m;
        }
    }

    return found;
}

SYSCALL_DEFINE5(msgrcv, int, id, void*, buf, u64, size, i64, type, int, flags) {
    struct message* m = NULL;
    int error;

    if (id < 0 || (i64)size < 0) return -EINVAL;
    if ((flags & MSG_COPY) && ((flags & MSG_EXCEPT) || !(flags & IPC_NOWAIT))) return -EINVAL;

    mutex_lock(&ipc_mutex);

    struct msg_queue* q = (struct msg_queue*)ipc_get(IPC_MSG, id, false, 0444, &error);

    while (q) {
        m = find_message(q, type, flags);

        if (m && m->size > size && !(flags & MSG_NOERROR)) {
            m = NULL;
            error = -E2BIG;
            break;
        }

        if (m && (flags & MSG_COPY)) {
            struct message* copy = kvmalloc(sizeof(*copy) + m->size);

            if (copy)
                memcpy(copy, m, sizeof(*copy) + m->size);

            m = copy;
            error = copy ? 0 : -ENOMEM;
            break;
        }

        if (m) {
            list_del(&m->node);
            q->bytes -= m->size;
            q->count--;
            q->lrpid = current->tgid;
            q->rtime = ipc_now();
            ipc_changed(&q->object);
            break;
        }

        error = flags & IPC_NOWAIT ? -ENOMSG : ipc_wait(&q->object, 0);

        if (!(flags & IPC_NOWAIT)) {
            bool removed = q->object.removed;

            ipc_put(&q->object);

            if (removed)
                error = -EIDRM;
        }

        if (error) break;
    }

    mutex_unlock(&ipc_mutex);

    if (error) return error;

    if (size > m->size)
        size = m->size;

    bool failed = put_user_words(buf, &m->type, 1) || copy_to_user((u8*)buf + LONG_SIZE, m->text, size);

    kvfree(m);

    return failed ? -EFAULT : (i64)size;
}

static void fill_status(const struct msg_queue* q, struct msqid64_ds* out) {
    *out = (struct msqid64_ds) {
        .stime = q->stime, .rtime = q->rtime, .ctime = q->object.ctime, .cbytes = q->bytes, .qnum = q->count,
        .qbytes = q->max_bytes, .lspid = pid_vnr(q->lspid), .lrpid = pid_vnr(q->lrpid),
    };
    ipc_fill_perm(&q->object, &out->perm);
}

static int info(int cmd, void* buf) {
    struct ipc_namespace* ns = current->nsproxy->ipc_ns;
    struct msg_queue* q;
    struct msginfo info = {
        .msgpool = MSGMNI * MSGMNB / 1024, .msgmap = MSGMNB, .msgmax = MSGMAX, .msgmnb = MSGMNB, .msgmni = MSGMNI, .msgssz = 16,
        .msgtql = MSGMNB, .msgseg = 0xFFFF,
    };

    mutex_lock(&ipc_mutex);

    int max = ipc_max_index(IPC_MSG);

    if (cmd == MSG_INFO) {
        info.msgpool = ns->count[IPC_MSG];
        info.msgmap = info.msgtql = 0;

        list_for_each_entry(q, &ns->objects[IPC_MSG], object.node) {
            info.msgmap += q->count;
            info.msgtql += q->bytes;
        }
    }

    mutex_unlock(&ipc_mutex);

    return copy_to_user(buf, &info, sizeof(info)) ? -EFAULT : max;
}

SYSCALL_DEFINE3(msgctl, int, id, int, cmd, void*, buf) {
    struct msqid64_ds data;
    bool stat = false;
    int error;

    cmd &= ~IPC_64;

    switch (cmd) {
    case IPC_INFO: case MSG_INFO:
        return info(cmd, buf);
    case IPC_STAT: case MSG_STAT: case MSG_STAT_ANY:
        stat = true;
        break;
    case IPC_SET:
        if (copy_from_user(&data, buf, sizeof(data))) return -EFAULT;
        break;
    case IPC_RMID:
        break;
    default:
        return -EINVAL;
    }

    mutex_lock(&ipc_mutex);

    struct msg_queue* q = (struct msg_queue*)ipc_get(IPC_MSG, id, cmd == MSG_STAT || cmd == MSG_STAT_ANY,
                                                     stat && cmd != MSG_STAT_ANY ? 0444 : 0, &error);
    int result = error;

    if (q && stat) {
        fill_status(q, &data);
        result = cmd == IPC_STAT ? 0 : q->object.id;
    } else if (q && !ipc_owner(&q->object)) {
        result = -EPERM;
    } else if (q && cmd == IPC_SET) {
        if (data.qbytes > MSGMNB && !ns_capable(current->nsproxy->ipc_ns->user_ns, CAP_SYS_RESOURCE)) {
            result = -EPERM;
        } else {
            result = ipc_set_perm(&q->object, &data.perm);

            if (!result)
                q->max_bytes = data.qbytes;

            ipc_changed(&q->object);
        }
    } else if (q) {
        ipc_remove(current->nsproxy->ipc_ns, &q->object);
    }

    mutex_unlock(&ipc_mutex);

    if (result >= 0 && stat && copy_to_user(buf, &data, sizeof(data))) return -EFAULT;

    return result;
}

// /proc/sysvipc/msg
void msg_seq_show(struct seq_file* m) {
    struct msg_queue* q;

    seq_puts(m, "       key      msqid perms      cbytes       qnum lspid lrpid   uid   gid  cuid  cgid      stime      rtime      "
                "ctime\n");
    mutex_lock(&ipc_mutex);

    list_for_each_entry(q, &current->nsproxy->ipc_ns->objects[IPC_MSG], object.node) {
        struct msqid64_ds d;

        fill_status(q, &d);
        seq_printf(m, "%10d %10d  %4o  %10llu %10llu %5u %5u %5u %5u %5u %5u %10lld %10lld %10lld\n", d.perm.key, q->object.id,
                   d.perm.mode, d.cbytes, d.qnum, d.lspid, d.lrpid, d.perm.uid, d.perm.gid, d.perm.cuid, d.perm.cgid, d.stime,
                   d.rtime, d.ctime);
    }

    mutex_unlock(&ipc_mutex);
}

#include <nucleus/fs/seq_file.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/syscall.h>
#include <nucleus/time/timer.h>
#include "internal.h"

// Sets of semaphores, on which several operations happen at once or not at all

#define SEM_UNDO 0x1000
#define SEMVMX   32767

#define GETPID       11
#define GETVAL       12
#define GETALL       13
#define GETNCNT      14
#define GETZCNT      15
#define SETVAL       16
#define SETALL       17
#define SEM_STAT     18
#define SEM_INFO     19
#define SEM_STAT_ANY 20

struct semaphore {
    int value;
    pid_t pid;                      // that has changed it last
    u32 ncnt, zcnt;                 // tasks that wait for it to grow, or to be 0
};

struct sem_set {
    struct ipc_object object;       // first
    struct list_head undos;
    i64 otime;
    u32 count;
    struct semaphore sems[];
};

// What to add when the task ends, for one set
struct sem_undo {
    struct list_head of_task, of_set;
    struct sem_set* set;
    i16 adjust[];
};

struct sem_undo_list {
    u32 refs;                       // tasks that share it, atomic
    struct list_head undos;
};

struct sembuf {
    u16 num;
    i16 op;
    i16 flags;
};

struct semid64_ds {
    struct ipc64_perm perm;
    i64 otime;
    u64 unused1;
    i64 ctime;
    u64 unused2, nsems, unused3, unused4;
};

struct seminfo {
    int semmap, semmni, semmns, semmnu, semmsl, semopm, semume, semusz, semvmx, semaem;
};

static void free_undo(struct sem_undo* undo) {
    list_del(&undo->of_task);
    list_del(&undo->of_set);
    kvfree(undo);
}

static void free_set(struct ipc_object* object) {
    struct sem_set* set = (struct sem_set*)object;

    while (!list_empty(&set->undos))
        free_undo(list_entry(set->undos.next, struct sem_undo, of_set));

    kvfree(set);
}

SYSCALL_DEFINE3(semget, int, key, int, count, int, flags) {
    int result;

    if (count < 0 || count > SEMMSL) return -EINVAL;

    mutex_lock(&ipc_mutex);

    struct ipc_object* object = ipc_find_key(IPC_SEM, key);

    if (!object && key && !(flags & IPC_CREAT)) {
        result = -ENOENT;
    } else if (!object) {
        usize size = sizeof(struct sem_set) + count * sizeof(struct semaphore);
        struct sem_set* set = count ? kvmalloc(size) : NULL;

        result = count ? -ENOMEM : -EINVAL;

        if (set) {
            memset(set, 0, size);
            set->count = count;
            set->object.free = free_set;
            INIT_LIST_HEAD(&set->undos);
            result = ipc_add(&set->object, IPC_SEM, key, flags, SEMMNI);
        }

        if (result < 0)
            kvfree(set);
    } else if ((flags & IPC_CREAT) && (flags & IPC_EXCL)) {
        result = -EEXIST;
    } else if ((u32)count > ((struct sem_set*)object)->count) {
        result = -EINVAL;
    } else {
        result = ipc_allowed(object, flags & 0777) ? object->id : -EACCES;
    }

    mutex_unlock(&ipc_mutex);

    return result;
}

// Operations

struct sem_undo_list* share_sem_undo(void) {
    struct sem_undo_list* list = current->sem_undo;

    if (!list) {
        list = kzalloc(sizeof(*list));
        if (!list) return NULL;

        list->refs = 1;
        INIT_LIST_HEAD(&list->undos);
        current->sem_undo = list;
    }

    __atomic_add_fetch(&list->refs, 1, __ATOMIC_RELAXED);

    return list;
}

static struct sem_undo* find_undo(struct sem_set* set) {
    struct sem_undo* undo;

    if (!current->sem_undo) {
        // Only to create it
        if (!share_sem_undo()) return NULL;

        __atomic_sub_fetch(&current->sem_undo->refs, 1, __ATOMIC_RELAXED);
    }

    list_for_each_entry(undo, &current->sem_undo->undos, of_task) {
        if (undo->set == set) return undo;
    }

    usize size = sizeof(*undo) + set->count * sizeof(i16);

    undo = kvmalloc(size);
    if (!undo) return NULL;

    memset(undo, 0, size);
    undo->set = set;
    list_add(&undo->of_task, &current->sem_undo->undos);
    list_add(&undo->of_set, &set->undos);

    return undo;
}

// Does all of them, or none. Returns 1 if it has to wait for the one in `blocker`.
static int try_ops(struct sem_set* set, const struct sembuf* ops, u32 count, struct sem_undo* undo,
                   const struct sembuf** blocker) {
    int error = 0;
    u32 done;

    for (done = 0; done < count && !error; done++) {
        const struct sembuf* op = &ops[done];
        struct semaphore* sem = &set->sems[op->num];

        *blocker = op;

        if (op->op ? sem->value + op->op < 0 : sem->value)
            error = op->flags & IPC_NOWAIT ? -EAGAIN : 1;
        else if (sem->value + op->op > SEMVMX)
            error = -ERANGE;
        else if ((op->flags & SEM_UNDO) && (undo->adjust[op->num] - op->op < -SEMVMX - 1 ||
                                            undo->adjust[op->num] - op->op > SEMVMX))
            error = -ERANGE;

        if (error) break;

        sem->value += op->op;

        if (op->flags & SEM_UNDO)
            undo->adjust[op->num] -= op->op;
    }

    if (!error) {
        for (u32 i = 0; i < count; i++)
            set->sems[ops[i].num].pid = current->tgid;

        set->otime = ipc_now();

        return 0;
    }

    while (done--) {
        set->sems[ops[done].num].value -= ops[done].op;

        if (ops[done].flags & SEM_UNDO)
            undo->adjust[ops[done].num] += ops[done].op;
    }

    return error;
}

static int do_semop(int id, const struct sembuf* user_ops, u32 count, u64 deadline) {
    struct sembuf fast[16];
    struct sembuf* ops = fast;
    bool changes = false;
    bool undoes = false;
    int error;

    if (!count || id < 0) return -EINVAL;
    if (count > SEMOPM) return -E2BIG;
    if (count > sizeof(fast) / sizeof(fast[0]) && !(ops = kmalloc(count * sizeof(*ops)))) return -ENOMEM;

    if (copy_from_user(ops, user_ops, count * sizeof(*ops))) {
        error = -EFAULT;
        goto out;
    }

    u32 max = 0;

    for (u32 i = 0; i < count; i++) {
        changes |= ops[i].op != 0;
        undoes |= ops[i].flags & SEM_UNDO;
        max = ops[i].num > max ? ops[i].num : max;
    }

    mutex_lock(&ipc_mutex);

    struct sem_set* set = (struct sem_set*)ipc_get(IPC_SEM, id, false, changes ? 0222 : 0444, &error);

    if (set && max >= set->count) {
        error = -EFBIG;
        set = NULL;
    }

    while (set) {
        const struct sembuf* blocker;
        struct sem_undo* undo = undoes ? find_undo(set) : NULL;

        error = undoes && !undo ? -ENOMEM : try_ops(set, ops, count, undo, &blocker);

        if (!error && changes)
            ipc_changed(&set->object);
        if (error <= 0) break;

        u32* waiting = blocker->op ? &set->sems[blocker->num].ncnt : &set->sems[blocker->num].zcnt;

        ++*waiting;
        error = ipc_wait(&set->object, deadline);
        --*waiting;

        bool removed = set->object.removed;

        ipc_put(&set->object);

        if (removed)
            error = -EIDRM;
        if (error) break;
    }

    mutex_unlock(&ipc_mutex);

out:
    if (ops != fast)
        kfree(ops);

    return error;
}

SYSCALL_DEFINE3(semop, int, id, const struct sembuf*, ops, u64, count) {
    return do_semop(id, ops, count > SEMOPM ? SEMOPM + 1 : count, 0);
}

SYSCALL_DEFINE4(semtimedop, int, id, const struct sembuf*, ops, u64, count, const struct timespec*, timeout) {
    struct timespec time;
    u64 deadline = 0;

    if (timeout) {
        if (copy_from_user(&time, timeout, sizeof(time))) return -EFAULT;
        if (time.tv_sec < 0 || time.tv_nsec < 0 || time.tv_nsec >= 1000000000) return -EINVAL;

        if (time.tv_sec > 1000000000)
            time.tv_sec = 1000000000;

        deadline = timer_ticks() + ns_to_ticks((u64)time.tv_sec * 1000000000 + time.tv_nsec);
        deadline += !deadline;
    }

    return do_semop(id, ops, count > SEMOPM ? SEMOPM + 1 : count, deadline);
}

void exit_sem(struct task_struct* task) {
    struct sem_undo_list* list = task->sem_undo;

    task->sem_undo = NULL;

    if (!list || __atomic_sub_fetch(&list->refs, 1, __ATOMIC_ACQ_REL)) return;

    mutex_lock(&ipc_mutex);

    while (!list_empty(&list->undos)) {
        struct sem_undo* undo = list_entry(list->undos.next, struct sem_undo, of_task);
        struct sem_set* set = undo->set;

        for (u32 i = 0; i < set->count; i++) {
            if (!undo->adjust[i]) continue;

            int value = set->sems[i].value + undo->adjust[i];

            set->sems[i].value = value < 0 ? 0 : value > SEMVMX ? SEMVMX : value;
            set->sems[i].pid = task->tgid;
        }

        set->otime = ipc_now();
        free_undo(undo);
        ipc_changed(&set->object);
    }

    mutex_unlock(&ipc_mutex);
    kfree(list);
}

// Control

static void clear_undo(struct sem_set* set, u32 first, u32 count) {
    struct sem_undo* undo;

    list_for_each_entry(undo, &set->undos, of_set)
        memset(&undo->adjust[first], 0, count * sizeof(i16));
}

static int get_or_set_all(int id, int cmd, u16* user) {
    u16* values = kvmalloc(SEMMSL * sizeof(u16));
    int error;

    if (!values) return -ENOMEM;

    mutex_lock(&ipc_mutex);

    struct sem_set* set = (struct sem_set*)ipc_get(IPC_SEM, id, false, cmd == GETALL ? 0444 : 0222, &error);
    usize size = set ? set->count * sizeof(u16) : 0;

    for (u32 i = 0; set && cmd == GETALL && i < set->count; i++)
        values[i] = set->sems[i].value;

    mutex_unlock(&ipc_mutex);

    if (!error && (cmd == GETALL ? copy_to_user(user, values, size) : copy_from_user(values, user, size)))
        error = -EFAULT;

    for (u32 i = 0; !error && cmd == SETALL && i < size / sizeof(u16); i++) {
        if (values[i] > SEMVMX)
            error = -ERANGE;
    }

    if (!error && cmd == SETALL) {
        mutex_lock(&ipc_mutex);
        set = (struct sem_set*)ipc_get(IPC_SEM, id, false, 0222, &error);

        for (u32 i = 0; set && i < set->count; i++) {
            set->sems[i].value = values[i];
            set->sems[i].pid = current->tgid;
        }

        if (set) {
            clear_undo(set, 0, set->count);
            set->object.ctime = ipc_now();
            ipc_changed(&set->object);
        }

        mutex_unlock(&ipc_mutex);
    }

    kvfree(values);

    return error;
}

static int one(struct sem_set* set, u32 num, int cmd, int value) {
    if (num >= set->count) return -EINVAL;

    struct semaphore* sem = &set->sems[num];

    switch (cmd) {
    case GETVAL:  return sem->value;
    case GETPID:  return pid_vnr(sem->pid);
    case GETNCNT: return sem->ncnt;
    case GETZCNT: return sem->zcnt;
    }

    if (value < 0 || value > SEMVMX) return -ERANGE;

    sem->value = value;
    sem->pid = current->tgid;
    clear_undo(set, num, 1);
    set->object.ctime = ipc_now();
    ipc_changed(&set->object);

    return 0;
}

static void fill_status(const struct sem_set* set, struct semid64_ds* out) {
    *out = (struct semid64_ds) { .otime = set->otime, .ctime = set->object.ctime, .nsems = set->count };
    ipc_fill_perm(&set->object, &out->perm);
}

static int info(int cmd, void* buf) {
    struct ipc_namespace* ns = current->nsproxy->ipc_ns;
    struct sem_set* set;
    struct seminfo info = {
        .semmni = SEMMNI, .semmns = SEMMNI * SEMMSL, .semmsl = SEMMSL, .semopm = SEMOPM, .semvmx = SEMVMX,
        .semmnu = SEMMNI * SEMMSL, .semmap = SEMMNI * SEMMSL, .semume = SEMOPM, .semusz = 20, .semaem = SEMVMX,
    };

    mutex_lock(&ipc_mutex);

    int max = ipc_max_index(IPC_SEM);

    if (cmd == SEM_INFO) {
        info.semusz = ns->count[IPC_SEM];
        info.semaem = 0;

        list_for_each_entry(set, &ns->objects[IPC_SEM], object.node)
            info.semaem += set->count;
    }

    mutex_unlock(&ipc_mutex);

    return copy_to_user(buf, &info, sizeof(info)) ? -EFAULT : max;
}

SYSCALL_DEFINE4(semctl, int, id, int, num, int, cmd, u64, arg) {
    struct semid64_ds data;
    u32 access = 0;
    int error;

    cmd &= ~IPC_64;

    switch (cmd) {
    case IPC_INFO: case SEM_INFO:
        return info(cmd, (void*)arg);
    case GETALL: case SETALL:
        return get_or_set_all(id, cmd, (u16*)arg);
    case IPC_SET:
        if (copy_from_user(&data, (void*)arg, sizeof(data))) return -EFAULT;
        break;
    case IPC_STAT: case SEM_STAT: case GETVAL: case GETPID: case GETNCNT: case GETZCNT:
        access = 0444;
        break;
    case SETVAL:
        access = 0222;
        break;
    case IPC_RMID: case SEM_STAT_ANY:
        break;
    default:
        return -EINVAL;
    }

    bool stat = cmd == IPC_STAT || cmd == SEM_STAT || cmd == SEM_STAT_ANY;

    mutex_lock(&ipc_mutex);

    struct sem_set* set = (struct sem_set*)ipc_get(IPC_SEM, id, cmd == SEM_STAT || cmd == SEM_STAT_ANY, access, &error);
    int result = error;

    if (set && stat) {
        fill_status(set, &data);
        result = cmd == IPC_STAT ? 0 : set->object.id;
    } else if (set && access) {
        result = one(set, num, cmd, arg);
    } else if (set && !ipc_owner(&set->object)) {
        result = -EPERM;
    } else if (set && cmd == IPC_SET) {
        result = ipc_set_perm(&set->object, &data.perm);
    } else if (set) {
        ipc_remove(current->nsproxy->ipc_ns, &set->object);
    }

    mutex_unlock(&ipc_mutex);

    if (result >= 0 && stat && copy_to_user((void*)arg, &data, sizeof(data))) return -EFAULT;

    return result;
}

// /proc/sysvipc/sem
void sem_seq_show(struct seq_file* m) {
    struct sem_set* set;

    seq_puts(m, "       key      semid perms      nsems   uid   gid  cuid  cgid      otime      ctime\n");
    mutex_lock(&ipc_mutex);

    list_for_each_entry(set, &current->nsproxy->ipc_ns->objects[IPC_SEM], object.node) {
        struct semid64_ds d;

        fill_status(set, &d);
        seq_printf(m, "%10d %10d  %4o %10llu %5u %5u %5u %5u %10lld %10lld\n", d.perm.key, set->object.id, d.perm.mode, d.nsems,
                   d.perm.uid, d.perm.gid, d.perm.cuid, d.perm.cgid, d.otime, d.ctime);
    }

    mutex_unlock(&ipc_mutex);
}

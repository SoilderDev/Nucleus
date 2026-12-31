#include <nucleus/fs/seq_file.h>
#include <nucleus/fs/vfs.h>
#include <nucleus/mem/mm.h>
#include <nucleus/syscall.h>
#include "internal.h"

// Shared memory. A segment is a file without a name, and the areas that map it are counted
// in its inode. So the memory stays until the last one is gone.

#define SHM_RDONLY  010000
#define SHM_RND     020000
#define SHM_REMAP   040000
#define SHM_EXEC    0100000
#define SHM_HUGETLB 04000

#define SHM_DEST    01000           // in the mode: goes away with the last area
#define SHM_LOCKED  02000

#define SHM_LOCK     11
#define SHM_UNLOCK   12
#define SHM_STAT     13
#define SHM_INFO     14
#define SHM_STAT_ANY 15

struct shm_segment {
    struct ipc_object object;       // first
    struct ipc_namespace* ns;
    struct file* file;
    struct file* reader;            // the same, only for reading
    u64 size;
    i64 atime, dtime;
    pid_t cpid, lpid;
};

struct shmid64_ds {
    struct ipc64_perm perm;
    u64 segsz;
    i64 atime, dtime, ctime;
    pid_t cpid, lpid;
    u64 nattch, unused[2];
};

struct shminfo64 {
    u64 shmmax, shmmin, shmmni, shmseg, shmall, unused[4];
};

struct shm_info {
    int used_ids;
    u64 shm_tot, shm_rss, shm_swp, swap_attempts, swap_successes;
};

static u64 attached(const struct shm_segment* s) {
    return __atomic_load_n(&s->file->inode->mappings, __ATOMIC_ACQUIRE);
}

static void free_segment(struct ipc_object* object) {
    struct shm_segment* s = (struct shm_segment*)object;

    s->file->inode->shm = NULL;
    fput(s->file);
    fput(s->reader);
    kfree(s);
}

static int create(int key, u64 size, int flags) {
    if (!size || size > SHMMAX) return -EINVAL;
    if (flags & SHM_HUGETLB) return -ENOMEM;

    struct shm_segment* s = kzalloc(sizeof(*s));
    if (!s) return -ENOMEM;

    char name[32];
    int result = -ENOMEM;

    s->object.free = free_segment;
    s->ns = current->nsproxy->ipc_ns;
    s->size = size;
    s->cpid = current->tgid;
    snprintf(name, sizeof(name), "/SYSV%08x (deleted)", key);
    s->file = anon_shared_file(page_align(size), name);

    if (s->file)
        s->reader = alloc_file_pseudo(s->file->inode, s->file->f_op, O_RDONLY, name);

    if (s->reader)
        result = ipc_add(&s->object, IPC_SHM, key, flags, SHMMNI);

    if (result < 0) {
        fput(s->file);
        fput(s->reader);
        kfree(s);
        return result;
    }

    s->file->inode->shm = s;

    return result;
}

SYSCALL_DEFINE3(shmget, int, key, u64, size, int, flags) {
    int result;

    mutex_lock(&ipc_mutex);

    struct ipc_object* object = ipc_find_key(IPC_SHM, key);

    if (!object)
        result = key && !(flags & IPC_CREAT) ? -ENOENT : create(key, size, flags);
    else if ((flags & IPC_CREAT) && (flags & IPC_EXCL))
        result = -EEXIST;
    else if (((struct shm_segment*)object)->size < size)
        result = -EINVAL;
    else
        result = ipc_allowed(object, flags & 0777) ? object->id : -EACCES;

    mutex_unlock(&ipc_mutex);

    return result;
}

SYSCALL_DEFINE3(shmat, int, id, u64, address, int, flags) {
    u32 prot = PROT_READ | (flags & SHM_RDONLY ? 0 : PROT_WRITE) | (flags & SHM_EXEC ? PROT_EXEC : 0);
    u32 access = flags & SHM_RDONLY ? 0444 : 0666;
    u32 map = MAP_SHARED;
    int error;

    if (address & ~PAGE_MASK) {
        if (!(flags & SHM_RND)) return -EINVAL;

        address &= PAGE_MASK;
    }

    if (address)
        map |= flags & SHM_REMAP ? MAP_FIXED : MAP_FIXED | MAP_FIXED_NOREPLACE;
    else if (flags & SHM_REMAP)
        return -EINVAL;

    mutex_lock(&ipc_mutex);

    struct shm_segment* s = (struct shm_segment*)ipc_get(IPC_SHM, id, false, access, &error);
    struct file* file = NULL;
    u64 size = 0;

    if (s) {
        file = get_file(flags & SHM_RDONLY ? s->reader : s->file);
        size = s->size;
        s->atime = ipc_now();
        s->lpid = current->tgid;
    }

    mutex_unlock(&ipc_mutex);

    if (error) return error;

    i64 result = vm_mmap(current->mm, file, address, size, prot, map, 0);

    fput(file);

    return result == -EEXIST ? -EINVAL : result;
}

SYSCALL_DEFINE1(shmdt, u64, address) {
    return address & ~PAGE_MASK ? -EINVAL : vm_detach_shm(current->mm, address);
}

// After an area is gone
void shm_unmapped(struct inode* inode) {
    mutex_lock(&ipc_mutex);

    struct shm_segment* s = inode->shm;

    if (s) {
        s->dtime = ipc_now();
        s->lpid = current->tgid;

        if ((s->object.mode & SHM_DEST) && !attached(s))
            ipc_remove(s->ns, &s->object);
    }

    mutex_unlock(&ipc_mutex);
}

static void fill_status(const struct shm_segment* s, struct shmid64_ds* out) {
    *out = (struct shmid64_ds) {
        .segsz = s->size, .atime = s->atime, .dtime = s->dtime, .ctime = s->object.ctime, .cpid = pid_vnr(s->cpid),
        .lpid = pid_vnr(s->lpid), .nattch = attached(s),
    };
    ipc_fill_perm(&s->object, &out->perm);
}

static int info(int cmd, void* buf) {
    struct ipc_namespace* ns = current->nsproxy->ipc_ns;
    struct shminfo64 limits = {
        .shmmax = SHMMAX, .shmmin = 1, .shmmni = SHMMNI, .shmseg = SHMMNI, .shmall = SHMMAX,
    };
    struct shm_info usage = { 0 };
    struct shm_segment* s;

    mutex_lock(&ipc_mutex);

    int max = ipc_max_index(IPC_SHM);

    usage.used_ids = ns->count[IPC_SHM];

    list_for_each_entry(s, &ns->objects[IPC_SHM], object.node) {
        usage.shm_tot += page_align(s->size) / PAGE_SIZE;
        usage.shm_rss += page_align(s->size) / PAGE_SIZE;
    }

    mutex_unlock(&ipc_mutex);

    bool failed = cmd == IPC_INFO ? copy_to_user(buf, &limits, sizeof(limits)) : copy_to_user(buf, &usage, sizeof(usage));

    return failed ? -EFAULT : max;
}

SYSCALL_DEFINE3(shmctl, int, id, int, cmd, void*, buf) {
    struct shmid64_ds data;
    int error = 0;
    bool stat = false;

    cmd &= ~IPC_64;

    switch (cmd) {
    case IPC_INFO: case SHM_INFO:
        return info(cmd, buf);
    case IPC_STAT: case SHM_STAT: case SHM_STAT_ANY:
        stat = true;
        break;
    case IPC_SET:
        if (copy_from_user(&data, buf, sizeof(data))) return -EFAULT;
        break;
    case IPC_RMID: case SHM_LOCK: case SHM_UNLOCK:
        break;
    default:
        return -EINVAL;
    }

    mutex_lock(&ipc_mutex);

    struct shm_segment* s = (struct shm_segment*)ipc_get(IPC_SHM, id, cmd == SHM_STAT || cmd == SHM_STAT_ANY,
                                                         stat && cmd != SHM_STAT_ANY ? 0444 : 0, &error);
    int result = error;

    if (s && stat) {
        fill_status(s, &data);
        result = cmd == IPC_STAT ? 0 : s->object.id;
    } else if (s && !ipc_owner(&s->object)) {
        result = -EPERM;
    } else if (s && cmd == IPC_SET) {
        result = ipc_set_perm(&s->object, &data.perm);
    } else if (s && cmd == IPC_RMID) {
        // It can still be used by number until nobody has it any more
        s->object.mode |= SHM_DEST;
        s->object.key = 0;

        if (!attached(s))
            ipc_remove(s->ns, &s->object);
    } else if (s) {
        // Nothing is ever swapped out
        s->object.mode = cmd == SHM_LOCK ? s->object.mode | SHM_LOCKED : s->object.mode & ~SHM_LOCKED;
    }

    mutex_unlock(&ipc_mutex);

    if (result >= 0 && stat && copy_to_user(buf, &data, sizeof(data))) return -EFAULT;

    return result;
}

// /proc/sysvipc/shm
void shm_seq_show(struct seq_file* m) {
    struct shm_segment* s;

    seq_puts(m, "       key      shmid perms                  size  cpid  lpid nattch   uid   gid  cuid  cgid      atime      "
                "dtime      ctime                   rss                  swap\n");
    mutex_lock(&ipc_mutex);

    list_for_each_entry(s, &current->nsproxy->ipc_ns->objects[IPC_SHM], object.node) {
        struct shmid64_ds d;

        fill_status(s, &d);
        seq_printf(m, "%10d %10d  %4o %21llu %5u %5u  %5llu %5u %5u %5u %5u %10lld %10lld %10lld %21llu %21llu\n", d.perm.key,
                   s->object.id, d.perm.mode, d.segsz, d.cpid, d.lpid, d.nattch, d.perm.uid, d.perm.gid, d.perm.cuid,
                   d.perm.cgid, d.atime, d.dtime, d.ctime, page_align(s->size), 0ULL);
    }

    mutex_unlock(&ipc_mutex);
}

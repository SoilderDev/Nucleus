#include <nucleus/mem/mm.h>
#include "internal.h"

// Copies between the memory of the caller and another process

#define CHUNK_SIZE 4096

static i64 copy_memory(struct mm_struct* mm, struct iov_iter* local, const struct iovec* remote, u64 nr_remote,
                       bool write) {
    u8* buf = kmalloc(CHUNK_SIZE);
    i64 done = 0;
    int error = buf ? 0 : -ENOMEM;

    for (u64 i = 0; i < nr_remote && local->left && !error; i++) {
        for (usize at = 0; at < remote[i].iov_len && local->left && !error;) {
            usize size = remote[i].iov_len - at;

            if (size > CHUNK_SIZE)
                size = CHUNK_SIZE;
            if (size > local->left)
                size = local->left;

            u64 address = (u64)remote[i].iov_base + at;
            usize ready = write ? copy_from_iter(buf, size, local) : size;
            usize copied = access_remote_vm(mm, address, buf, ready, write, false);

            if (!write)
                copied = copy_to_iter(buf, copied, local);

            done += copied;
            at += copied;

            if (copied < size)
                error = -EFAULT;
            else if (fatal_signal_pending(current))
                error = -EINTR;
        }
    }

    kfree(buf);

    return done ? done : error;
}

static i64 process_vm_rw(pid_t pid, const struct iovec* local, u64 nr_local, const struct iovec* remote, u64 nr_remote,
                         u64 flags, bool write) {
    struct iovec* local_iov;
    struct iovec* remote_iov;
    struct iov_iter here, there;

    if (flags) return -EINVAL;

    i64 result = import_iovec(local, nr_local, &local_iov, &here);
    if (result < 0) return result;

    result = import_iovec(remote, nr_remote, &remote_iov, &there);

    if (result < 0) {
        kfree(local_iov);
        return result;
    }

    struct task_struct* task = find_get_task_by_vpid(pid);
    struct mm_struct* mm = NULL;

    if (!task) {
        result = -ESRCH;
    } else if (!ptrace_may_access(task, PTRACE_MODE_ATTACH | PTRACE_MODE_REALCREDS)) {
        result = -EPERM;
    } else {
        mm = get_task_mm(task);
        result = mm ? copy_memory(mm, &here, remote_iov, nr_remote, write) : -ESRCH;
    }

    mmput(mm);

    if (task)
        put_task_struct(task);

    kfree(local_iov);
    kfree(remote_iov);

    return result;
}

SYSCALL_DEFINE6(process_vm_readv, pid_t, pid, const struct iovec*, local, u64, nr_local, const struct iovec*, remote,
                u64, nr_remote, u64, flags) {
    return process_vm_rw(pid, local, nr_local, remote, nr_remote, flags, false);
}

SYSCALL_DEFINE6(process_vm_writev, pid_t, pid, const struct iovec*, local, u64, nr_local, const struct iovec*, remote,
                u64, nr_remote, u64, flags) {
    return process_vm_rw(pid, local, nr_local, remote, nr_remote, flags, true);
}

#include <nucleus/smp/smp.h>
#include "internal.h"

#define MFD_CLOEXEC       0x01
#define MFD_ALLOW_SEALING 0x02
#define MFD_NOEXEC_SEAL   0x08
#define MFD_EXEC          0x10
#define MFD_NAME_MAX      249

#define MLOCK_ONFAULT 1

#define MCL_CURRENT 1
#define MCL_FUTURE  2
#define MCL_ONFAULT 4

#define MEMBARRIER_CMD_GLOBAL                               0x01
#define MEMBARRIER_CMD_GLOBAL_EXPEDITED                     0x02
#define MEMBARRIER_CMD_REGISTER_GLOBAL_EXPEDITED            0x04
#define MEMBARRIER_CMD_PRIVATE_EXPEDITED                    0x08
#define MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED           0x10
#define MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE          0x20
#define MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE 0x40
#define MEMBARRIER_ALL                                      0x7F

SYSCALL_DEFINE1(brk, u64, address) {
    return vm_brk(current->mm, address);
}

SYSCALL_DEFINE6(mmap, u64, address, u64, length, u32, prot, u32, flags, int, fd, u64, offset) {
    struct file* file = NULL;

    if (offset & (4096 - 1)) return -EINVAL;

    if (!(flags & MAP_ANONYMOUS)) {
        file = fget(fd);
        if (!file) return -EBADF;

        if (file->flags & O_PATH) {
            fput(file);
            return -EBADF;
        }
    }

    i64 result = vm_mmap(current->mm, file, address, length, prot, flags, offset);

    fput(file);

    return result;
}

SYSCALL_DEFINE2(munmap, u64, address, u64, length) {
    return vm_munmap(current->mm, address, length);
}

SYSCALL_DEFINE3(mprotect, u64, address, u64, length, u32, prot) {
    return vm_mprotect(current->mm, address, length, prot);
}

SYSCALL_DEFINE5(mremap, u64, address, u64, old_length, u64, new_length, u32, flags, u64, new_address) {
    return vm_mremap(current->mm, address, old_length, new_length, flags, new_address);
}

SYSCALL_DEFINE3(madvise, u64, address, u64, length, int, advice) {
    return vm_madvise(current->mm, address, length, advice);
}

SYSCALL_DEFINE3(msync, u64, address, u64, length, int, flags) {
    return vm_msync(current->mm, address, length, flags);
}

SYSCALL_DEFINE2(mlock, u64, address, u64, length) {
    return vm_mlock(current->mm, address, length, true);
}

SYSCALL_DEFINE3(mlock2, u64, address, u64, length, int, flags) {
    if (flags & ~MLOCK_ONFAULT) return -EINVAL;

    return vm_mlock(current->mm, address, length, !(flags & MLOCK_ONFAULT));
}

SYSCALL_DEFINE2(munlock, u64, address, u64, length) {
    return vm_mlock(current->mm, address, length, false);
}

SYSCALL_DEFINE1(mlockall, int, flags) {
    if (!flags || flags == MCL_ONFAULT || (flags & ~(MCL_CURRENT | MCL_FUTURE | MCL_ONFAULT))) return -EINVAL;

    return 0;
}

SYSCALL_DEFINE0(munlockall) {
    return 0;
}

SYSCALL_DEFINE2(memfd_create, const char*, user_name, u32, flags) {
    char name[MFD_NAME_MAX + 1];

    // Large pages are not supported
    if (flags & ~(MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL | MFD_EXEC)) return -EINVAL;
    if ((flags & MFD_NOEXEC_SEAL) && (flags & MFD_EXEC)) return -EINVAL;

    ssize_t length = strncpy_from_user(name, user_name, sizeof(name));

    if (length < 0) return length;
    if (length >= (ssize_t)sizeof(name)) return -EINVAL;

    u32 seals = flags & MFD_NOEXEC_SEAL ? F_SEAL_EXEC : flags & MFD_ALLOW_SEALING ? 0 : F_SEAL_SEAL;
    struct file* file = memfd_file(name, flags & MFD_NOEXEC_SEAL ? 0666 : 0777, seals);

    if (!file) return -ENOMEM;

    int fd = fd_install(file, 0, flags & MFD_CLOEXEC);

    if (fd < 0)
        fput(file);

    return fd;
}

static void barrier_here(void* arg) {
    (void)arg;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

// Every thread that runs passes a barrier. Those that do not run have passed one when
// they were stopped. The interrupt also makes a CPU read changed instructions again.
SYSCALL_DEFINE3(membarrier, int, cmd, u32, flags, int, cpu) {
    struct mm_struct* mm = current->mm;

    (void)cpu;

    if (flags) return -EINVAL;

    switch (cmd) {
    case 0:
        return MEMBARRIER_ALL;
    case MEMBARRIER_CMD_REGISTER_GLOBAL_EXPEDITED:
    case MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED:
    case MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE:
        __atomic_or_fetch(&mm->membarrier, cmd, __ATOMIC_SEQ_CST);
        return 0;
    case MEMBARRIER_CMD_GLOBAL:
    case MEMBARRIER_CMD_GLOBAL_EXPEDITED:
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        smp_call_others(barrier_here, NULL, true);
        return 0;
    case MEMBARRIER_CMD_PRIVATE_EXPEDITED:
    case MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE:
        if (!(__atomic_load_n(&mm->membarrier, __ATOMIC_SEQ_CST) & (cmd << 1))) return -EPERM;

        __atomic_thread_fence(__ATOMIC_SEQ_CST);

        for (usize i = 0; i < smp_cpu_count(); i++) {
            if (__atomic_load_n(&smp_get_cpu(i)->active_space, __ATOMIC_SEQ_CST) == mm->pgd)
                smp_call(i, barrier_here, NULL, true);
        }

        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        return 0;
    default:
        return -EINVAL;
    }
}

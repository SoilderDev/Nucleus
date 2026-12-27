#include "internal.h"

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

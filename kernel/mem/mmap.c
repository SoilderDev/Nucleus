#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/string.h>
#include <nucleus/dev/device.h>
#include <nucleus/fs/vfs.h>
#include <nucleus/ipc.h>
#include <nucleus/mem/mm.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>
#include <nucleus/uaccess.h>
#include "internal.h"

#define MREMAP_MAYMOVE   1
#define MREMAP_FIXED     2

#define MADV_NORMAL      0
#define MADV_RANDOM      1
#define MADV_SEQUENTIAL  2
#define MADV_WILLNEED    3
#define MADV_DONTNEED    4
#define MADV_FREE        8
#define MADV_MERGEABLE   12
#define MADV_UNMERGEABLE 13
#define MADV_HUGEPAGE    14
#define MADV_NOHUGEPAGE  15
#define MADV_DONTDUMP    16
#define MADV_DODUMP      17
#define MADV_COLD        20
#define MADV_PAGEOUT     21

#define MS_ASYNC      1
#define MS_INVALIDATE 2
#define MS_SYNC       4

#define LOW_ADDRESS_END 0x80000000ULL

struct mm_struct* mm_alloc(void) {
    struct mm_struct* mm = kzalloc(sizeof(*mm));
    if (!mm) return NULL;

    mm->pgd = vmm_create_address_space();

    if (!mm->pgd) {
        kfree(mm);
        return NULL;
    }

    mm->count = 1;
    mm->refs = 1;
    mm->task_size = TASK_SIZE;
    mutex_init(&mm->mmap_lock);
    INIT_LIST_HEAD(&mm->mmap);

    return mm;
}

static void count_mapping(struct vm_area_struct* vma, int change) {
    struct inode* inode = vma->vm_file->inode;

    __atomic_add_fetch(&inode->mappings, change, __ATOMIC_SEQ_CST);

    if ((vma->vm_flags & VM_SHARED) && (vma->vm_flags & VM_MAYWRITE))
        __atomic_add_fetch(&inode->writable, change, __ATOMIC_SEQ_CST);
}

static void vma_get_file(struct vm_area_struct* vma) {
    get_file(vma->vm_file);
    count_mapping(vma, 1);
}

static void free_vma(struct mm_struct* mm, struct vm_area_struct* vma) {
    list_del(&vma->node);
    mm->map_count--;

    if (vma->vm_file) {
        count_mapping(vma, -1);

#ifdef CONFIG_SYSVIPC
        if (vma->vm_file->inode->shm)
            shm_unmapped(vma->vm_file->inode);
#endif

        fput(vma->vm_file);
    }

    kfree(vma);
}

void mmput(struct mm_struct* mm) {
    if (!mm || __atomic_sub_fetch(&mm->count, 1, __ATOMIC_ACQ_REL)) return;

    // Drops the references to all pages as well
    vmm_destroy_address_space(mm->pgd);

    while (!list_empty(&mm->mmap))
        free_vma(mm, list_entry(mm->mmap.next, struct vm_area_struct, node));

    fput(mm->exe_file);
    mm_unpin(mm);
}

struct mm_struct* mm_pin(struct mm_struct* mm) {
    if (mm)
        __atomic_add_fetch(&mm->refs, 1, __ATOMIC_RELAXED);

    return mm;
}

void mm_unpin(struct mm_struct* mm) {
    if (mm && !__atomic_sub_fetch(&mm->refs, 1, __ATOMIC_ACQ_REL))
        kfree(mm);
}

bool mm_tryget(struct mm_struct* mm) {
    u32 count = __atomic_load_n(&mm->count, __ATOMIC_RELAXED);

    while (count) {
        if (__atomic_compare_exchange_n(&mm->count, &count, count + 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            return true;
    }

    return false;
}

struct mm_struct* get_task_mm(struct task_struct* task) {
    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    struct mm_struct* mm = task->mm;

    if (mm)
        __atomic_add_fetch(&mm->count, 1, __ATOMIC_RELAXED);

    lock_release_irqrestore(&tasklist_lock, flags);

    return mm;
}

bool task_dumpable(struct task_struct* task) {
    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    bool dumpable = task->mm && task->mm->dumpable;

    lock_release_irqrestore(&tasklist_lock, flags);

    return dumpable;
}

// The first area that ends after the address. It may start after it as well.
struct vm_area_struct* find_vma(struct mm_struct* mm, u64 address) {
    struct vm_area_struct* vma;

    list_for_each_entry(vma, &mm->mmap, node) {
        if (vma->vm_end > address)
            return vma;
    }

    return NULL;
}

static bool range_used(struct mm_struct* mm, u64 start, u64 end) {
    struct vm_area_struct* vma = find_vma(mm, start);

    return vma && vma->vm_start < end;
}

static struct vm_area_struct* clone_vma(struct mm_struct* mm, struct vm_area_struct* vma) {
    struct vm_area_struct* copy = kmalloc(sizeof(*copy));
    if (!copy) return NULL;

    *copy = *vma;
    INIT_LIST_HEAD(&copy->node);

    if (copy->vm_file)
        vma_get_file(copy);

    mm->map_count++;

    return copy;
}

static bool can_merge(struct vm_area_struct* a, struct vm_area_struct* b) {
    if (a->vm_end != b->vm_start || a->vm_flags != b->vm_flags || a->vm_file != b->vm_file)
        return false;

    if (a->vm_flags & VM_GROWSDOWN) return false;

    // Shared anonymous areas are identified by their own file
    return !a->vm_file || a->vm_pgoff + (a->vm_end - a->vm_start) / PAGE_SIZE == b->vm_pgoff;
}

static void merge_around(struct mm_struct* mm, struct vm_area_struct* vma) {
    if (vma->node.next != &mm->mmap) {
        struct vm_area_struct* next = list_entry(vma->node.next, struct vm_area_struct, node);

        if (can_merge(vma, next)) {
            vma->vm_end = next->vm_end;
            free_vma(mm, next);
        }
    }

    if (vma->node.prev != &mm->mmap) {
        struct vm_area_struct* prev = list_entry(vma->node.prev, struct vm_area_struct, node);

        if (can_merge(prev, vma)) {
            prev->vm_end = vma->vm_end;
            free_vma(mm, vma);
        }
    }
}

static void insert_vma(struct mm_struct* mm, struct vm_area_struct* vma) {
    struct vm_area_struct* next = find_vma(mm, vma->vm_start);

    list_add_tail(&vma->node, next ? &next->node : &mm->mmap);
}

// Makes `address` a border between areas
static int split_vma(struct mm_struct* mm, struct vm_area_struct* vma, u64 address) {
    if (address <= vma->vm_start || address >= vma->vm_end) return 0;
    if (mm->map_count >= MAX_MAP_COUNT) return -ENOMEM;

    struct vm_area_struct* upper = clone_vma(mm, vma);
    if (!upper) return -ENOMEM;

    upper->vm_start = address;
    upper->vm_pgoff += (address - vma->vm_start) / PAGE_SIZE;
    vma->vm_end = address;
    list_add(&upper->node, &vma->node);

    return 0;
}

// Splits areas so that none crosses the ends of the range
static int isolate_range(struct mm_struct* mm, u64 start, u64 end) {
    struct vm_area_struct* vma = find_vma(mm, start);
    int result = vma ? split_vma(mm, vma, start) : 0;

    if (result) return result;

    vma = find_vma(mm, end - 1);

    return vma ? split_vma(mm, vma, end) : 0;
}

static int do_munmap(struct mm_struct* mm, u64 start, u64 length) {
    u64 end = start + length;

    if (!range_used(mm, start, end)) return 0;

    int result = isolate_range(mm, start, end);
    if (result) return result;

    vmm_zap_range(mm->pgd, start, end);

    struct vm_area_struct* vma;
    struct vm_area_struct* next;

    list_for_each_entry_safe(vma, next, &mm->mmap, node) {
        if (vma->vm_start >= end) break;

        if (vma->vm_end > start)
            free_vma(mm, vma);
    }

    return 0;
}

// Finds the highest free range below `top`
static u64 find_gap_below(struct mm_struct* mm, u64 length, u64 top) {
    u64 end = top;
    struct list_head* pos;

    if (length > top - MMAP_MIN_ADDR) return 0;

    for (pos = mm->mmap.prev; pos != &mm->mmap; pos = pos->prev) {
        struct vm_area_struct* vma = list_entry(pos, struct vm_area_struct, node);
        u64 start = vma->vm_start;

        if (vma->vm_flags & VM_GROWSDOWN)
            start = start > STACK_GUARD_GAP ? start - STACK_GUARD_GAP : 0;

        if (vma->vm_end <= end && end - vma->vm_end >= length)
            return end - length;

        if (start < end)
            end = start;

        if (end < MMAP_MIN_ADDR + length) return 0;
    }

    return end >= MMAP_MIN_ADDR + length ? end - length : 0;
}

static u64 get_unmapped_area(struct mm_struct* mm, u64 hint, u64 length, u32 flags) {
    u64 limit = flags & MAP_32BIT && mm->task_size > LOW_ADDRESS_END ? LOW_ADDRESS_END : mm->task_size;

    hint = page_align(hint);

    if (hint >= MMAP_MIN_ADDR && length <= limit && hint <= limit - length &&
        !range_used(mm, hint, hint + length))
        return hint;

    if (flags & MAP_32BIT)
        return find_gap_below(mm, length, limit);

    u64 address = find_gap_below(mm, length, mm->mmap_base);

    return address ? address : find_gap_below(mm, length, mm->task_size);
}

static u64 prot_to_vm(u32 prot) {
    return (prot & PROT_READ ? VM_READ : 0) |
           (prot & PROT_WRITE ? VM_WRITE : 0) |
           (prot & PROT_EXEC ? VM_EXEC : 0);
}

// Checks what the open mode of a file allows, and returns the VM_ flags
static i64 file_vm_flags(struct file* file, u32 type, u32 prot) {
    u64 flags = VM_MAYREAD | VM_MAYWRITE | VM_MAYEXEC;

    if (!(file->mode & FMODE_READ)) return -EACCES;
    if (S_ISDIR(file->inode->mode) || !file->f_op) return -ENODEV;
    if (!file->f_op->mmap && !file->f_op->get_page && !file->f_op->mmap_file && !is_dev_zero(file)) return -ENODEV;

    if (type != MAP_PRIVATE) {
        flags |= VM_SHARED;

        if (!(file->mode & FMODE_WRITE)) {
            if (prot & PROT_WRITE) return -EACCES;
            flags &= ~VM_MAYWRITE;
        }

        // Seals of memfd_create()
        bool later = true;

        if (!memfd_can_map(file, prot & PROT_WRITE, &later)) return -EPERM;
        if (!later)
            flags &= ~VM_MAYWRITE;
    }

    if (file->path.mnt && (file->path.mnt->flags & MS_NOEXEC)) {
        if (prot & PROT_EXEC) return -EPERM;
        flags &= ~VM_MAYEXEC;
    }

    return flags;
}

static i64 do_mmap(struct mm_struct* mm, struct file* file, u64 address, u64 length,
                   u32 prot, u32 flags, u64 offset) {
    u32 type = flags & MAP_TYPE;
    u64 vm_flags = VM_MAYREAD | VM_MAYWRITE | VM_MAYEXEC;
    bool owned = false;     // there is a reference to `file` already

    if (!length) return -EINVAL;
    if (type != MAP_SHARED && type != MAP_PRIVATE && type != MAP_SHARED_VALIDATE) return -EINVAL;
    if (offset & ~PAGE_MASK) return -EINVAL;
    if (length > mm->task_size) return -ENOMEM;

    length = page_align(length);

    if (offset + length < offset) return -EOVERFLOW;
    if (mm->map_count >= MAX_MAP_COUNT) return -ENOMEM;

    if (flags & MAP_FIXED_NOREPLACE)
        flags |= MAP_FIXED;

    if (flags & MAP_FIXED) {
        if (address & ~PAGE_MASK) return -EINVAL;
        if (address > mm->task_size - length || length > mm->task_size) return -ENOMEM;
        if (address < MMAP_MIN_ADDR) return -EPERM;
        if ((flags & MAP_FIXED_NOREPLACE) && range_used(mm, address, address + length)) return -EEXIST;
    } else {
        address = get_unmapped_area(mm, address, length, flags);
        if (!address) return -ENOMEM;
    }

    if (file) {
        i64 allowed = file_vm_flags(file, type, prot);
        if (allowed < 0) return allowed;

        vm_flags = allowed;

        if (file->f_op->mmap_check) {
            int error = file->f_op->mmap_check(file, offset, length, &vm_flags);
            if (error) return error;

            if (!(vm_flags & VM_MAYWRITE))
                prot &= ~PROT_WRITE;
        }

        if (file->f_op->mmap_file) {
            struct file* other = NULL;
            off_t inside = offset;
            int error = file->f_op->mmap_file(file, &inside, length, vm_flags, &other);
            if (error) return error;

            if (other) {
                file = other;
                offset = inside;
                owned = true;
            }
        }
    }

    // /dev/zero is another way to ask for anonymous memory
    if (file && !is_dev_zero(file)) {
        if (!owned)
            get_file(file);
    } else if (type != MAP_PRIVATE) {
        // Shared anonymous memory is a file without a name
        file = anon_shared_file(length, "/dev/zero (deleted)");
        if (!file) return -ENOMEM;

        vm_flags |= VM_SHARED;
        offset = 0;
    } else {
        // Refuse what can never be used, like the overcommit heuristic of Linux
        if ((prot & PROT_WRITE) && !(flags & MAP_NORESERVE) && length > pmm_get_total_memory())
            return -ENOMEM;

        offset = 0;

        if (flags & MAP_GROWSDOWN)
            vm_flags |= VM_GROWSDOWN;

        file = NULL;
    }

    struct vm_area_struct* vma = kzalloc(sizeof(*vma));
    int result = vma ? do_munmap(mm, address, length) : -ENOMEM;

    if (result) {
        kfree(vma);
        fput(file);
        return result;
    }

    vma->vm_start = address;
    vma->vm_end = address + length;
    vma->vm_flags = vm_flags | prot_to_vm(prot);
    vma->vm_pgoff = offset / PAGE_SIZE;
    vma->vm_file = file;
    mm->map_count++;

    if (file)
        count_mapping(vma, 1);

    insert_vma(mm, vma);

    // It could have been sealed since the check
    bool later;

    if (file && (vma->vm_flags & VM_SHARED) && (vma->vm_flags & VM_MAYWRITE) &&
        !memfd_can_map(file, true, &later)) {
        free_vma(mm, vma);
        return -EPERM;
    }

    merge_around(mm, vma);

    return address;
}

// Faults in a range ahead of its use. Errors do not matter: the access will
// report them.
static void populate(struct mm_struct* mm, u64 start, u64 length, bool write) {
    int code;

    for (u64 address = start; address < start + length; address += PAGE_SIZE) {
        if (handle_user_fault(mm, address, write, false, &code) || fatal_signal_pending(current))
            return;

        cond_resched();
    }
}

i64 vm_mmap(struct mm_struct* mm, struct file* file, u64 address, u64 length,
            u32 prot, u32 flags, u64 offset) {
    mutex_lock(&mm->mmap_lock);
    i64 result = do_mmap(mm, file, address, length, prot, flags, offset);
    mutex_unlock(&mm->mmap_lock);

    if (result >= 0 && (flags & MAP_POPULATE) && prot != PROT_NONE && mm == current->mm)
        populate(mm, result, page_align(length), (prot & PROT_WRITE) && (flags & MAP_TYPE) == MAP_PRIVATE);

    return result;
}

int vm_munmap(struct mm_struct* mm, u64 address, u64 length) {
    if ((address & ~PAGE_MASK) || !length) return -EINVAL;
    if (length > mm->task_size || address > mm->task_size - length) return -EINVAL;

    mutex_lock(&mm->mmap_lock);
    int result = do_munmap(mm, address, page_align(length));
    mutex_unlock(&mm->mmap_lock);

    return result;
}

// Unmaps what is left of a segment of shared memory that was attached at `address`
int vm_detach_shm(struct mm_struct* mm, u64 address) {
    struct vm_area_struct* vma;
    struct vm_area_struct* next;
    struct inode* inode = NULL;
    u64 end = 0;

    mutex_lock(&mm->mmap_lock);

    list_for_each_entry_safe(vma, next, &mm->mmap, node) {
        if (vma->vm_start < address || !vma->vm_file) continue;
        if (inode ? vma->vm_start >= end || vma->vm_file->inode != inode : !vma->vm_file->inode->shm) continue;
        if (vma->vm_start - address != vma->vm_pgoff * PAGE_SIZE) continue;

        if (!inode) {
            inode = vma->vm_file->inode;
            end = address + page_align(inode->size);
        }

        vmm_zap_range(mm->pgd, vma->vm_start, vma->vm_end);
        free_vma(mm, vma);
    }

    mutex_unlock(&mm->mmap_lock);

    return inode ? 0 : -EINVAL;
}

static int do_mprotect(struct mm_struct* mm, u64 start, u64 end, u32 prot) {
    struct vm_area_struct* vma = find_vma(mm, start);

    if (!vma) return -ENOMEM;

    if (prot & PROT_GROWSDOWN) {
        if (!(vma->vm_flags & VM_GROWSDOWN)) return -EINVAL;
        if (vma->vm_start < start)
            start = vma->vm_start;
    }

    u64 wanted = prot_to_vm(prot);

    // Areas before a gap or a forbidden one are changed, as in Linux
    while (start < end) {
        vma = find_vma(mm, start);

        if (!vma || vma->vm_start > start) return -ENOMEM;
        if ((wanted << 4) & ~vma->vm_flags & (VM_MAYREAD | VM_MAYWRITE | VM_MAYEXEC)) return -EACCES;

        u64 stop = vma->vm_end < end ? vma->vm_end : end;
        int result = split_vma(mm, vma, start);

        if (!result) {
            vma = find_vma(mm, start);
            result = split_vma(mm, vma, stop);
        }

        if (result) return result;

        u64 old = vma->vm_flags;
        vma->vm_flags = (old & ~(VM_READ | VM_WRITE | VM_EXEC)) | wanted;

        if (vma->vm_flags != old)
            vmm_protect_range(mm->pgd, start, stop, vma_page_flags(vma));

        merge_around(mm, vma);
        start = stop;
    }

    return 0;
}

int vm_mprotect(struct mm_struct* mm, u64 address, u64 length, u32 prot) {
    if (address & ~PAGE_MASK) return -EINVAL;
    if (prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC | PROT_GROWSDOWN)) return -EINVAL;
    if (!length) return 0;

    length = page_align(length);

    if (!length || length > mm->task_size || address > mm->task_size - length) return -ENOMEM;

    mutex_lock(&mm->mmap_lock);
    int result = do_mprotect(mm, address, address + length, prot);
    mutex_unlock(&mm->mmap_lock);

    return result;
}

static i64 do_mremap(struct mm_struct* mm, u64 address, u64 old_length, u64 new_length,
                     u32 flags, u64 new_address) {
    if (flags & MREMAP_FIXED) {
        if (new_address & ~PAGE_MASK) return -EINVAL;
        if (new_length > mm->task_size || new_address > mm->task_size - new_length) return -EINVAL;
        if (new_address < address + old_length && address < new_address + new_length) return -EINVAL;
        if (new_address < MMAP_MIN_ADDR) return -EPERM;
    }

    struct vm_area_struct* vma = find_vma(mm, address);

    if (!vma || vma->vm_start > address) return -EFAULT;

    int result;

    if (!(flags & MREMAP_FIXED) && old_length >= new_length) {
        result = old_length > new_length ? do_munmap(mm, address + new_length, old_length - new_length) : 0;
        return result ? result : (i64)address;
    }

    if (!old_length) return -EINVAL;
    if (address + old_length > vma->vm_end) return -EFAULT;

    if (!(flags & MREMAP_FIXED)) {
        // Grow in place if the pages behind the area are free
        u64 end = address + new_length;

        if (address + old_length == vma->vm_end && end > address && end <= mm->task_size &&
            !range_used(mm, vma->vm_end, end)) {
            vma->vm_end = end;
            merge_around(mm, vma);
            return address;
        }

        if (!(flags & MREMAP_MAYMOVE)) return -ENOMEM;

        new_address = get_unmapped_area(mm, 0, new_length, 0);
        if (!new_address) return -ENOMEM;
    } else {
        result = do_munmap(mm, new_address, new_length);
        if (result) return result;

        if (old_length > new_length) {
            result = do_munmap(mm, address + new_length, old_length - new_length);
            if (result) return result;

            old_length = new_length;
        }
    }

    result = isolate_range(mm, address, address + old_length);
    if (result) return result;

    vma = find_vma(mm, address);

    struct vm_area_struct* moved = clone_vma(mm, vma);
    if (!moved) return -ENOMEM;

    moved->vm_start = new_address;
    moved->vm_end = new_address + new_length;

    insert_vma(mm, moved);

    if (!vmm_move_range(mm->pgd, address, new_address, old_length)) {
        // Put back what was moved
        vmm_move_range(mm->pgd, new_address, address, old_length);
        free_vma(mm, moved);
        return -ENOMEM;
    }

    free_vma(mm, vma);
    merge_around(mm, moved);

    return new_address;
}

i64 vm_mremap(struct mm_struct* mm, u64 address, u64 old_length, u64 new_length,
              u32 flags, u64 new_address) {
    if (flags & ~(MREMAP_MAYMOVE | MREMAP_FIXED)) return -EINVAL;
    if ((flags & MREMAP_FIXED) && !(flags & MREMAP_MAYMOVE)) return -EINVAL;
    if (address & ~PAGE_MASK) return -EINVAL;

    old_length = page_align(old_length);
    new_length = page_align(new_length);

    if (!new_length || new_length > mm->task_size) return -EINVAL;
    if (old_length > mm->task_size || address > mm->task_size - old_length) return -EINVAL;

    mutex_lock(&mm->mmap_lock);
    i64 result = do_mremap(mm, address, old_length, new_length, flags, new_address);
    mutex_unlock(&mm->mmap_lock);

    return result;
}

// Returns the new end of the heap, or the old one if it cannot move
u64 vm_brk(struct mm_struct* mm, u64 brk) {
    mutex_lock(&mm->mmap_lock);

    u64 old_end = page_align(mm->brk);
    u64 new_end = page_align(brk);

    if (brk >= mm->start_brk && brk < mm->task_size) {
        bool ok = true;

        if (new_end < old_end) {
            ok = !do_munmap(mm, new_end, old_end - new_end);
        } else if (new_end > old_end) {
            ok = !range_used(mm, old_end, new_end + PAGE_SIZE) &&
                 do_mmap(mm, NULL, old_end, new_end - old_end, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, 0) >= 0;
        }

        if (ok)
            mm->brk = brk;
    }

    u64 result = mm->brk;

    mutex_unlock(&mm->mmap_lock);

    return result;
}

// Walks the areas of a range. Returns -ENOMEM if there are gaps.
static int check_range(struct mm_struct* mm, u64 start, u64 end) {
    while (start < end) {
        struct vm_area_struct* vma = find_vma(mm, start);

        if (!vma || vma->vm_start > start) return -ENOMEM;
        start = vma->vm_end;
    }

    return 0;
}

int vm_madvise(struct mm_struct* mm, u64 address, u64 length, int advice) {
    bool discard = advice == MADV_DONTNEED || advice == MADV_FREE;

    // The others are hints that have no effect here
    switch (advice) {
    case MADV_NORMAL: case MADV_RANDOM: case MADV_SEQUENTIAL: case MADV_WILLNEED:
    case MADV_DONTNEED: case MADV_FREE: case MADV_MERGEABLE: case MADV_UNMERGEABLE:
    case MADV_HUGEPAGE: case MADV_NOHUGEPAGE: case MADV_DONTDUMP: case MADV_DODUMP:
    case MADV_COLD: case MADV_PAGEOUT:
        break;
    default:
        return -EINVAL;
    }

    if (address & ~PAGE_MASK) return -EINVAL;

    u64 end = address + page_align(length);

    if (end < address || (length && !page_align(length))) return -EINVAL;
    if (end == address) return 0;
    if (end > TASK_SIZE) return -ENOMEM;

    mutex_lock(&mm->mmap_lock);

    int result = 0;
    struct vm_area_struct* vma;

    if (advice == MADV_FREE) {
        list_for_each_entry(vma, &mm->mmap, node) {
            if (vma->vm_start < end && vma->vm_end > address && vma->vm_file)
                result = -EINVAL;
        }
    }

    if (!result && discard)
        vmm_zap_range(mm->pgd, address, end);

    if (!result)
        result = check_range(mm, address, end);

    mutex_unlock(&mm->mmap_lock);

    return result;
}

// Shared mappings use the pages of the file itself, so nothing has to be written
int vm_msync(struct mm_struct* mm, u64 address, u64 length, int flags) {
    if (flags & ~(MS_ASYNC | MS_INVALIDATE | MS_SYNC)) return -EINVAL;
    if ((flags & MS_ASYNC) && (flags & MS_SYNC)) return -EINVAL;
    if (address & ~PAGE_MASK) return -EINVAL;

    u64 end = address + page_align(length);

    if (end < address) return -ENOMEM;

    mutex_lock(&mm->mmap_lock);
    int result = check_range(mm, address, end);

    // Write files back one after the other, without the lock
    while (!result && (flags & MS_SYNC) && address < end) {
        struct vm_area_struct* vma = find_vma(mm, address);

        if (!vma || vma->vm_start >= end) break;

        address = vma->vm_end;

        if (!vma->vm_file || !(vma->vm_flags & VM_SHARED) || !vma->vm_file->f_op->fsync) continue;

        struct file* file = get_file(vma->vm_file);

        mutex_unlock(&mm->mmap_lock);
        result = file->f_op->fsync(file);
        fput(file);
        mutex_lock(&mm->mmap_lock);
    }

    mutex_unlock(&mm->mmap_lock);

    return result;
}

// All memory stays where it is, so locking it only means to make it present
int vm_mlock(struct mm_struct* mm, u64 address, u64 length, bool now) {
    u64 end = page_align(address + length);

    address &= PAGE_MASK;

    if (end < address) return -EINVAL;
    if (end > TASK_SIZE) return -ENOMEM;

    mutex_lock(&mm->mmap_lock);
    int result = check_range(mm, address, end);
    mutex_unlock(&mm->mmap_lock);

    if (!result && now)
        populate(mm, address, end - address, false);

    return result;
}

static bool dup_areas(struct mm_struct* mm, struct mm_struct* old) {
    struct vm_area_struct* vma;

    list_for_each_entry(vma, &old->mmap, node) {
        struct vm_area_struct* copy = clone_vma(mm, vma);
        if (!copy) return false;

        list_add_tail(&copy->node, &mm->mmap);

        if (!vmm_copy_range(mm->pgd, old->pgd, vma->vm_start, vma->vm_end,
                            !(vma->vm_flags & VM_SHARED)))
            return false;
    }

    return true;
}

struct mm_struct* dup_mm(struct mm_struct* old) {
    struct mm_struct* mm = mm_alloc();
    if (!mm) return NULL;

    mutex_lock(&old->mmap_lock);

    mm->task_size = old->task_size;
    mm->mmap_base = old->mmap_base;
    mm->start_brk = old->start_brk;
    mm->brk = old->brk;
    mm->start_code = old->start_code;
    mm->end_code = old->end_code;
    mm->start_data = old->start_data;
    mm->end_data = old->end_data;
    mm->start_stack = old->start_stack;
    mm->arg_start = old->arg_start;
    mm->arg_end = old->arg_end;
    mm->env_start = old->env_start;
    mm->env_end = old->env_end;
    memcpy(mm->auxv, old->auxv, sizeof(mm->auxv));
    mm->exe_file = old->exe_file ? get_file(old->exe_file) : NULL;
    mm->dumpable = old->dumpable;
    mm->membarrier = old->membarrier;

    bool ok = dup_areas(mm, old);

    mutex_unlock(&old->mmap_lock);

    if (ok) return mm;

    mmput(mm);
    return NULL;
}

static void unmap_from(struct mm_struct* mm, struct inode* inode, u64 size) {
    struct vm_area_struct* vma;
    u64 first = page_align(size) / PAGE_SIZE;

    mutex_lock(&mm->mmap_lock);

    list_for_each_entry(vma, &mm->mmap, node) {
        if (!vma->vm_file || vma->vm_file->inode != inode)
            continue;

        u64 pages = (vma->vm_end - vma->vm_start) / PAGE_SIZE;
        u64 keep = first > vma->vm_pgoff ? first - vma->vm_pgoff : 0;

        if (keep < pages)
            vmm_zap_range(mm->pgd, vma->vm_start + keep * PAGE_SIZE, vma->vm_end);
    }

    mutex_unlock(&mm->mmap_lock);
}

void unmap_mapping_range(struct inode* inode, u64 size) {
    pid_t last = 0;

    if (!__atomic_load_n(&inode->mappings, __ATOMIC_SEQ_CST)) return;

    // The lock cannot be held while working on an address space, so go through
    // the processes in the order of their numbers
    for (;;) {
        struct task_struct* p;
        struct task_struct* t;
        struct mm_struct* mm = NULL;
        pid_t next = PID_MAX;
        u64 flags = lock_acquire_irqsave(&tasklist_lock);

        for_each_process(p) {
            if (p->pid > last && p->pid < next) {
                // The first thread may have exited
                for_each_thread(p, t) {
                    if (t->mm) {
                        next = p->pid;
                        mm = t->mm;
                        break;
                    }
                }
            }
        }

        if (mm)
            __atomic_add_fetch(&mm->count, 1, __ATOMIC_RELAXED);

        lock_release_irqrestore(&tasklist_lock, flags);

        if (!mm) return;

        unmap_from(mm, inode, size);
        mmput(mm);
        last = next;
    }
}

int vm_setup_stack(struct mm_struct* mm, u64 top, u64* pages, usize count) {
    mutex_lock(&mm->mmap_lock);

    u64 start = top - (u64)count * PAGE_SIZE;
    i64 result = do_mmap(mm, NULL, start, (u64)count * PAGE_SIZE, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_GROWSDOWN, 0);

    for (usize i = 0; result >= 0 && i < count; i++) {
        if (!pages[i])
            continue;

        if (vmm_map(mm->pgd, (void*)(start + i * PAGE_SIZE), (void*)pages[i],
                    VMM_USER_PAGE | PAGE_NX | PAGE_OWNED))
            pages[i] = 0;
        else
            result = -ENOMEM;
    }

    mutex_unlock(&mm->mmap_lock);

    return result < 0 ? result : 0;
}

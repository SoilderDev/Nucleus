#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/fs/vfs.h>
#include <nucleus/mem/mm.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/proc/sched.h>
#include <nucleus/uaccess.h>
#include "internal.h"

#define PTE_ADDRESS(entry) ((void*)((entry) & 0x000FFFFFFFFFF000ULL))
#define PHYS_TO_VIRT(addr) ((void*)((u64)(addr) + hhdm_offset))

extern u64 hhdm_offset;

extern usize __copy_user(void* to, const void* from, usize size);
extern usize __clear_user(void* to, usize size);
extern int __cmpxchg_user(u32* ptr, u32 expected, u32 desired, u32* old);

u64 vma_page_flags(struct vm_area_struct* vma) {
    if (!(vma->vm_flags & (VM_READ | VM_WRITE | VM_EXEC)))
        return PAGE_PROTNONE;

    u64 flags = PAGE_PRESENT | PAGE_USER;

    if (!(vma->vm_flags & VM_EXEC))
        flags |= PAGE_NX;

    if ((vma->vm_flags & VM_WRITE) && (vma->vm_flags & VM_SHARED))
        flags |= PAGE_WRITE;

    return flags;
}

// Gets the page of a file that backs an address. `owned` tells whether the
// mapping holds a reference to it.
static int file_page(struct vm_area_struct* vma, u64 index, void** phys, bool* owned) {
    struct file* file = vma->vm_file;
    u64 result = 0;
    int error;

    *owned = true;

    if (file->f_op->get_page) {
        error = file->f_op->get_page(file, index, &result);
    } else {
        *owned = false;
        error = file->f_op->mmap(file, index * PAGE_SIZE, &result);
    }

    if (!error && !result)
        error = -EIO;

    *phys = (void*)result;

    return error;
}

static int map_new_page(struct mm_struct* mm, struct vm_area_struct* vma, u64 address, bool write) {
    u64 flags = vma_page_flags(vma);
    void* phys;
    bool owned = true;

    if (!vma->vm_file) {
        phys = pmm_alloc();
        if (!phys) return -ENOMEM;

        // Nobody else has this page, so a later write does not need to copy it
        if (vma->vm_flags & VM_WRITE)
            flags |= PAGE_WRITE;
    } else {
        int error = file_page(vma, vma->vm_pgoff + (address - vma->vm_start) / PAGE_SIZE, &phys, &owned);
        if (error) return error;

        // Drivers can ask for a kind of caching in the low bits
        flags |= (u64)phys & PAGE_WRITECOMBINE;
        phys = PTE_ADDRESS((u64)phys);

        // Device memory cannot be copied, so even private mappings show it
        if (!owned && (vma->vm_flags & VM_WRITE))
            flags |= PAGE_WRITE;

        if (owned && write && !(vma->vm_flags & VM_SHARED)) {
            // A debugger also writes where the program cannot
            void* copy = pmm_alloc();

            if (copy)
                memcpy(PHYS_TO_VIRT(copy), PHYS_TO_VIRT(phys), PAGE_SIZE);

            pmm_free(phys);

            if (!copy) return -ENOMEM;

            phys = copy;

            if (vma->vm_flags & VM_WRITE)
                flags |= PAGE_WRITE;
        }
    }

    if (vmm_map(mm->pgd, (void*)address, phys, flags | (owned ? PAGE_OWNED : 0))) return 0;

    if (owned)
        pmm_free(phys);

    return -ENOMEM;
}

// A write to a page that is mapped without write access
static int copy_on_write(struct mm_struct* mm, struct vm_area_struct* vma, u64 address, u64 entry) {
    void* phys = PTE_ADDRESS(entry);
    u64 flags = vma_page_flags(vma) | (vma->vm_flags & VM_WRITE ? PAGE_WRITE : 0);

    // The last owner keeps the page, and device memory is never copied
    if ((vma->vm_flags & VM_SHARED) || !(entry & PAGE_OWNED) || !pmm_page_shared(phys)) {
        vmm_protect_range(mm->pgd, address, address + PAGE_SIZE, flags);
        return 0;
    }

    void* copy = pmm_alloc();
    if (!copy) return -ENOMEM;

    memcpy(PHYS_TO_VIRT(copy), PHYS_TO_VIRT(phys), PAGE_SIZE);

    // This also flushes the old page from all TLBs, before it can be reused
    if (!vmm_map(mm->pgd, (void*)address, copy, flags | PAGE_OWNED)) {
        pmm_free(copy);
        return -ENOMEM;
    }

    if (entry & PAGE_OWNED)
        pmm_free(phys);

    return 0;
}

static struct vm_area_struct* find_fault_area(struct mm_struct* mm, u64 address) {
    struct vm_area_struct* vma = find_vma(mm, address);

    if (!vma || vma->vm_start <= address) return vma;
    if (!(vma->vm_flags & VM_GROWSDOWN)) return NULL;
    if (vma->vm_end - address > rlimit(RLIMIT_STACK)) return NULL;

    // Keep a gap, so that a growing stack does not run into other memory
    if (vma->node.prev != &mm->mmap) {
        struct vm_area_struct* prev = list_entry(vma->node.prev, struct vm_area_struct, node);

        if (!(prev->vm_flags & VM_GROWSDOWN) && address < prev->vm_end + STACK_GUARD_GAP) return NULL;
    }

    vma->vm_start = address;

    return vma;
}

int handle_user_fault(struct mm_struct* mm, u64 address, bool write, bool exec, int* code) {
    address &= PAGE_MASK;

    mutex_lock(&mm->mmap_lock);

    struct vm_area_struct* vma = find_fault_area(mm, address);

    if (!vma) {
        mutex_unlock(&mm->mmap_lock);
        *code = SEGV_MAPERR;
        return SIGSEGV;
    }

    u64 needed = write ? VM_WRITE : exec ? VM_EXEC : VM_READ | VM_WRITE | VM_EXEC;

    if (!(vma->vm_flags & needed)) {
        mutex_unlock(&mm->mmap_lock);
        *code = SEGV_ACCERR;
        return SIGSEGV;
    }

    u64 entry = vmm_get_entry_value(mm->pgd, address);
    int error = 0;

    // Another thread may have resolved the same fault already
    if (!entry) {
        error = map_new_page(mm, vma, address, write);
        current->min_flt++;
    } else if (write && !(entry & PAGE_WRITE)) {
        error = copy_on_write(mm, vma, address, entry);
        current->min_flt++;
    }

    mutex_unlock(&mm->mmap_lock);

    if (error == -ENOMEM) {
        // Without an error, the instruction runs again
        return out_of_memory() ? 0 : SIGKILL;
    }

    if (error) {
        *code = BUS_ADRERR;
        return SIGBUS;
    }

    return 0;
}

// Makes a page available for access_remote_vm(). mmap_lock is held.
static void* get_remote_page(struct mm_struct* mm, u64 address, bool write, bool force) {
    struct vm_area_struct* vma = find_vma(mm, address);

    if (!vma || vma->vm_start > address) return NULL;

    // Reading registers of a device could change it
    if (vma->vm_file && vma->vm_file->f_op->mmap && !vma->vm_file->f_op->get_page) return NULL;

    bool allowed = vma->vm_flags & (write ? VM_WRITE : VM_READ);

    if (!allowed && (!force || !(vma->vm_flags & (write ? VM_MAYWRITE : VM_MAYREAD)))) return NULL;
    if (!allowed && write && (vma->vm_flags & VM_SHARED)) return NULL;

    u64 entry = vmm_get_entry_value(mm->pgd, address);

    if (!entry) {
        if (map_new_page(mm, vma, address, write)) return NULL;
    } else if (write && !(entry & PAGE_WRITE)) {
        if (copy_on_write(mm, vma, address, entry)) return NULL;
    }

    return PTE_ADDRESS(vmm_get_entry_value(mm->pgd, address));
}

usize access_remote_vm(struct mm_struct* mm, u64 address, void* buf, usize size, bool write, bool force) {
    usize done = 0;

    while (done < size) {
        u64 at = address + done;
        usize offset = at & ~PAGE_MASK;
        usize chunk = PAGE_SIZE - offset < size - done ? PAGE_SIZE - offset : size - done;

        if (at < address || at >= TASK_SIZE) break;

        mutex_lock(&mm->mmap_lock);

        u8* page = get_remote_page(mm, at & PAGE_MASK, write, force);

        if (page && write)
            memcpy((u8*)PHYS_TO_VIRT(page) + offset, (u8*)buf + done, chunk);
        else if (page)
            memcpy((u8*)buf + done, (u8*)PHYS_TO_VIRT(page) + offset, chunk);

        mutex_unlock(&mm->mmap_lock);

        if (!page) break;

        done += chunk;
        cond_resched();
    }

    return done;
}

u64 vm_shared_phys(struct mm_struct* mm, u64 address, bool* shared) {
    mutex_lock(&mm->mmap_lock);

    struct vm_area_struct* vma = find_vma(mm, address);
    u64 phys = 0;

    *shared = vma && vma->vm_start <= address && (vma->vm_flags & VM_SHARED);

    if (*shared) {
        u64 entry = vmm_get_entry_value(mm->pgd, address);

        if (entry)
            phys = (u64)PTE_ADDRESS(entry) + (address & ~PAGE_MASK);
    }

    mutex_unlock(&mm->mmap_lock);

    return phys;
}

void pagefault_disable(void) {
    current->pagefault_disabled++;
}

void pagefault_enable(void) {
    current->pagefault_disabled--;
}

usize copy_from_user(void* to, const void* from, usize size) {
    usize left = access_ok(from, size) ? __copy_user(to, from, size) : size;

    // Never leave kernel memory uninitialised
    if (left)
        memset((u8*)to + size - left, 0, left);

    return left;
}

usize copy_to_user(void* to, const void* from, usize size) {
    return access_ok(to, size) ? __copy_user(to, from, size) : size;
}

usize clear_user(void* to, usize size) {
    return access_ok(to, size) ? __clear_user(to, size) : size;
}

ssize_t strncpy_from_user(char* to, const char* from, usize size) {
    usize done = 0;

    while (done < size) {
        // Stay within a page: the next one may not be mapped
        usize chunk = PAGE_SIZE - ((u64)(from + done) & ~PAGE_MASK);

        if (chunk > size - done)
            chunk = size - done;

        if (!access_ok(from + done, chunk) || __copy_user(to + done, from + done, chunk))
            return -EFAULT;

        char* end = memchr(to + done, '\0', chunk);

        if (end) return end - to;

        done += chunk;
    }

    return size;
}

int cmpxchg_user(u32* ptr, u32 expected, u32 desired, u32* old) {
    return access_ok(ptr, sizeof(*ptr)) ? __cmpxchg_user(ptr, expected, desired, old) : -EFAULT;
}

static int get_long_array(u64* to, const void* from, usize count, bool is_signed) {
    if (!in_ia32_syscall()) return copy_from_user(to, from, count * sizeof(*to)) ? -EFAULT : 0;

    // Expand them in place, from the end
    u32* words = (u32*)to;

    if (copy_from_user(words, from, count * sizeof(*words))) return -EFAULT;

    while (count--) {
        u32 value;

        memcpy(&value, words + count, sizeof(value));
        to[count] = is_signed ? (u64)(i64)(i32)value : value;
    }

    return 0;
}

int get_user_words(void* to, const void* from, usize count) {
    return get_long_array(to, from, count, false);
}

int get_user_longs(void* to, const void* from, usize count) {
    return get_long_array(to, from, count, true);
}

int put_user_words(void* to, const void* from, usize count) {
    const u64* values = from;

    if (!in_ia32_syscall()) return copy_to_user(to, from, count * sizeof(*values)) ? -EFAULT : 0;

    for (usize i = 0; i < count; i++) {
        if (put_user((u32)values[i], (u32*)to + i)) return -EFAULT;
    }

    return 0;
}

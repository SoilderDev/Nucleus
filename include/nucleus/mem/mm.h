#ifndef _MM_H
#define _MM_H

#include <nucleus/kernel.h>
#include <nucleus/arch/vmm.h>
#include <nucleus/util/list.h>
#include <nucleus/util/mutex.h>

#define PROT_NONE      0x0
#define PROT_READ      0x1
#define PROT_WRITE     0x2
#define PROT_EXEC      0x4
#define PROT_GROWSDOWN 0x01000000
#define PROT_GROWSUP   0x02000000

#define MAP_SHARED          0x01
#define MAP_PRIVATE         0x02
#define MAP_SHARED_VALIDATE 0x03
#define MAP_TYPE            0x0F
#define MAP_FIXED           0x10
#define MAP_ANONYMOUS       0x20
#define MAP_32BIT           0x40
#define MAP_GROWSDOWN       0x0100
#define MAP_NORESERVE       0x4000
#define MAP_POPULATE        0x8000
#define MAP_FIXED_NOREPLACE 0x100000

#define VM_READ      0x01
#define VM_WRITE     0x02
#define VM_EXEC      0x04
#define VM_SHARED    0x08
#define VM_MAYREAD   0x10
#define VM_MAYWRITE  0x20
#define VM_MAYEXEC   0x40
#define VM_GROWSDOWN 0x100

#define MMAP_MIN_ADDR 0x10000ULL
#define STACK_GUARD_GAP (256ULL * PAGE_SIZE)

#define AUXV_SIZE 40

struct file;
struct inode;
struct task_struct;

// A range of user addresses with the same backing and permissions
static inline u64 page_align(u64 value) {
    return (value + PAGE_SIZE - 1) & PAGE_MASK;
}

struct vm_area_struct {
    struct list_head node;
    u64 vm_start;
    u64 vm_end;
    u64 vm_flags;
    u64 vm_pgoff;           // page offset of vm_start in the file
    struct file* vm_file;   // NULL for anonymous memory
};

// The address space of a process, shared by its threads (CLONE_VM)
struct mm_struct {
    address_space_t* pgd;
    u32 count;              // users of the memory
    u32 refs;               // of this structure; all users together hold one
    mutex_t mmap_lock;      // protects everything below and the page tables
    struct list_head mmap;  // sorted by address
    u32 map_count;
    u64 task_size;          // end of the addresses for programs
    u64 mmap_base;
    u64 start_brk, brk;

    // Where exec put the program. For information only, see /proc/PID.
    u64 start_code, end_code, start_data, end_data;
    u64 start_stack;
    u64 arg_start, arg_end, env_start, env_end;
    u64 auxv[AUXV_SIZE];
    struct file* exe_file;
    bool dumpable;          // others with the same user may look at the memory
    u32 membarrier;         // commands that it has registered for
};

#define MAX_MAP_COUNT 65530

// Belongs to a 32-bit program
static inline bool mm_is_ia32(const struct mm_struct* mm) {
    return mm->task_size <= 1ULL << 32;
}

int vm_detach_shm(struct mm_struct* mm, u64 address);

struct mm_struct* mm_alloc(void);
struct mm_struct* dup_mm(struct mm_struct* old);
void mmput(struct mm_struct* mm);

// Keep only the structure. mm_tryget() makes a user of it again, unless the last
// one is gone.
struct mm_struct* mm_pin(struct mm_struct* mm);
void mm_unpin(struct mm_struct* mm);
bool mm_tryget(struct mm_struct* mm);

// The address space of another task with a reference, or NULL
struct mm_struct* get_task_mm(struct task_struct* task);

// Whether its user may look into a task. Not for kernel threads and zombies.
bool task_dumpable(struct task_struct* task);

// Copies between a kernel buffer and an address space that may not be the
// current one, and returns the number of bytes. With `force`, a debugger can
// write to its own copy of memory that the program itself cannot write.
usize access_remote_vm(struct mm_struct* mm, u64 address, void* buf, usize size, bool write, bool force);

struct vm_area_struct* find_vma(struct mm_struct* mm, u64 address);

// These take mmap_lock themselves and return an address or a negative error
i64 vm_mmap(struct mm_struct* mm, struct file* file, u64 address, u64 length,
            u32 prot, u32 flags, u64 offset);
int vm_munmap(struct mm_struct* mm, u64 address, u64 length);
int vm_mprotect(struct mm_struct* mm, u64 address, u64 length, u32 prot);
i64 vm_mremap(struct mm_struct* mm, u64 address, u64 old_length, u64 new_length,
              u32 flags, u64 new_address);
u64 vm_brk(struct mm_struct* mm, u64 brk);
int vm_madvise(struct mm_struct* mm, u64 address, u64 length, int advice);
int vm_mlock(struct mm_struct* mm, u64 address, u64 length, bool now);
int vm_msync(struct mm_struct* mm, u64 address, u64 length, int flags);

// Adds the stack of a new program, with the given page array at its top
int vm_setup_stack(struct mm_struct* mm, u64 top, u64* pages, usize count);

// Removes the pages of a file beyond `size` from all address spaces, after it was
// truncated. Call it without locks.
void unmap_mapping_range(struct inode* inode, u64 size);

// Returns the physical address behind a user address, or 0. With `shared` set,
// only for shared mappings.
u64 vm_shared_phys(struct mm_struct* mm, u64 address, bool* shared);

// Resolves a fault. Returns 0, or a signal number with its si_code.
int handle_user_fault(struct mm_struct* mm, u64 address, bool write, bool exec, int* code);

#endif // _MM_H

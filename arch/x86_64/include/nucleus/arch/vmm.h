#ifndef _VMM_H
#define _VMM_H

#include <nucleus/kernel.h>
#include <stdbool.h>

#define PAGE_PRESENT    (1ULL << 0)
#define PAGE_WRITE      (1ULL << 1)
#define PAGE_USER       (1ULL << 2)
#define PAGE_WRITETHROUGH (1ULL << 3)
#define PAGE_NOCACHE    (1ULL << 4)
#define PAGE_ACCESSED   (1ULL << 5)
#define PAGE_DIRTY      (1ULL << 6)
#define PAGE_HUGE       (1ULL << 7)
#define PAGE_GLOBAL     (1ULL << 8)
#define PAGE_OWNED      (1ULL << 9) // software bit: page is freed with its address space
#define PAGE_PROTNONE   (1ULL << 8) // without PAGE_PRESENT: mapped, but no access at all
#define PAGE_NX         (1ULL << 63)
#define PAGE_VALID      (PAGE_PRESENT | PAGE_PROTNONE)

#define PAGE_PAT            (1ULL << 7)
#define PAGE_WRITECOMBINE   (PAGE_PAT | PAGE_WRITETHROUGH)

#define DEFAULT_PRIV_PAGE_FLAGS (PAGE_PRESENT | PAGE_WRITE)

#define VMM_USER_PAGE (PAGE_PRESENT | PAGE_WRITE | PAGE_USER)
#define VMM_KERNEL_PAGE DEFAULT_PRIV_PAGE_FLAGS

#define PAGE_SIZE       4096
#define PAGE_MASK       0xFFFFFFFFFFFFF000ULL

#define KERNEL_BASE     0xFFFFFFFF80000000ULL
#define USER_MAX        0x00007FFFFFFFFFFFULL

typedef struct {
    u64 entries[512];
} __attribute__((aligned(PAGE_SIZE))) page_table_t;
typedef struct {
    page_table_t* pml4;
    void* pml4_virt;
    u64 resident; // mapped pages, changed with the lock of the page tables
} address_space_t;

static inline u64 vmm_get_resident(address_space_t* space) {
    return __atomic_load_n(&space->resident, __ATOMIC_RELAXED);
}

void vmm_init(void);
void vmm_init_pat(void);
bool vmm_release_boot_tables(void);
address_space_t* vmm_get_kernel_space(void);
address_space_t* vmm_create_address_space(void);
void vmm_destroy_address_space(address_space_t* space);
void vmm_switch_space(address_space_t* space);
bool vmm_map(address_space_t* space, void* virt, void* phys, u64 flags);
bool vmm_map_range(address_space_t* space, void* virt, void* phys, usize pages, u64 flags);

void vmm_unmap(address_space_t* space, void* virt);

void vmm_unmap_range(address_space_t* space, void* virt, usize pages);

void* vmm_get_physical(address_space_t* space, void* virt);

bool vmm_is_mapped(address_space_t* space, void* virt);

void* vmm_map_contiguous(address_space_t* space, void* virt, usize count, u64 flags);

void* vmm_alloc_page(address_space_t* space, void* virt, u64 flags);
void* vmm_alloc_pages(address_space_t* space, void* virt, usize count, u64 flags);
void vmm_free_page(address_space_t* space, void* virt);
void vmm_free_pages(address_space_t* space, void* virt, usize count);

void vmm_release_range(address_space_t* space, void* virt, usize count, bool free_phys);

// Operations on user address ranges, page aligned. Large pages are not
// supported there. PAGE_PRESENT has to be given in the flags.

// The page table entry for an address, or 0
u64 vmm_get_entry_value(address_space_t* space, u64 v);

// Unmaps a range and drops the reference to every owned page in it
void vmm_zap_range(address_space_t* space, u64 start, u64 end);

// Changes the flags of all mapped pages
void vmm_protect_range(address_space_t* space, u64 start, u64 end, u64 page_flags);

// Maps the pages of `src` in `dst` too. With `cow`, both lose write access.
bool vmm_copy_range(address_space_t* dst, address_space_t* src, u64 start, u64 end, bool cow);

// Moves mappings to an unused range
bool vmm_move_range(address_space_t* space, u64 from, u64 to, u64 length);

static inline void vmm_invlpg(void* virt) {
    __asm__ volatile("invlpg (%0)" :: "r"(virt) : "memory");
}

static inline u64 vmm_get_cr3(void) {
    u64 cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    return cr3;
}

static inline void vmm_set_cr3(u64 cr3) {
    __asm__ volatile("mov %0, %%cr3" :: "r"(cr3) : "memory");
}

#endif // _VMM_H
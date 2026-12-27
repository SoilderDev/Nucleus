#include <nucleus/arch/vmm.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/smp/smp.h>
#include <nucleus/util/spinlock.h>

extern u64 hhdm_offset;

#define PHYS_TO_VIRT(addr) ((void*)((u64)(addr) + hhdm_offset))
#define VIRT_TO_PHYS(addr) ((void*)((u64)(addr) - hhdm_offset))

#define PML4_INDEX(addr) (((u64)(addr) >> 39) & 0x1FF)
#define PDPT_INDEX(addr) (((u64)(addr) >> 30) & 0x1FF)
#define PD_INDEX(addr)   (((u64)(addr) >> 21) & 0x1FF)
#define PT_INDEX(addr)   (((u64)(addr) >> 12) & 0x1FF)

#define PTE_ADDR_MASK 0x000FFFFFFFFFF000ULL
#define PTE_GET_ADDR(entry) ((entry) & PTE_ADDR_MASK)
#define PTE_CREATE(addr, flags) (((u64)(addr) & PAGE_MASK) | (flags))

#define KERNEL_RESERVE_SCRATCH_BASE 0xFFFFFF7F00000000ULL
#define KERNEL_RESERVE_SCRATCH_PAGES 16

static address_space_t kernel_space = {0};
static bool own_tables = false;
static spinlock_t vmm_lock = SPINLOCK_INIT;

#define UNMAP_BATCH 32

// What stays the same in an entry when its permissions change
#define PAGE_KEEP (PTE_ADDR_MASK | PAGE_OWNED | PAGE_NOCACHE | PAGE_WRITETHROUGH | PAGE_PAT)

static bool vmm_is_large(u64 entry, int level) {
    return level < 4 && (entry & PAGE_HUGE);
}

// Frees a page table and all tables below it, but not the pages they map
static void vmm_free_table(u64 phys, int level) {
    page_table_t* table = (page_table_t*)PHYS_TO_VIRT(phys);

    for (int i = 0; level > 1 && i < 512; i++) {
        u64 entry = table->entries[i];

        if ((entry & PAGE_PRESENT) && !vmm_is_large(entry, level))
            vmm_free_table(PTE_GET_ADDR(entry), level - 1);
    }

    pmm_free((void*)phys);
}

// Copies a page table and all tables below it. Returns 0 if out of memory.
static u64 vmm_copy_table(u64 phys, int level) {
    void* copy = pmm_alloc();
    if (!copy) return 0;

    page_table_t* from = (page_table_t*)PHYS_TO_VIRT(phys);
    page_table_t* to = (page_table_t*)PHYS_TO_VIRT(copy);

    for (int i = 0; i < 512; i++) {
        u64 entry = from->entries[i];

        if (!(entry & PAGE_PRESENT))
            continue;

        if (level > 1 && !vmm_is_large(entry, level)) {
            u64 next = vmm_copy_table(PTE_GET_ADDR(entry), level - 1);

            if (!next) {
                vmm_free_table((u64)copy, level);
                return 0;
            }

            entry = (entry & ~PTE_ADDR_MASK) | next;
        }

        to->entries[i] = entry;
    }

    return (u64)copy;
}

static void vmm_populate_kernel_pml4(void) {
    page_table_t* pml4 = (page_table_t*)kernel_space.pml4_virt;

    for (int i = 256; i < 512; i++) {
        if (pml4->entries[i] & PAGE_PRESENT)
            continue;

        void* phys = pmm_alloc();
        if (!phys) {
            pr_err("vmm: failed to pre-populate kernel pml4 index %d\n", i);
            continue;
        }

        page_table_t* table = (page_table_t*)PHYS_TO_VIRT(phys);
        memset(table, 0, PAGE_SIZE);

        pml4->entries[i] = PTE_CREATE(phys, PAGE_PRESENT | PAGE_WRITE);
    }
}

static page_table_t* vmm_get_next_level(page_table_t* current, usize index, bool create, u64 flags) {
    u64 entry = current->entries[index];

    if (entry & PAGE_PRESENT) {
        // Large pages come from the bootloader and are never split. The top
        // level has no large pages; its bit 7 is always clear.
        if (entry & PAGE_HUGE) return NULL;

        current->entries[index] |= (flags & (PAGE_USER | PAGE_WRITE));

        void* phys = (void*)PTE_GET_ADDR(entry);
        return (page_table_t*)PHYS_TO_VIRT(phys);
    }

    if (!create) return NULL;

    void* phys = pmm_alloc();
    if (!phys) {
        pr_alert("vmm: failed to allocate page table\n");
        return NULL;
    }

    page_table_t* table = (page_table_t*)PHYS_TO_VIRT(phys);
    memset(table, 0, PAGE_SIZE);

    current->entries[index] = PTE_CREATE(phys, flags | PAGE_PRESENT);

    return table;
}

static void vmm_reserve_range(u64 base, usize pages) {
    page_table_t* pml4 = (page_table_t*)kernel_space.pml4_virt;

    u64 v = base & PAGE_MASK;
    u64 end = v + (u64)pages * PAGE_SIZE;

    while (v < end) {
        page_table_t* pdpt = vmm_get_next_level(pml4, PML4_INDEX(v), true, PAGE_WRITE);
        page_table_t* pd   = vmm_get_next_level(pdpt, PDPT_INDEX(v), true, PAGE_WRITE);
        vmm_get_next_level(pd, PD_INDEX(v), true, PAGE_WRITE);

        v += (u64)512 * PAGE_SIZE;
    }
}

void vmm_init_pat(void) {
    const u64 pat_msr = 0x0007010600070406ULL;

    __asm__ volatile(
        "wbinvd\n\t"
        "mov %%cr3, %%rax\n\t"
        "mov %%rax, %%cr3\n\t"
        "mov $0x277, %%rcx\n\t"
        "mov %[lo], %%eax\n\t"
        "mov %[hi], %%edx\n\t"
        "wrmsr\n\t"
        "wbinvd\n\t"
        "mov %%cr3, %%rax\n\t"
        "mov %%rax, %%cr3\n\t"
        :
        : [lo] "rm" ((u32)(pat_msr & 0xFFFFFFFF)),
          [hi] "rm" ((u32)(pat_msr >> 32))
        : "rax", "rcx", "rdx", "memory"
    );

    pr_notice("vmm: PAT programmed\n");
}

void vmm_init(void) {
    vmm_init_pat();

    u64 boot_pml4 = vmm_get_cr3() & PTE_ADDR_MASK;
    void* pml4_phys = (void*)vmm_copy_table(boot_pml4, 4);

    if (pml4_phys) {
        own_tables = true;
        vmm_set_cr3((u64)pml4_phys);
    } else {
        pr_err("vmm: cannot copy page tables, keeping the bootloader's\n");
        pml4_phys = (void*)boot_pml4;
    }

    kernel_space.pml4 = (page_table_t*)pml4_phys;
    kernel_space.pml4_virt = PHYS_TO_VIRT(pml4_phys);

    vmm_populate_kernel_pml4();

    vmm_reserve_range(KERNEL_RESERVE_SCRATCH_BASE, KERNEL_RESERVE_SCRATCH_PAGES);

    pr_notice("vmm: kernel pml4 ready\n");
}

// Drops the lower-half mappings inherited from the bootloader, so that NULL
// dereferences fault. Returns false if the kernel uses the bootloader's tables.
bool vmm_release_boot_tables(void) {
    if (!own_tables) return false;

    page_table_t* pml4 = (page_table_t*)kernel_space.pml4_virt;
    u64 old[256];
    u64 flags = lock_acquire_irqsave(&vmm_lock);

    for (int i = 0; i < 256; i++) {
        old[i] = pml4->entries[i];
        pml4->entries[i] = 0;
    }

    lock_release_irqrestore(&vmm_lock, flags);

    // A range this large flushes the whole TLB
    smp_tlb_flush(&kernel_space, 0, 512);

    for (int i = 0; i < 256; i++) {
        if (old[i] & PAGE_PRESENT)
            vmm_free_table(PTE_GET_ADDR(old[i]), 3);
    }

    return true;
}

address_space_t* vmm_get_kernel_space(void) {
    return &kernel_space;
}

void* vmm_map_contiguous(address_space_t* space, void* virt, usize count, u64 flags) {
    if (!space) space = &kernel_space;
    if (!virt || !count) return NULL;

    void* phys = pmm_alloc_pages(count);
    if (!phys) {
        pr_err("vmm: alloc contig failed\n");
        return NULL;
    }

    if (!vmm_map_range(space, virt, phys, count, flags | PAGE_OWNED)) {
        pmm_free_pages(phys, count);
        return NULL;
    }

    return virt;
}

address_space_t* vmm_create_address_space(void) {
    void* space_phys = pmm_alloc();
    if (!space_phys) return NULL;

    address_space_t* space = (address_space_t*)PHYS_TO_VIRT(space_phys);

    void* pml4_phys = pmm_alloc();
    if (!pml4_phys) {
        pmm_free(space_phys);
        return NULL;
    }

    space->pml4 = (page_table_t*)pml4_phys;
    space->pml4_virt = PHYS_TO_VIRT(pml4_phys);

    memset(space->pml4_virt, 0, PAGE_SIZE);

    page_table_t* k = (page_table_t*)kernel_space.pml4_virt;
    page_table_t* n = (page_table_t*)space->pml4_virt;

    for (int i = 256; i < 512; i++) {
        n->entries[i] = k->entries[i];
    }

    return space;
}

void vmm_destroy_address_space(address_space_t* space) {
    if (!space || space == &kernel_space) return;

    page_table_t* pml4 = (page_table_t*)space->pml4_virt;

    for (int i = 0; i < 256; i++) {
        if (!(pml4->entries[i] & PAGE_PRESENT)) continue;

        page_table_t* pdpt = (page_table_t*)PHYS_TO_VIRT(PTE_GET_ADDR(pml4->entries[i]));

        for (int j = 0; j < 512; j++) {
            if (!(pdpt->entries[j] & PAGE_PRESENT)) continue;

            page_table_t* pd = (page_table_t*)PHYS_TO_VIRT(PTE_GET_ADDR(pdpt->entries[j]));

            for (int k = 0; k < 512; k++) {
                if (!(pd->entries[k] & PAGE_PRESENT)) continue;

                page_table_t* pt = (page_table_t*)PHYS_TO_VIRT(PTE_GET_ADDR(pd->entries[k]));

                for (int l = 0; l < 512; l++) {
                    u64 entry = pt->entries[l];

                    if ((entry & PAGE_VALID) && (entry & PAGE_OWNED))
                        pmm_free((void*)PTE_GET_ADDR(entry));
                }

                pmm_free(VIRT_TO_PHYS(pt));
            }

            pmm_free(VIRT_TO_PHYS(pd));
        }

        pmm_free(VIRT_TO_PHYS(pdpt));
    }

    pmm_free(space->pml4);
    pmm_free(VIRT_TO_PHYS(space));
}

void vmm_switch_space(address_space_t* space) {
    if (!space) return;
    vmm_set_cr3((u64)space->pml4);
}

static u64* vmm_get_entry(address_space_t* space, u64 v) {
    page_table_t* pml4 = (page_table_t*)space->pml4_virt;

    page_table_t* pdpt = vmm_get_next_level(pml4, PML4_INDEX(v), false, 0);
    if (!pdpt) return NULL;

    page_table_t* pd = vmm_get_next_level(pdpt, PDPT_INDEX(v), false, 0);
    if (!pd) return NULL;

    page_table_t* pt = vmm_get_next_level(pd, PD_INDEX(v), false, 0);
    if (!pt) return NULL;

    return &pt->entries[PT_INDEX(v)];
}

// Writes an entry of a user address space that has no valid one yet
static bool set_entry(address_space_t* space, u64 v, u64 value) {
    u64 flags = lock_acquire_irqsave(&vmm_lock);

    page_table_t* pml4 = (page_table_t*)space->pml4_virt;
    page_table_t* pdpt = vmm_get_next_level(pml4, PML4_INDEX(v), true, PAGE_WRITE | PAGE_USER);
    page_table_t* pd = pdpt ? vmm_get_next_level(pdpt, PDPT_INDEX(v), true, PAGE_WRITE | PAGE_USER) : NULL;
    page_table_t* pt = pd ? vmm_get_next_level(pd, PD_INDEX(v), true, PAGE_WRITE | PAGE_USER) : NULL;

    if (pt) {
        pt->entries[PT_INDEX(v)] = value;
        space->resident++;
    }

    lock_release_irqrestore(&vmm_lock, flags);

    return pt;
}

bool vmm_map(address_space_t* space, void* virt, void* phys, u64 flags) {
    if (!space) space = &kernel_space;
    if (!phys) {
        pr_warn("vmm_map: refusing to map NULL physical address at %p\n", virt);
        return false;
    }

    u64 v = (u64)virt & PAGE_MASK;
    u64 p = (u64)phys & PAGE_MASK;
    u64 old = 0;
    bool mapped = false;

    u64 irq_flags = lock_acquire_irqsave(&vmm_lock);

    page_table_t* pml4 = (page_table_t*)space->pml4_virt;
    page_table_t* pdpt = vmm_get_next_level(pml4, PML4_INDEX(v), true, PAGE_WRITE | PAGE_USER);
    page_table_t* pd = pdpt ? vmm_get_next_level(pdpt, PDPT_INDEX(v), true, PAGE_WRITE | PAGE_USER) : NULL;
    page_table_t* pt = pd ? vmm_get_next_level(pd, PD_INDEX(v), true, PAGE_WRITE | PAGE_USER) : NULL;

    if (pt) {
        old = pt->entries[PT_INDEX(v)];

        if (!(old & PAGE_VALID))
            space->resident++;

        pt->entries[PT_INDEX(v)] = PTE_CREATE(p, flags | PAGE_PRESENT);
        mapped = true;
    }

    lock_release_irqrestore(&vmm_lock, irq_flags);

    if (!mapped) {
        pr_err("vmm: cannot map %p: out of memory or inside a large page\n", virt);
        return false;
    }

    if (old & PAGE_PRESENT)
        smp_tlb_flush(space, v, 1);
    else
        vmm_invlpg((void*)v);

    return true;
}

bool vmm_map_range(address_space_t* space, void* virt, void* phys, usize pages, u64 flags) {
    u64 v = (u64)virt;
    u64 p = (u64)phys;

    for (usize i = 0; i < pages; i++) {
        if (!vmm_map(space, (void*)(v + (u64)i * PAGE_SIZE), (void*)(p + (u64)i * PAGE_SIZE), flags)) {
            vmm_unmap_range(space, virt, i);
            return false;
        }
    }

    return true;
}

static void release_range(address_space_t* space, void* virt, usize count, bool free_phys, bool free_owned) {
    if (!space) space = &kernel_space;

    u64 v = (u64)virt & PAGE_MASK;

    while (count) {
        u64 phys[UNMAP_BATCH];
        usize batch = count < UNMAP_BATCH ? count : UNMAP_BATCH;
        usize found = 0;

        u64 flags = lock_acquire_irqsave(&vmm_lock);

        for (usize i = 0; i < batch; i++) {
            u64* entry = vmm_get_entry(space, v + (u64)i * PAGE_SIZE);

            if (entry && (*entry & PAGE_VALID)) {
                // A shared page may be mapped next to device memory, which
                // must not be freed
                phys[found++] = !free_owned || (*entry & PAGE_OWNED) ? PTE_GET_ADDR(*entry) : 0;
                *entry = 0;
                space->resident--;
            }
        }

        lock_release_irqrestore(&vmm_lock, flags);

        if (found) {
            smp_tlb_flush(space, v, batch);

            if (free_phys) {
                for (usize i = 0; i < found; i++)
                    pmm_free((void*)phys[i]);
            }
        }

        v += (u64)batch * PAGE_SIZE;
        count -= batch;
    }
}

void vmm_release_range(address_space_t* space, void* virt, usize count, bool free_phys) {
    release_range(space, virt, count, free_phys, false);
}

// The end of the address range covered by the entry for `v` at a level
static u64 level_end(u64 v, int level) {
    u64 size = 1ULL << (12 + (level - 1) * 9);

    return (v + size) & ~(size - 1);
}

// Finds the first valid entry at or after *v and below `end`. Skips ranges
// without page tables, so that large sparse mappings cost little. The caller
// holds vmm_lock.
static u64* next_entry(address_space_t* space, u64* v, u64 end) {
    while (*v < end) {
        page_table_t* table = (page_table_t*)space->pml4_virt;
        int level = 4;

        while (level > 1) {
            u64 entry = table->entries[(*v >> (12 + (level - 1) * 9)) & 0x1FF];

            if (!(entry & PAGE_PRESENT)) break;

            table = (page_table_t*)PHYS_TO_VIRT(PTE_GET_ADDR(entry));
            level--;
        }

        if (level == 1) {
            u64* entry = &table->entries[PT_INDEX(*v)];

            if (*entry & PAGE_VALID) return entry;
        }

        *v = level_end(*v, level);
    }

    return NULL;
}

u64 vmm_get_entry_value(address_space_t* space, u64 v) {
    u64 flags = lock_acquire_irqsave(&vmm_lock);
    u64* entry = vmm_get_entry(space, v);
    u64 value = entry && (*entry & PAGE_VALID) ? *entry : 0;

    lock_release_irqrestore(&vmm_lock, flags);

    return value;
}

void vmm_zap_range(address_space_t* space, u64 start, u64 end) {
    while (start < end) {
        u64 flags = lock_acquire_irqsave(&vmm_lock);
        u64* entry = next_entry(space, &start, end);

        lock_release_irqrestore(&vmm_lock, flags);

        if (!entry) return;

        u64 pages = (end - start) / PAGE_SIZE;

        if (pages > UNMAP_BATCH)
            pages = UNMAP_BATCH;

        release_range(space, (void*)start, pages, true, true);
        start += pages * PAGE_SIZE;
    }
}

void vmm_protect_range(address_space_t* space, u64 start, u64 end, u64 page_flags) {
    u64 first = start;
    bool changed = false;
    u64* entry;

    for (;;) {
        u64 flags = lock_acquire_irqsave(&vmm_lock);

        entry = next_entry(space, &start, end);

        if (entry)
            *entry = (*entry & PAGE_KEEP) | page_flags;

        lock_release_irqrestore(&vmm_lock, flags);

        if (!entry) break;

        changed = true;
        start += PAGE_SIZE;
    }

    if (changed)
        smp_tlb_flush(space, first, (end - first) / PAGE_SIZE);
}

bool vmm_copy_range(address_space_t* dst, address_space_t* src, u64 start, u64 end, bool cow) {
    u64 v = start;
    bool ok = true;

    while (ok) {
        u64 flags = lock_acquire_irqsave(&vmm_lock);
        u64* entry = next_entry(src, &v, end);
        u64 value = 0;

        if (entry) {
            if (cow)
                *entry &= ~PAGE_WRITE;

            value = *entry;
        }

        lock_release_irqrestore(&vmm_lock, flags);

        if (!entry) break;

        void* phys = (void*)PTE_GET_ADDR(value);

        if (value & PAGE_OWNED)
            pmm_get_page(phys);

        ok = set_entry(dst, v, value);

        if (!ok && (value & PAGE_OWNED))
            pmm_free(phys);

        v += PAGE_SIZE;
    }

    // Also after a failure: the source may have lost write access
    if (cow)
        smp_tlb_flush(src, start, (end - start) / PAGE_SIZE);

    return ok;
}

bool vmm_move_range(address_space_t* space, u64 from, u64 to, u64 length) {
    u64 end = from + length;
    u64 first = from;
    u64 offset = to - from;
    bool ok = true;

    while (ok) {
        u64 flags = lock_acquire_irqsave(&vmm_lock);
        u64* entry = next_entry(space, &from, end);
        u64 value = entry ? *entry : 0;

        lock_release_irqrestore(&vmm_lock, flags);

        if (!entry) break;

        ok = set_entry(space, from + offset, value);

        if (ok) {
            flags = lock_acquire_irqsave(&vmm_lock);
            *entry = 0;
            space->resident--;
            lock_release_irqrestore(&vmm_lock, flags);
        }

        from += PAGE_SIZE;
    }

    smp_tlb_flush(space, first, length / PAGE_SIZE);

    return ok;
}

void vmm_unmap(address_space_t* space, void* virt) {
    vmm_release_range(space, virt, 1, false);
}

void vmm_unmap_range(address_space_t* space, void* virt, usize pages) {
    vmm_release_range(space, virt, pages, false);
}

void* vmm_get_physical(address_space_t* space, void* virt) {
    if (!space) space = &kernel_space;

    void* phys = NULL;
    u64 v = (u64)virt;
    u64 flags = lock_acquire_irqsave(&vmm_lock);
    page_table_t* table = (page_table_t*)space->pml4_virt;

    for (int level = 4; level >= 1; level--) {
        int shift = 12 + (level - 1) * 9;
        u64 entry = table->entries[(v >> shift) & 0x1FF];

        if (!(entry & PAGE_PRESENT)) break;

        if (level == 1 || vmm_is_large(entry, level)) {
            u64 offset = v & ((1ULL << shift) - 1);

            phys = (void*)((PTE_GET_ADDR(entry) & ~((1ULL << shift) - 1)) | (offset & PAGE_MASK));
            break;
        }

        table = (page_table_t*)PHYS_TO_VIRT(PTE_GET_ADDR(entry));
    }

    lock_release_irqrestore(&vmm_lock, flags);

    return phys;
}

bool vmm_is_mapped(address_space_t* space, void* virt) {
    return vmm_get_physical(space, virt) != NULL;
}

void* vmm_alloc_page(address_space_t* space, void* virt, u64 flags) {
    void* phys = pmm_alloc();
    if (!phys) return NULL;

    if (!vmm_map(space, virt, phys, flags | PAGE_OWNED)) {
        pmm_free(phys);
        return NULL;
    }

    return virt;
}

void* vmm_alloc_pages(address_space_t* space, void* virt, usize count, u64 flags) {
    void* phys = pmm_alloc_pages(count);
    if (!phys) return NULL;

    if (!vmm_map_range(space, virt, phys, count, flags | PAGE_OWNED)) {
        pmm_free_pages(phys, count);
        return NULL;
    }

    return virt;
}

void vmm_free_page(address_space_t* space, void* virt) {
    vmm_release_range(space, virt, 1, true);
}

void vmm_free_pages(address_space_t* space, void* virt, usize count) {
    vmm_release_range(space, virt, count, true);
}

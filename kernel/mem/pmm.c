#include <nucleus/kernel.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/boot/limine_req.h>
#include <nucleus/mem/pagemap.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/util/spinlock.h>

// How many cached pages are given up at once when memory runs out
#define RECLAIM_PAGES 256

static u8* bitmap = NULL;
static u64 bitmap_size = 0;
static u64 total_pages = 0;
static u64 ram_pages = 0;
static u64 used_pages = 0;
static bool reclaimed = false;


// Extra references to each page: 0 for a page with a single owner
static u32* page_refs = NULL;

// No page below this one is free
static u64 first_free = 0;

static u64 highest_addr = 0;
static spinlock_t pmm_lock = SPINLOCK_INIT;


extern u64 hhdm_offset;
extern struct limine_memmap_response* memmap;


#define PHYS_TO_VIRT(addr) ((void*)((u64)(addr) + hhdm_offset))
#define VIRT_TO_PHYS(addr) ((u64)(addr) - hhdm_offset)




void* pmm_get_end_of_memory(void) {
    return (void*)highest_addr;
}




static bool is_ram(u64 type) {
    return type == LIMINE_MEMMAP_USABLE ||
           type == LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE ||
           type == LIMINE_MEMMAP_EXECUTABLE_AND_MODULES;
}

static inline void bitmap_set(u64 page) {
    bitmap[page / 8] |= (1 << (page % 8));

}

static inline void bitmap_clear(u64 page) {
    bitmap[page / 8] &= ~(1 << (page % 8));
}

static inline bool bitmap_test(u64 page) {
    return bitmap[page / 8] & (1 << (page % 8));
}


static cstr type_name(u64 type) {
    switch (type) {
    case LIMINE_MEMMAP_USABLE: return "usable";
    case LIMINE_MEMMAP_ACPI_RECLAIMABLE: return "acpi tables";
    case LIMINE_MEMMAP_ACPI_NVS: return "acpi nvs";
    case LIMINE_MEMMAP_BAD_MEMORY: return "bad";
    case LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE: return "bootloader";
    case LIMINE_MEMMAP_EXECUTABLE_AND_MODULES: return "kernel and modules";
    case LIMINE_MEMMAP_FRAMEBUFFER: return "framebuffer";
    default: return "reserved";
    }
}

int pmm_init(void) {
    if (!memmap) {
        pr_crit("pmm: no memory map available\n");
        return -1;
    }

    pr_debug("pmm: initializing physical memory manager...\n");

    
    for (u64 i = 0; i < memmap->entry_count; i++) {
        struct limine_memmap_entry* entry = memmap->entries[i];
        u64 top = entry->base + entry->length;

        pr_debug("pmm: 0x%012llx-0x%012llx %s\n", entry->base, top, type_name(entry->type));

        if (top > highest_addr) {
            highest_addr = top;
        }

        // Reserved regions can lie far above RAM, so they do not count here
        if (is_ram(entry->type)) {
            ram_pages += entry->length / PAGE_SIZE;

            if (top / PAGE_SIZE > total_pages)
                total_pages = top / PAGE_SIZE;
        }
    }

    bitmap_size = (total_pages + 7) / 8;

    pr_info("pmm: total memory: %llu MB\n", ram_pages * PAGE_SIZE / (1024 * 1024));
    pr_info("pmm: total pages: %llu\n", ram_pages);
    pr_info("pmm: bitmap size: %llu KB\n", bitmap_size / 1024);

    bitmap = NULL;

    
    for (u64 i = 0; i < memmap->entry_count; i++) {
        struct limine_memmap_entry* entry = memmap->entries[i];

        if (entry->type == LIMINE_MEMMAP_USABLE &&
            entry->length >= bitmap_size) {

            bitmap = (u8*)PHYS_TO_VIRT(entry->base);
            pr_notice("pmm: bitmap placed at phys 0x%llx\n", entry->base);
            break;
        }
    }

    if (!bitmap) {
        pr_crit("pmm: Could not find space for bitmap\n");
        return -1;
    }

    
    memset(bitmap, 0xFF, bitmap_size);
    used_pages = ram_pages;

    
    for (u64 i = 0; i < memmap->entry_count; i++) {
        struct limine_memmap_entry* entry = memmap->entries[i];

        if (entry->type == LIMINE_MEMMAP_USABLE) {
            u64 base_page = entry->base / PAGE_SIZE;
            u64 page_count = entry->length / PAGE_SIZE;

            for (u64 j = 0; j < page_count; j++) {
                u64 page = base_page + j;

                if (page < total_pages) {
                    bitmap_clear(page);
                    used_pages--;
                }
            }
        }
    }

    
    u64 bitmap_phys = VIRT_TO_PHYS((u64)bitmap);
    u64 bitmap_pages = (bitmap_size + PAGE_SIZE - 1) / PAGE_SIZE;
    u64 bitmap_base_page = bitmap_phys / PAGE_SIZE;

    for (u64 i = 0; i < bitmap_pages; i++) {
        u64 page = bitmap_base_page + i;

        if (page < total_pages && !bitmap_test(page)) {
            bitmap_set(page);
            used_pages++;
        }
    }

    
    for (u64 i = 0; i < memmap->entry_count; i++) {
        struct limine_memmap_entry* entry = memmap->entries[i];

        if (entry->type == LIMINE_MEMMAP_EXECUTABLE_AND_MODULES ||
            entry->type == LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE) {

            u64 base_page = entry->base / PAGE_SIZE;
            u64 page_count = (entry->length + PAGE_SIZE - 1) / PAGE_SIZE;

            for (u64 j = 0; j < page_count; j++) {
                u64 page = base_page + j;

                if (page < total_pages && !bitmap_test(page)) {
                    bitmap_set(page);
                    used_pages++;
                }
            }
        }
    }

    void* refs = pmm_alloc_pages((total_pages * sizeof(u32) + PAGE_SIZE - 1) / PAGE_SIZE);
    if (!refs) {
        pr_crit("pmm: no memory for page reference counts\n");
        return -1;
    }

    page_refs = PHYS_TO_VIRT(refs);

    pr_notice("pmm: initalized\n");
    return 0;
}




u64 pmm_reclaim_bootloader(void) {
    if (reclaimed || !bitmap || !memmap) return 0;

    u64 count = 0;
    u64 flags = lock_acquire_irqsave(&pmm_lock);

    for (u64 i = 0; i < memmap->entry_count; i++) {
        struct limine_memmap_entry* entry = memmap->entries[i];

        if (entry->type != LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE)
            continue;

        u64 first = entry->base / PAGE_SIZE;
        u64 end = first + entry->length / PAGE_SIZE;

        // Page 0 stays reserved: its address doubles as the failure value
        for (u64 page = first ? first : 1; page < end && page < total_pages; page++) {
            if (!bitmap_test(page)) continue;

            bitmap_clear(page);
            used_pages--;
            count++;

            if (page < first_free)
                first_free = page;
        }
    }

    reclaimed = true;
    lock_release_irqrestore(&pmm_lock, flags);

    return count;
}

static void* pmm_alloc_locked(void) {
    for (u64 i = first_free; i < total_pages; i++) {
        // Skip eight used pages at a time
        if (!(i % 8) && bitmap[i / 8] == 0xFF) {
            i += 7;
            continue;
        }

        if (!bitmap_test(i)) {
            bitmap_set(i);
            used_pages++;
            first_free = i + 1;

            return (void*)(i * PAGE_SIZE);
        }
    }

    first_free = total_pages;

    return NULL;
}

static void* pmm_alloc_pages_locked(usize count) {
    if (count == 0) return NULL;
    if (count == 1) return pmm_alloc_locked();

    u64 found = 0;
    u64 start = 0;

    for (u64 i = first_free; i < total_pages; i++) {
        if (!bitmap_test(i)) {
            if (!found) start = i;

            found++;

            if (found == count) {
                for (u64 j = 0; j < count; j++) {
                    bitmap_set(start + j);
                    used_pages++;
                }

                return (void*)(start * PAGE_SIZE);
            }
        } else {
            found = 0;
        }
    }

    return NULL;
}

static void pmm_free_locked(void* page) {
    if (!page) return;

    u64 p = (u64)page / PAGE_SIZE;

    if (p >= total_pages) return;
    if (!bitmap_test(p)) return;

    if (page_refs && page_refs[p]) {
        page_refs[p]--;
        return;
    }

    bitmap_clear(p);
    used_pages--;

    if (p < first_free)
        first_free = p;
}

static void pmm_free_pages_locked(void* page, usize count) {
    if (!page || count == 0) return;

    u64 start = (u64)page / PAGE_SIZE;

    for (usize i = 0; i < count; i++) {
        u64 p = start + i;

        if (p >= total_pages) {
            pr_warn("pmm: invalid free page\n");
            continue;
        }

        if (!bitmap_test(p)) {
            pr_warn("pmm: double free detected\n");
            continue;
        }

        bitmap_clear(p);
        used_pages--;

        if (p < first_free)
            first_free = p;
    }
}

// Pages are cleared after the lock is released, as that takes the most time
void* pmm_alloc(void) {
    return pmm_alloc_pages(1);
}

void pmm_get_page(void* page) {
    u64 p = (u64)page / PAGE_SIZE;

    if (p >= total_pages) return;

    u64 flags = lock_acquire_irqsave(&pmm_lock);
    page_refs[p]++;
    lock_release_irqrestore(&pmm_lock, flags);
}

bool pmm_page_shared(void* page) {
    u64 p = (u64)page / PAGE_SIZE;

    return p < total_pages && __atomic_load_n(&page_refs[p], __ATOMIC_ACQUIRE);
}

void* pmm_alloc_pages(usize count) {
    u64 flags = lock_acquire_irqsave(&pmm_lock);
    void* page = pmm_alloc_pages_locked(count);
    lock_release_irqrestore(&pmm_lock, flags);

    // What is cached of disks has to make room
    while (!page && count && page_cache_reclaim(RECLAIM_PAGES)) {
        flags = lock_acquire_irqsave(&pmm_lock);
        page = pmm_alloc_pages_locked(count);
        lock_release_irqrestore(&pmm_lock, flags);
    }

    if (page)
        memset(PHYS_TO_VIRT(page), 0, count * PAGE_SIZE);
    else
        pr_alert("pmm: OUT OF MEMORY (%llu pages)\n", count);

    return page;
}

void pmm_free(void* page) {
    u64 flags = lock_acquire_irqsave(&pmm_lock);
    pmm_free_locked(page);
    lock_release_irqrestore(&pmm_lock, flags);
}

void pmm_free_pages(void* page, usize count) {
    u64 flags = lock_acquire_irqsave(&pmm_lock);
    pmm_free_pages_locked(page, count);
    lock_release_irqrestore(&pmm_lock, flags);
}

u64 pmm_get_total_memory(void) {
    return ram_pages * PAGE_SIZE;
}

u64 pmm_get_used_memory(void) {
    return used_pages * PAGE_SIZE;
}

u64 pmm_get_free_memory(void) {
    return (ram_pages - used_pages) * PAGE_SIZE;
}
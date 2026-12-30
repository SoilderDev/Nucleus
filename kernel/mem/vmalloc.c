#include <nucleus/kernel.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/arch/vmm.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/util/spinlock.h>

extern u64 hhdm_offset;

#define VMALLOC_FLAGS (PAGE_PRESENT | PAGE_WRITE | PAGE_NX)
#define GUARD_SIZE PAGE_SIZE

typedef struct vm_area {
    u64 addr;
    usize pages;
    bool io;
    struct vm_area* next;
} vm_area_t;

static vm_area_t* areas = NULL;
static kmem_cache_t* area_cache = NULL;
static spinlock_t vmalloc_lock = SPINLOCK_INIT;

static bool area_insert(vm_area_t* area) {
    u64 length = (u64)area->pages * PAGE_SIZE + GUARD_SIZE;
    u64 addr = VMALLOC_START;
    vm_area_t** link = &areas;

    while (*link) {
        if ((*link)->addr - addr >= length)
            break;

        addr = (*link)->addr + (u64)(*link)->pages * PAGE_SIZE + GUARD_SIZE;
        link = &(*link)->next;
    }

    if (!*link && VMALLOC_END - addr < length)
        return false;

    area->addr = addr;
    area->next = *link;
    *link = area;

    return true;
}

static vm_area_t** area_find(const void* ptr) {
    vm_area_t** link = &areas;

    while (*link && (*link)->addr != (u64)ptr)
        link = &(*link)->next;

    return *link ? link : NULL;
}

static void area_release(vm_area_t** link) {
    vm_area_t* area = *link;

    vmm_release_range(NULL, (void*)area->addr, area->pages, !area->io);
    *link = area->next;
}

static void area_unmap(u64 addr, usize pages) {
    vmm_release_range(NULL, (void*)addr, pages, true);
}

static bool area_map(vm_area_t* area) {
    for (usize i = 0; i < area->pages; i++) {
        void* virt = (void*)(area->addr + (u64)i * PAGE_SIZE);

        if (!vmm_alloc_page(NULL, virt, VMALLOC_FLAGS)) {
            area_unmap(area->addr, i);
            return false;
        }
    }

    return true;
}

int vmalloc_init(void) {
    u64 hhdm_end = hhdm_offset + (u64)pmm_get_end_of_memory();

    if (hhdm_offset < VMALLOC_END && hhdm_end > VMALLOC_START) {
        pr_crit("vmalloc: region overlaps the hhdm\n");
        return -1;
    }

    area_cache = kmem_cache_create("vm_area", sizeof(vm_area_t), 0, NULL);
    if (!area_cache) {
        pr_crit("vmalloc: failed to create area cache\n");
        return -1;
    }

    pr_notice("vmalloc: ready at 0x%llx\n", VMALLOC_START);
    return 0;
}

void* vmalloc(usize size) {
    if (!size || !area_cache || size > pmm_get_free_memory()) return NULL;

    vm_area_t* area = kmem_cache_alloc(area_cache);
    if (!area) return NULL;

    area->pages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    area->io = false;

    u64 flags = lock_acquire_irqsave(&vmalloc_lock);

    bool ok = area_insert(area);

    if (ok && !area_map(area)) {
        vm_area_t** link = area_find((void*)area->addr);
        *link = area->next;
        ok = false;
    }

    lock_release_irqrestore(&vmalloc_lock, flags);

    if (!ok) {
        pr_err("vmalloc: failed to allocate %llu bytes\n", (u64)size);
        kmem_cache_free(area_cache, area);
        return NULL;
    }

    return (void*)area->addr;
}

void* vzalloc(usize size) {
    void* ptr = vmalloc(size);

    if (ptr)
        memset(ptr, 0, size);

    return ptr;
}

static void area_free(void* ptr, bool io) {
    u64 flags = lock_acquire_irqsave(&vmalloc_lock);
    vm_area_t** link = area_find(ptr);
    vm_area_t* area = NULL;

    if (link && (*link)->io == io) {
        area = *link;
        area_release(link);
    }

    lock_release_irqrestore(&vmalloc_lock, flags);

    if (!area) {
        pr_err("vmalloc: invalid free of %p\n", ptr);
        return;
    }

    kmem_cache_free(area_cache, area);
}

void vfree(void* ptr) {
    if (ptr)
        area_free(ptr, false);
}

static void* ioremap_flags(u64 phys, usize size, u64 map_flags) {
    if (!phys || !size || !area_cache) return NULL;

    u64 offset = phys & (PAGE_SIZE - 1);
    u64 base = phys - offset;

    vm_area_t* area = kmem_cache_alloc(area_cache);
    if (!area) return NULL;

    area->pages = (offset + size + PAGE_SIZE - 1) / PAGE_SIZE;
    area->io = true;

    u64 flags = lock_acquire_irqsave(&vmalloc_lock);

    bool ok = area_insert(area);

    if (ok && !vmm_map_range(NULL, (void*)area->addr, (void*)base, area->pages, map_flags)) {
        *area_find((void*)area->addr) = area->next;
        ok = false;
    }

    lock_release_irqrestore(&vmalloc_lock, flags);

    if (!ok) {
        pr_err("vmalloc: failed to map 0x%llx\n", phys);
        kmem_cache_free(area_cache, area);
        return NULL;
    }

    return (void*)(area->addr + offset);
}

void* ioremap(u64 phys, usize size) {
    return ioremap_flags(phys, size, VMALLOC_FLAGS | PAGE_NOCACHE | PAGE_WRITETHROUGH);
}

void* ioremap_cache(u64 phys, usize size) {
    return ioremap_flags(phys, size, VMALLOC_FLAGS);
}

void* ioremap_wc(u64 phys, usize size) {
    return ioremap_flags(phys, size, VMALLOC_FLAGS | PAGE_WRITECOMBINE);
}

void iounmap(void* ptr) {
    if (ptr)
        area_free((void*)((u64)ptr & PAGE_MASK), true);
}

void* vmap(const u64* pages, usize count) {
    if (!count || !area_cache) return NULL;

    vm_area_t* area = kmem_cache_alloc(area_cache);
    if (!area) return NULL;

    area->pages = count;
    area->io = true;

    u64 flags = lock_acquire_irqsave(&vmalloc_lock);
    bool ok = area_insert(area);

    if (ok) {
        usize done = 0;

        while (done < count &&
               vmm_map(NULL, (void*)(area->addr + (u64)done * PAGE_SIZE), (void*)pages[done],
                       VMALLOC_FLAGS | (pages[done] & PAGE_WRITECOMBINE)))
            done++;

        if (done < count) {
            vmm_release_range(NULL, (void*)area->addr, done, false);
            *area_find((void*)area->addr) = area->next;
            ok = false;
        }
    }

    lock_release_irqrestore(&vmalloc_lock, flags);

    if (!ok) {
        kmem_cache_free(area_cache, area);
        return NULL;
    }

    return (void*)area->addr;
}

void vunmap(void* ptr) {
    iounmap(ptr);
}

usize vsize(const void* ptr) {
    u64 flags = lock_acquire_irqsave(&vmalloc_lock);
    vm_area_t** link = area_find(ptr);
    usize size = link ? (*link)->pages * PAGE_SIZE : 0;
    lock_release_irqrestore(&vmalloc_lock, flags);

    return size;
}

bool is_vmalloc_addr(const void* ptr) {
    return (u64)ptr >= VMALLOC_START && (u64)ptr < VMALLOC_END;
}

void* kvmalloc(usize size) {
    if (size <= KMALLOC_MAX_CACHE_SIZE)
        return kmalloc(size);

    void* ptr = kmalloc(size);

    return ptr ? ptr : vmalloc(size);
}

void* kvzalloc(usize size) {
    void* ptr = kvmalloc(size);

    if (ptr)
        memset(ptr, 0, size);

    return ptr;
}

void kvfree(void* ptr) {
    if (is_vmalloc_addr(ptr))
        vfree(ptr);
    else
        kfree(ptr);
}

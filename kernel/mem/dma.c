#include <nucleus/kernel.h>
#include <nucleus/string.h>
#include <nucleus/mem/dma.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/mem/slab.h>
#include <nucleus/util/spinlock.h>

extern u64 hhdm_offset;

static usize to_pages(usize size) {
    return (size + PAGE_SIZE - 1) / PAGE_SIZE;
}

void* dma_alloc_coherent(usize size, u64 mask, u64* dma) {
    u64 phys = (u64)pmm_alloc_pages(to_pages(size));

    if (!phys) return NULL;

    // The lowest free pages are taken first, so there are none further down
    if (phys + size - 1 > mask) {
        pmm_free_pages((void*)phys, to_pages(size));
        return NULL;
    }

    *dma = phys;

    return (void*)(phys + hhdm_offset);
}

void dma_free_coherent(void* memory, usize size) {
    if (memory)
        pmm_free_pages((void*)((u64)memory - hhdm_offset), to_pages(size));
}

bool dma_map(const void* memory, usize size, u64 mask, u64* dma) {
    u64 phys = (u64)memory - hhdm_offset;

    if ((u64)memory < hhdm_offset || phys + size > (u64)pmm_get_end_of_memory() || phys + size - 1 > mask) return false;

    *dma = phys;

    return true;
}

// Pools ---------------------------------------------------------------------------

struct pool_page {
    void* memory;
    struct pool_page* next;
};

struct dma_pool {
    spinlock_t lock;
    usize size;
    u64 mask;
    void* free;                     // blocks, each with a pointer to the next one
    struct pool_page* pages;
};

struct dma_pool* dma_pool_create(usize size, usize align, u64 mask) {
    if (size < sizeof(void*))
        size = sizeof(void*);

    size = (size + align - 1) & ~(align - 1);
    if (size > PAGE_SIZE) return NULL;

    struct dma_pool* pool = kzalloc(sizeof(*pool));
    if (!pool) return NULL;

    lock_init(&pool->lock);
    pool->size = size;
    pool->mask = mask;

    return pool;
}

void dma_pool_destroy(struct dma_pool* pool) {
    if (!pool) return;

    while (pool->pages) {
        struct pool_page* page = pool->pages;

        pool->pages = page->next;
        dma_free_coherent(page->memory, PAGE_SIZE);
        kfree(page);
    }

    kfree(pool);
}

static bool add_page(struct dma_pool* pool) {
    struct pool_page* page = kmalloc(sizeof(*page));
    u64 dma;

    if (!page) return false;

    page->memory = dma_alloc_coherent(PAGE_SIZE, pool->mask, &dma);

    if (!page->memory) {
        kfree(page);
        return false;
    }

    u64 flags = lock_acquire_irqsave(&pool->lock);

    for (usize at = 0; at + pool->size <= PAGE_SIZE; at += pool->size) {
        void** block = (void**)((u8*)page->memory + at);

        *block = pool->free;
        pool->free = block;
    }

    page->next = pool->pages;
    pool->pages = page;
    lock_release_irqrestore(&pool->lock, flags);

    return true;
}

void* dma_pool_zalloc(struct dma_pool* pool, u64* dma) {
    for (;;) {
        u64 flags = lock_acquire_irqsave(&pool->lock);
        void** block = pool->free;

        if (block)
            pool->free = *block;

        lock_release_irqrestore(&pool->lock, flags);

        if (block) {
            memset(block, 0, pool->size);
            *dma = (u64)block - hhdm_offset;
            return block;
        }

        if (!add_page(pool)) return NULL;
    }
}

void dma_pool_free(struct dma_pool* pool, void* block) {
    if (!block) return;

    u64 flags = lock_acquire_irqsave(&pool->lock);

    *(void**)block = pool->free;
    pool->free = block;
    lock_release_irqrestore(&pool->lock, flags);
}

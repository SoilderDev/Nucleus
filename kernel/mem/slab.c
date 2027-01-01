#include <nucleus/kernel.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/mem/slab.h>
#include <nucleus/util/spinlock.h>

extern u64 hhdm_offset;

#define PHYS_TO_VIRT(addr) ((void*)((u64)(addr) + hhdm_offset))
#define VIRT_TO_PHYS(addr) ((u64)(addr) - hhdm_offset)

#define CACHE_NAME_LEN 32
#define SLAB_MIN_ALIGN 8
#define SLAB_MAX_ORDER 3
#define SLAB_MIN_OBJECTS 8
#define SLAB_MAX_EMPTY 1

#define KPAGE_UNUSED 0
#define KPAGE_SLAB   1
#define KPAGE_TAIL   2
#define KPAGE_LARGE  3

#define LEAF_BITS  6
#define LEVEL_BITS 9
#define LEAF_MASK  ((1ULL << LEAF_BITS) - 1)
#define LEVEL_MASK ((1ULL << LEVEL_BITS) - 1)
#define PFN_BITS   (LEAF_BITS + 3 * LEVEL_BITS)

typedef struct kpage {
    struct kpage* head;
    struct kpage* next;
    struct kpage* prev;
    void* freelist;
    kmem_cache_t* cache;
    usize inuse;
    u32 pages;
    u32 type;
    u64 base_pfn;
} kpage_t;

_Static_assert((sizeof(kpage_t) << LEAF_BITS) <= PAGE_SIZE, "kpage_t leaf too large");

struct kmem_cache {
    char name[CACHE_NAME_LEN];
    usize object_size;
    usize size;
    usize free_offset;
    usize order;
    usize objects;
    usize empty_count;
    usize slab_count;
    usize used_objects;
    void (*ctor)(void*);
    kpage_t* partial;
    kpage_t* full;
    kpage_t* empty;
    kmem_cache_t* next;
};

static const usize kmalloc_sizes[] = {
    8, 16, 32, 64, 96, 128, 192, 256, 512, 1024, 2048, 4096, KMALLOC_MAX_CACHE_SIZE
};

static const cstr kmalloc_names[] = {
    "kmalloc-8", "kmalloc-16", "kmalloc-32", "kmalloc-64", "kmalloc-96",
    "kmalloc-128", "kmalloc-192", "kmalloc-256", "kmalloc-512", "kmalloc-1k",
    "kmalloc-2k", "kmalloc-4k", "kmalloc-8k"
};

#define KMALLOC_CACHE_COUNT (sizeof(kmalloc_sizes) / sizeof(kmalloc_sizes[0]))

static kmem_cache_t kmalloc_caches[KMALLOC_CACHE_COUNT];
static kmem_cache_t* cache_list = NULL;
static void* page_root[1 << LEVEL_BITS];
static spinlock_t slab_lock = SPINLOCK_INIT;

static inline usize align_up(usize value, usize align) {
    return (value + align - 1) & ~(align - 1);
}

static void* table_next(void** table, usize index, bool create) {
    if (!table[index] && create) {
        void* phys = pmm_alloc();
        if (!phys) return NULL;

        table[index] = PHYS_TO_VIRT(phys);
    }

    return table[index];
}

static kpage_t* kpage_get(u64 pfn, bool create) {
    if (pfn >> PFN_BITS) return NULL;

    void** level = table_next(page_root, (pfn >> (LEAF_BITS + 2 * LEVEL_BITS)) & LEVEL_MASK, create);
    if (!level) return NULL;

    level = table_next(level, (pfn >> (LEAF_BITS + LEVEL_BITS)) & LEVEL_MASK, create);
    if (!level) return NULL;

    kpage_t* leaf = table_next(level, (pfn >> LEAF_BITS) & LEVEL_MASK, create);
    if (!leaf) return NULL;

    return &leaf[pfn & LEAF_MASK];
}

static kpage_t* kpage_from_ptr(const void* ptr) {
    if ((u64)ptr < hhdm_offset) return NULL;

    kpage_t* page = kpage_get(VIRT_TO_PHYS(ptr) / PAGE_SIZE, false);
    if (!page || page->type == KPAGE_UNUSED) return NULL;

    return page->type == KPAGE_TAIL ? page->head : page;
}

static void list_push(kpage_t** list, kpage_t* page) {
    page->prev = NULL;
    page->next = *list;

    if (*list)
        (*list)->prev = page;

    *list = page;
}

static void list_remove(kpage_t** list, kpage_t* page) {
    if (page->prev)
        page->prev->next = page->next;
    else
        *list = page->next;

    if (page->next)
        page->next->prev = page->prev;

    page->next = NULL;
    page->prev = NULL;
}

static inline u8* slab_base(kpage_t* head) {
    return (u8*)PHYS_TO_VIRT(head->base_pfn * PAGE_SIZE);
}

static inline void** free_pointer(kmem_cache_t* cache, void* obj) {
    return (void**)((u8*)obj + cache->free_offset);
}

static kpage_t* slab_grow(kmem_cache_t* cache) {
    usize pages = (usize)1 << cache->order;

    void* phys = pmm_alloc_pages(pages);
    if (!phys) return NULL;

    u64 pfn = (u64)phys / PAGE_SIZE;

    for (usize i = 0; i < pages; i++) {
        if (!kpage_get(pfn + i, true)) {
            pmm_free_pages(phys, pages);
            return NULL;
        }
    }

    kpage_t* head = kpage_get(pfn, false);
    head->type = KPAGE_SLAB;
    head->head = head;
    head->cache = cache;
    head->pages = pages;
    head->base_pfn = pfn;
    head->inuse = 0;
    head->freelist = NULL;

    for (usize i = 1; i < pages; i++) {
        kpage_t* tail = kpage_get(pfn + i, false);
        tail->type = KPAGE_TAIL;
        tail->head = head;
    }

    u8* base = (u8*)PHYS_TO_VIRT(phys);

    for (usize i = cache->objects; i > 0; i--) {
        void* obj = base + (i - 1) * cache->size;

        if (cache->ctor)
            cache->ctor(obj);

        *free_pointer(cache, obj) = head->freelist;
        head->freelist = obj;
    }

    cache->slab_count++;

    return head;
}

static void slab_release(kmem_cache_t* cache, kpage_t* head) {
    usize pages = head->pages;
    u64 pfn = head->base_pfn;

    for (usize i = 0; i < pages; i++)
        memset(kpage_get(pfn + i, false), 0, sizeof(kpage_t));

    pmm_free_pages((void*)(pfn * PAGE_SIZE), pages);
    cache->slab_count--;
}

static void* cache_alloc_locked(kmem_cache_t* cache) {
    kpage_t* page = cache->partial;

    if (!page) {
        page = cache->empty;

        if (page) {
            list_remove(&cache->empty, page);
            cache->empty_count--;
        } else {
            page = slab_grow(cache);
            if (!page) return NULL;
        }

        list_push(&cache->partial, page);
    }

    void* obj = page->freelist;
    page->freelist = *free_pointer(cache, obj);
    page->inuse++;
    cache->used_objects++;

    if (page->inuse == cache->objects) {
        list_remove(&cache->partial, page);
        list_push(&cache->full, page);
    }

    return obj;
}

static void cache_free_locked(kpage_t* page, void* obj) {
    kmem_cache_t* cache = page->cache;

    usize offset = (u8*)obj - slab_base(page);

    if (offset % cache->size || offset / cache->size >= cache->objects) {
        pr_crit("slab: %s: invalid free of %p\n", cache->name, obj);
        return;
    }

    if (!page->inuse || page->freelist == obj) {
        pr_crit("slab: %s: double free of %p\n", cache->name, obj);
        return;
    }

    if (page->inuse == cache->objects) {
        list_remove(&cache->full, page);
        list_push(&cache->partial, page);
    }

    *free_pointer(cache, obj) = page->freelist;
    page->freelist = obj;
    page->inuse--;
    cache->used_objects--;

    if (page->inuse)
        return;

    list_remove(&cache->partial, page);

    if (cache->empty_count < SLAB_MAX_EMPTY) {
        list_push(&cache->empty, page);
        cache->empty_count++;
    } else {
        slab_release(cache, page);
    }
}

static void cache_shrink_locked(kmem_cache_t* cache) {
    while (cache->empty) {
        kpage_t* page = cache->empty;
        list_remove(&cache->empty, page);
        cache->empty_count--;
        slab_release(cache, page);
    }
}

static void cache_setup(kmem_cache_t* cache, cstr name, usize size, usize align, void (*ctor)(void*)) {
    memset(cache, 0, sizeof(*cache));
    strncpy(cache->name, name, CACHE_NAME_LEN - 1);

    if (align < SLAB_MIN_ALIGN)
        align = SLAB_MIN_ALIGN;

    usize raw = size < sizeof(void*) ? sizeof(void*) : size;

    if (ctor) {
        cache->free_offset = align_up(size, sizeof(void*));
        raw = cache->free_offset + sizeof(void*);
    }

    cache->object_size = size;
    cache->size = align_up(raw, align);
    cache->ctor = ctor;

    while (cache->order < SLAB_MAX_ORDER &&
           ((usize)PAGE_SIZE << cache->order) / cache->size < SLAB_MIN_OBJECTS)
        cache->order++;

    cache->objects = ((usize)PAGE_SIZE << cache->order) / cache->size;
}

static void cache_register(kmem_cache_t* cache) {
    u64 flags = lock_acquire_irqsave(&slab_lock);

    cache->next = cache_list;
    cache_list = cache;

    lock_release_irqrestore(&slab_lock, flags);
}

int kmem_cache_init(void) {
    for (usize i = 0; i < KMALLOC_CACHE_COUNT; i++) {
        usize size = kmalloc_sizes[i];
        usize align = size & (~size + 1);

        if (align > PAGE_SIZE)
            align = PAGE_SIZE;

        cache_setup(&kmalloc_caches[i], kmalloc_names[i], size, align, NULL);

        cache_register(&kmalloc_caches[i]);
    }

    pr_notice("slab: kmalloc caches ready\n");
    return 0;
}

kmem_cache_t* kmem_cache_create(cstr name, usize size, usize align, void (*ctor)(void*)) {
    if (!name || !size || size > KMALLOC_MAX_CACHE_SIZE) return NULL;
    if (align > PAGE_SIZE || (align & (align - 1))) return NULL;

    kmem_cache_t* cache = kmalloc(sizeof(kmem_cache_t));
    if (!cache) return NULL;

    cache_setup(cache, name, size, align, ctor);
    cache_register(cache);

    return cache;
}

bool kmem_cache_destroy(kmem_cache_t* cache) {
    if (!cache) return false;
    if (cache >= kmalloc_caches && cache < kmalloc_caches + KMALLOC_CACHE_COUNT) return false;

    u64 flags = lock_acquire_irqsave(&slab_lock);

    if (cache->used_objects) {
        pr_err("slab: %s: destroy with %llu live objects\n", cache->name, (u64)cache->used_objects);
        lock_release_irqrestore(&slab_lock, flags);
        return false;
    }

    cache_shrink_locked(cache);

    kmem_cache_t** link = &cache_list;

    while (*link && *link != cache)
        link = &(*link)->next;

    if (*link)
        *link = cache->next;

    lock_release_irqrestore(&slab_lock, flags);

    kfree(cache);
    return true;
}

void* kmem_cache_alloc(kmem_cache_t* cache) {
    if (!cache) return NULL;

    u64 flags = lock_acquire_irqsave(&slab_lock);
    void* obj = cache_alloc_locked(cache);
    lock_release_irqrestore(&slab_lock, flags);

    return obj;
}

void* kmem_cache_zalloc(kmem_cache_t* cache) {
    void* obj = kmem_cache_alloc(cache);

    if (obj)
        memset(obj, 0, cache->object_size);

    return obj;
}

void kmem_cache_free(kmem_cache_t* cache, void* obj) {
    if (!cache || !obj) return;

    u64 flags = lock_acquire_irqsave(&slab_lock);
    kpage_t* page = kpage_from_ptr(obj);

    if (page && page->type == KPAGE_SLAB && page->cache == cache)
        cache_free_locked(page, obj);
    else
        pr_err("slab: %s: %p does not belong to this cache\n", cache->name, obj);

    lock_release_irqrestore(&slab_lock, flags);
}

void kmem_cache_shrink(kmem_cache_t* cache) {
    if (!cache) return;

    u64 flags = lock_acquire_irqsave(&slab_lock);
    cache_shrink_locked(cache);
    lock_release_irqrestore(&slab_lock, flags);
}

void kmem_cache_dump(void) {
    u64 flags = lock_acquire_irqsave(&slab_lock);

    for (kmem_cache_t* c = cache_list; c; c = c->next) {
        pr_info("slab: %s size=%llu used=%llu total=%llu slabs=%llu\n",
                c->name,
                (u64)c->size,
                (u64)c->used_objects,
                (u64)(c->slab_count * c->objects),
                (u64)c->slab_count);
    }

    lock_release_irqrestore(&slab_lock, flags);
}

static void* kmalloc_large(usize size) {
    usize pages = align_up(size, PAGE_SIZE) / PAGE_SIZE;
    void* ptr = NULL;

    u64 flags = lock_acquire_irqsave(&slab_lock);

    void* phys = pmm_alloc_pages(pages);

    if (phys) {
        kpage_t* page = kpage_get((u64)phys / PAGE_SIZE, true);

        if (page) {
            page->type = KPAGE_LARGE;
            page->head = page;
            page->pages = pages;
            ptr = PHYS_TO_VIRT(phys);
        } else {
            pmm_free_pages(phys, pages);
        }
    }

    lock_release_irqrestore(&slab_lock, flags);

    return ptr;
}

void* kmalloc(usize size) {
    if (!size || size > KMALLOC_MAX_SIZE) return NULL;

    for (usize i = 0; i < KMALLOC_CACHE_COUNT; i++) {
        if (size <= kmalloc_sizes[i])
            return kmem_cache_alloc(&kmalloc_caches[i]);
    }

    return kmalloc_large(size);
}

void* kzalloc(usize size) {
    void* ptr = kmalloc(size);

    if (ptr)
        memset(ptr, 0, size);

    return ptr;
}

void* kmalloc_array(usize count, usize size) {
    usize total;

    if (__builtin_mul_overflow(count, size, &total)) return NULL;

    return kmalloc(total);
}

void* kcalloc(usize count, usize size) {
    usize total;

    if (__builtin_mul_overflow(count, size, &total)) return NULL;

    return kzalloc(total);
}

usize ksize(const void* ptr) {
    if (!ptr) return 0;

    usize size = 0;
    u64 flags = lock_acquire_irqsave(&slab_lock);
    kpage_t* page = kpage_from_ptr(ptr);

    if (page && page->type == KPAGE_SLAB)
        size = page->cache->object_size;
    else if (page && page->type == KPAGE_LARGE)
        size = page->pages * PAGE_SIZE;

    lock_release_irqrestore(&slab_lock, flags);

    return size;
}

void* krealloc(void* ptr, usize size) {
    if (!ptr) return kmalloc(size);

    if (!size) {
        kfree(ptr);
        return NULL;
    }

    usize old = ksize(ptr);

    if (!old) {
        pr_crit("slab: krealloc of invalid pointer %p\n", ptr);
        return NULL;
    }

    if (size <= old) return ptr;

    void* new_ptr = kmalloc(size);
    if (!new_ptr) return NULL;

    memcpy(new_ptr, ptr, old);
    kfree(ptr);

    return new_ptr;
}

char* kstrdup(cstr str) {
    if (!str) return NULL;

    usize len = strlen(str) + 1;
    char* copy = kmalloc(len);

    if (copy)
        memcpy(copy, str, len);

    return copy;
}

void kfree(void* ptr) {
    if (!ptr) return;

    u64 flags = lock_acquire_irqsave(&slab_lock);
    kpage_t* page = kpage_from_ptr(ptr);

    if (page && page->type == KPAGE_SLAB) {
        cache_free_locked(page, ptr);
    } else if (page && page->type == KPAGE_LARGE && !((u64)ptr & (PAGE_SIZE - 1))) {
        usize pages = page->pages;
        memset(page, 0, sizeof(kpage_t));
        pmm_free_pages((void*)VIRT_TO_PHYS(ptr), pages);
    } else {
        pr_crit("slab: kfree of invalid pointer %p\n", ptr);
    }

    lock_release_irqrestore(&slab_lock, flags);
}

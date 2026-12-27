#ifndef _SLAB_H
#define _SLAB_H

#include <nucleus/kernel.h>

#define KMALLOC_MAX_CACHE_SIZE 8192
#define KMALLOC_MAX_SIZE (4 * 1024 * 1024)

typedef struct kmem_cache kmem_cache_t;

int kmem_cache_init(void);

kmem_cache_t* kmem_cache_create(cstr name, usize size, usize align, void (*ctor)(void*));
bool kmem_cache_destroy(kmem_cache_t* cache);
void* kmem_cache_alloc(kmem_cache_t* cache);
void* kmem_cache_zalloc(kmem_cache_t* cache);
void kmem_cache_free(kmem_cache_t* cache, void* obj);
void kmem_cache_shrink(kmem_cache_t* cache);
void kmem_cache_dump(void);

void* kmalloc(usize size);
void* kzalloc(usize size);
void* kmalloc_array(usize count, usize size);
void* kcalloc(usize count, usize size);
void* krealloc(void* ptr, usize size);
char* kstrdup(cstr str);
usize ksize(const void* ptr);
void kfree(void* ptr);

#endif // _SLAB_H

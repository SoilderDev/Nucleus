#ifndef _VMALLOC_H
#define _VMALLOC_H

#include <nucleus/kernel.h>

#define VMALLOC_START 0xFFFFC90000000000ULL
#define VMALLOC_END   0xFFFFE90000000000ULL

int vmalloc_init(void);

void* vmalloc(usize size);
void* vzalloc(usize size);
void vfree(void* ptr);
usize vsize(const void* ptr);
bool is_vmalloc_addr(const void* ptr);

void* ioremap(u64 phys, usize size);
void* ioremap_cache(u64 phys, usize size);
void* ioremap_wc(u64 phys, usize size);  // write combining, for video memory
void iounmap(void* ptr);

// Shows pages that somebody else owns in one piece, at the given physical addresses
void* vmap(const u64* pages, usize count);
void vunmap(void* ptr);

void* kvmalloc(usize size);
void* kvzalloc(usize size);
void kvfree(void* ptr);

#endif // _VMALLOC_H

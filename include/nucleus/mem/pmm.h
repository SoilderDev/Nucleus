#ifndef _PMM_H
#define _PMM_H

#include <nucleus/kernel.h>

#define PAGE_SIZE 4096

// Highest address in the memory map, including reserved regions
void* pmm_get_end_of_memory(void);

int pmm_init(void);

void* pmm_alloc(void);

void* pmm_alloc_pages(usize count);

// Drops a reference, and frees the page if it was the last one
void pmm_free(void* page);

// Adds a reference to a page from pmm_alloc(), which then has several owners
void pmm_get_page(void* page);
bool pmm_page_shared(void* page);

void pmm_free_pages(void* page, usize count);

// Frees bootloader-reclaimable memory, which nothing may use any more: see
// reclaim_boot_memory() in arch.c. Returns the number of pages freed.
u64 pmm_reclaim_bootloader(void);

u64 pmm_get_total_memory(void);
u64 pmm_get_used_memory (void);
u64 pmm_get_free_memory (void);


#endif // _PMM_H
#ifndef _DMA_H
#define _DMA_H

#include <nucleus/kernel.h>

// Memory that devices read and write on their own. A device may only reach a part
// of all memory: `mask` is the highest address it can use, such as DMA_BIT_MASK(32).
// On x86, caches need no attention.

#define DMA_BIT_MASK(bits) ((bits) >= 64 ? ~0ULL : (1ULL << (bits)) - 1)

// Whole pages with zeros, in one piece. The address for the device goes to `dma`.
void* dma_alloc_coherent(usize size, u64 mask, u64* dma);
void dma_free_coherent(void* memory, usize size);

// The address of memory from kmalloc() for a device. False if the device cannot
// reach it, or if it is other memory, such as from vmalloc() or on a stack.
bool dma_map(const void* memory, usize size, u64 mask, u64* dma);

// Many small blocks of the same size, which never cross the border of a page
struct dma_pool;

struct dma_pool* dma_pool_create(usize size, usize align, u64 mask);
void dma_pool_destroy(struct dma_pool* pool);
void* dma_pool_zalloc(struct dma_pool* pool, u64* dma);
void dma_pool_free(struct dma_pool* pool, void* block);

#endif // _DMA_H

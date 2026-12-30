#include "nv.h"

#include <nucleus/mem/dma.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/string.h>
#include <nucleus/time/timer.h>

#define PRAMIN_BASE  0x1700
#define PRAMIN       0x700000
#define FLUSH        0x70000

#define TLB_TABLES    0xB830A0
#define TLB_TABLES_HI 0xB830A4
#define TLB_COMMAND   0xB830B0
#define TLB_START     0x80000001U
#define TLB_BAR       0x6U

struct nv_range {                   // free video memory; they are in order, and never touch
    struct list_head node;
    u64 addr, size;
};

struct nv_chunk {                   // 2 MB for small things that the CPU writes as well
    struct list_head node;
    struct nv_vram vram;
    u8* map;
    u64 used[8];                    // one bit for each page
    u32 count;
};

#define CHUNK_PAGES (NV_LARGE_PAGE / PAGE_SIZE)

int nv_mem_alloc(struct nv_mem* mem, usize size) {
    size = nv_align(size, PAGE_SIZE);
    // Some registers have room for 40 bits
    mem->data = dma_alloc_coherent(size, DMA_BIT_MASK(40), &mem->addr);
    mem->size = mem->data ? size : 0;

    if (!mem->data) return -ENOMEM;

    memset(mem->data, 0, size);

    return 0;
}

void nv_mem_free(struct nv_mem* mem) {
    dma_free_coherent(mem->data, mem->size);
    *mem = (struct nv_mem) { 0 };
}

bool nv_wait(struct nv* nv, u32 reg, u32 mask, u32 value, u32 ms) {
    u64 end = ktime_get_ns() + (u64)ms * 1000000;

    for (u32 i = 0;; i++) {
        bool late = ktime_get_ns() > end;

        if ((nv_rd32(nv, reg) & mask) == value) return true;
        if (late) return false;

        if (i < 200)
            udelay(5);
        else
            timer_sleep_ms(1);
    }
}

// Video memory -------------------------------------------------------------------------------

static u32 window(struct nv* nv, u64 addr) {
    u32 base = addr >> 16;

    if (nv_rd32(nv, PRAMIN_BASE) != base)
        nv_wr32(nv, PRAMIN_BASE, base);

    return PRAMIN + (addr & 0xFFFF);
}

u32 nv_vram_rd32(struct nv* nv, u64 addr) {
    return nv_rd32(nv, window(nv, addr));
}

void nv_vram_wr32(struct nv* nv, u64 addr, u32 value) {
    nv_wr32(nv, window(nv, addr), value);
}

// From the start of a range if `up`, or from the end of one
static bool find_free(struct nv* nv, u64 size, u64 align, u64 low, u64 high, bool up, struct nv_vram* vram) {
    struct nv_range* range;
    bool found = false;

    list_for_each_entry(range, &nv->vram_free, node) {
        u64 start = range->addr > low ? range->addr : low;
        u64 end = range->addr + range->size < high ? range->addr + range->size : high;

        if (end <= start || end - start < size) continue;

        u64 addr = up ? nv_align(start, align) : nv_align_down(end - size, align);

        if (addr < start || addr + size > end) continue;

        *vram = (struct nv_vram) { addr, size };
        found = true;

        if (up) break;
    }

    return found;
}

static struct nv_range* add_range(struct list_head* after, u64 addr, u64 size) {
    struct nv_range* range = kzalloc(sizeof(*range));

    if (!range) return NULL;

    range->addr = addr;
    range->size = size;
    list_add(&range->node, after);

    return range;
}

static int take_range(struct nv* nv, const struct nv_vram* vram) {
    struct nv_range* range;

    list_for_each_entry(range, &nv->vram_free, node) {
        u64 end = range->addr + range->size, vram_end = vram->addr + vram->size;

        if (vram->addr < range->addr || vram_end > end) continue;

        // Something is left behind it, and maybe before it as well
        if (vram_end < end && !add_range(&range->node, vram_end, end - vram_end)) return -ENOMEM;

        range->size = vram->addr - range->addr;

        if (!range->size) {
            list_del(&range->node);
            kfree(range);
        }

        nv->vram_used += vram->size;

        return 0;
    }

    return -ENOSPC;
}

// Large things come from the bottom and small ones from the top, so that they do not break up
// the memory for the large ones. What the CPU does not need stays out of a small window.
static int alloc_locked(struct nv* nv, u64 size, u64 align, bool visible, struct nv_vram* vram) {
    u64 high = nv->window_base + nv->window_size;
    bool up = size >= NV_LARGE_PAGE, small_window = high < nv->vram_top;

    if (!visible && small_window && find_free(nv, size, align, high, nv->vram_top, up, vram))
        return take_range(nv, vram);

    if (!find_free(nv, size, align, nv->window_base, high, up, vram)) return -ENOSPC;

    return take_range(nv, vram);
}

int nv_vram_alloc(struct nv* nv, usize size, usize align, bool visible, struct nv_vram* vram) {
    mutex_lock(&nv->vram_lock);

    int error = alloc_locked(nv, nv_align(size, PAGE_SIZE), align, visible, vram);

    mutex_unlock(&nv->vram_lock);

    return error;
}

void nv_vram_free(struct nv* nv, struct nv_vram* vram) {
    struct list_head* after = &nv->vram_free;
    struct nv_range *range, *before = NULL, *behind = NULL;

    if (!vram->size) return;

    mutex_lock(&nv->vram_lock);

    list_for_each_entry(range, &nv->vram_free, node) {
        if (range->addr > vram->addr) {
            behind = range;
            break;
        }

        before = range;
        after = &range->node;
    }

    bool joins_before = before && before->addr + before->size == vram->addr;
    bool joins_behind = behind && vram->addr + vram->size == behind->addr;

    if (joins_before) {
        before->size += vram->size + (joins_behind ? behind->size : 0);

        if (joins_behind) {
            list_del(&behind->node);
            kfree(behind);
        }
    } else if (joins_behind) {
        behind->addr = vram->addr;
        behind->size += vram->size;
    } else if (!add_range(after, vram->addr, vram->size)) {
        nv_err(nv, "%zu bytes of video memory are lost\n", vram->size);
    }

    nv->vram_used -= vram->size;
    mutex_unlock(&nv->vram_lock);
    *vram = (struct nv_vram) { 0 };
}

void nv_vram_fini(struct nv* nv) {
    struct nv_range *range, *next;
    struct nv_chunk *chunk, *next_chunk;

    if (!nv->window_size) return;

    list_for_each_entry_safe(chunk, next_chunk, &nv->chunks, node) {
        iounmap(chunk->map);
        kfree(chunk);
    }

    list_for_each_entry_safe(range, next, &nv->vram_free, node)
        kfree(range);
}

// The window to video memory (BAR 1) -------------------------------------------------------------

// The firmware has made its first page table. There is room in it for ours, which show all of the
// video memory in its order, or as much as fits. They never change afterwards.

void nv_tlb_flush(struct nv* nv, u64 tables, bool window) {
    mutex_lock(&nv->tlb_lock);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    // What was written through the window has to be in the memory
    nv_wr32(nv, FLUSH, 1);
    nv_wait(nv, FLUSH, 2, 0, 100);
    nv_wr32(nv, TLB_TABLES, tables >> 8);
    nv_wr32(nv, TLB_TABLES_HI, tables >> 40);
    nv_wr32(nv, TLB_COMMAND, TLB_START | (window ? TLB_BAR : 0));

    if (!nv_wait(nv, TLB_COMMAND, 0x80000000, 0, 2000))
        nv_err(nv, "the page tables cannot be flushed\n");

    mutex_unlock(&nv->tlb_lock);
}

static void write_entry(struct nv* nv, u64 table, u32 index, u64 entry) {
    nv_vram_wr32(nv, table + index * 8, entry);
    nv_vram_wr32(nv, table + index * 8 + 4, entry >> 32);
}

int nv_vram_init(struct nv* nv, u64 rm_tables) {
    const struct pci_area* bar = &nv->pdev->areas[1];
    u64 low = nv_align(nv->vram_low, NV_LARGE_PAGE), size = nv_align_down(nv->vram_top, NV_LARGE_PAGE) - low;
    u64 bar_size = nv_align_down(bar->end - bar->start + 1, NV_LARGE_PAGE);
    struct nv_vram tables;

    nv->window_base = low;
    nv->window_size = size < bar_size ? size : bar_size;
    nv->vram_top = nv_align_down(nv->vram_top, NV_LARGE_PAGE);
    INIT_LIST_HEAD(&nv->vram_free);
    INIT_LIST_HEAD(&nv->chunks);

    if (!add_range(&nv->vram_free, low, size)) return -ENOMEM;

    // A table for each 512 MB, with entries for 2 MB, and two above them
    u32 count = nv_align(nv->window_size, NV_LARGE_PAGE * 256ULL) / (NV_LARGE_PAGE * 256ULL);
    int error = nv_vram_alloc(nv, (2 + count) * PAGE_SIZE, PAGE_SIZE, true, &tables);

    if (error) return error;

    for (u32 i = 0; i < (2 + count) * PAGE_SIZE; i += 4)
        nv_vram_wr32(nv, tables.addr + i, 0);

    u64 middle = tables.addr + PAGE_SIZE, last = middle + PAGE_SIZE;

    // The address starts at bit 8, without its lowest 12 bits. 2 is for a table in video memory.
    write_entry(nv, tables.addr, 0, middle >> 4 | 2);

    for (u32 i = 0; i < count; i++)
        write_entry(nv, middle, i, (last + i * PAGE_SIZE) >> 4 | 2);

    // The lowest tables have two entries in one: the second is for the smallest pages
    for (u64 at = 0; at < nv->window_size; at += NV_LARGE_PAGE)
        write_entry(nv, last, at / NV_LARGE_PAGE * 2, (low + at) >> 4 | 1);

    write_entry(nv, rm_tables, 0, tables.addr >> 4 | 2);
    nv_tlb_flush(nv, rm_tables, true);

    return 0;
}

u64 nv_window_addr(struct nv* nv, u64 vram) {
    if (vram < nv->window_base || vram >= nv->window_base + nv->window_size) return 0;

    return nv->pdev->areas[1].start + vram - nv->window_base;
}

u8* nv_vram_map(struct nv* nv, const struct nv_vram* vram) {
    u64 addr = nv_window_addr(nv, vram->addr);

    return addr && nv_window_addr(nv, vram->addr + vram->size - 1) ? ioremap_wc(addr, vram->size) : NULL;
}

// Small things ---------------------------------------------------------------------------------------

static struct nv_chunk* add_chunk(struct nv* nv) {
    struct nv_chunk* chunk = kzalloc(sizeof(*chunk));

    if (!chunk) return NULL;

    if (nv_vram_alloc(nv, NV_LARGE_PAGE, NV_LARGE_PAGE, true, &chunk->vram)) {
        kfree(chunk);
        return NULL;
    }

    chunk->map = nv_vram_map(nv, &chunk->vram);

    if (!chunk->map) {
        nv_vram_free(nv, &chunk->vram);
        kfree(chunk);
        return NULL;
    }

    list_add(&chunk->node, &nv->chunks);

    return chunk;
}

static bool is_used(const struct nv_chunk* chunk, u32 page) {
    return chunk->used[page / 64] >> page % 64 & 1;
}

// The first of `count` free pages in a row, or CHUNK_PAGES
static u32 find_pages(const struct nv_chunk* chunk, u32 count) {
    u32 found = 0;

    if (chunk->count + count > CHUNK_PAGES) return CHUNK_PAGES;

    for (u32 page = 0; page < CHUNK_PAGES; page++) {
        found = is_used(chunk, page) ? 0 : found + 1;

        if (found == count) return page + 1 - count;
    }

    return CHUNK_PAGES;
}

static void mark_pages(struct nv_chunk* chunk, u32 page, u32 count, bool used) {
    for (u32 i = page; i < page + count; i++)
        chunk->used[i / 64] = (chunk->used[i / 64] & ~(1ULL << i % 64)) | (u64)used << i % 64;

    chunk->count = used ? chunk->count + count : chunk->count - count;
}

int nv_inst_alloc(struct nv* nv, u32 pages, struct nv_inst* inst) {
    struct nv_chunk *chunk, *found = NULL;
    u32 page = CHUNK_PAGES;

    mutex_lock(&nv->chunk_lock);

    list_for_each_entry(chunk, &nv->chunks, node) {
        page = find_pages(chunk, pages);

        if (page < CHUNK_PAGES) {
            found = chunk;
            break;
        }
    }

    if (!found && (found = add_chunk(nv)))
        page = 0;

    if (found) {
        mark_pages(found, page, pages, true);
        *inst = (struct nv_inst) {
            .chunk = found, .addr = found->vram.addr + (u64)page * PAGE_SIZE, .map = found->map + page * PAGE_SIZE,
            .pages = pages,
        };
        memset(inst->map, 0, pages * PAGE_SIZE);
    }

    mutex_unlock(&nv->chunk_lock);

    return found ? 0 : -ENOMEM;
}

void nv_inst_free(struct nv* nv, struct nv_inst* inst) {
    struct nv_chunk* chunk = inst->chunk;

    if (!chunk) return;

    mutex_lock(&nv->chunk_lock);
    mark_pages(chunk, (inst->map - chunk->map) / PAGE_SIZE, inst->pages, false);

    if (!chunk->count) {
        list_del(&chunk->node);
        iounmap(chunk->map);
        nv_vram_free(nv, &chunk->vram);
        kfree(chunk);
    }

    mutex_unlock(&nv->chunk_lock);
    *inst = (struct nv_inst) { 0 };
}

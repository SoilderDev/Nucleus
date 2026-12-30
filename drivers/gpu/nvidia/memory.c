#include "nv.h"

#include <nucleus/mem/dma.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/string.h>
#include <nucleus/time/timer.h>

#define PRAMIN_BASE  0x1700
#define PRAMIN       0x700000
#define FLUSH        0x70000

#define TLB_TABLES   0xB830A0
#define TLB_TABLES_HI 0xB830A4
#define TLB_COMMAND  0xB830B0

#define LARGE_PAGE   0x200000U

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

int nv_vram_alloc(struct nv* nv, usize size, usize align, struct nv_vram* vram) {
    size = nv_align(size, PAGE_SIZE);

    if (nv->vram_top < size) return -ENOSPC;

    u64 addr = nv_align_down(nv->vram_top - size, align);

    if (addr < nv->vram_low) return -ENOSPC;

    nv->vram_top = addr;
    *vram = (struct nv_vram) { addr, size };

    return 0;
}

// The window to video memory (BAR 1). The firmware has made its first page table, and there is
// room for ours in it: two more tables, and one for 512 MB with large pages.

static void flush_tables(struct nv* nv, u64 rm_pdb) {
    nv_wr32(nv, FLUSH, 1);
    nv_wait(nv, FLUSH, 2, 0, 100);
    nv_wr32(nv, TLB_TABLES, rm_pdb >> 8);
    nv_wr32(nv, TLB_TABLES_HI, 0);
    nv_wr32(nv, TLB_COMMAND, 0x80000007);

    if (!nv_wait(nv, TLB_COMMAND, 0x80000000, 0, 2000))
        nv_err(nv, "the page tables cannot be flushed\n");
}

static void write_entry(struct nv* nv, u64 table, u32 index, u64 entry) {
    nv_vram_wr32(nv, table + index * 8, entry);
    nv_vram_wr32(nv, table + index * 8 + 4, entry >> 32);
}

int nv_bar1_init(struct nv* nv, u64 rm_pdb) {
    struct nv_vram tables;
    int error = nv_vram_alloc(nv, 3 * PAGE_SIZE, PAGE_SIZE, &tables);

    if (error) return error;

    for (u32 i = 0; i < 3 * PAGE_SIZE; i += 4)
        nv_vram_wr32(nv, tables.addr + i, 0);

    // The address starts at bit 8, without its lowest 12 bits. 2 is for a table in video memory.
    write_entry(nv, tables.addr, 0, (tables.addr + PAGE_SIZE) >> 4 | 2);
    // The lowest table has two entries in one: the second is for the smallest pages
    write_entry(nv, tables.addr + PAGE_SIZE, 0, (tables.addr + 2 * PAGE_SIZE) >> 4 | 2);
    nv->bar1_tables = tables.addr;
    write_entry(nv, rm_pdb, 0, tables.addr >> 4 | 2);
    flush_tables(nv, rm_pdb);
    nv->bar1_pdb = rm_pdb;

    return 0;
}

u8* nv_bar1_map(struct nv* nv, const struct nv_vram* vram) {
    u64 table = nv->bar1_tables + 2 * PAGE_SIZE, offset = nv->bar1_next;
    const struct pci_area* bar = &nv->pdev->areas[1];
    u32 count = nv_align(vram->size, LARGE_PAGE) / LARGE_PAGE;

    if (vram->addr % LARGE_PAGE || offset + (u64)count * LARGE_PAGE > bar->end - bar->start + 1 ||
        offset / LARGE_PAGE + count > PAGE_SIZE / 16)
        return NULL;

    for (u32 i = 0; i < count; i++)
        write_entry(nv, table, (offset / LARGE_PAGE + i) * 2, (vram->addr + (u64)i * LARGE_PAGE) >> 4 | 1);

    flush_tables(nv, nv->bar1_pdb);
    nv->bar1_next = offset + (u64)count * LARGE_PAGE;

    return ioremap_wc(bar->start + offset, vram->size);
}

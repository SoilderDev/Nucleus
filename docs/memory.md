# Memory management

## Which allocator?

| Need | Use |
|---|---|
| Object or buffer up to 8 KiB | `kmalloc`, `kzalloc` |
| Many objects of one type | `kmem_cache_create`, `kmem_cache_alloc` |
| Physically contiguous buffer up to 4 MiB | `kmalloc` |
| Large buffer that need not be contiguous | `vmalloc` |
| Large buffer, either kind | `kvmalloc`, freed with `kvfree` |
| Device registers | `ioremap` |
| Memory that a device accesses | [`dma_alloc_coherent`, `dma_pool_zalloc`](#memory-for-devices) |
| Raw physical pages | `pmm_alloc`, `pmm_alloc_pages` |

All of them return `NULL` on failure. None sleeps. Memory of user programs is covered [below](#user-memory).

## Physical pages

`kernel/mem/pmm.c`, `<nucleus/mem/pmm.h>`

A bitmap holds one bit per 4 KiB page; a set bit means "in use". `pmm_init` places it at the start of the first usable region large enough. Memory that Limine marks as usable is handed out from the start; bootloader-reclaimable memory is added at the end of boot.

- `pmm_alloc()` and `pmm_alloc_pages(count)` return zeroed pages as a **physical** address. Add `hhdm_offset` to access them.
- `pmm_free(page)` and `pmm_free_pages(page, count)` take the same physical address.

Allocation scans linearly from the lowest page that may be free. `pmm_get_page(page)` adds a reference to a single page, which `pmm_free` drops again; copy-on-write uses this.

`pmm_get_total_memory()` counts RAM: usable, bootloader and kernel image memory. `pmm_get_end_of_memory()` returns the highest address in the memory map, which can be far above the end of RAM.

## Page tables

`arch/x86_64/vmm.c`, `<nucleus/arch/vmm.h>`

`vmm_init` copies the page tables that Limine created, switches to the copy, and fills every empty top-level entry in the upper half, so that new address spaces can copy those entries and share all later kernel mappings.

An `address_space_t` holds the physical and virtual address of a top-level table. Passing `NULL` for `space` means the kernel address space in the map, unmap, query and allocate functions.

| Function | Effect |
|---|---|
| `vmm_map`, `vmm_map_range` | Map existing physical pages |
| `vmm_unmap`, `vmm_unmap_range` | Unmap, leaving the physical pages allocated |
| `vmm_alloc_page` | Allocate and map one page |
| `vmm_alloc_pages`, `vmm_map_contiguous` | Allocate and map contiguous pages |
| `vmm_free_page`, `vmm_free_pages` | Unmap and free the physical pages |
| `vmm_get_physical`, `vmm_is_mapped` | Look up a mapping; the result is page-aligned |
| `vmm_create_address_space` | New space sharing the kernel half |
| `vmm_copy_range` | Share user pages with another space, optionally copy-on-write |
| `vmm_zap_range`, `vmm_protect_range`, `vmm_move_range` | Unmap, change or move a user range |
| `vmm_destroy_address_space` | Free the page tables and the pages the space owns |
| `vmm_switch_space` | Load the space on this CPU |

Pages allocated by `vmm_alloc_page`, `vmm_alloc_pages` and `vmm_map_contiguous` are marked with `PAGE_OWNED` and freed with their address space. Pages you map yourself with `vmm_map` stay yours to free.

The VMM creates only 4 KiB mappings. Limine uses large pages for parts of the HHDM. Lookups handle them, but they are never split: mapping inside one fails, and unmapping inside one has no effect.

Common flags are `VMM_KERNEL_PAGE`, `VMM_USER_PAGE`, `PAGE_NX`, `PAGE_NOCACHE` and `PAGE_WRITECOMBINE`. Write-combining relies on the PAT that `vmm_init_pat` programs on every CPU.

Changing or removing a mapping flushes the TLB on all CPUs that use the address space.

## Slab allocator

`kernel/mem/slab.c`, `<nucleus/mem/slab.h>`

A cache hands out objects of one size from slabs of 1 to 8 contiguous pages. Each cache keeps partial, full and empty slabs, with at most one empty slab retained. A three-level table maps each page to its slab, which is how `kfree` finds an object's cache.

`kmalloc` uses 13 general caches: 8, 16, 32, 64, 96, 128, 192, 256, 512, 1024, 2048, 4096 and 8192 bytes. Larger requests, up to 4 MiB, take whole pages. Power-of-two caches are naturally aligned, up to one page.

```c
kmem_cache_t* cache = kmem_cache_create("thing", sizeof(struct thing), 0, NULL);
struct thing* t = kmem_cache_zalloc(cache);
kmem_cache_free(cache, t);
```

- Memory from `kmalloc` and `kmem_cache_alloc` is not cleared; use the `z` variants.
- A constructor runs when a slab is created, not on each allocation, so return objects to their constructed state before freeing them. Do not combine a constructor with `kmem_cache_zalloc`, which erases its work.
- `kmem_cache_destroy` refuses and returns `false` while objects are live.
- Foreign pointers and immediate double frees are logged and ignored. Other double frees are not detected.
- `kmem_cache_dump()` logs the usage of every cache.

One global lock protects all caches.

## `vmalloc` and `ioremap`

`kernel/mem/vmalloc.c`, `<nucleus/mem/vmalloc.h>`

Areas are kept in an address-ordered list and placed first-fit, each followed by an unmapped guard page that turns overruns into page faults. All mappings are non-executable.

- `vmalloc(size)` maps individually allocated pages. Free with `vfree`.
- `vmap(pages, count)` maps pages that you have already. `vunmap` leaves the pages alone.
- `ioremap(phys, size)` maps device registers uncached. Free with `iounmap`.
- `ioremap_cache(phys, size)` maps with normal caching, for firmware tables in RAM.

The physical address passed to `ioremap` need not be page-aligned; the returned pointer includes the offset. Physical address 0 is rejected.

## Memory for devices

`kernel/mem/dma.c`, `<nucleus/mem/dma.h>`

Devices use physical addresses, and some reach only a part of the memory. The highest address is passed as a mask, such as `DMA_BIT_MASK(32)`.

| Function | Use |
|---|---|
| `dma_alloc_coherent` | Whole pages in one piece, and their address for the device |
| `dma_pool_create`, `dma_pool_zalloc`, `dma_pool_free` | Many small descriptors of one size |
| `dma_map` | The address of existing memory, or false if the device cannot use it. Then copy through `dma_alloc_coherent` |

## User memory

`kernel/mem/mmap.c`, `kernel/mem/fault.c`, `<nucleus/mem/mm.h>`

An `mm_struct` is the address space of a process. Its list of `vm_area_struct` describes what is mapped where, and pages are added when a fault asks for them. `mmap_lock` protects the list and the page tables.

`fork` shares all private pages without write access; the first write copies the page. Shared file mappings map the pages of the file itself, for filesystems that support it. Truncating a file removes the pages beyond its end from every mapping, and touching them raises `SIGBUS`.

To access memory of the current program, use only `<nucleus/uaccess.h>`:

| Function | Returns |
|---|---|
| `copy_from_user`, `copy_to_user`, `clear_user` | Bytes **not** processed; 0 is success |
| `get_user(x, ptr)`, `put_user(x, ptr)` | 0 or `-EFAULT` |
| `strncpy_from_user` | Length, or `-EFAULT` |

They check that the address is in user space and survive faults. They can sleep. Read each value once: another thread may change it between two reads.

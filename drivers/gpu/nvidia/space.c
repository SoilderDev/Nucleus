#include "render.h"

#include <nucleus/mem/pmm.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/string.h>

// Address spaces on the card. The page tables are in video memory and have five levels: the
// first has 4 entries, then 512, 512, 256, and the last again 512 for 4 KB each. An entry of the
// fourth covers 2 MB, and is either one large page or a table of the last level.

#define LEVELS 5
#define LAST   (LEVELS - 1)         // the table of small pages
#define LARGE  (LEVELS - 2)         // the one with entries for 2 MB

static const u8 shifts[LEVELS] = { 47, 38, 29, 21, 12 };
static const u16 counts[LEVELS] = { 4, 512, 512, 256, 512 };

#define ENTRY_VALID      0x01ULL
#define ENTRY_HOST       0x04ULL    // memory of the computer, and look into its caches
#define ENTRY_VOLATILE   0x08ULL    // without ENTRY_VALID: sparse
#define ENTRY_PRIVILEGED 0x20ULL
#define ENTRY_READ_ONLY  0x40ULL
#define ENTRY_TABLE      0x02ULL
#define ENTRY_KIND       56

// The part that the firmware uses
#define RESERVED_START 0x100000000ULL
#define RESERVED_SIZE  0x20000000ULL

#define DEVICE  0xDE1D0000
#define VASPACE 0x90F10000

enum { STATE_EMPTY, STATE_SPARSE, STATE_LARGE, STATE_TABLE };

struct nv_table {
    struct nv_inst memory;
    struct nv_table** children;     // not on the last level
    u8* states;                     // of the entries for 2 MB
};

// Tables ---------------------------------------------------------------------------------------

static void set_entry(struct nv_table* table, u32 index, u64 entry) {
    ((volatile u64*)table->memory.map)[index] = entry;
}

static u64 get_entry(struct nv_table* table, u32 index) {
    return ((volatile u64*)table->memory.map)[index];
}

static u32 index_of(u64 addr, u32 level) {
    return addr >> shifts[level] & (counts[level] - 1);
}

static struct nv_table* make_table(struct nv* nv, u32 level) {
    u32 count = level == LAST ? 0 : counts[level];
    // What it points to follows it
    struct nv_table* table = kvzalloc(sizeof(*table) + count * (sizeof(void*) + 1));

    if (!table) return NULL;

    table->children = (struct nv_table**)(table + 1);
    table->states = (u8*)(table->children + count);

    if (!nv_inst_alloc(nv, 1, &table->memory)) return table;

    kvfree(table);

    return NULL;
}

static void free_table(struct nv* nv, struct nv_table* table, u32 level) {
    for (u32 i = 0; level < LAST && i < counts[level]; i++) {
        if (table->children[i])
            free_table(nv, table->children[i], level + 1);
    }

    nv_inst_free(nv, &table->memory);
    kvfree(table);
}

static u64 table_entry(const struct nv_table* table) {
    return table->memory.addr >> 4 | ENTRY_TABLE;
}

// The table of a level for an address. Makes those that are missing, or returns NULL.
static struct nv_table* get_table(struct nv_space* space, u64 addr, u32 level) {
    struct nv_table* table = space->root;

    for (u32 i = 0; i < level; i++) {
        u32 index = index_of(addr, i);
        struct nv_table* child = table->children[index];

        if (!child) {
            child = make_table(space->nv, i + 1);

            if (!child) return NULL;

            table->children[index] = child;

            // Those of the last level are only used when they are filled
            if (i != LARGE)
                set_entry(table, index, table_entry(child));
        }

        table = child;
    }

    return table;
}

// What is somewhere ---------------------------------------------------------------------------------

// The address of a part, and how much follows it in one piece
static u64 backing_addr(const struct nv_backing* backing, u64 offset, u64* left) {
    if (backing->pages) {
        *left = PAGE_SIZE - offset % PAGE_SIZE;

        return backing->pages[offset / PAGE_SIZE] + offset % PAGE_SIZE;
    }

    for (u32 i = 0; i < backing->count; i++) {
        if (offset < backing->pieces[i].size) {
            *left = backing->pieces[i].size - offset;
            return backing->pieces[i].addr + offset;
        }

        offset -= backing->pieces[i].size;
    }

    *left = 0;

    return 0;
}

static u64 page_entry(const struct nv_mapping* map, u64 addr) {
    return addr >> 4 | ENTRY_VALID | (map->backing.host ? ENTRY_HOST | ENTRY_VOLATILE : 0) |
           (map->flags & NV_MAP_PRIVILEGED ? ENTRY_PRIVILEGED : 0) |
           (map->flags & NV_MAP_READ_ONLY ? ENTRY_READ_ONLY : 0) | (u64)map->kind << ENTRY_KIND;
}

// The entry for a large page at `block`, or 0 if it has to be small ones
static u64 large_entry(const struct nv_mapping* map, u64 block) {
    u64 left;

    if (block < map->start || block + NV_LARGE_PAGE > map->end) return 0;

    u64 addr = backing_addr(&map->backing, map->offset + block - map->start, &left);

    return addr % NV_LARGE_PAGE || left < NV_LARGE_PAGE ? 0 : page_entry(map, addr);
}

static bool is_sparse(const struct nv_space* space, u64 addr) {
    for (u32 i = 0; i < space->num_sparse; i++) {
        if (addr >= space->sparse[i].start && addr < space->sparse[i].end) return true;
    }

    return false;
}

// Whether all of a block is sparse, or nothing of it
static bool same_sparse(const struct nv_space* space, u64 block) {
    for (u32 i = 0; i < space->num_sparse; i++) {
        const struct nv_span* span = &space->sparse[i];

        if ((span->start > block && span->start < block + NV_LARGE_PAGE) ||
            (span->end > block && span->end < block + NV_LARGE_PAGE))
            return false;
    }

    return true;
}

// Whether a block needs no table of small pages, to show `map` or nothing in a part of it
static bool fits_large(const struct nv_space* space, const struct nv_mapping* map, u64 block, u64 start, u64 end) {
    if (start > block || end < block + NV_LARGE_PAGE) return false;

    return map ? large_entry(map, block) != 0 : same_sparse(space, block);
}

#define for_each_block(at, block, next, start, end)                                                 \
    for (u64 at = (start), block = nv_align_down(at, NV_LARGE_PAGE),                                \
         next = block + NV_LARGE_PAGE < (end) ? block + NV_LARGE_PAGE : (end);                      \
         at < (end); at = next, block = at, next = at + NV_LARGE_PAGE < (end) ? at + NV_LARGE_PAGE : (end))

// Makes all tables that a change needs, so that it cannot fail afterwards
static int prepare(struct nv_space* space, const struct nv_mapping* map, u64 start, u64 end) {
    for_each_block(at, block, next, start, end) {
        if (!get_table(space, block, fits_large(space, map, block, at, next) ? LARGE : LAST)) return -ENOMEM;
    }

    return 0;
}

// Gives a table of small pages what the entry for all of them says
static void fill_table(struct nv_table* table, u32 state, u64 large) {
    for (u32 i = 0; i < counts[LAST]; i++)
        set_entry(table, i, state == STATE_LARGE ? large + ((u64)i * PAGE_SIZE >> 4) :
                            state == STATE_SPARSE ? ENTRY_VOLATILE : 0);
}

static void write_block(struct nv_space* space, const struct nv_mapping* map, u64 block, u64 start, u64 end) {
    struct nv_table* table = get_table(space, block, LARGE);
    u32 index = index_of(block, LARGE);

    if (fits_large(space, map, block, start, end)) {
        u64 entry = map ? large_entry(map, block) : is_sparse(space, block) ? ENTRY_VOLATILE : 0;

        // Each has two parts: a large page, and a table of small ones
        set_entry(table, 2 * index, entry);
        set_entry(table, 2 * index + 1, 0);
        table->states[index] = map ? STATE_LARGE : entry ? STATE_SPARSE : STATE_EMPTY;
        return;
    }

    struct nv_table* small = table->children[index];

    if (table->states[index] != STATE_TABLE)
        fill_table(small, table->states[index], get_entry(table, 2 * index));

    for (u64 at = start, left = 0, addr = 0; at < end; at += PAGE_SIZE, left -= PAGE_SIZE, addr += PAGE_SIZE) {
        if (map && !left)
            addr = backing_addr(&map->backing, map->offset + at - map->start, &left);

        set_entry(small, index_of(at, LAST), map ? page_entry(map, addr) : is_sparse(space, at) ? ENTRY_VOLATILE : 0);
    }

    if (table->states[index] != STATE_TABLE) {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        set_entry(table, 2 * index + 1, table_entry(small));
        set_entry(table, 2 * index, 0);
        table->states[index] = STATE_TABLE;
    }
}

static void write_range(struct nv_space* space, const struct nv_mapping* map, u64 start, u64 end) {
    for_each_block(at, block, next, start, end)
        write_block(space, map, block, at, next);

    nv_tlb_flush(space->nv, space->root->memory.addr, false);
}

// The list of mappings ---------------------------------------------------------------------------------

// Room for `count` more of `size` bytes
static int reserve(void** array, u32 used, u32* max, u32 count, usize size) {
    if (used + count <= *max) return 0;

    u32 new_max = 2 * *max + count + 16;
    void* new = kvmalloc(new_max * size);

    if (!new) return -ENOMEM;

    if (used)
        memcpy(new, *array, used * size);

    kvfree(*array);
    *array = new;
    *max = new_max;

    return 0;
}

// The first mapping that ends behind an address
static u32 find_map(const struct nv_space* space, u64 addr) {
    u32 low = 0, high = space->num_maps;

    while (low < high) {
        u32 middle = (low + high) / 2;

        if (space->maps[middle].end <= addr)
            low = middle + 1;
        else
            high = middle;
    }

    return low;
}

static void insert_map(struct nv_space* space, u32 index, const struct nv_mapping* map) {
    memmove(&space->maps[index + 1], &space->maps[index], (space->num_maps - index) * sizeof(*space->maps));
    space->maps[index] = *map;
    space->num_maps++;
}

// Takes all mappings in a range out of the list; there has to be room for one more. Those that
// are gone go to `gone`, which has room for all.
static u32 cut_maps(struct nv_space* space, u64 start, u64 end, struct drm_gem_object** gone) {
    u32 first = find_map(space, start), last = first, count = 0;

    if (first < space->num_maps && space->maps[first].start < start) {
        struct nv_mapping* map = &space->maps[first];

        if (map->end > end) {
            // A hole in the middle
            struct nv_mapping rest = *map;

            rest.offset += end - rest.start;
            rest.start = end;
            map->end = start;

            if (rest.obj)
                drm_gem_object_get(rest.obj);

            insert_map(space, first + 1, &rest);

            return 0;
        }

        map->end = start;
        last = ++first;
    }

    for (; last < space->num_maps && space->maps[last].end <= end; last++) {
        if (space->maps[last].obj)
            gone[count++] = space->maps[last].obj;
    }

    if (last < space->num_maps && space->maps[last].start < end) {
        space->maps[last].offset += end - space->maps[last].start;
        space->maps[last].start = end;
    }

    memmove(&space->maps[first], &space->maps[last], (space->num_maps - last) * sizeof(*space->maps));
    space->num_maps -= last - first;

    return count;
}

// Shows `map`, or nothing without it
static int change(struct nv_space* space, const struct nv_mapping* map, u64 start, u64 end) {
    int error = reserve((void**)&space->maps, space->num_maps, &space->max_maps, 2, sizeof(*space->maps));

    if (!error)
        error = prepare(space, map, start, end);
    if (error) return error;

    u32 count = find_map(space, end) - find_map(space, start);
    struct drm_gem_object** gone = count ? kvmalloc((count + 1) * sizeof(*gone)) : NULL;

    if (count && !gone) return -ENOMEM;

    count = cut_maps(space, start, end, gone);

    if (map) {
        if (map->obj)
            drm_gem_object_get(map->obj);

        insert_map(space, find_map(space, start), map);
    }

    write_range(space, map, start, end);

    // The card cannot reach them any more
    for (u32 i = 0; i < count; i++)
        drm_gem_object_put(gone[i]);

    kvfree(gone);

    return 0;
}

int nv_space_map(struct nv_space* space, const struct nv_mapping* map) {
    mutex_lock(&space->lock);

    int error = change(space, map, map->start, map->end);

    mutex_unlock(&space->lock);

    return error;
}

int nv_space_unmap(struct nv_space* space, u64 start, u64 end) {
    mutex_lock(&space->lock);

    int error = change(space, NULL, start, end);

    mutex_unlock(&space->lock);

    return error;
}

static int add_sparse(struct nv_space* space, u64 start, u64 end) {
    for (u32 i = 0; i < space->num_sparse; i++) {
        if (space->sparse[i].start < end && space->sparse[i].end > start) return -EEXIST;
    }

    int error = reserve((void**)&space->sparse, space->num_sparse, &space->max_sparse, 1, sizeof(*space->sparse));

    if (error) return error;

    space->sparse[space->num_sparse++] = (struct nv_span) { start, end };
    error = change(space, NULL, start, end);

    if (error)
        space->num_sparse--;

    return error;
}

static int remove_sparse(struct nv_space* space, u64 start, u64 end) {
    for (u32 i = 0; i < space->num_sparse; i++) {
        struct nv_span old = space->sparse[i];

        if (old.start != start || old.end != end) continue;

        space->sparse[i] = space->sparse[--space->num_sparse];

        int error = change(space, NULL, start, end);

        if (error)
            space->sparse[space->num_sparse++] = old;

        return error;
    }

    return -ENOENT;
}

int nv_space_set_sparse(struct nv_space* space, u64 start, u64 end, bool sparse) {
    mutex_lock(&space->lock);

    int error = sparse ? add_sparse(space, start, end) : remove_sparse(space, start, end);

    mutex_unlock(&space->lock);

    return error;
}

int nv_space_map_kernel(struct nv_space* space, struct nv_mapping* map, u64 size, u64 align) {
    u64 start = NV_KERNEL_START;
    int error = -ENOSPC;

    mutex_lock(&space->lock);

    for (u32 i = find_map(space, start); i < space->num_maps; i++) {
        if (start + size <= space->maps[i].start) break;

        start = nv_align(space->maps[i].end, align);
    }

    if (start + size <= NV_SPACE_END) {
        map->start = start;
        map->end = start + size;
        error = change(space, map, map->start, map->end);
    }

    mutex_unlock(&space->lock);

    return error;
}

// The firmware has to know it ------------------------------------------------------------------------------

static int reserve_for_firmware(struct nv_space* space) {
    NV90F1_CTRL_VASPACE_COPY_SERVER_RESERVED_PDES_PARAMS params = {
        .pageSize = RESERVED_SIZE, .virtAddrLo = RESERVED_START, .virtAddrHi = RESERVED_START + RESERVED_SIZE - 1,
        .numLevelsToCopy = LARGE,
    };

    // It writes an entry into the last of these
    for (u32 i = 0; i < LARGE; i++) {
        const struct nv_table* table = get_table(space, RESERVED_START, i);

        if (!table) return -ENOMEM;

        params.levels[i].physAddress = table->memory.addr;
        params.levels[i].size = counts[i] * 8;
        params.levels[i].aperture = 1;
        params.levels[i].pageShift = shifts[i];
    }

    nv_tlb_flush(space->nv, space->root->memory.addr, false);

    return nv_rm_control(space->nv, space->client, VASPACE, NV90F1_CTRL_CMD_VASPACE_COPY_SERVER_RESERVED_PDES,
                         &params, sizeof(params));
}

static int register_space(struct nv_space* space, bool golden) {
    struct nv* nv = space->nv;
    NV_VASPACE_ALLOCATION_PARAMETERS params = { .flags = golden ? 0 : NV_VASPACE_ALLOCATION_FLAGS_IS_EXTERNALLY_OWNED };
    int error = nv_rm_make_client(nv, space->client);

    if (!error)
        error = nv_rm_alloc(nv, space->client, DEVICE, VASPACE, FERMI_VASPACE_A, &params, sizeof(params));
    if (error) return error;
    if (golden) return reserve_for_firmware(space);

    NV0080_CTRL_DMA_SET_PAGE_DIRECTORY_PARAMS directory = {
        .physAddress = space->root->memory.addr, .numEntries = counts[0], .hVASpace = VASPACE,
    };

    error = nv_rm_control(nv, space->client, DEVICE, NV0080_CTRL_CMD_DMA_SET_PAGE_DIRECTORY, &directory,
                          sizeof(directory));
    space->external = !error;

    return error;
}

struct nv_space* nv_space_create(struct nv* nv, bool golden) {
    struct nv_space* space = kzalloc(sizeof(*space));

    if (!space) return ERR_PTR(-ENOMEM);

    space->nv = nv;
    space->count = 1;
    mutex_init(&space->lock);
    space->root = make_table(nv, 0);

    int error = -ENOMEM;

    if (space->root) {
        mutex_lock(&nv->render->clients_lock);
        error = idr_alloc(&nv->render->clients, space);
        mutex_unlock(&nv->render->clients_lock);
    }

    if (error > 0) {
        // The first is the one of the display
        space->client = NV_CLIENT + error;
        error = register_space(space, golden);
    }

    if (!error) return space;

    nv_space_put(space);

    return ERR_PTR(error);
}

struct nv_space* nv_space_get(struct nv_space* space) {
    __atomic_add_fetch(&space->count, 1, __ATOMIC_RELAXED);

    return space;
}

void nv_space_put(struct nv_space* space) {
    if (!space || __atomic_sub_fetch(&space->count, 1, __ATOMIC_ACQ_REL)) return;

    struct nv* nv = space->nv;

    if (space->external) {
        NV0080_CTRL_DMA_UNSET_PAGE_DIRECTORY_PARAMS params = { .hVASpace = VASPACE };

        nv_rm_control(nv, space->client, DEVICE, NV0080_CTRL_CMD_DMA_UNSET_PAGE_DIRECTORY, &params, sizeof(params));
    }

    if (space->client) {
        // With all that belongs to it
        nv_rm_free(nv, space->client, space->client);
        mutex_lock(&nv->render->clients_lock);
        idr_remove(&nv->render->clients, space->client - NV_CLIENT);
        mutex_unlock(&nv->render->clients_lock);
    }

    if (space->root)
        nv_tlb_flush(nv, space->root->memory.addr, false);

    for (u32 i = 0; i < space->num_maps; i++)
        drm_gem_object_put(space->maps[i].obj);

    if (space->root)
        free_table(nv, space->root, 0);

    kvfree(space->maps);
    kvfree(space->sparse);
    kfree(space);
}

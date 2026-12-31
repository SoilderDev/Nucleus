#include "render.h"

#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/string.h>

// The graphics engine. For each channel it keeps its state in a few buffers, and some more are
// shared by all. The firmware says how large they are, and gets their addresses.

#define DEVICE    0xDE1D0000
#define SUBDEVICE 0x5D1D0000

#define GOLDEN_CHANNEL   0xF1F00000
#define SCRUBBER_CHANNEL 0xDADA0045

#define PRIVILEGED_MAP   10         // a list of registers
#define UNRESTRICTED_MAP 11         // and the same again
#define MAIN             0
#define ATTRIBUTES       5

#define MEMORY_VRAM 4

struct classes { u32 graphics, compute, copy, video; };

static const struct classes classes[] = {
    [NV_TURING] = { 0xC597, 0xC5C0, 0xC5B5, 0xC4B0 },
    [NV_AMPERE] = { 0xC797, 0xC7C0, 0xC7B5, 0xC7B0 },
    [NV_ADA]    = { 0xC997, 0xC9C0, 0xC7B5, 0xC9B0 },
};

u32 nv_class_3d(const struct nv* nv) { return classes[nv->chip->family].graphics; }
u32 nv_class_copy(const struct nv* nv) { return classes[nv->chip->family].copy; }
u32 nv_class_compute(const struct nv* nv) { return classes[nv->chip->family].compute; }
u32 nv_class_video(const struct nv* nv) { return classes[nv->chip->family].video; }

static int control(struct nv* nv, u32 command, void* params, usize size) {
    return nv_rm_control(nv, nv->internal_client, nv->internal_subdevice, command, params, size);
}

// Buffers --------------------------------------------------------------------------------------

// Large ones have large pages, so they are a little larger than they have to be
static u64 rounded(u32 size) {
    return size >= 0x10000 ? nv_align(size, NV_LARGE_PAGE) : nv_align(size, PAGE_SIZE);
}

static void add_buffer(struct nv_render* render, u32 id, u32 size, bool global, bool init, bool read_only) {
    // The attributes have to start at a multiple of their size
    u32 align = size >= 0x10000 ? NV_LARGE_PAGE : PAGE_SIZE;

    while (id == ATTRIBUTES && align < size)
        align *= 2;

    render->buffers[render->num_buffers++] = (struct nv_ctx_buffer) {
        .id = id, .size = size, .align = align, .global = global, .init = init, .read_only = read_only,
    };
}

static int read_buffers(struct nv* nv) {
    static const struct { u32 engine, id; bool global, init, read_only; } known[] = {
        { 0x00, MAIN, false, true, false },
        { 0x10, 2, false, true, false },
        { 0x11, 3, true, false, false },
        { 0x0D, 4, true, false, false },
        { 0x13, ATTRIBUTES, true, false, false },
        { 0x14, 6, true, false, false },
        { 0x17, 9, true, true, false },
        { 0x18, PRIVILEGED_MAP, true, true, true },
    };
    NV2080_CTRL_INTERNAL_STATIC_GR_GET_CONTEXT_BUFFERS_INFO_PARAMS* info = kzalloc(sizeof(*info));

    if (!info) return -ENOMEM;

    int error = control(nv, NV2080_CTRL_CMD_INTERNAL_STATIC_KGR_GET_CONTEXT_BUFFERS_INFO, info, sizeof(*info));

    for (u32 i = 0; !error && i < sizeof(known) / sizeof(known[0]); i++) {
        u32 size = info->engineContextBuffersInfo[0].engine[known[i].engine].size;

        // Not all chips have all of them
        if (!size) continue;

        if (size > 0x20000000) {
            error = -EIO;
            break;
        }

        // And headers for up to 64 parts
        if (known[i].id == MAIN)
            size = nv_align(size, PAGE_SIZE) + 64 * PAGE_SIZE;

        add_buffer(nv->render, known[i].id, size, known[i].global, known[i].init, known[i].read_only);

        if (known[i].id == PRIVILEGED_MAP)
            add_buffer(nv->render, UNRESTRICTED_MAP, size, true, true, true);
    }

    kfree(info);

    return error;
}

static int make_buffer(struct nv* nv, const struct nv_ctx_buffer* buffer, struct nv_vram* memory) {
    u64 size = rounded(buffer->size);
    int error = nv_vram_alloc(nv, size, size >= NV_LARGE_PAGE ? NV_LARGE_PAGE : PAGE_SIZE, buffer->init, memory);

    if (error || !buffer->init) return error;

    u8* map = nv_vram_map(nv, memory);

    if (!map) return -ENOMEM;

    memset(map, 0, size);
    iounmap(map);

    return 0;
}

// Channels ---------------------------------------------------------------------------------------

// The first time (`golden`), the shared buffers are made as well
int nv_context_create(struct nv_chan* chan, struct nv_context* context, bool golden) {
    struct nv* nv = chan->nv;
    struct nv_render* render = nv->render;
    NV2080_CTRL_GPU_PROMOTE_CTX_PARAMS* params = kzalloc(sizeof(*params));
    int error = params ? 0 : -ENOMEM;

    for (u32 i = 0; !error && i < render->num_buffers; i++) {
        const struct nv_ctx_buffer* buffer = &render->buffers[i];
        NV2080_CTRL_GPU_PROMOTE_CTX_BUFFER_ENTRY* entry = &params->promoteEntry[params->entryCount];
        struct nv_vram* memory = buffer->global ? &render->global.memory[i] : &context->memory[i];
        bool make = golden || !buffer->global;

        if (!make && buffer->id == UNRESTRICTED_MAP) continue;
        if (make && (error = make_buffer(nv, buffer, memory))) break;

        entry->bufferId = buffer->id;
        entry->bNonmapped = golden && buffer->id == PRIVILEGED_MAP;

        if (!entry->bNonmapped) {
            struct nv_mapping map = {
                .backing = { .pieces = memory, .count = 1 },
                .flags = NV_MAP_PRIVILEGED | (buffer->read_only ? NV_MAP_READ_ONLY : 0),
            };

            if ((error = nv_space_map_kernel(chan->space, &map, memory->size, buffer->align))) break;

            entry->gpuVirtAddr = context->addr[i] = map.start;
        }

        if (make && buffer->init) {
            entry->bInitialize = 1;
            entry->gpuPhysAddr = memory->addr;
            entry->size = buffer->size;
            entry->physAttr = MEMORY_VRAM;
        }

        params->entryCount++;
    }

    if (!error) {
        params->engineType = NV2080_ENGINE_TYPE_GR0;
        params->hChanClient = chan->space->client;
        params->hObject = chan->handle;
        error = nv_rm_control(nv, chan->space->client, SUBDEVICE, NV2080_CTRL_CMD_GPU_PROMOTE_CTX, params,
                              sizeof(*params));
    }

    kfree(params);

    return error;
}

void nv_context_destroy(struct nv_chan* chan, struct nv_context* context) {
    const struct nv_render* render = chan->nv->render;

    for (u32 i = 0; i < render->num_buffers; i++) {
        if (context->addr[i])
            nv_space_unmap(chan->space, context->addr[i], context->addr[i] + rounded(render->buffers[i].size));

        nv_vram_free(chan->nv, &context->memory[i]);
    }

    *context = (struct nv_context) { 0 };
}

// A video engine keeps everything in one buffer, and needs nothing in it at first
int nv_video_context_create(struct nv_chan* chan) {
    struct nv* nv = chan->nv;
    struct nv_ctx_buffer buffer = { .size = nv_align(chan->engine->context_size, PAGE_SIZE), .init = true };
    int error = make_buffer(nv, &buffer, &chan->video);

    if (error) return error;

    struct nv_mapping map = { .backing = { .pieces = &chan->video, .count = 1 } };

    if ((error = nv_space_map_kernel(chan->space, &map, chan->video.size, PAGE_SIZE))) return error;

    chan->video_addr = map.start;

    NV2080_CTRL_GPU_PROMOTE_CTX_PARAMS* params = kzalloc(sizeof(*params));

    if (!params) return -ENOMEM;

    params->engineType = chan->engine->type;
    params->hClient = params->hChanClient = chan->space->client;
    params->hObject = chan->handle;
    params->ChID = chan->id;
    params->virtAddress = chan->video_addr;
    params->size = buffer.size;
    error = nv_rm_control(nv, chan->space->client, SUBDEVICE, NV2080_CTRL_CMD_GPU_PROMOTE_CTX, params,
                          sizeof(*params));
    kfree(params);

    return error;
}

void nv_video_context_destroy(struct nv_chan* chan) {
    if (chan->video_addr)
        nv_space_unmap(chan->space, chan->video_addr, chan->video_addr + chan->video.size);

    nv_vram_free(chan->nv, &chan->video);
    chan->video_addr = 0;
}

// Setting up ------------------------------------------------------------------------------------------

static u32 count_bits(u32 value) {
    u32 count = 0;

    for (; value; value &= value - 1)
        count++;

    return count;
}

static int count_units(struct nv* nv) {
    NV2080_CTRL_GPU_GET_FERMI_GPC_INFO_PARAMS groups = { 0 };
    u32 units = 0;
    int error = control(nv, NV2080_CTRL_CMD_GPU_GET_FERMI_GPC_INFO, &groups, sizeof(groups));

    for (u32 rest = groups.gpcMask; !error && rest; rest &= rest - 1) {
        NV2080_CTRL_GPU_GET_FERMI_TPC_INFO_PARAMS params = { .gpcId = __builtin_ctz(rest) };

        error = control(nv, NV2080_CTRL_CMD_GPU_GET_FERMI_TPC_INFO, &params, sizeof(params));
        units += count_bits(params.tpcMask);
    }

    nv->render->units = units << 8 | count_bits(groups.gpcMask);

    return error;
}

// The first context is only there for the firmware, which keeps a copy of its state for all others
static int make_golden(struct nv* nv) {
    struct nv_space* space = nv_space_create(nv, true);
    struct nv_chan chan = { .nv = nv, .space = space, .id = 1, .engine = &nv->render->graphics };
    u32 class = nv_class_3d(nv), object = class << 16;

    if (IS_ERR(space)) return PTR_ERR(space);

    int error = nv_chan_alloc(&chan, GOLDEN_CHANNEL, true);

    if (!error)
        error = read_buffers(nv);
    if (!error)
        error = nv_context_create(&chan, &chan.context, true);

    if (!error) {
        error = nv_rm_alloc(nv, space->client, GOLDEN_CHANNEL, object, class, NULL, 0);

        if (!error)
            nv_rm_free(nv, space->client, object);
    }

    if (chan.allocated)
        nv_rm_free(nv, space->client, GOLDEN_CHANNEL);

    nv_context_destroy(&chan, &chan.context);
    nv_inst_free(nv, &chan.inst);
    nv_mem_free(&chan.faults);
    nv_space_put(space);

    return error;
}

// The first chips of the generation cannot clear a part of their memory themselves, and use a
// channel for that
static int make_scrubber(struct nv* nv) {
    if (nv->chip->id != 0x162 && nv->chip->id != 0x164 && nv->chip->id != 0x166) return 0;

    struct nv_space* space = nv_space_create(nv, true);

    if (IS_ERR(space)) return PTR_ERR(space);

    struct nv_chan* chan = nv->render->scrubber = kzalloc(sizeof(*chan));

    if (!chan) {
        nv_space_put(space);
        return -ENOMEM;
    }

    *chan = (struct nv_chan) { .nv = nv, .space = space, .engine = &nv->render->graphics };

    int id = nv_chid_take(nv->render);

    if (id < 0) return id;

    chan->id = id;

    NV2080_CTRL_INTERNAL_GR_INIT_BUG4208224_WAR_PARAMS params = { .bTeardown = 0 };
    int error = nv_chan_alloc(chan, SCRUBBER_CHANNEL, false);

    if (!error)
        error = nv_context_create(chan, &chan->context, false);
    if (!error)
        error = nv_rm_alloc(nv, space->client, SCRUBBER_CHANNEL, SCRUBBER_CHANNEL + 1, nv_class_3d(nv), NULL, 0);
    if (!error)
        error = nv_rm_control(nv, space->client, SUBDEVICE, NV2080_CTRL_CMD_INTERNAL_KGR_INIT_BUG4208224_WAR, &params,
                              sizeof(params));

    nv->render->scrubbing = !error;

    return error;
}

int nv_graphics_init(struct nv* nv) {
    int error = make_golden(nv);

    if (!error)
        error = count_units(nv);

    return error ? error : make_scrubber(nv);
}

void nv_graphics_fini(struct nv* nv) {
    struct nv_render* render = nv->render;
    struct nv_chan* chan = render->scrubber;

    if (chan) {
        NV2080_CTRL_INTERNAL_GR_INIT_BUG4208224_WAR_PARAMS params = { .bTeardown = 1 };

        if (nv->render->scrubbing)
            nv_rm_control(nv, chan->space->client, SUBDEVICE, NV2080_CTRL_CMD_INTERNAL_KGR_INIT_BUG4208224_WAR,
                          &params, sizeof(params));
        if (chan->allocated)
            nv_rm_free(nv, chan->space->client, chan->handle);

        nv_context_destroy(chan, &chan->context);
        nv_inst_free(nv, &chan->inst);
        nv_mem_free(&chan->faults);
        nv_space_put(chan->space);
        kfree(chan);
        render->scrubber = NULL;
    }

    for (u32 i = 0; i < render->num_buffers; i++)
        nv_vram_free(nv, &render->global.memory[i]);
}

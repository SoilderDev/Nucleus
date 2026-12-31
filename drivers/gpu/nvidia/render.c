#include "render.h"

#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/string.h>

// Whether and how the card can draw. This is set up when there is a picture already, and if
// something is wrong, the card only shows pictures.

#define TEST_TICKS (2 * TIMER_HZ)
#define MAX_ENTRIES 128
#define STEP NV2080_CTRL_FIFO_GET_DEVICE_INFO_TABLE_MAX_ENTRIES

static int control(struct nv* nv, u32 command, void* params, usize size) {
    return nv_rm_control(nv, nv->internal_client, nv->internal_subdevice, command, params, size);
}

static u32 copy_type(u32 engine) {
    u32 number = engine - RM_ENGINE_TYPE_COPY0;

    return number < 10 ? NV2080_ENGINE_TYPE_COPY0 + number : NV2080_ENGINE_TYPE_COPY10 + number - 10;
}

static void add_engine(struct nv_render* render, u32 type, u32 runlist, u32 desc) {
    if (type == RM_ENGINE_TYPE_GR0) {
        render->graphics = (struct nv_engine) { .kind = NV_GRAPHICS, .type = NV2080_ENGINE_TYPE_GR0, .runlist = runlist };
        return;
    }

    if (type >= RM_ENGINE_TYPE_NVDEC0 && type <= RM_ENGINE_TYPE_NVDEC7 && !render->video.type) {
        u32 number = type - RM_ENGINE_TYPE_NVDEC0;

        render->video = (struct nv_engine) {
            .kind = NV_VIDEO, .type = NV2080_ENGINE_TYPE_NVDEC0 + number, .runlist = runlist, .number = number,
            .desc = desc,
        };
    }

    if (type < RM_ENGINE_TYPE_COPY0 || type > RM_ENGINE_TYPE_COPY19) return;

    // The graphics engine is the first in the list. Some copy engines are fed together with it, and
    // the others work at the same time.
    if (render->graphics.type && runlist == render->graphics.runlist) {
        if (!render->graphics_copy)
            render->graphics_copy = copy_type(type);
    } else if (!render->copy.type) {
        render->copy = (struct nv_engine) { .kind = NV_COPY, .type = copy_type(type), .runlist = runlist };
    }
}

static int find_engines(struct nv* nv) {
    NV2080_CTRL_FIFO_GET_DEVICE_INFO_TABLE_PARAMS* table = kvzalloc(sizeof(*table));
    struct nv_render* render = nv->render;
    int error = 0;

    if (!table) return -ENOMEM;

    // Two rounds, in case that the graphics engine comes later
    for (u32 i = 0; !error && i < 2 * MAX_ENTRIES; i += STEP) {
        memset(table, 0, sizeof(*table));
        table->baseIndex = i % MAX_ENTRIES;
        error = control(nv, NV2080_CTRL_CMD_FIFO_GET_DEVICE_INFO_TABLE, table, sizeof(*table));

        for (u32 j = 0; !error && j < table->numEntries && j < STEP; j++) {
            const NvU32* data = table->entries[j].engineData;
            u32 type = data[ENGINE_INFO_TYPE_RM_ENGINE_TYPE];

            if (type == RM_ENGINE_TYPE_GR0 || render->graphics.type)
                add_engine(render, type, data[ENGINE_INFO_TYPE_RUNLIST], data[ENGINE_INFO_TYPE_ENG_DESC]);
        }

        if (!table->bMore)
            i = i < MAX_ENTRIES ? MAX_ENTRIES - STEP : 2 * MAX_ENTRIES;
    }

    kvfree(table);

    return error ? error : render->graphics.type ? 0 : -ENODEV;
}

static int find_fault_size(struct nv* nv) {
    NV2080_CTRL_CE_GET_FAULT_METHOD_BUFFER_SIZE_PARAMS params = { 0 };
    int error = control(nv, NV2080_CTRL_CMD_CE_GET_FAULT_METHOD_BUFFER_SIZE, &params, sizeof(params));

    nv->render->fault_size = params.size;

    return error ? error : !params.size || params.size > 0x100000 ? -EIO : 0;
}

// Without this, there is only no video
static int find_video_size(struct nv* nv) {
    NV2080_CTRL_GPU_GET_CONSTRUCTED_FALCON_INFO_PARAMS* info = kvzalloc(sizeof(*info));
    struct nv_engine* video = &nv->render->video;

    if (!info) return -ENOMEM;

    int error = control(nv, NV2080_CTRL_CMD_GPU_GET_CONSTRUCTED_FALCON_INFO, info, sizeof(*info));

    for (u32 i = 0; !error && i < info->numConstructedFalcons && i < NV2080_CTRL_GPU_MAX_CONSTRUCTED_FALCONS; i++) {
        if (info->constructedFalconsTable[i].engDesc == video->desc)
            video->context_size = info->constructedFalconsTable[i].ctxBufferSize;
    }

    kvfree(info);

    return error ? error : !video->context_size || video->context_size > 0x1000000 ? -EIO : 0;
}

// Does nothing with a channel, and looks whether it has done that
static int test_engine(struct nv* nv, struct nv_space* space, const struct nv_engine* engine) {
    struct nv_chan* chan = nv_chan_create(space, engine);
    struct nv_job* job = IS_ERR(chan) ? NULL : kzalloc(sizeof(*job));
    struct dma_fence* fence;
    u32 class = engine->kind == NV_GRAPHICS ? nv_class_3d(nv) : engine->kind == NV_VIDEO ? nv_class_video(nv) :
                nv_class_copy(nv);

    if (IS_ERR(chan)) return PTR_ERR(chan);

    int error = job ? nv_chan_add_object(chan, class) : -ENOMEM;

    if (error) {
        nv_job_free(job);
    } else if (!(error = nv_chan_submit(chan, job, &fence))) {
        error = dma_fence_wait(fence, false, timer_ticks() + TEST_TICKS);

        if (!error)
            error = fence->error;

        dma_fence_put(fence);
    }

    nv_chan_destroy(chan);

    return error;
}

static int test(struct nv* nv) {
    struct nv_space* space = nv_space_create(nv, false);
    struct nv_render* render = nv->render;

    if (IS_ERR(space)) return PTR_ERR(space);

    int error = test_engine(nv, space, &render->graphics);

    // Without this one, programs copy with the graphics engine
    if (!error && render->copy.type && test_engine(nv, space, &render->copy)) {
        nv_err(nv, "the copy engine does not work\n");
        render->copy.type = 0;
    }

    if (!error && render->video.type) {
        int result = find_video_size(nv);

        if (!result)
            result = test_engine(nv, space, &render->video);

        if (result) {
            nv_err(nv, "the video engine does not work: %d\n", result);
            render->video.type = 0;
        }
    }

    nv_space_put(space);

    return error;
}

static void look_for_fences(struct timer_list* timer) {
    struct nv_render* render = container_of(timer, struct nv_render, timer);

    if (nv_chan_poll(render))
        mod_timer(timer, timer_ticks() + 1);
}

int nv_render_init(struct nv* nv) {
    struct nv_render* render = kzalloc(sizeof(*render));

    if (!render) return -ENOMEM;

    render->nv = nv;
    idr_init(&render->clients);
    mutex_init(&render->clients_lock);
    mutex_init(&render->chids_lock);
    mutex_init(&render->destroy_lock);
    lock_init(&render->lock);
    INIT_LIST_HEAD(&render->channels);
    timer_setup(&render->timer, look_for_fences);
    nv_chids_init(render);
    __atomic_store_n(&nv->render, render, __ATOMIC_RELEASE);

    int error = find_engines(nv);

    if (!error)
        error = find_fault_size(nv);
    if (!error)
        error = nv_graphics_init(nv);
    if (!error)
        error = test(nv);
    if (error) return error;

    nv_info(nv, "3D works, with %u units in %u groups%s\n", render->units >> 8, render->units & 0xFF,
            render->video.type ? ", and video" : "");

    return 0;
}

void nv_render_stop(struct nv* nv) {
    if (!nv->render) return;

    nv_chan_stop(nv);
    nv_graphics_fini(nv);
}

void nv_render_fini(struct nv* nv) {
    struct nv_render* render = nv->render;

    if (!render) return;

    del_timer_sync(&render->timer);
    idr_destroy(&render->clients);
    nv->render = NULL;
    kfree(render);
}

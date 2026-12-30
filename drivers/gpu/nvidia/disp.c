#include "disp.h"

#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/string.h>
#include <nucleus/time/timer.h>

// The display engine. A mode is set with methods, which are written to rings ("channels"): one
// for the core, and for each window one with its picture and one with its position.

#define CLIENT     NV_CLIENT
#define DEVICE     0xDE1D0000
#define SUBDEVICE  0x5D1D0000
#define DISPLAY    0x00730000
#define HOTPLUG    0x007E0000

#define NOT_SUPPORTED 0x56

// Objects in the instance memory, with names for the methods
#define HANDLE_NOTIFIER 0xF0000000
#define HANDLE_VRAM     0xF0000001
#define HANDLE_SCREEN   0xFB000000
#define HANDLE_BLOCKS   0xFB000006
#define INSTANCE_SIZE   0x10000
#define HASH_SIZE       0x2000
#define HASH_BITS       10
#define OBJECT_SIZE     32

#define USER_CORE     0x680000
#define USER_WINDOW   0x690000
#define USER_POSITION 0x6B0000
#define USER_CURSOR   0x6D8000
#define USER_PUT      0
#define USER_GET      4

#define CHANNEL_CORE        0
#define CHANNEL_WINDOW(i)   (1 + (i))
#define CHANNEL_POSITION(i) (33 + (i))

#define RING_WORDS 1024
#define RING_BATCH 256              // the most that is written at once
#define RING_JUMP  0x20000000

#define EXCEPTION 0x611020

#define NOTIFIER_BEGUN    1U
#define NOTIFIER_FINISHED 2U
#define NOTIFIER_SIZE     16

#define SCAN_LINE(head) (0x616330 + (head) * 0x800)

// Methods of the core
#define CORE_UPDATE            0x200
#define CORE_NOTIFIER          0x208
#define CORE_NOTIFIER_CONTROL  0x20C
#define CORE_INTERLOCK         0x218    // with cursors, and with windows
#define CORE_SOR(i)            (0x300 + (i) * 0x20)
#define CORE_WINDOW_OWNER(i)   (0x1000 + (i) * 0x80)
#define CORE_WINDOW_FORMATS(i) (0x1004 + (i) * 0x80)
#define CORE_WINDOW_USAGE(i)   (0x1010 + (i) * 0x80)

#define HEAD(i, method) ((method) + (i) * 0x400)
#define HEAD_PROCAMP    0x2000
#define HEAD_RESOURCE   0x2004
#define HEAD_INTERLACE  0x2008
#define HEAD_CLOCK      0x200C
#define HEAD_DITHER     0x2018
#define HEAD_DISPLAY    0x2020
#define HEAD_CLOCK_MAX  0x2028
#define HEAD_USAGE      0x2030
#define HEAD_VIEW_IN    0x204C
#define HEAD_VIEW_OUT   0x2058
#define HEAD_RASTER     0x2064
#define HEAD_BLANK2     0x2074
#define HEAD_CURSOR_MEMORY 0x2088
#define HEAD_CURSOR_OFFSET 0x2090
#define HEAD_CURSOR     0x209C          // and how it is mixed with the rest
#define HEAD_LUT        0x2280
#define HEAD_LUT_MEMORY 0x2288

// Methods of windows
#define WINDOW_UPDATE          0x200
#define WINDOW_SEMAPHORE       0x218    // and a notifier
#define WINDOW_NOTIFIER        0x21C    // and where in it
#define WINDOW_SIZE            0x224
#define WINDOW_MEMORY          0x240
#define WINDOW_OFFSET          0x260
#define WINDOW_POINT_IN        0x290
#define WINDOW_SIZE_IN         0x298
#define WINDOW_SIZE_OUT        0x2A4
#define WINDOW_COMPOSITION     0x2EC
#define WINDOW_PRESENT         0x308
#define WINDOW_INTERLOCK       0x370    // with the core, and with other windows
#define WINDOW_COLORS          0x400
#define WINDOW_LUT             0x440
#define WINDOW_LUT_MEMORY      0x444

#define POSITION_POINT_OUT     0x208

#define CURSOR_POINT_OUT       0x208    // a register, like CURSOR_UPDATE
#define CURSOR_UPDATE          0x200
#define CURSOR_ARGB            0xCFU
#define CURSOR_ON              0x80000000U
#define CURSOR_BLEND           0x72FF   // the colors have the alpha in them already

#define FORMAT_XRGB 0xE6
#define LINEAR      0x10               // only for Turing, the others see it from the memory

#define DEPTH_24 4

// Tables with 1024 colors and one more, after a header
#define LUT_ENTRIES 1024
#define LUT_HEADER  0x20
#define LUT_SIZE    0x4000

struct classes {
    u32 root, core, window, position, cursor;
};

static const struct classes classes[] = {
    [NV_TURING] = { 0xC570, 0xC57D, 0xC57E, 0xC57B, 0xC57A },
    [NV_AMPERE] = { 0xC670, 0xC67D, 0xC67E, 0xC67B, 0xC67A },
    [NV_ADA]    = { 0xC770, 0xC77D, 0xC67E, 0xC67B, 0xC67A },
};

int nv_disp_control(struct nv* nv, u32 command, void* params, usize size) {
    return nv_rm_control(nv, CLIENT, DISPLAY, command, params, size);
}

int nv_disp_try_control(struct nv* nv, u32 command, void* params, usize size) {
    u32 status;

    return nv_rm_try_control(nv, CLIENT, DISPLAY, command, params, size, &status);
}

static int internal_control(struct nv* nv, u32 command, void* params, usize size) {
    return nv_rm_control(nv, nv->internal_client, nv->internal_subdevice, command, params, size);
}

// Channels --------------------------------------------------------------------------------------------

static int channel_init(struct nv* nv, struct nv_channel* channel, u32 class, u32 instance, u32 number, u32 user) {
    *channel = (struct nv_channel) { .class = class, .instance = instance, .number = number, .user = user };

    int error = nv_mem_alloc(&channel->push, RING_WORDS * 4);

    if (error) return error;

    NV2080_CTRL_INTERNAL_DISPLAY_CHANNEL_PUSHBUFFER_PARAMS ring = {
        .addressSpace = ADDR_SYSMEM, .physicalAddr = channel->push.addr, .limit = channel->push.size - 1,
        .cacheSnoop = 1, .hclass = class, .channelInstance = instance, .valid = 1,
        .pbTargetAperture = PHYS_PCI_COHERENT, .subDeviceId = 1,
    };
    NV50VAIO_CHANNELDMA_ALLOCATION_PARAMETERS params = { .channelInstance = instance, .subDeviceId = 1 };

    error = internal_control(nv, NV2080_CTRL_CMD_INTERNAL_DISPLAY_CHANNEL_PUSHBUFFER, &ring, sizeof(ring));

    return error ? error : nv_rm_alloc(nv, CLIENT, classes[nv->chip->family].root << 16, class << 16 | instance,
                                       class, &params, sizeof(params));
}

static void channel_fini(struct nv* nv, struct nv_channel* channel) {
    if (!channel->push.data) return;

    nv_rm_free(nv, CLIENT, channel->class << 16 | channel->instance);
    nv_mem_free(&channel->push);
}

static bool wait_get(struct nv* nv, struct nv_channel* channel, u32 offset) {
    if (nv_wait(nv, channel->user + USER_GET, ~0U, offset, 2000)) return true;

    nv_err(nv, "channel %u is stuck at %x, not %x\n", channel->number, nv_rd32(nv, channel->user + USER_GET), offset);

    return false;
}

static void kick(struct nv* nv, struct nv_channel* channel) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    nv_wr32(nv, channel->user + USER_PUT, channel->used * 4);
}

// Makes room for one batch. The ring starts again only when it is empty.
static int begin(struct nv* nv, struct nv_channel* channel) {
    if (channel->used + RING_BATCH < RING_WORDS) return 0;
    if (!wait_get(nv, channel, channel->used * 4)) return -ETIMEDOUT;

    ((volatile u32*)channel->push.data)[channel->used] = RING_JUMP;
    channel->used = 0;
    kick(nv, channel);

    return wait_get(nv, channel, 0) ? 0 : -ETIMEDOUT;
}

// Values for a method and those after it
static void push(struct nv_channel* channel, u32 method, const u32* values, u32 count) {
    volatile u32* ring = channel->push.data;

    ring[channel->used++] = count << 18 | method;

    for (u32 i = 0; i < count; i++)
        ring[channel->used++] = values[i];
}

#define PUSH(channel, method, ...)                                                                      \
    push(channel, method, (const u32[]) { __VA_ARGS__ }, sizeof((const u32[]) { __VA_ARGS__ }) / sizeof(u32))

static void report_exceptions(struct nv* nv) {
    for (u32 i = 0; i <= 2 * NV_MAX_HEADS; i++) {
        u32 at = EXCEPTION + i * 12, status = nv_rd32(nv, at);

        if (!(status & 0x80000000)) continue;

        nv_err(nv, "channel %u: error %u at method %x, data %x, code %x\n", i, status >> 12 & 7,
               (status & 0xFFF) << 2, nv_rd32(nv, at + 4), nv_rd32(nv, at + 8));
        nv_wr32(nv, at, 0x90000000);
    }
}

// Makes everything count that was written before, together with that of a window if there is one
static int update_core(struct nv* nv, u32 windows) {
    struct nv_disp* disp = nv->disp;
    struct nv_channel* core = &disp->core;

    for (u32 i = 0; i < 16; i += 4)
        nv_vram_wr32(nv, disp->notifier.addr + i, 0);

    // The registers have to be there before the display engine writes to the same memory
    nv_vram_rd32(nv, disp->notifier.addr);
    PUSH(core, CORE_NOTIFIER_CONTROL, 1U << 12);
    PUSH(core, CORE_INTERLOCK, 0, windows);
    PUSH(core, CORE_UPDATE, 1);
    PUSH(core, CORE_NOTIFIER_CONTROL, 0);
    kick(nv, core);

    for (u32 ms = 0; ms < 3000; ms++) {
        if (nv_vram_rd32(nv, disp->notifier.addr) >> 30 == NOTIFIER_FINISHED) return 0;

        // It may have something to say
        nv_rpc_wait(nv, 0, NULL, 0, 0);
        timer_sleep_ms(1);
    }

    nv_err(nv, "the display engine does not answer\n");
    report_exceptions(nv);

    return -ETIMEDOUT;
}

static void update_window(struct nv* nv, struct nv_head* head, bool position) {
    struct nv_channel* window = &head->window;

    PUSH(window, WINDOW_INTERLOCK, 1, 1U << window->instance);
    PUSH(window, WINDOW_UPDATE, 1U | (position ? 1U << 12 : 0));
    kick(nv, window);
}

// Objects that channels know by their handles ---------------------------------------------------------

static u32 add_object(struct nv* nv, u32 flags, u64 start, u64 limit) {
    struct nv_disp* disp = nv->disp;
    u32 offset = disp->next_object;
    const u32 words[] = {
        flags, start >> 8, start >> 40, limit >> 8, limit >> 40, 0,
    };

    for (u32 i = 0; i < 6; i++)
        nv_vram_wr32(nv, disp->instance.addr + offset + i * 4, words[i]);

    disp->next_object += OBJECT_SIZE;

    return offset;
}

static void bind_object(struct nv* nv, u32 channel, u32 handle, u32 offset) {
    u64 table = nv->disp->instance.addr;
    u32 mask = HASH_SIZE / 8 - 1, slot = channel << (HASH_BITS - 4);

    for (u32 rest = handle; rest; rest >>= HASH_BITS)
        slot ^= rest & mask;

    for (slot &= mask; nv_vram_rd32(nv, table + slot * 8); slot = (slot + 1) & mask);

    nv_vram_wr32(nv, table + slot * 8 + 4, offset << 9 | channel << 25 | (CLIENT & 0x3FFF));
    nv_vram_wr32(nv, table + slot * 8, handle);
}

static void make_objects(struct nv* nv) {
    struct nv_disp* disp = nv->disp;

    for (u32 i = 0; i < INSTANCE_SIZE; i += 4)
        nv_vram_wr32(nv, disp->instance.addr + i, 0);

    disp->next_object = HASH_SIZE;

    // 1: video memory, 4: can be written, 0x40: small pages
    u32 notifier = add_object(nv, 0x45, disp->notifier.addr, disp->notifier.addr + 0xFFF);
    u32 vram = add_object(nv, 0x45, 0, nv->fb.size - 1);
    u32 flips = add_object(nv, 0x45, disp->flips.addr, disp->flips.addr + 0xFFF);
    u32 screen = add_object(nv, 0x05, 0, nv->fb.size - 1);
    u32 blocks = add_object(nv, 0x100005, 0, nv->fb.size - 1);

    bind_object(nv, CHANNEL_CORE, HANDLE_NOTIFIER, notifier);
    bind_object(nv, CHANNEL_CORE, HANDLE_VRAM, vram);

    for (u32 i = 0; i < disp->num_heads; i++) {
        bind_object(nv, CHANNEL_WINDOW(2 * i), HANDLE_NOTIFIER, flips);
        bind_object(nv, CHANNEL_WINDOW(2 * i), HANDLE_VRAM, vram);
        bind_object(nv, CHANNEL_WINDOW(2 * i), HANDLE_SCREEN, screen);
        bind_object(nv, CHANNEL_WINDOW(2 * i), HANDLE_BLOCKS, blocks);
    }

    nv_vram_rd32(nv, disp->instance.addr);
}

// 0 to 0xFFFF for 0 to 1, as a floating-point number with 16 bits
static u16 to_float(u16 value) {
    u32 exponent = 14;

    if (!value) return 0;

    for (; !(value & 0x8000); value <<= 1)
        exponent--;

    return exponent << 10 | (value >> 5 & 0x3FF);
}

// Tables that change nothing. The hardware always wants one for the output and one for windows.
static void make_luts(struct nv* nv) {
    for (u32 table = 0; table < 2; table++) {
        u64 at = nv->disp->luts.addr + table * LUT_SIZE;

        for (u32 i = 0; i < LUT_HEADER; i += 4)
            nv_vram_wr32(nv, at + i, 0);

        for (u32 i = 0; i <= LUT_ENTRIES; i++) {
            // The last one is there twice, to have something between it and the next
            u32 value = (i < LUT_ENTRIES ? i : LUT_ENTRIES - 1) << 6;

            if (table)
                value = to_float(value);

            nv_vram_wr32(nv, at + LUT_HEADER + i * 8, value << 16 | value);
            nv_vram_wr32(nv, at + LUT_HEADER + i * 8 + 4, value);
        }
    }
}

// Heads --------------------------------------------------------------------------------------------------

static void push_timings(struct nv_channel* core, u32 head, const struct drm_mode_modeinfo* info) {
    // Counted from one after the start of the sync
    u32 h_sync = info->hsync_end - info->hsync_start - 1, h_blank = info->htotal - info->hsync_start - 1;
    u32 v_sync = info->vsync_end - info->vsync_start - 1, v_blank = info->vtotal - info->vsync_start - 1;

    PUSH(core, HEAD(head, HEAD_RASTER), info->htotal | (u32)info->vtotal << 16, h_sync | v_sync << 16,
         h_blank | v_blank << 16, (h_blank + info->hdisplay) | (v_blank + info->vdisplay) << 16);
    PUSH(core, HEAD(head, HEAD_BLANK2), 1);
    PUSH(core, HEAD(head, HEAD_INTERLACE), 0);
    PUSH(core, HEAD(head, HEAD_CLOCK), info->clock * 1000);
    PUSH(core, HEAD(head, HEAD_CLOCK_MAX), info->clock * 1000);
    // Cursors up to 256x256, a table for colors, and two taps for scaling
    PUSH(core, HEAD(head, HEAD_USAGE), 4 | 1U << 4 | 1U << 8 | 1U << 12);
}

static void push_surface(struct nv* nv, struct nv_channel* window, const struct nv_surface* surface, u32 x, u32 y) {
    u32 linear = !surface->blocks && nv->chip->family == NV_TURING ? LINEAR : 0;

    // At a vblank, and not before the next one
    PUSH(window, WINDOW_PRESENT, 1);
    PUSH(window, WINDOW_SIZE, surface->width | surface->height << 16, linear | surface->block_height, FORMAT_XRGB,
         surface->pitch >> 6);
    PUSH(window, WINDOW_MEMORY, surface->blocks ? HANDLE_BLOCKS : HANDLE_SCREEN);
    PUSH(window, WINDOW_OFFSET, surface->addr >> 8);
    PUSH(window, WINDOW_POINT_IN, x | y << 16);
}

static struct nv_surface own_screen(const struct nv_head* head, u32 width, u32 height) {
    return (struct nv_surface) { .addr = head->memory.addr, .width = width, .height = height, .pitch = head->pitch };
}

static void push_window(struct nv* nv, struct nv_head* head, const struct nv_mode* mode) {
    static const u32 identity[12] = { 0x10000, 0, 0, 0, 0, 0x10000, 0, 0, 0, 0, 0x10000, 0 };
    struct nv_channel* window = &head->window;
    struct nv_surface screen = own_screen(head, mode->info->hdisplay, mode->info->vdisplay);
    u32 size = mode->info->hdisplay | (u32)mode->info->vdisplay << 16;

    PUSH(window, WINDOW_SEMAPHORE, 0, 0);
    push_surface(nv, window, &screen, 0, 0);
    PUSH(window, WINDOW_SIZE_IN, size);
    PUSH(window, WINDOW_SIZE_OUT, size);
    // Entries with 10 bits: header, 1024 and one more
    PUSH(window, WINDOW_LUT, (4 + LUT_ENTRIES + 1) << 8 | 2 << 2, HANDLE_VRAM, (nv->disp->luts.addr + LUT_SIZE) >> 8);
    push(window, WINDOW_COLORS, identity, 12);
    // Covers everything: depth, alpha, factors K1 and 1 - K1, and no color keys
    PUSH(window, WINDOW_COMPOSITION, 255 << 4, 0xFF, 0x4422, 0xFFFF0000, 0xFFFF0000, 0xFFFF0000, 0xFFFF0000);
}

static void set_timing(struct nv_head* head, const struct drm_mode_modeinfo* info) {
    // As in push_timings(), and the picture comes after the blank lines
    head->lines = info->vtotal;
    head->blank_line = info->vtotal - info->vsync_start - 1 + info->vdisplay;
    head->line_ns = (u64)info->htotal * 1000000 / info->clock;
}

int nv_head_enable(struct nv* nv, struct nv_head* head, const struct nv_mode* mode) {
    const struct drm_mode_modeinfo* info = mode->info;
    struct nv_disp* disp = nv->disp;
    struct nv_channel *core = &disp->core, *position = &head->position;
    u32 size = info->hdisplay | (u32)info->vdisplay << 16, index = head->index;
    int error = begin(nv, core);

    if (error || (error = begin(nv, &head->window)) || (error = begin(nv, position))) return error;

    head->pitch = mode->pitch;
    head->width = info->hdisplay;
    head->height = info->vdisplay;
    head->flipping = false;
    set_timing(head, info);

    PUSH(core, HEAD(index, HEAD_DISPLAY), mode->display);
    PUSH(core, CORE_SOR(mode->sor), 1U << index | mode->protocol << 8);
    PUSH(core, HEAD(index, HEAD_VIEW_IN), size);
    PUSH(core, HEAD(index, HEAD_VIEW_OUT), size);
    push_timings(core, index, info);
    PUSH(core, HEAD(index, HEAD_DITHER), 0);
    PUSH(core, HEAD(index, HEAD_PROCAMP), 0);
    PUSH(core, HEAD(index, HEAD_RESOURCE), (info->flags & DRM_MODE_FLAG_NHSYNC ? 1U << 2 : 0) |
         (info->flags & DRM_MODE_FLAG_NVSYNC ? 1U << 3 : 0) | DEPTH_24 << 4 | 0x3FU << 26);

    // The owners of windows can only change in an update without windows
    for (u32 i = 0; i < 2 * disp->num_heads; i++)
        PUSH(core, CORE_WINDOW_OWNER(i), i / 2);

    if ((error = update_core(nv, 0))) return error;

    PUSH(core, HEAD(index, HEAD_LUT), (4 + LUT_ENTRIES + 1) << 8 | 2 << 2 | 1, ~0U, HANDLE_VRAM,
         disp->luts.addr >> 8);
    push_window(nv, head, mode);
    PUSH(position, POSITION_POINT_OUT, 0);
    PUSH(position, WINDOW_UPDATE, 1 | 1U << 1);
    kick(nv, position);
    update_window(nv, head, true);

    return update_core(nv, 1U << head->window.instance);
}

int nv_head_disable(struct nv* nv, struct nv_head* head, u32 sor) {
    struct nv_channel *core = &nv->disp->core, *window = &head->window;
    int error = begin(nv, core);

    if (error || (error = begin(nv, window))) return error;

    PUSH(core, HEAD(head->index, HEAD_LUT_MEMORY), 0);
    PUSH(core, HEAD(head->index, HEAD_CURSOR), CURSOR_ARGB);
    PUSH(core, HEAD(head->index, HEAD_CURSOR_MEMORY), 0);
    PUSH(window, WINDOW_NOTIFIER, 0);
    PUSH(window, WINDOW_PRESENT, 0);
    PUSH(window, WINDOW_MEMORY, 0);
    PUSH(window, WINDOW_LUT_MEMORY, 0);
    PUSH(core, HEAD(head->index, HEAD_DISPLAY), 0);
    PUSH(core, CORE_SOR(sor), 0);
    update_window(nv, head, false);

    return update_core(nv, 1U << window->instance);
}

// Pictures of programs -----------------------------------------------------------------------------------

int nv_head_flip(struct nv* nv, struct nv_head* head, const struct nv_surface* surface, u32 x, u32 y) {
    struct nv_channel* window = &head->window;
    struct nv_surface screen = own_screen(head, head->width, head->height);
    int error = begin(nv, window);

    if (error) return error;

    __atomic_store_n(&head->flipping, false, __ATOMIC_RELEASE);
    head->notifier[0] = 0;
    head->notifier[0];
    __atomic_store_n(&head->flipping, true, __ATOMIC_RELEASE);

    PUSH(window, WINDOW_NOTIFIER, HANDLE_NOTIFIER, head->index * NOTIFIER_SIZE);
    push_surface(nv, window, surface ? surface : &screen, x, y);
    // Without the core, as nothing changes for it
    PUSH(window, WINDOW_INTERLOCK, 0, 0);
    PUSH(window, WINDOW_UPDATE, 1);
    kick(nv, window);

    return 0;
}

bool nv_head_flip_done(struct nv_head* head) {
    return !__atomic_load_n(&head->flipping, __ATOMIC_ACQUIRE) || head->notifier[0] >> 30 >= NOTIFIER_BEGUN;
}

i64 nv_head_vblank_time(struct nv* nv, struct nv_head* head) {
    u32 line = nv_rd32(nv, SCAN_LINE(head->index)) & 0xFFFF;
    i64 now = ktime_get_ns();

    if (line >= head->lines) return 0;

    return now - (i64)((line + head->lines - head->blank_line) % head->lines) * head->line_ns;
}

void nv_head_cursor(struct nv* nv, struct nv_head* head, const void* image, u32 size) {
    struct nv_channel* core = &nv->disp->core;
    u32 index = head->index, bytes = size * size * 4;
    u64 offset = (u64)head->next_cursor * NV_CURSOR_SIZE * NV_CURSOR_SIZE * 4;

    if (!head->cursor_user || begin(nv, core)) return;

    if (image) {
        memcpy(head->cursors + offset, image, bytes);
        // Read, so that all of it is there
        *(volatile u32*)(head->cursors + offset + bytes - 4);
        head->next_cursor = (head->next_cursor + 1) % NV_CURSORS;

        // 0 is 32x32, 1 is 64x64 and so on
        PUSH(core, HEAD(index, HEAD_CURSOR), CURSOR_ON | (u32)(__builtin_ctz(size) - 5) << 8 | CURSOR_ARGB,
             CURSOR_BLEND);
        PUSH(core, HEAD(index, HEAD_CURSOR_MEMORY), HANDLE_VRAM);
        PUSH(core, HEAD(index, HEAD_CURSOR_OFFSET), (head->cursor_memory.addr + offset) >> 8);
    } else {
        PUSH(core, HEAD(index, HEAD_CURSOR), CURSOR_ARGB);
        PUSH(core, HEAD(index, HEAD_CURSOR_MEMORY), 0);
    }

    // Nobody waits for this, so a program can change it often
    PUSH(core, CORE_INTERLOCK, 0, 0);
    PUSH(core, CORE_UPDATE, 1);
    kick(nv, core);
}

void nv_head_cursor_at(struct nv* nv, struct nv_head* head, int x, int y) {
    if (!head->cursor_user) return;

    nv_wr32(nv, head->cursor_user + CURSOR_POINT_OUT, (x & 0xFFFF) | (u32)y << 16);
    nv_wr32(nv, head->cursor_user + CURSOR_UPDATE, 1);
}

// What the BIOS shows is switched off, as it uses the hardware in other ways
static int first_update(struct nv* nv) {
    struct nv_disp* disp = nv->disp;
    struct nv_channel* core = &disp->core;
    u32 active = 0;

    for (u32 i = 0; i < disp->num_heads; i++) {
        NV0073_CTRL_SYSTEM_GET_ACTIVE_PARAMS params = { .head = i };

        if (!nv_disp_control(nv, NV0073_CTRL_CMD_SYSTEM_GET_ACTIVE, &params, sizeof(params)))
            active |= params.displayId;
    }

    PUSH(core, CORE_NOTIFIER, HANDLE_NOTIFIER);

    for (u32 i = 0; i < 2 * disp->num_heads; i++) {
        PUSH(core, CORE_WINDOW_FORMATS(i), 0xF, 0);
        // Long lines, a table for colors, and two taps for scaling
        PUSH(core, CORE_WINDOW_USAGE(i), 0x7FFF | 1U << 16 | 1U << 20);
    }

    for (u32 i = 0; i < disp->num_heads; i++)
        PUSH(core, HEAD(i, HEAD_DISPLAY), 0);

    for (u32 i = 0; i < NV_MAX_SORS; i++)
        PUSH(core, CORE_SOR(i), 0);

    int error = update_core(nv, 0);

    for (u32 rest = active & disp->supported; !error && rest; rest &= rest - 1)
        nv_dp_off(nv, rest & -rest);

    return error;
}

// Setting up ------------------------------------------------------------------------------------------------

static int init_firmware(struct nv* nv) {
    struct nv_disp* disp = nv->disp;
    NV2080_CTRL_INTERNAL_INIT_BRIGHTC_STATE_LOAD_PARAMS* backlight = kzalloc(sizeof(*backlight));

    if (!backlight) return -ENOMEM;

    // There is no backlight that only the ACPI tables of a laptop know about
    backlight->status = NOT_SUPPORTED;

    int error = internal_control(nv, NV2080_CTRL_CMD_INTERNAL_INIT_BRIGHTC_STATE_LOAD, backlight, sizeof(*backlight));

    kfree(backlight);

    // Links are trained when this driver says so
    NV0073_CTRL_CMD_DP_SET_MANUAL_DISPLAYPORT_PARAMS manual = { 0 };
    NV0073_CTRL_SYSTEM_GET_NUM_HEADS_PARAMS heads = { 0 };
    NV0073_CTRL_SYSTEM_GET_SUPPORTED_PARAMS supported = { 0 };

    if (!error)
        error = nv_disp_control(nv, NV0073_CTRL_CMD_DP_SET_MANUAL_DISPLAYPORT, &manual, sizeof(manual));
    if (!error)
        error = nv_disp_control(nv, NV0073_CTRL_CMD_SYSTEM_GET_NUM_HEADS, &heads, sizeof(heads));
    if (!error)
        error = nv_disp_control(nv, NV0073_CTRL_CMD_SYSTEM_GET_SUPPORTED, &supported, sizeof(supported));

    disp->num_heads = heads.numHeads < NV_MAX_HEADS ? heads.numHeads : NV_MAX_HEADS;
    disp->supported = supported.displayMask;

    // Such as cards that only compute
    return error ? error : !disp->num_heads || !disp->supported ? -ENODEV : 0;
}

// Not being told is not a reason to have no picture
static void listen_for_monitors(struct nv* nv) {
    NV0005_ALLOC_PARAMETERS event = {
        .hParentClient = CLIENT, .hClass = NV01_EVENT_KERNEL_CALLBACK_EX,
        .notifyIndex = NV01_EVENT_CLIENT_RM | NV2080_NOTIFIERS_HOTPLUG,
    };
    NV2080_CTRL_EVENT_SET_NOTIFICATION_PARAMS notification = {
        .event = NV2080_NOTIFIERS_HOTPLUG, .action = NV2080_CTRL_EVENT_SET_NOTIFICATION_ACTION_REPEAT,
    };

    if (nv_rm_alloc(nv, CLIENT, SUBDEVICE, HOTPLUG, NV01_EVENT_KERNEL_CALLBACK_EX, &event, sizeof(event)) ||
        nv_rm_control(nv, CLIENT, SUBDEVICE, NV2080_CTRL_CMD_EVENT_SET_NOTIFICATION, &notification,
                      sizeof(notification)))
        nv_err(nv, "new monitors are not noticed\n");
}

static int make_memory(struct nv* nv) {
    struct nv_disp* disp = nv->disp;
    int error = nv_vram_alloc(nv, INSTANCE_SIZE, INSTANCE_SIZE, false, &disp->instance);

    if (!error)
        error = nv_vram_alloc(nv, 0x1000, 0x1000, false, &disp->notifier);
    if (!error)
        error = nv_vram_alloc(nv, 2 * LUT_SIZE, 0x1000, false, &disp->luts);
    // The CPU looks at these in interrupts
    if (!error)
        error = nv_vram_alloc(nv, 0x1000, 0x1000, true, &disp->flips);
    if (!error)
        error = (disp->flip_map = nv_vram_map(nv, &disp->flips)) ? 0 : -ENOMEM;
    if (error) return error;

    make_luts(nv);

    NV2080_CTRL_INTERNAL_DISPLAY_WRITE_INST_MEM_PARAMS params = {
        .instMemPhysAddr = disp->instance.addr, .instMemSize = disp->instance.size, .instMemAddrSpace = ADDR_FBMEM,
        .instMemCpuCacheAttr = NV_MEMORY_WRITECOMBINED,
    };

    return internal_control(nv, NV2080_CTRL_CMD_INTERNAL_DISPLAY_WRITE_INST_MEM, &params, sizeof(params));
}

static int make_screens(struct nv* nv) {
    struct nv_disp* disp = nv->disp;

    for (u32 i = 0; i < disp->num_heads; i++) {
        struct nv_head* head = &disp->heads[i];
        int error = nv_vram_alloc(nv, NV_SCREEN_SIZE, NV_LARGE_PAGE, true, &head->memory);

        if (error) return error;

        head->index = i;
        head->notifier = (volatile u32*)(disp->flip_map + i * NOTIFIER_SIZE);
        head->screen = nv_vram_map(nv, &head->memory);

        if (!head->screen) return -ENOMEM;
    }

    return 0;
}

// Without cursors, programs draw them into the picture
static int make_cursor(struct nv* nv, struct nv_head* head) {
    u32 class = classes[nv->chip->family].cursor;
    NV2080_CTRL_INTERNAL_DISPLAY_CHANNEL_PUSHBUFFER_PARAMS no_ring = {
        .hclass = class, .channelInstance = head->index,
    };
    NV50VAIO_CHANNELPIO_ALLOCATION_PARAMETERS params = { .channelInstance = head->index };
    u32 size = NV_CURSORS * NV_CURSOR_SIZE * NV_CURSOR_SIZE * 4;
    int error = nv_vram_alloc(nv, size, 0x10000, true, &head->cursor_memory);

    if (!error)
        error = (head->cursors = nv_vram_map(nv, &head->cursor_memory)) ? 0 : -ENOMEM;
    if (!error)
        error = internal_control(nv, NV2080_CTRL_CMD_INTERNAL_DISPLAY_CHANNEL_PUSHBUFFER, &no_ring, sizeof(no_ring));
    if (!error)
        error = nv_rm_alloc(nv, CLIENT, classes[nv->chip->family].root << 16, class << 16 | head->index, class,
                            &params, sizeof(params));
    if (!error)
        head->cursor_user = USER_CURSOR + head->index * 0x1000;

    return error;
}

static void make_cursors(struct nv* nv) {
    int error = 0;

    for (u32 i = 0; !error && i < nv->disp->num_heads; i++)
        error = make_cursor(nv, &nv->disp->heads[i]);

    if (error)
        nv_err(nv, "there are no cursors: %d\n", error);
    else
        nv->shadow.cursor_size = NV_CURSOR_SIZE;
}

static int make_channels(struct nv* nv) {
    const struct classes* class = &classes[nv->chip->family];
    struct nv_disp* disp = nv->disp;
    int error = nv_rm_alloc(nv, CLIENT, DEVICE, class->root << 16, class->root, NULL, 0);

    if (!error)
        error = channel_init(nv, &disp->core, class->core, 0, CHANNEL_CORE, USER_CORE);

    // Each head has two windows, and one is enough
    for (u32 i = 0; !error && i < disp->num_heads; i++) {
        struct nv_head* head = &disp->heads[i];
        u32 window = 2 * i;

        error = channel_init(nv, &head->window, class->window, window, CHANNEL_WINDOW(window),
                             USER_WINDOW + window * 0x1000);

        if (!error)
            error = channel_init(nv, &head->position, class->position, window, CHANNEL_POSITION(window),
                                 USER_POSITION + window * 0x1000);
    }

    return error;
}

int nv_disp_init(struct nv* nv) {
    struct nv_disp* disp = nv->disp = kzalloc(sizeof(*disp));

    if (!disp) return -ENOMEM;

    mutex_init(&disp->lock);

    int error = make_memory(nv);

    if (!error)
        error = nv_rm_make_client(nv, CLIENT);
    if (!error)
        error = nv_rm_alloc(nv, CLIENT, DEVICE, DISPLAY, NV04_DISPLAY_COMMON, NULL, 0);
    if (!error)
        error = init_firmware(nv);
    if (!error)
        error = make_screens(nv);
    if (error) return error;

    listen_for_monitors(nv);
    nv->taken = true;
    fb_remove_conflicting(nv->pdev->areas[1].start, nv->pdev->areas[1].end - nv->pdev->areas[1].start + 1);
    make_objects(nv);
    error = make_channels(nv);

    if (!error) {
        make_cursors(nv);
        error = first_update(nv);
    }

    return error ? error : nv_outputs_init(nv);
}

void nv_disp_stop(struct nv* nv) {
    struct nv_disp* disp = nv->disp;

    if (!disp) return;

    mutex_lock(&disp->lock);

    for (u32 i = 0; i < disp->num_heads; i++) {
        if (disp->heads[i].cursor_user)
            nv_rm_free(nv, CLIENT, classes[nv->chip->family].cursor << 16 | i);

        disp->heads[i].cursor_user = 0;
        channel_fini(nv, &disp->heads[i].position);
        channel_fini(nv, &disp->heads[i].window);
    }

    channel_fini(nv, &disp->core);
    mutex_unlock(&disp->lock);
}

void nv_disp_free(struct nv* nv) {
    for (u32 i = 0; nv->disp && i < NV_MAX_HEADS; i++) {
        if (nv->disp->heads[i].screen)
            iounmap(nv->disp->heads[i].screen);
        if (nv->disp->heads[i].cursors)
            iounmap(nv->disp->heads[i].cursors);
    }

    if (nv->disp && nv->disp->flip_map)
        iounmap(nv->disp->flip_map);

    kfree(nv->disp);
    nv->disp = NULL;
}

// Streams of DisplayPort ---------------------------------------------------------------------------------------

// Pixels are sent in units of 64 symbols, which have to be filled at the right time. The rules are
// those of NVIDIA for streams with 24 bits for each pixel.
bool nv_dp_stream(const struct nv_dp_link* link, const struct drm_mode_modeinfo* mode, struct nv_dp_stream* stream) {
    const u64 precision = 100000, unit = 64, depth = 24;
    u64 rate = link->rate * 27000000ULL, clock = mode->clock * 1000ULL, lanes = link->lanes;
    u32 adjust = link->more_watermark ? 8 : 2, least = link->more_watermark ? 22 : 20;
    u32 width = mode->hdisplay, total = mode->htotal;

    if (!clock || !lanes || clock * depth >= 8 * rate * lanes || width <= 60) return false;

    u64 ratio = clock * depth * precision / (8 * rate * lanes);

    if (ratio > precision) return false;

    u64 fill = ratio * unit * (precision - ratio) / precision;
    u32 watermark = adjust + (2 * (depth * precision / (8 * lanes)) + fill) / precision;

    if (watermark > 39 || watermark > width * depth / (8 * lanes)) return false;

    // Between two lines there are a few more symbols, and pixels that fill up the lanes
    u64 bits = 3 * 8 * lanes * (link->enhanced ? 2 : 1) + 3 * 8 * 4;

    if (width % lanes)
        bits += (lanes - width % lanes) * depth;

    u32 min_blank = bits * precision / (8 * lanes) * clock / rate / precision + 12;

    if (min_blank > total - width) return false;

    i64 h_symbols = (i64)((total - width - min_blank) * rate / clock) - 4 - (lanes == 1 ? 9 : lanes == 2 ? 6 : 3);
    i64 v_symbols = (i64)((width - 40) * rate / clock) - 1 - (lanes == 1 ? 39 : lanes == 2 ? 21 : 12);

    *stream = (struct nv_dp_stream) {
        .watermark = watermark < least ? least : watermark,
        .h_symbols = h_symbols < 0 ? 0 : h_symbols, .v_symbols = v_symbols < 0 ? 0 : v_symbols,
    };

    return true;
}

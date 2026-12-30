#ifndef _NV_DISP_H
#define _NV_DISP_H

#include "nv.h"

// Heads make a picture from the windows on them, and give it to an SOR ("serial output
// resource"), which sends it to a connector.

#define NV_MAX_HEADS 4
#define NV_MAX_SORS  4

// Of each head. Enough for 5120x2160.
#define NV_SCREEN_SIZE  0x3000000U
#define NV_PITCH_ALIGN  256
#define NV_CURSOR_SIZE  256
#define NV_CURSORS      4           // images of each head, so that the one that is shown does not change

struct nv_channel {                 // takes commands from a ring in memory
    u32 class, instance, number;
    u32 user;                       // its registers
    struct nv_mem push;
    u32 used;                       // in the ring, in words
};

struct nv_head {
    u32 index;
    struct nv_vram memory;
    u8* screen;
    u32 width, height, pitch;
    struct nv_channel window, position;
    bool used;

    struct nv_vram cursor_memory;
    u8* cursors;
    u32 cursor_user, next_cursor;   // its registers, or 0

    // For interrupts. The card writes to `notifier` when a picture is on the screen. The lines are
    // counted from the start of the sync, and the blank ones start at `blank_line`.
    volatile u32* notifier;
    bool flipping;
    u32 lines, blank_line, line_ns;
};

struct nv_mode {                    // what a head sends
    const struct drm_mode_modeinfo* info;
    u32 pitch;
    u32 sor, protocol;              // a protocol of SOR_SET_CONTROL
    u32 display;                    // one bit
};

struct nv_disp {
    mutex_t lock;                   // of everything here. Comes after the one of the modes.
    u32 num_heads, sors;            // those that are in use, as bits
    struct nv_head heads[NV_MAX_HEADS];
    struct nv_vram instance, notifier, luts, flips;
    u8* flip_map;
    u32 next_object;                // free memory in `instance`
    struct nv_channel core;
    u32 supported;                  // all displays, as bits
    u32 link_rate;                  // the highest for DisplayPort, in 270 MHz
    bool more_watermark;
};

struct nv_dp_link {                 // what a stream needs to know
    u32 lanes, rate;                // in 270 MHz
    bool enhanced, more_watermark;
};

struct nv_dp_stream {
    u32 watermark, h_symbols, v_symbols;
};

// A command for the object that has the monitors
int nv_disp_control(struct nv* nv, u32 command, void* params, usize size);
int nv_disp_try_control(struct nv* nv, u32 command, void* params, usize size);     // without a message
int nv_head_enable(struct nv* nv, struct nv_head* head, const struct nv_mode* mode);
int nv_head_disable(struct nv* nv, struct nv_head* head, u32 sor);
// Another picture for a head that is on, from the next vblank on; or its own, with NULL
int nv_head_flip(struct nv* nv, struct nv_head* head, const struct nv_surface* surface, u32 x, u32 y);
bool nv_head_flip_done(struct nv_head* head);
i64 nv_head_vblank_time(struct nv* nv, struct nv_head* head);
// An image with size * size pixels, or none with NULL
void nv_head_cursor(struct nv* nv, struct nv_head* head, const void* image, u32 size);
void nv_head_cursor_at(struct nv* nv, struct nv_head* head, int x, int y);
// False if the link is too slow
bool nv_dp_stream(const struct nv_dp_link* link, const struct drm_mode_modeinfo* mode, struct nv_dp_stream* stream);

// Connectors (output.c)
int nv_outputs_init(struct nv* nv);
bool nv_mode_valid(struct shadow_output* output, const struct drm_mode_modeinfo* mode);
int nv_set_mode(struct shadow_output* output, const struct drm_mode_modeinfo* mode);
void nv_disable(struct shadow_output* output);
void nv_detect(struct shadow_output* output);
void nv_scan_out(struct shadow_output* output, const struct drm_framebuffer* fb, u32 x, u32 y);
void nv_panic(struct shadow_output* output);
i64 nv_vblank_time(struct shadow_output* output);
bool nv_flip_done(struct shadow_output* output);
void nv_set_cursor(struct shadow_output* output, const struct drm_framebuffer* fb);
void nv_move_cursor(struct shadow_output* output, int x, int y);
void nv_dp_off(struct nv* nv, u32 display);
// After a monitor was plugged in: its link has to be trained again if it was in use
void nv_outputs_check(struct nv* nv);

#endif // _NV_DISP_H

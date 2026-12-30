#ifndef _NV_H
#define _NV_H

#include <nucleus/dev/firmware.h>
#include <nucleus/dev/pci.h>
#include <nucleus/errno.h>
#include <nucleus/stdio.h>
#include <nucleus/util/completion.h>
#include <nucleus/util/mutex.h>

#include "../shadow.h"
#include "nvrm.h"

// NVIDIA cards with a GSP: a RISC-V processor on the card that runs most of what is a driver
// elsewhere ("RM"). This starts its firmware, and then asks it for monitors and links. Only the
// display channels are used directly. See docs/nvidia.md.

#define NV_REGS_SIZE 0x1000000
#define NV_MESSAGE_SIZE 0x10000
#define NV_FIRMWARE_VERSION "570.144"
#define NV_LARGE_PAGE 0x200000U

enum nv_family { NV_TURING, NV_AMPERE, NV_ADA };

struct nv_chip {
    u16 id;
    enum nv_family family;
    cstr name, firmware;            // and the directory of its firmware
    cstr signature;                 // section in the firmware
};

struct nv_mem {                     // memory of the computer that the card can reach
    void* data;
    u64 addr;
    usize size;
};

struct nv_falcon {                  // a small processor on the card
    struct nv* nv;
    cstr name;
    u32 base;
};

struct nv_ucode {                   // a program for one
    struct nv_mem img;
    // Three parts: where they are in the image, where they belong to, and how large they are
    u32 nmem_img, nmem_base, nmem_size;     // code that needs no signature
    u32 imem_img, imem_base, imem_size;
    u32 dmem_img, dmem_base, dmem_size;
    u32 dmem_sign, boot_addr, engine_id, ucode_id;
    const u8* loader;               // starts it, or NULL. Not a copy.
    u32 loader_size;
};

struct nv_layout {                  // where the firmware is in video memory
    u64 size, vga, end, frts, boot, elf, elf_size, heap, heap_size, wpr, rsvd;
};

struct nv_queue {                   // of messages, one page each
    volatile u32* write;
    volatile u32* read;
    u8* entries;
    u32 count, sequence;
};

struct nv_radix3 {                  // a page table with three levels for the firmware
    struct nv_mem top, middle;
    u64* tables;                    // physical addresses of pages
    u64* pages;
    u32 num_tables, num_pages;
};

struct nv_vram {                    // of the card
    u64 addr;
    usize size;
};

struct nv_chunk;

struct nv_inst {                    // a few pages of it that the CPU writes
    struct nv_chunk* chunk;
    u64 addr;
    u8* map;
    u32 pages;
};

#define NV_MAX_RECORDS 16
#define NV_MAX_EVENTS  32

struct nv_start_log {               // what the firmware sent while it started, in case that it fails
    u32 num_records, num_events;
    u16 events[NV_MAX_EVENTS];
    NV2080CtrlNocatJournalInsertRecord records[NV_MAX_RECORDS];
};

struct nv_disp;
struct nv_render;

struct nv {
    struct shadow_card shadow;
    struct pci_dev* pdev;
    const struct nv_chip* chip;
    volatile u32* regs;
    cstr name;

    u8* bios;
    u32 bios_size, image0_size, imaged_addr;

    const struct firmware *fw_gsp, *fw_boot, *fw_load, *fw_unload, *fw_loader;
    struct nv_falcon gsp, sec2;
    struct nv_layout fb;
    struct nv_mem boot, wpr_meta, signature, libos, logs[3], rmargs, shared, flush;
    struct nv_radix3 image;
    struct nv_queue cmdq, msgq;
    u32 app_version, boot_size;
    u32 fwsec_command;
    bool loaded, running;           // the firmware is in video memory, and answers
    bool heard;                     // it has sent something
    struct nv_start_log* start_log; // or NULL
    mutex_t lock;                   // one request at a time
    void* message;                  // NV_MESSAGE_SIZE, for the one that is written or read
    bool monitors_changed;

    u32 internal_client, internal_subdevice, client;
    u64 vram_low, vram_top;         // video memory that can be used
    u64 window_base, window_size;   // the part of it that the CPU can reach
    mutex_t vram_lock, chunk_lock, tlb_lock;
    struct list_head vram_free, chunks;
    u64 vram_used;
    u32 bar1_mode;                  // before the firmware was started

    struct nv_disp* disp;
    struct nv_render* render;       // or NULL, if it cannot draw
    bool taken;                     // the picture of the BIOS is gone
    bool has_drm, registered;
    int state;                      // of the thread
    struct completion finished;
};

#define to_nv(card) container_of(card, struct nv, shadow)

#define nv_info(nv, ...) pr_info("nvkms: " __VA_ARGS__)
#define nv_err(nv, ...)  pr_err("nvkms: " __VA_ARGS__)

static inline u32 nv_rd32(struct nv* nv, u32 reg) {
    return nv->regs[reg / 4];
}

static inline void nv_wr32(struct nv* nv, u32 reg, u32 value) {
    nv->regs[reg / 4] = value;
}

static inline void nv_mask(struct nv* nv, u32 reg, u32 mask, u32 value) {
    nv_wr32(nv, reg, (nv_rd32(nv, reg) & ~mask) | value);
}

static inline u64 nv_align(u64 value, u64 to) {
    return (value + to - 1) / to * to;
}

static inline u64 nv_align_down(u64 value, u64 to) {
    return value / to * to;
}

// Memory (memory.c)
int nv_mem_alloc(struct nv_mem* mem, usize size);
void nv_mem_free(struct nv_mem* mem);
// Until (reg & mask) == value; false after `ms`
bool nv_wait(struct nv* nv, u32 reg, u32 mask, u32 value, u32 ms);
// Video memory through a small window; 4 bytes, for page tables and such
u32 nv_vram_rd32(struct nv* nv, u64 addr);
void nv_vram_wr32(struct nv* nv, u64 addr, u32 value);
int nv_vram_init(struct nv* nv, u64 rm_tables);
void nv_vram_fini(struct nv* nv);
// In one piece, with whatever was in it. Only what is `visible` can be mapped.
int nv_vram_alloc(struct nv* nv, usize size, usize align, bool visible, struct nv_vram* vram);
void nv_vram_free(struct nv* nv, struct nv_vram* vram);
u64 nv_window_addr(struct nv* nv, u64 vram);                    // the physical address, or 0
u8* nv_vram_map(struct nv* nv, const struct nv_vram* vram);     // or NULL. iounmap() ends it.
int nv_inst_alloc(struct nv* nv, u32 pages, struct nv_inst* inst);  // zeros; at most 512
void nv_inst_free(struct nv* nv, struct nv_inst* inst);
// After changes in page tables: those with this root, or those of the window
void nv_tlb_flush(struct nv* nv, u64 tables, bool window);

// The BIOS of the card (bios.c)
int nv_bios_load(struct nv* nv);
const u8* nv_bios_at(struct nv* nv, u32 offset, u32 size);      // or NULL
u32 nv_bios_find_fwsec(struct nv* nv);                          // its offset, or 0

// Programs on falcons (falcon.c)
int nv_falcon_reset(struct nv_falcon* falcon);
int nv_falcon_reset_engine(struct nv_falcon* falcon);
void nv_falcon_start(struct nv_falcon* falcon);
bool nv_riscv_active(struct nv* nv);
int nv_ucode_run(struct nv_falcon* falcon, struct nv_ucode* ucode, u32 mbox0, u32 mbox1);
int nv_booter_run(struct nv* nv, const struct firmware* firmware, u64 argument);

#define NV_FWSEC_FRTS 0x15
#define NV_FWSEC_SB   0x19
int nv_fwsec_run(struct nv* nv, u32 command);

static inline u32 nv_flcn_rd32(struct nv_falcon* falcon, u32 reg) {
    return nv_rd32(falcon->nv, falcon->base + reg);
}

static inline void nv_flcn_wr32(struct nv_falcon* falcon, u32 reg, u32 value) {
    nv_wr32(falcon->nv, falcon->base + reg, value);
}

// The firmware (gsp.c)
void nv_layout_init(struct nv_layout* fb, enum nv_family family, u64 size, u64 vga, u64 boot_size, u64 elf_size);
int nv_gsp_start(struct nv* nv);
void nv_gsp_stop(struct nv* nv);
void nv_gsp_free(struct nv* nv);
int nv_gsp_reset(struct nv* nv);
int nv_gsp_sequencer(struct nv* nv, rpc_run_cpu_sequencer_v17_00* seq, usize size);

// Talking to it (rpc.c). RM has objects with handles, which belong to a client.
int nv_rpc_send(struct nv* nv, u32 function, const void* data, usize size);
// Also handles all other messages. Without a function, that is all.
int nv_rpc_wait(struct nv* nv, u32 function, void* answer, usize size, u32 ms);
int nv_rpc_call(struct nv* nv, u32 function, void* data, usize size);           // the answer goes to `data`
// Asks the firmware to end, also if it could not start. Returns whether it answered.
bool nv_rpc_unload(struct nv* nv);
void nv_rpc_print_start(struct nv* nv);
int nv_rm_alloc(struct nv* nv, u32 client, u32 parent, u32 handle, u32 class, const void* params, usize size);
void nv_rm_free(struct nv* nv, u32 client, u32 handle);
// A client with the card in it, whose handles are always the same
#define NV_CLIENT 0xC1D00000U
int nv_rm_make_client(struct nv* nv, u32 client);
// -EAGAIN if it should be tried again, then `params` can tell when
int nv_rm_control(struct nv* nv, u32 client, u32 object, u32 command, void* params, usize size);
// The same without a message, for what can fail in a working system. `status` is that of the firmware.
int nv_rm_try_control(struct nv* nv, u32 client, u32 object, u32 command, void* params, usize size, u32* status);

// A picture in video memory. Those that the card has drawn are often not stored line by line,
// but in blocks: 64 bytes wide, and 8 lines high, or that times a power of two.
struct nv_surface {
    u64 addr;
    u32 width, height, pitch;
    u32 block_height;               // the power of two
    bool blocks;
};

#ifdef CONFIG_DRM_NVIDIA_RENDER

// Whether it can be shown from where it is: 1, or 0 if it has to be copied, or an error (buffer.c)
int nv_fb_surface(const struct drm_framebuffer* fb, struct nv_surface* surface);

// Drawing them (render.c, channel.c)
void nv_render_stop(struct nv* nv);
void nv_render_fini(struct nv* nv);
void nv_chan_check(struct nv* nv);                  // ends those that hang
void nv_chan_failed(struct nv* nv, u32 id);         // the firmware says so

#else

static inline int nv_fb_surface(const struct drm_framebuffer* fb, struct nv_surface* surface) {
    (void)fb, (void)surface;

    return 0;
}

static inline void nv_render_stop(struct nv* nv) { (void)nv; }
static inline void nv_render_fini(struct nv* nv) { (void)nv; }
static inline void nv_chan_check(struct nv* nv) { (void)nv; }
static inline void nv_chan_failed(struct nv* nv, u32 id) { (void)nv, (void)id; }

#endif

// Showing pictures (disp.c, output.c)
int nv_disp_init(struct nv* nv);
void nv_disp_stop(struct nv* nv);
void nv_disp_free(struct nv* nv);

#endif // _NV_H

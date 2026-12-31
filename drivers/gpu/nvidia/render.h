#ifndef _NV_RENDER_H
#define _NV_RENDER_H

#include "nv.h"

#include <nucleus/mem/pmm.h>
#include <nucleus/time/timer.h>
#include <nucleus/util/workqueue.h>

// Drawing with the card. A program has an address space on the card, with a page table, into
// which it maps its buffers. It writes commands into them, and gives their addresses to a
// channel: a ring that an engine of the card reads. The programs come from Mesa (NVK), which
// uses the interface of the nouveau driver of Linux. See docs/nvidia.md.

// Parts of an address space: programs have everything but what the kernel uses
#define NV_KERNEL_START (1ULL << 39)
#define NV_SPACE_END    (1ULL << 40)

// Memory as the card sees it: pieces of video memory or of that of the computer, or pages of it
struct nv_backing {
    const struct nv_vram* pieces;   // or NULL
    u32 count;
    const u64* pages;               // or NULL; always of the computer
    bool host;
};

#define NV_MAP_PRIVILEGED 1U        // only for the kernel's own work
#define NV_MAP_READ_ONLY  2U

struct nv_mapping {
    u64 start, end;
    struct nv_backing backing;
    u64 offset;                     // in it
    struct drm_gem_object* obj;     // has a reference, or NULL
    u32 flags;
    u8 kind;                        // how the pixels are arranged
};

struct nv_table;

struct nv_space {                   // an address space
    struct nv* nv;
    u32 count;
    mutex_t lock;
    struct nv_table* root;
    struct nv_mapping* maps;        // in order
    u32 num_maps, max_maps;
    struct nv_span { u64 start, end; }* sparse;  // where nothing can be read as zeros
    u32 num_sparse, max_sparse;
    u32 client;                     // of the firmware, or 0
    bool external;                  // the firmware knows our page table
};

#define NV_CTX_BUFFERS 9

struct nv_context {                 // what the graphics engine keeps for a channel
    struct nv_vram memory[NV_CTX_BUFFERS];
    u64 addr[NV_CTX_BUFFERS];
};

struct nv_fence {
    struct dma_fence base;
    struct list_head node;          // in chan->pending
    u32 sequence, entries;
};

struct nv_push { u64 addr; u32 size; bool no_prefetch; };

struct nv_job {
    struct list_head node;
    struct nv_push* pushes;
    u32 num_pushes, num_waits;
    struct dma_fence** waits;
    struct nv_fence* fence;
};

struct nv_chan {
    struct list_head node;          // in render->channels
    struct nv* nv;
    struct nv_space* space;
    u32 id, handle, runlist;
    const struct nv_engine* engine;
    bool dead;
    bool allocated;                 // the firmware knows it
    struct nv_inst inst;            // its state, and then its registers
    struct nv_mem faults, ring;
    u64 ring_addr;
    struct nv_context context;      // for graphics
    struct nv_vram video;           // what a video engine keeps, at video_addr
    u64 video_addr;
    u32 put;

    mutex_t submit;                 // protects the ring and the jobs
    u32 sequence;
    u64 fence_context;
    struct list_head jobs;          // wait for something else first
    struct work_struct work;
    struct workqueue_struct* wq;

    spinlock_t lock;                // also in interrupts
    struct list_head pending;       // fences that the card will signal
    u32 num_pending, used;          // and entries of the ring that they have
    u64 progress;                   // when the last one was signaled, in ticks
    wait_queue_head_t room;
};

enum nv_engine_kind { NV_COPY, NV_GRAPHICS, NV_VIDEO };

struct nv_engine {
    enum nv_engine_kind kind;
    u32 type, runlist;              // type of NV2080_ENGINE_TYPE_*, or 0 if there is none
    u32 number, desc;               // for video: which of them, its name for the firmware, and what
    u32 context_size;               // it keeps for a channel
};

struct nv_render {
    struct nv* nv;
    struct idr clients;             // with clients_lock
    mutex_t clients_lock;
    u32 fault_size;
    struct nv_engine graphics, copy, video;
    u32 graphics_copy;              // the copy engine that graphics channels use
    u32 units;                      // of the graphics engine, as programs want it

    struct nv_ctx_buffer {
        u32 id, size, align;
        bool global, init, read_only;
    } buffers[NV_CTX_BUFFERS];
    u32 num_buffers;
    struct nv_context global;
    struct nv_chan* scrubber;       // for a mistake of the first generation
    bool scrubbing;

    mutex_t chids_lock;
    mutex_t destroy_lock;           // the firmware can only forget a channel with this
    bool stopped;                   // also with it
    u64 chids[2048 / 64];           // one bit for each number that is in use
    spinlock_t lock;
    struct list_head channels;
    struct timer_list timer;        // looks for finished work
};

struct nv_client {                  // a program that has opened the card
    mutex_t lock;
    struct nv_space* space;
    struct idr channels;            // struct nv_chan
    struct workqueue_struct* bind_wq;   // changes the page table later, or NULL
    u64 bind_context, bind_sequence;
};

// Address spaces (space.c). `golden` is for the firmware, which wants a part of it for itself.
struct nv_space* nv_space_create(struct nv* nv, bool golden);   // or an error
struct nv_space* nv_space_get(struct nv_space* space);
void nv_space_put(struct nv_space* space);
// Replaces what was there
int nv_space_map(struct nv_space* space, const struct nv_mapping* mapping);
int nv_space_unmap(struct nv_space* space, u64 start, u64 end);
int nv_space_set_sparse(struct nv_space* space, u64 start, u64 end, bool sparse);
// Finds a place in the part of the kernel, and sets start and end
int nv_space_map_kernel(struct nv_space* space, struct nv_mapping* mapping, u64 size, u64 align);

// Channels (channel.c)
struct nv_chan* nv_chan_create(struct nv_space* space, const struct nv_engine* engine);   // or an error
void nv_chan_destroy(struct nv_chan* chan);
int nv_chan_add_object(struct nv_chan* chan, u32 class);
// Takes over the job, also if it fails. The fence is the one that it has made.
int nv_chan_submit(struct nv_chan* chan, struct nv_job* job, struct dma_fence** fence);
void nv_job_free(struct nv_job* job);
bool nv_chan_poll(struct nv_render* render);        // signals fences; returns whether there are more
void nv_chan_stop(struct nv* nv);                   // ends all of them
// The lowest level, for the graphics engine
int nv_chan_alloc(struct nv_chan* chan, u32 handle, bool privileged);
void nv_chids_init(struct nv_render* render);
int nv_chid_take(struct nv_render* render);

// The graphics engine (context.c)
int nv_graphics_init(struct nv* nv);
void nv_graphics_fini(struct nv* nv);
int nv_context_create(struct nv_chan* chan, struct nv_context* context, bool golden);
void nv_context_destroy(struct nv_chan* chan, struct nv_context* context);
int nv_video_context_create(struct nv_chan* chan);
void nv_video_context_destroy(struct nv_chan* chan);
u32 nv_class_3d(const struct nv* nv);
u32 nv_class_copy(const struct nv* nv);
u32 nv_class_compute(const struct nv* nv);
u32 nv_class_video(const struct nv* nv);

// Everything (render.c)
int nv_render_init(struct nv* nv);

// For programs (ioctl.c)
#define NV_RENDER_IOCTLS 0x50
extern const struct drm_ioctl_desc nv_render_ioctls[NV_RENDER_IOCTLS];
int nv_render_open(struct drm_device* dev, struct drm_file* file);
void nv_render_close(struct drm_device* dev, struct drm_file* file);

// Buffers (buffer.c)
struct nv_buffer {
    struct drm_gem_object base;
    struct nv_vram* pieces;         // of video memory, or NULL
    u32 num_pieces, domain, tile_mode, tile_flags;
};

struct nv_buffer* nv_to_buffer(struct drm_gem_object* obj);     // NULL if it is another kind
struct nv_backing nv_gem_backing(struct drm_gem_object* obj);
int nv_gem_new_ioctl(struct drm_device* dev, void* data, struct drm_file* file);
int nv_gem_info_ioctl(struct drm_device* dev, void* data, struct drm_file* file);
int nv_gem_cpu_prep_ioctl(struct drm_device* dev, void* data, struct drm_file* file);
int nv_gem_cpu_fini_ioctl(struct drm_device* dev, void* data, struct drm_file* file);

#endif // _NV_RENDER_H

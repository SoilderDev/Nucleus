#ifndef _VIRTGPU_H
#define _VIRTGPU_H

#include <nucleus/dev/virtio.h>
#include <nucleus/drm/drm.h>
#include <nucleus/drm/kms.h>
#include <nucleus/drm/virtgpu_uapi.h>
#include <nucleus/errno.h>
#include <nucleus/mem/mm.h>
#include <nucleus/mem/slab.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/proc/sched.h>
#include <nucleus/uaccess.h>
#include <nucleus/util/workqueue.h>

// The graphics card of virtual machines [Virtual I/O Device 1.2, 5.7]. The host has a copy of
// each buffer, a resource. Drawing by the CPU happens in our memory, and is then transferred
// to the resource. The host shows a resource on a screen (scanout) when it is told to flush it.
//
// With 3D (virgl), programs have contexts on the host, and send commands for its card there.

// The protocol -----------------------------------------------------------------------------------

#define VIRTIO_GPU_F_VIRGL 0
#define VIRTIO_GPU_F_EDID  1

#define VIRTIO_GPU_EVENT_DISPLAY 1
#define MAX_SCANOUTS 16

struct virtio_gpu_config { u32 events_read, events_clear, num_scanouts, num_capsets; };

enum {
    CMD_GET_DISPLAY_INFO = 0x100, CMD_RESOURCE_CREATE_2D, CMD_RESOURCE_UNREF, CMD_SET_SCANOUT, CMD_RESOURCE_FLUSH,
    CMD_TRANSFER_TO_HOST_2D, CMD_RESOURCE_ATTACH_BACKING, CMD_RESOURCE_DETACH_BACKING, CMD_GET_CAPSET_INFO,
    CMD_GET_CAPSET, CMD_GET_EDID,
    CMD_CTX_CREATE = 0x200, CMD_CTX_DESTROY, CMD_CTX_ATTACH_RESOURCE, CMD_CTX_DETACH_RESOURCE,
    CMD_RESOURCE_CREATE_3D, CMD_TRANSFER_TO_HOST_3D, CMD_TRANSFER_FROM_HOST_3D, CMD_SUBMIT_3D,
    CMD_UPDATE_CURSOR = 0x300, CMD_MOVE_CURSOR,
    RESP_OK_NODATA = 0x1100, RESP_ERR_UNSPEC = 0x1200,
};

#define FLAG_FENCE 1                // answer when it is really finished

struct gpu_ctrl_hdr { u32 type, flags; u64 fence_id; u32 ctx_id; u8 ring_idx, pad[3]; };
struct gpu_rect { u32 x, y, width, height; };

struct gpu_resp_display_info {
    struct gpu_ctrl_hdr hdr;
    struct { struct gpu_rect rect; u32 enabled, flags; } modes[MAX_SCANOUTS];
};

struct gpu_resource_create_2d { struct gpu_ctrl_hdr hdr; u32 resource_id, format, width, height; };
struct gpu_resource { struct gpu_ctrl_hdr hdr; u32 resource_id, pad; };      // unref, and attach to a context
struct gpu_set_scanout { struct gpu_ctrl_hdr hdr; struct gpu_rect rect; u32 scanout_id, resource_id; };
struct gpu_resource_flush { struct gpu_ctrl_hdr hdr; struct gpu_rect rect; u32 resource_id, pad; };
struct gpu_transfer_2d { struct gpu_ctrl_hdr hdr; struct gpu_rect rect; u64 offset; u32 resource_id, pad; };
struct gpu_attach_backing { struct gpu_ctrl_hdr hdr; u32 resource_id, count; };
struct gpu_mem_entry { u64 address; u32 length, pad; };

struct gpu_get_capset_info { struct gpu_ctrl_hdr hdr; u32 index, pad; };
struct gpu_resp_capset_info { struct gpu_ctrl_hdr hdr; u32 id, max_version, max_size, pad; };
struct gpu_get_capset { struct gpu_ctrl_hdr hdr; u32 id, version; };
struct gpu_get_edid { struct gpu_ctrl_hdr hdr; u32 scanout, pad; };
struct gpu_resp_edid { struct gpu_ctrl_hdr hdr; u32 size, pad; u8 edid[1024]; };

struct gpu_ctx_create { struct gpu_ctrl_hdr hdr; u32 name_length, context_init; char name[64]; };
struct gpu_resource_create_3d {
    struct gpu_ctrl_hdr hdr;
    u32 resource_id, target, format, bind, width, height, depth, array_size, last_level, nr_samples, flags, pad;
};
struct gpu_transfer_3d {
    struct gpu_ctrl_hdr hdr;
    struct drm_virtgpu_3d_box box;
    u64 offset;
    u32 resource_id, level, stride, layer_stride;
};
struct gpu_submit_3d { struct gpu_ctrl_hdr hdr; u32 size, pad; };
struct gpu_update_cursor {
    struct gpu_ctrl_hdr hdr;
    struct { u32 scanout_id, x, y, pad; } pos;
    u32 resource_id, hot_x, hot_y, pad;
};

// Formats by the order of the bytes in memory, not by that in a number like DRM_FORMAT_*
#define FORMAT_B8G8R8A8 1
#define FORMAT_B8G8R8X8 2

// The driver ---------------------------------------------------------------------------------------

#define MAX_CAPSETS 16

struct vgpu;

struct vgpu_queue {
    struct virtqueue* vq;
    spinlock_t lock;
    wait_queue_head_t space;
};

// A command on its way. Commands and answers have to be from kmalloc().
struct vgpu_command {
    u32 count;                      // references
    void* data;                     // more for the host to read
    u32 data_size;
    struct gpu_ctrl_hdr* response;  // behind the command, or somewhere else if it is large
    u32 response_size;
    bool done;
    void (*callback)(struct vgpu* gpu, struct vgpu_command* command);   // in an interrupt
    void* arg;
    u32 size;
    u8 command[] __attribute__((aligned(8)));
};

struct vgpu_fence {
    struct dma_fence base;          // its number is the one the host gets
    struct list_head node;
};

struct vgpu_output {
    struct vgpu* gpu;
    u32 index;
    struct drm_plane primary, cursor;
    struct drm_crtc crtc;
    struct drm_encoder encoder;
    struct drm_connector connector;
    struct gpu_rect rect;           // that the host would like
    bool enabled;
    u8* edid;                       // or NULL
    u32 edid_size;
};

struct vgpu_capset {
    u32 id, max_version, max_size;
    void* data;                     // of version data_version, or NULL
    u32 data_version;
};

struct vgpu {
    struct drm_device drm;
    struct drm_mode_config* config;
    struct virtio_device* vdev;
    bool gone;                      // all commands fail from now on
    bool has_virgl, has_edid;
    struct vgpu_queue control, cursor;
    wait_queue_head_t answer;

    struct vgpu_output outputs[MAX_SCANOUTS];
    u32 num_outputs;
    struct work_struct config_work;

    spinlock_t fence_lock;
    struct list_head fences;        // in order
    u64 fence_context, last_fence;

    u32 last_resource;
    mutex_t contexts_lock;
    struct idr contexts;
    mutex_t capsets_lock;
    struct vgpu_capset capsets[MAX_CAPSETS];
    u32 num_capsets;

    struct vgpu_command* panic_commands[3];
};

struct vgpu_object {
    struct drm_gem_object base;
    u32 resource;                   // number on the host
    bool dumb;                      // is drawn by the CPU
    struct work_struct free_work;
};

struct vgpu_file {
    mutex_t lock;
    u32 context;                    // number, or 0
};

static inline struct vgpu* to_vgpu(struct drm_device* dev) { return container_of(dev, struct vgpu, drm); }

static inline struct vgpu_object* to_vgpu_object(struct drm_gem_object* obj) {
    return container_of(obj, struct vgpu_object, base);
}

static inline bool vgpu_is_gone(const struct vgpu* gpu) {
    return __atomic_load_n(&gpu->gone, __ATOMIC_ACQUIRE) || __atomic_load_n(&gpu->vdev->broken, __ATOMIC_ACQUIRE);
}

// virtgpu_vq.c
int vgpu_find_queues(struct vgpu* gpu);
void vgpu_stop_queues(struct vgpu* gpu);        // everything on its way fails
struct vgpu_command* vgpu_command_alloc(u32 type, u32 size);
void vgpu_command_put(struct vgpu_command* command);
// Sends it, and gives the reference away. Sleeps while there is no room. With a fence, the
// fence is signaled when the host has finished it.
void vgpu_send(struct vgpu* gpu, struct vgpu_command* command, struct vgpu_fence* fence);
void vgpu_send_cursor(struct vgpu* gpu, struct vgpu_command* command);
// Sends it and waits for the answer, for which `response` has room (or NULL). The reference stays.
int vgpu_call(struct vgpu* gpu, struct vgpu_command* command, void* response, u32 size);
void vgpu_panic_send(struct vgpu* gpu, struct vgpu_command** commands, u32 count);
struct vgpu_fence* vgpu_fence_alloc(struct vgpu* gpu);

// virtgpu_object.c
int vgpu_object_create(struct vgpu* gpu, usize size, struct vgpu_object** out);     // without a resource yet
// `create` makes the resource on the host, which then gets our pages. Sends both.
int vgpu_object_attach(struct vgpu* gpu, struct vgpu_object* obj, struct vgpu_command* create,
                       struct vgpu_fence* fence);
int vgpu_dumb_create(struct drm_file* file, struct drm_device* dev, struct drm_mode_create_dumb* args);
struct vgpu_command* vgpu_transfer_2d(const struct vgpu_object* obj, const struct gpu_rect* rect, u64 offset);
struct vgpu_command* vgpu_create_2d(struct vgpu* gpu, u32 format, u32 width, u32 height);

// virtgpu_display.c
int vgpu_modeset_init(struct vgpu* gpu);
int vgpu_read_displays(struct vgpu* gpu);
void vgpu_panic_flush(struct drm_device* dev, struct drm_framebuffer* fb);

// virtgpu_3d.c
extern const struct drm_ioctl_desc vgpu_ioctls[];
extern const u32 vgpu_ioctl_count;
int vgpu_file_open(struct drm_device* dev, struct drm_file* file);
void vgpu_file_close(struct drm_device* dev, struct drm_file* file);
int vgpu_object_open(struct drm_gem_object* obj, struct drm_file* file);
void vgpu_object_close(struct drm_gem_object* obj, struct drm_file* file);

#endif // _VIRTGPU_H

#ifndef _VIRTGPU_UAPI_H
#define _VIRTGPU_UAPI_H

#include <nucleus/drm/uapi.h>

// The ioctls of virtio graphics cards, as in Linux. Mesa uses them for 3D.

#define VIRTGPU_EXECBUF_FENCE_FD_IN  1
#define VIRTGPU_EXECBUF_FENCE_FD_OUT 2
#define VIRTGPU_EXECBUF_RING_IDX     4

struct drm_virtgpu_map { u64 offset; u32 handle, pad; };
struct drm_virtgpu_execbuffer {
    u32 flags, size;
    u64 command, bo_handles;
    u32 num_bo_handles;
    i32 fence_fd;
    u32 ring_idx, syncobj_stride, num_in_syncobjs, num_out_syncobjs;
    u64 in_syncobjs, out_syncobjs;
};

#define VIRTGPU_EXECBUF_SYNCOBJ_RESET 1
struct drm_virtgpu_execbuffer_syncobj { u32 handle, flags; u64 point; };

#define VIRTGPU_PARAM_3D_FEATURES          1
#define VIRTGPU_PARAM_CAPSET_QUERY_FIX     2
#define VIRTGPU_PARAM_RESOURCE_BLOB        3
#define VIRTGPU_PARAM_HOST_VISIBLE         4
#define VIRTGPU_PARAM_CROSS_DEVICE         5
#define VIRTGPU_PARAM_CONTEXT_INIT         6
#define VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs 7
#define VIRTGPU_PARAM_EXPLICIT_DEBUG_NAME  8

struct drm_virtgpu_getparam { u64 param, value; };
struct drm_virtgpu_resource_create {
    u32 target, format, bind, width, height, depth, array_size, last_level, nr_samples, flags;
    u32 bo_handle, res_handle, size, stride;
};
struct drm_virtgpu_resource_info { u32 bo_handle, res_handle, size, blob_mem; };
struct drm_virtgpu_3d_box { u32 x, y, z, w, h, d; };
struct drm_virtgpu_3d_transfer {        // both ways
    u32 bo_handle;
    struct drm_virtgpu_3d_box box;
    u32 level, offset, stride, layer_stride;
};

#define VIRTGPU_WAIT_NOWAIT 1
struct drm_virtgpu_3d_wait { u32 handle, flags; };
struct drm_virtgpu_get_caps { u32 cap_set_id, cap_set_ver; u64 addr; u32 size, pad; };

#define VIRTGPU_CONTEXT_PARAM_CAPSET_ID       1
#define VIRTGPU_CONTEXT_PARAM_NUM_RINGS       2
#define VIRTGPU_CONTEXT_PARAM_POLL_RINGS_MASK 3
#define VIRTGPU_CONTEXT_PARAM_DEBUG_NAME      4
struct drm_virtgpu_context_set_param { u64 param, value; };
struct drm_virtgpu_context_init { u32 num_params, pad; u64 ctx_set_params; };

#define DRM_VIRTGPU_IOCTL(nr, type) DRM_IOWR(DRM_COMMAND_BASE + (nr), type)
#define DRM_IOCTL_VIRTGPU_MAP                DRM_VIRTGPU_IOCTL(0x1, struct drm_virtgpu_map)
#define DRM_IOCTL_VIRTGPU_EXECBUFFER         DRM_VIRTGPU_IOCTL(0x2, struct drm_virtgpu_execbuffer)
#define DRM_IOCTL_VIRTGPU_GETPARAM           DRM_VIRTGPU_IOCTL(0x3, struct drm_virtgpu_getparam)
#define DRM_IOCTL_VIRTGPU_RESOURCE_CREATE    DRM_VIRTGPU_IOCTL(0x4, struct drm_virtgpu_resource_create)
#define DRM_IOCTL_VIRTGPU_RESOURCE_INFO      DRM_VIRTGPU_IOCTL(0x5, struct drm_virtgpu_resource_info)
#define DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST DRM_VIRTGPU_IOCTL(0x6, struct drm_virtgpu_3d_transfer)
#define DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST   DRM_VIRTGPU_IOCTL(0x7, struct drm_virtgpu_3d_transfer)
#define DRM_IOCTL_VIRTGPU_WAIT               DRM_VIRTGPU_IOCTL(0x8, struct drm_virtgpu_3d_wait)
#define DRM_IOCTL_VIRTGPU_GET_CAPS           DRM_VIRTGPU_IOCTL(0x9, struct drm_virtgpu_get_caps)
#define DRM_IOCTL_VIRTGPU_CONTEXT_INIT       DRM_VIRTGPU_IOCTL(0xB, struct drm_virtgpu_context_init)

#endif // _VIRTGPU_UAPI_H

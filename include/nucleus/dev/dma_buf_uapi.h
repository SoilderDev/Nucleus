#ifndef _DMA_BUF_UAPI_H
#define _DMA_BUF_UAPI_H

#include <nucleus/drm/uapi.h>

// The ioctls of shared buffers and of fences as files

struct sync_merge_data { char name[32]; i32 fd2, fence; u32 flags, pad; };
struct sync_fence_info { char obj_name[32], driver_name[32]; i32 status; u32 flags; u64 timestamp_ns; };
struct sync_file_info { char name[32]; i32 status; u32 flags, num_fences, pad; u64 sync_fence_info; };
struct sync_set_deadline { u64 deadline_ns, pad; };

#define SYNC_IOC_MERGE        DRM_IOC(3, '>', 3, sizeof(struct sync_merge_data))
#define SYNC_IOC_FILE_INFO    DRM_IOC(3, '>', 4, sizeof(struct sync_file_info))
#define SYNC_IOC_SET_DEADLINE DRM_IOC(1, '>', 5, sizeof(struct sync_set_deadline))

#define DMA_BUF_SYNC_READ  1
#define DMA_BUF_SYNC_WRITE 2
#define DMA_BUF_SYNC_RW    3
#define DMA_BUF_SYNC_START 0
#define DMA_BUF_SYNC_END   4

struct dma_buf_sync { u64 flags; };
struct dma_buf_export_sync_file { u32 flags; i32 fd; };
struct dma_buf_import_sync_file { u32 flags; i32 fd; };

#define DMA_BUF_IOCTL_SYNC             DRM_IOC(1, 'b', 0, sizeof(struct dma_buf_sync))
#define DMA_BUF_SET_NAME_A             DRM_IOC(1, 'b', 1, sizeof(u32))
#define DMA_BUF_SET_NAME_B             DRM_IOC(1, 'b', 1, sizeof(u64))
#define DMA_BUF_IOCTL_EXPORT_SYNC_FILE DRM_IOC(3, 'b', 2, sizeof(struct dma_buf_export_sync_file))
#define DMA_BUF_IOCTL_IMPORT_SYNC_FILE DRM_IOC(1, 'b', 3, sizeof(struct dma_buf_import_sync_file))

#endif // _DMA_BUF_UAPI_H

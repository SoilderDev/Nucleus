#ifndef _NOUVEAU_UAPI_H
#define _NOUVEAU_UAPI_H

#include <nucleus/drm/uapi.h>

// The ioctls of the nouveau driver of Linux, as far as Mesa uses them for Vulkan (NVK)

#define NOUVEAU_GETPARAM_PCI_VENDOR       3
#define NOUVEAU_GETPARAM_PCI_DEVICE       4
#define NOUVEAU_GETPARAM_BUS_TYPE         5
#define NOUVEAU_GETPARAM_FB_SIZE          8
#define NOUVEAU_GETPARAM_AGP_SIZE         9
#define NOUVEAU_GETPARAM_CHIPSET_ID       11
#define NOUVEAU_GETPARAM_GRAPH_UNITS      13
#define NOUVEAU_GETPARAM_PTIMER_TIME      14
#define NOUVEAU_GETPARAM_HAS_BO_USAGE     15
#define NOUVEAU_GETPARAM_HAS_PAGEFLIP     16
#define NOUVEAU_GETPARAM_EXEC_PUSH_MAX    17
#define NOUVEAU_GETPARAM_VRAM_BAR_SIZE    18
#define NOUVEAU_GETPARAM_VRAM_USED        19
#define NOUVEAU_GETPARAM_HAS_VMA_TILEMODE 20
struct drm_nouveau_getparam { u64 param, value; };

// Engines, in tt_ctxdma_handle with fb_ctxdma_handle = ~0
#define NOUVEAU_FIFO_ENGINE_GR 0x01
#define NOUVEAU_FIFO_ENGINE_CE 0x30
#define NOUVEAU_FIFO_ENGINE_NVDEC 0x300
struct drm_nouveau_channel_alloc {
    u32 fb_ctxdma_handle, tt_ctxdma_handle;
    i32 channel;
    u32 pushbuf_domains, notifier_handle;
    struct { u32 handle, grclass; } subchan[8];
    u32 nr_subchan;
};
struct drm_nouveau_channel_free { i32 channel; };

#define NOUVEAU_GEM_DOMAIN_VRAM     (1U << 1)
#define NOUVEAU_GEM_DOMAIN_GART     (1U << 2)
#define NOUVEAU_GEM_DOMAIN_MAPPABLE (1U << 3)
#define NOUVEAU_GEM_DOMAIN_COHERENT (1U << 4)
#define NOUVEAU_GEM_DOMAIN_NO_SHARE (1U << 5)
#define NOUVEAU_GEM_TILE_NONCONTIG  0x8U
struct drm_nouveau_gem_info {
    u32 handle, domain;
    u64 size, offset, map_handle;
    u32 tile_mode, tile_flags;
};
struct drm_nouveau_gem_new { struct drm_nouveau_gem_info info; u32 channel_hint, align; };
struct drm_nouveau_gem_pushbuf {
    u32 channel, nr_buffers;
    u64 buffers;
    u32 nr_relocs, nr_push;
    u64 relocs, push;
    u32 suffix0, suffix1;
    u64 vram_available, gart_available;
};

#define NOUVEAU_GEM_CPU_PREP_NOWAIT 0x1U
#define NOUVEAU_GEM_CPU_PREP_WRITE  0x4U
struct drm_nouveau_gem_cpu_prep { u32 handle, flags; };
struct drm_nouveau_gem_cpu_fini { u32 handle; };

#define DRM_NOUVEAU_SYNC_SYNCOBJ          0U
#define DRM_NOUVEAU_SYNC_TIMELINE_SYNCOBJ 1U
struct drm_nouveau_sync { u32 flags, handle; u64 timeline_value; };

struct drm_nouveau_vm_init { u64 kernel_managed_addr, kernel_managed_size; };

#define DRM_NOUVEAU_VM_BIND_OP_MAP    0U
#define DRM_NOUVEAU_VM_BIND_OP_UNMAP  1U
#define DRM_NOUVEAU_VM_BIND_SPARSE    (1U << 8)     // in `flags`, above the kind of the pages
#define DRM_NOUVEAU_VM_BIND_RUN_ASYNC 1U
struct drm_nouveau_vm_bind_op { u32 op, flags, handle, pad; u64 addr, bo_offset, range; };
struct drm_nouveau_vm_bind { u32 op_count, flags, wait_count, sig_count; u64 wait_ptr, sig_ptr, op_ptr; };

#define DRM_NOUVEAU_EXEC_PUSH_NO_PREFETCH 1U
struct drm_nouveau_exec_push { u64 va; u32 va_len, flags; };
struct drm_nouveau_exec { u32 channel, push_count, wait_count, sig_count; u64 wait_ptr, sig_ptr, push_ptr; };

// A tunnel to the objects of the driver
#define NVIF_IOCTL_V0_NOP       0x00
#define NVIF_IOCTL_V0_SCLASS    0x01
#define NVIF_IOCTL_V0_NEW       0x02
#define NVIF_IOCTL_V0_DEL       0x03
#define NVIF_IOCTL_V0_MTHD      0x04
#define NVIF_IOCTL_V0_ROUTE_CHANNEL 0xFF            // `token` is a channel
struct nvif_ioctl_v0 { u8 version, type, pad02[4], owner, route; u64 token, object; };
struct nvif_ioctl_sclass_oclass_v0 { i32 oclass; i16 minver, maxver; };
struct nvif_ioctl_sclass_v0 { u8 version, count, pad02[6]; struct nvif_ioctl_sclass_oclass_v0 oclass[]; };
struct nvif_ioctl_new_v0 { u8 version, pad01[6], route; u64 token, object; u32 handle; i32 oclass; };
struct nvif_ioctl_mthd_v0 { u8 version, method, pad02[6]; };

#define NV_DEVICE         0x80
#define NV_DEVICE_V0_INFO 0x00
#define NV_DEVICE_V0_TIME 0x01
#define NV_DEVICE_INFO_V0_PCIE    0x03
#define NV_DEVICE_INFO_V0_MAXWELL 0x09              // the last with a number of its own
struct nv_device_info_v0 {
    u8 version, platform;
    u16 chipset;
    u8 revision, family, pad06[2];
    u64 ram_size, ram_user;
    char chip[16], name[64];
};
struct nv_device_time_v0 { u8 version, pad01[7]; u64 time; };

// The structure has parts of different sizes, and this is more than all of them have
struct drm_nouveau_nvif { struct nvif_ioctl_v0 ioctl; u8 data[488]; };

#define DRM_IOCTL_NOUVEAU_GETPARAM      DRM_IOWR(0x40, struct drm_nouveau_getparam)
#define DRM_IOCTL_NOUVEAU_CHANNEL_ALLOC DRM_IOWR(0x42, struct drm_nouveau_channel_alloc)
#define DRM_IOCTL_NOUVEAU_CHANNEL_FREE  DRM_IOW(0x43, struct drm_nouveau_channel_free)
#define DRM_IOCTL_NOUVEAU_NVIF          DRM_IOWR(0x47, struct drm_nouveau_nvif)
#define DRM_IOCTL_NOUVEAU_VM_INIT       DRM_IOWR(0x50, struct drm_nouveau_vm_init)
#define DRM_IOCTL_NOUVEAU_VM_BIND       DRM_IOWR(0x51, struct drm_nouveau_vm_bind)
#define DRM_IOCTL_NOUVEAU_EXEC          DRM_IOWR(0x52, struct drm_nouveau_exec)
#define DRM_IOCTL_NOUVEAU_GEM_NEW       DRM_IOWR(0x80, struct drm_nouveau_gem_new)
#define DRM_IOCTL_NOUVEAU_GEM_PUSHBUF   DRM_IOWR(0x81, struct drm_nouveau_gem_pushbuf)
#define DRM_IOCTL_NOUVEAU_GEM_CPU_PREP  DRM_IOW(0x82, struct drm_nouveau_gem_cpu_prep)
#define DRM_IOCTL_NOUVEAU_GEM_CPU_FINI  DRM_IOW(0x83, struct drm_nouveau_gem_cpu_fini)
#define DRM_IOCTL_NOUVEAU_GEM_INFO      DRM_IOWR(0x84, struct drm_nouveau_gem_info)

#endif // _NOUVEAU_UAPI_H

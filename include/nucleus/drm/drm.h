#ifndef _DRM_H
#define _DRM_H

#include <nucleus/dev/device.h>
#include <nucleus/dev/dma_buf.h>
#include <nucleus/drm/uapi.h>
#include <nucleus/util/idr.h>
#include <nucleus/util/list.h>
#include <nucleus/util/mutex.h>

// Graphics cards, as in the DRM of Linux. This part is about the card as a whole, the
// programs that have opened it, and buffers in memory (GEM). kms.h is about screens.
//
// A card has up to two files: /dev/dri/cardN can do everything, and one program at a time,
// the master, decides what the screens show. /dev/dri/renderDN can only draw into buffers.

struct drm_device;
struct drm_file;
struct drm_framebuffer;
struct drm_mode_config;
struct drm_vblank_crtc;
struct drm_fbdev;

// Features of a driver
#define DRIVER_GEM              0x001
#define DRIVER_MODESET          0x002   // has screens; see kms.h
#define DRIVER_RENDER           0x004   // can draw, and gets a render node
#define DRIVER_SYNCOBJ          0x010
#define DRIVER_SYNCOBJ_TIMELINE 0x020
#define DRIVER_CURSOR_HOTSPOT   0x040   // the cursor is drawn by somebody who has a pointer too

// Who may call an ioctl
#define DRM_AUTH         0x01           // on the card, only the master and those it trusts
#define DRM_MASTER       0x02
#define DRM_ROOT_ONLY    0x04
#define DRM_RENDER_ALLOW 0x20           // also on the render node

// `data` is a copy of the structure of the program, which gets it back
typedef int (*drm_ioctl_t)(struct drm_device* dev, void* data, struct drm_file* file);

struct drm_ioctl_desc {
    u32 cmd, flags;
    drm_ioctl_t func;
    cstr name;
};

#define DRM_IOCTL_DEF(ioctl, function, permissions) \
    [DRM_IOC_NR(DRM_IOCTL_##ioctl)] = { DRM_IOCTL_##ioctl, permissions, function, #ioctl }
// For drivers: their table starts at DRM_COMMAND_BASE
#define DRM_IOCTL_DEF_DRV(ioctl, function, permissions) \
    [DRM_IOC_NR(DRM_IOCTL_##ioctl) - DRM_COMMAND_BASE] = { DRM_IOCTL_##ioctl, permissions, function, #ioctl }

struct drm_driver {
    cstr name, desc;
    int major, minor, patchlevel;
    u32 features;                       // DRIVER_*
    const struct drm_ioctl_desc* ioctls;
    u32 num_ioctls;

    int (*open)(struct drm_device* dev, struct drm_file* file);         // a program has opened it
    void (*postclose)(struct drm_device* dev, struct drm_file* file);
    // A simple buffer for pictures that the CPU has drawn. Sets pitch, size and handle.
    int (*dumb_create)(struct drm_file* file, struct drm_device* dev, struct drm_mode_create_dumb* args);
    // An object for a buffer of somebody else. drm_gem_init_import() helps. Optional.
    struct drm_gem_object* (*gem_prime_import)(struct drm_device* dev, struct dma_buf* buf);
    // The kernel has panicked: shows a buffer on the screen, without waiting for anything. Optional.
    void (*panic_flush)(struct drm_device* dev, struct drm_framebuffer* fb);
    // Nobody uses the card any more. Frees `dev`, or what it is a part of.
    void (*release)(struct drm_device* dev);
};

// The program that decides what is on the screen
struct drm_master {
    u32 count;
    struct drm_device* dev;
    struct idr magics;                  // files that ask for its trust; dev->master_mutex
    bool has_unique;                    // it has asked for the name with SET_VERSION
};

enum drm_minor_type { DRM_MINOR_PRIMARY, DRM_MINOR_RENDER, DRM_MINOR_COUNT };

struct drm_device {
    const struct drm_driver* driver;
    struct device* parent;              // the hardware
    u32 count;
    int index;
    struct device* minors[DRM_MINOR_COUNT];
    char unique[DEVICE_NAME_MAX + 8];

    // While the hardware is there, drm_dev_enter() counts who uses it
    bool registered, unplugged;
    u32 users;
    wait_queue_head_t users_wait;

    mutex_t file_mutex;
    struct list_head files;
    u32 open_count;

    mutex_t master_mutex;
    struct drm_master* master;          // the active one, or NULL

    // Buffers by the number that programs map, and by their global name. The lock also
    // protects how many handles an object has, and object->dma_buf.
    mutex_t object_lock;
    struct idr map_idr, name_idr;

    spinlock_t event_lock;              // all events of all files
    struct drm_mode_config* mode_config;    // with DRIVER_MODESET
    struct drm_vblank_crtc* vblank;
    u32 num_crtcs;                      // that have vblanks
    struct drm_fbdev* fbdev;
};

// A program that has opened the card
struct drm_file {
    struct drm_device* dev;
    enum drm_minor_type minor;
    struct list_head node;
    pid_t pid;
    uid_t uid;
    u64 client_id;
    char client_name[64];

    bool authenticated, is_master, was_master;      // master_mutex
    struct drm_master* master;                      // the active one when this was opened, or its own
    u32 magic;
    bool stereo_allowed, universal_planes, atomic, aspect_ratio_allowed, writeback_connectors, cursor_hotspot;

    mutex_t handles_lock;
    struct idr handles;                 // struct drm_gem_object
    mutex_t syncobjs_lock;
    struct idr syncobjs;

    // With the lock of the mode_config
    struct list_head fbs, blobs;

    // With dev->event_lock
    struct list_head pending_events, events;
    u32 event_space;
    wait_queue_head_t event_wait;
    mutex_t event_read_lock;

    void* driver_priv;
};

// `dev` is zeros, usually as a part of something larger. If this fails, only free it.
// Afterwards, drop the reference with drm_dev_put(), which calls driver->release.
int drm_dev_init(struct drm_device* dev, const struct drm_driver* driver, struct device* parent);
int drm_dev_register(struct drm_device* dev);       // programs can open it from now on
// The hardware goes away. Waits until nobody is between enter and exit any more.
void drm_dev_unplug(struct drm_device* dev);
void drm_dev_get(struct drm_device* dev);
void drm_dev_put(struct drm_device* dev);

// False if the hardware is not there any more. It stays until drm_dev_exit().
bool drm_dev_enter(struct drm_device* dev);
void drm_dev_exit(struct drm_device* dev);

static inline bool drm_core_check_feature(const struct drm_device* dev, u32 feature) {
    return dev->driver->features & feature;
}

bool drm_is_current_master(struct drm_file* file);

// Tells programs that something about the screens has changed, by a message of the kernel
void drm_sysfs_hotplug_event(struct drm_device* dev);

// Events ----------------------------------------------------------------------------------
// Programs read them from the file. An event is made when it is asked for, and sent later.

struct drm_crtc_commit;

struct drm_pending_event {
    struct list_head link;              // in the queue of the one who will send it
    struct list_head pending_link;      // in file->pending_events
    struct drm_file* file;              // NULL: it was closed, or nobody wants to read it
    struct drm_event* event;
    struct dma_fence* fence;            // signaled together with it, or NULL
    struct drm_crtc_commit* commit;     // the picture that is shown then, or NULL
};

// Takes room in the file. -ENOMEM if it has too many.
int drm_event_reserve_init(struct drm_file* file, struct drm_pending_event* event, struct drm_event* data);
void drm_event_cancel_free(struct drm_device* dev, struct drm_pending_event* event);
// With event_lock. Frees it, sooner or later. The time is in ns since boot.
void drm_send_event_locked(struct drm_device* dev, struct drm_pending_event* event, i64 timestamp);

// Buffers ---------------------------------------------------------------------------------
// An object is a buffer in memory. Programs have handles for them, which are numbers that
// only mean something for their file. Other programs get them as a file (dma-buf), or by a
// global name.

#define DRM_GEM_MAX_SIZE (1ULL << 32)

struct drm_gem_object;

struct drm_gem_object_funcs {
    void (*free)(struct drm_gem_object* obj);       // calls drm_gem_object_fini() and frees it
    int (*open)(struct drm_gem_object* obj, struct drm_file* file);     // gets a handle in this file
    void (*close)(struct drm_gem_object* obj, struct drm_file* file);
    // For buffers in the memory of the card, which have no `pages`: the physical address of a
    // page, with a kind of caching such as PAGE_WRITECOMBINE, or 0 if the CPU cannot reach it.
    // The object has to be set up with drm_gem_object_init_device().
    u64 (*page)(struct drm_gem_object* obj, usize index);
};

struct drm_gem_object {
    u32 count;
    u32 handle_count;                   // it has a name as long as there are any
    struct drm_device* dev;
    const struct drm_gem_object_funcs* funcs;
    usize size;
    u64* pages;                         // physical addresses, or NULL for memory of the card
    u32 name;                           // for DRM_IOCTL_GEM_OPEN, or 0
    u32 map_id;                         // number in map_idr, or 0
    struct dma_resv* resv;
    struct dma_resv own_resv;
    struct dma_buf* dma_buf;            // that shows it to others, if there is one now
    struct dma_buf* import;             // or it comes from there
    void* vaddr;                        // address in the kernel, or NULL
};

static inline usize drm_gem_page_count(const struct drm_gem_object* obj) {
    return obj->size >> 12;
}

// Makes one with pages of zeros. The size is rounded up. `obj` is zeros.
int drm_gem_object_init(struct drm_device* dev, struct drm_gem_object* obj, const struct drm_gem_object_funcs* funcs,
                        usize size);
int drm_gem_object_init_device(struct drm_device* dev, struct drm_gem_object* obj,
                               const struct drm_gem_object_funcs* funcs, usize size);
int drm_gem_object_init_import(struct drm_device* dev, struct drm_gem_object* obj,
                               const struct drm_gem_object_funcs* funcs, struct dma_buf* buf);
void drm_gem_object_fini(struct drm_gem_object* obj);

struct drm_gem_object* drm_gem_object_get(struct drm_gem_object* obj);
void drm_gem_object_put(struct drm_gem_object* obj);

// Shows it to the kernel in one piece, until it is freed. NULL if there is no memory.
void* drm_gem_vmap(struct drm_gem_object* obj);

int drm_gem_handle_create(struct drm_file* file, struct drm_gem_object* obj, u32* handle);
int drm_gem_handle_delete(struct drm_file* file, u32 handle);
struct drm_gem_object* drm_gem_object_lookup(struct drm_file* file, u32 handle);    // with a reference
// What programs give to mmap()
int drm_gem_create_mmap_offset(struct drm_gem_object* obj, u64* offset);

// Objects for synchronisation: a place for a fence, which programs can wait for before
// anybody has put it there. A timeline has one for every number.

struct drm_syncobj;

struct drm_syncobj* drm_syncobj_find(struct drm_file* file, u32 handle);            // with a reference
void drm_syncobj_put(struct drm_syncobj* syncobj);
void drm_syncobj_replace_fence(struct drm_syncobj* syncobj, struct dma_fence* fence);
int drm_syncobj_add_point(struct drm_syncobj* syncobj, struct dma_fence* fence, u64 point);
// All that have to be signaled for a point, or 0 for a plain one. -EINVAL if there is none.
int drm_syncobj_find_fence(struct drm_file* file, u32 handle, u64 point, struct dma_fence** fence);

#endif // _DRM_H

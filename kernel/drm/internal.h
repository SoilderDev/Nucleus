#ifndef _DRM_INTERNAL_H
#define _DRM_INTERNAL_H

#include <nucleus/errno.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/uaccess.h>
#include <nucleus/drm/drm.h>
#include <nucleus/drm/kms.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/proc/sched.h>

// Parts of the graphics framework that drivers do not use

#define user_ptr(value) ((void*)(value))    // from a u64 in a structure of a program

extern struct device_class drm_class;

int drm_ioctl(struct file* file, u64 cmd, void* arg);

// drm_drv.c
struct drm_file* drm_file_alloc(struct drm_device* dev, enum drm_minor_type type);   // also without a program
void drm_file_free(struct drm_file* file);
struct drm_master* drm_master_get(struct drm_master* master);
void drm_master_put(struct drm_master* master);
bool drm_master_is_set(struct drm_device* dev);     // somebody decides about the screens now

// drm_gem.c
void drm_gem_open_file(struct drm_file* file);
void drm_gem_close_file(struct drm_file* file);
int drm_gem_mmap_file(struct file* file, off_t* offset, u64 length, u64 flags, struct file** out);

// drm_syncobj.c
void drm_syncobj_open_file(struct drm_file* file);
void drm_syncobj_close_file(struct drm_file* file);

// drm_mode_object.c
int drm_mode_object_add(struct drm_device* dev, struct drm_mode_object* obj, u32 type,
                        void (*free)(struct drm_mode_object*));
void drm_mode_object_remove(struct drm_device* dev, struct drm_mode_object* obj);
struct drm_mode_object* drm_mode_object_get(struct drm_mode_object* obj);
int drm_mode_create_standard_properties(struct drm_device* dev);
void drm_property_destroy_all(struct drm_device* dev);
struct drm_property* drm_mode_obj_find_property(struct drm_mode_object* obj, u32 id);
// With mode_config->mutex. `count` is the room, and then how many there are.
int drm_mode_object_get_properties(struct drm_mode_object* obj, struct drm_file* file, u64 ids, u64 values,
                                   u32* count);
void drm_object_set_value(struct drm_mode_object* obj, struct drm_property* property, u64 value);
// Whether a value is possible. Also finds the object with this number, with a reference.
bool drm_property_change_valid_get(struct drm_device* dev, struct drm_property* property, u64 value,
                                   struct drm_mode_object** ref);
struct drm_property_blob* drm_property_lookup_blob(struct drm_device* dev, u32 id);

static inline struct drm_crtc* obj_to_crtc(struct drm_mode_object* obj) {
    return container_of(obj, struct drm_crtc, base);
}

static inline struct drm_plane* obj_to_plane(struct drm_mode_object* obj) {
    return container_of(obj, struct drm_plane, base);
}

static inline struct drm_connector* obj_to_connector(struct drm_mode_object* obj) {
    return container_of(obj, struct drm_connector, base);
}

static inline struct drm_encoder* obj_to_encoder(struct drm_mode_object* obj) {
    return container_of(obj, struct drm_encoder, base);
}

static inline struct drm_property_blob* obj_to_blob(struct drm_mode_object* obj) {
    return container_of(obj, struct drm_property_blob, base);
}

static inline struct drm_crtc* drm_crtc_find(struct drm_device* dev, u32 id) {
    struct drm_mode_object* obj = drm_mode_object_find(dev, id, DRM_MODE_OBJECT_CRTC);

    return obj ? obj_to_crtc(obj) : NULL;
}

static inline struct drm_plane* drm_plane_find(struct drm_device* dev, u32 id) {
    struct drm_mode_object* obj = drm_mode_object_find(dev, id, DRM_MODE_OBJECT_PLANE);

    return obj ? obj_to_plane(obj) : NULL;
}

static inline struct drm_connector* drm_connector_find(struct drm_device* dev, u32 id) {
    struct drm_mode_object* obj = drm_mode_object_find(dev, id, DRM_MODE_OBJECT_CONNECTOR);

    return obj ? obj_to_connector(obj) : NULL;
}

// drm_modes.c
int drm_mode_validate(const struct drm_mode_modeinfo* mode);
void drm_mode_set_name(struct drm_mode_modeinfo* mode);

// drm_connector.c
int drm_connector_register_all(struct drm_device* dev);
void drm_connector_unregister_all(struct drm_device* dev);
void drm_connector_free_modes(struct drm_connector* connector);
// Looks what is connected, with mode_config->mutex. Returns whether something has changed.
bool drm_connector_probe(struct drm_connector* connector);
bool drm_connector_can_use_crtc(struct drm_connector* connector, struct drm_crtc* crtc);

// drm_framebuffer.c
int drm_framebuffer_check_src_coords(u32 src_x, u32 src_y, u32 src_w, u32 src_h, const struct drm_framebuffer* fb);
bool drm_plane_has_format(const struct drm_plane* plane, u32 format, u64 modifier);
void drm_fb_close_file(struct drm_file* file);

// drm_atomic.c
void drm_crtc_commit_put(struct drm_crtc_commit* commit);
void drm_crtc_commit_flip_done(struct drm_device* dev, struct drm_crtc_commit* commit);
int drm_atomic_create_event(struct drm_file* file, struct drm_crtc_state* state, u64 user_data);
int drm_atomic_set_property(struct drm_atomic_state* state, struct drm_file* file, struct drm_mode_object* obj,
                            struct drm_property* property, u64 value);
void drm_atomic_get_property(struct drm_mode_object* obj, struct drm_property* property, u64* value);
struct drm_crtc_state* drm_atomic_crtc_state_duplicate(struct drm_crtc* crtc);
void drm_atomic_crtc_state_destroy(struct drm_crtc_state* state);
void drm_atomic_plane_state_destroy(struct drm_plane_state* state);
int drm_atomic_disable_plane(struct drm_atomic_state* state, struct drm_plane* plane);
int drm_atomic_disable_crtc(struct drm_atomic_state* state, struct drm_crtc* crtc);  // with its connectors
int drm_atomic_remove_fb(struct drm_framebuffer* fb);

// drm_legacy.c
// With mode_config->mutex. No mode means off, and the connectors are a set of indexes.
int drm_atomic_set_config(struct drm_atomic_state* state, struct drm_crtc* crtc, const struct drm_mode_modeinfo* mode,
                          struct drm_framebuffer* fb, u32 x, u32 y, u32 connectors);
int drm_atomic_dirty_fb(struct drm_framebuffer* fb, const struct drm_mode_rect* clips, u32 count);  // without locks
int drm_connector_set_dpms(struct drm_connector* connector, int dpms);  // releases mode_config->mutex

// drm_vblank.c
void drm_vblank_device_gone(struct drm_device* dev);
void drm_crtc_set_vblank_timing(struct drm_crtc* crtc, const struct drm_mode_modeinfo* mode);

// drm_fbdev.c
#ifdef CONFIG_DRM_FBDEV_EMULATION
void drm_fbdev_restore(struct drm_device* dev);     // the last master is gone
void drm_fbdev_hotplug(struct drm_device* dev);
void drm_fbdev_remove(struct drm_device* dev);
#else
static inline void drm_fbdev_restore(struct drm_device* dev) { (void)dev; }
static inline void drm_fbdev_hotplug(struct drm_device* dev) { (void)dev; }
static inline void drm_fbdev_remove(struct drm_device* dev) { (void)dev; }
#endif

// Functions behind the ioctls
#define DRM_IOCTL_FUNC(name) int name(struct drm_device* dev, void* data, struct drm_file* file)

DRM_IOCTL_FUNC(drm_getmagic);
DRM_IOCTL_FUNC(drm_authmagic);
DRM_IOCTL_FUNC(drm_setmaster_ioctl);
DRM_IOCTL_FUNC(drm_dropmaster_ioctl);
DRM_IOCTL_FUNC(drm_gem_close_ioctl);
DRM_IOCTL_FUNC(drm_gem_flink_ioctl);
DRM_IOCTL_FUNC(drm_gem_open_ioctl);
DRM_IOCTL_FUNC(drm_prime_handle_to_fd_ioctl);
DRM_IOCTL_FUNC(drm_prime_fd_to_handle_ioctl);
DRM_IOCTL_FUNC(drm_mode_create_dumb_ioctl);
DRM_IOCTL_FUNC(drm_mode_map_dumb_ioctl);
DRM_IOCTL_FUNC(drm_mode_destroy_dumb_ioctl);
DRM_IOCTL_FUNC(drm_syncobj_create_ioctl);
DRM_IOCTL_FUNC(drm_syncobj_destroy_ioctl);
DRM_IOCTL_FUNC(drm_syncobj_handle_to_fd_ioctl);
DRM_IOCTL_FUNC(drm_syncobj_fd_to_handle_ioctl);
DRM_IOCTL_FUNC(drm_syncobj_transfer_ioctl);
DRM_IOCTL_FUNC(drm_syncobj_wait_ioctl);
DRM_IOCTL_FUNC(drm_syncobj_timeline_wait_ioctl);
DRM_IOCTL_FUNC(drm_syncobj_eventfd_ioctl);
DRM_IOCTL_FUNC(drm_syncobj_reset_ioctl);
DRM_IOCTL_FUNC(drm_syncobj_signal_ioctl);
DRM_IOCTL_FUNC(drm_syncobj_timeline_signal_ioctl);
DRM_IOCTL_FUNC(drm_syncobj_query_ioctl);
DRM_IOCTL_FUNC(drm_mode_getresources);
DRM_IOCTL_FUNC(drm_mode_getcrtc);
DRM_IOCTL_FUNC(drm_mode_getencoder);
DRM_IOCTL_FUNC(drm_mode_getconnector);
DRM_IOCTL_FUNC(drm_mode_getplane_res);
DRM_IOCTL_FUNC(drm_mode_getplane);
DRM_IOCTL_FUNC(drm_mode_getproperty_ioctl);
DRM_IOCTL_FUNC(drm_connector_property_set_ioctl);
DRM_IOCTL_FUNC(drm_mode_getblob_ioctl);
DRM_IOCTL_FUNC(drm_mode_createblob_ioctl);
DRM_IOCTL_FUNC(drm_mode_destroyblob_ioctl);
DRM_IOCTL_FUNC(drm_mode_obj_get_properties_ioctl);
DRM_IOCTL_FUNC(drm_mode_obj_set_property_ioctl);
DRM_IOCTL_FUNC(drm_mode_getfb);
DRM_IOCTL_FUNC(drm_mode_getfb2_ioctl);
DRM_IOCTL_FUNC(drm_mode_addfb_ioctl);
DRM_IOCTL_FUNC(drm_mode_addfb2_ioctl);
DRM_IOCTL_FUNC(drm_mode_rmfb_ioctl);
DRM_IOCTL_FUNC(drm_mode_closefb_ioctl);
DRM_IOCTL_FUNC(drm_mode_dirtyfb_ioctl);
DRM_IOCTL_FUNC(drm_mode_setcrtc);
DRM_IOCTL_FUNC(drm_mode_setplane);
DRM_IOCTL_FUNC(drm_mode_cursor_ioctl);
DRM_IOCTL_FUNC(drm_mode_cursor2_ioctl);
DRM_IOCTL_FUNC(drm_mode_gamma_get_ioctl);
DRM_IOCTL_FUNC(drm_mode_gamma_set_ioctl);
DRM_IOCTL_FUNC(drm_mode_page_flip_ioctl);
DRM_IOCTL_FUNC(drm_mode_atomic_ioctl);
DRM_IOCTL_FUNC(drm_wait_vblank_ioctl);
DRM_IOCTL_FUNC(drm_crtc_get_sequence_ioctl);
DRM_IOCTL_FUNC(drm_crtc_queue_sequence_ioctl);

#endif // _DRM_INTERNAL_H

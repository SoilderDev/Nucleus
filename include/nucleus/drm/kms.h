#ifndef _DRM_KMS_H
#define _DRM_KMS_H

#include <nucleus/drm/drm.h>
#include <nucleus/time/timer.h>
#include <nucleus/util/workqueue.h>

// Screens (kernel mode setting). A picture takes this way:
//
//   framebuffer -> plane -> CRTC -> encoder -> connector -> monitor
//
// A framebuffer is a buffer with a size and a format. A plane shows a part of it somewhere on
// the screen, a CRTC puts its planes together and produces a signal with the timing of a mode,
// the encoder converts it, and the connector is where the cable is.
//
// All changes are atomic: a struct drm_atomic_state has the new state of everything that
// changes. It is checked first, and then either all of it happens or nothing. The older
// ioctls for programs make such changes too, so a driver only has to know this way.

#define DRM_MAX_PIPES      32           // of each kind, because there are sets of them
#define DRM_MAX_PROPERTIES 24           // of an object

struct drm_crtc;
struct drm_plane;
struct drm_connector;
struct drm_encoder;
struct drm_atomic_state;

// Objects and their properties --------------------------------------------------------------

struct drm_property;

struct drm_mode_object {
    u32 id, type;                       // DRM_MODE_OBJECT_*
    u32 count;                          // references, for those that come and go
    void (*free)(struct drm_mode_object* obj);      // for the same ones
    u32 property_count;
    struct drm_property* properties[DRM_MAX_PROPERTIES];
    u64 values[DRM_MAX_PROPERTIES];     // of those that are not a part of the state
};

struct drm_prop_enum_list { u64 value; cstr name; };

struct drm_property {
    struct drm_mode_object base;
    struct list_head node;
    u32 flags;                          // DRM_MODE_PROP_*
    char name[DRM_PROP_NAME_LEN];
    u32 num_values;                     // two for a range, one for an object: its type
    u64 values[2];
    const struct drm_prop_enum_list* enums;
};

struct drm_property_blob {
    struct drm_mode_object base;
    struct drm_device* dev;
    struct list_head file_node;         // of the program that has made it
    usize length;
    u8 data[];
};

struct drm_property* drm_property_create(struct drm_device* dev, u32 flags, cstr name);
struct drm_property* drm_property_create_range(struct drm_device* dev, u32 flags, cstr name, u64 min, u64 max);
struct drm_property* drm_property_create_enum(struct drm_device* dev, u32 flags, cstr name,
                                              const struct drm_prop_enum_list* enums, u32 count);   // is not copied
void drm_object_attach_property(struct drm_mode_object* obj, struct drm_property* property, u64 value);

struct drm_property_blob* drm_property_create_blob(struct drm_device* dev, usize length, const void* data);
struct drm_property_blob* drm_property_blob_get(struct drm_property_blob* blob);    // or NULL
void drm_property_blob_put(struct drm_property_blob* blob);

// With a reference if it is of a kind that has some
struct drm_mode_object* drm_mode_object_find(struct drm_device* dev, u32 id, u32 type);
void drm_mode_object_put(struct drm_mode_object* obj);

// Modes: size and timing of a picture ---------------------------------------------------------

struct drm_display_mode {
    struct list_head node;
    struct drm_mode_modeinfo info;
};

// A mode by the rules of VESA (CVT) for a size, or NULL
struct drm_display_mode* drm_cvt_mode(u32 width, u32 height, u32 refresh);
u32 drm_mode_vrefresh(const struct drm_mode_modeinfo* mode);
bool drm_mode_equal(const struct drm_mode_modeinfo* a, const struct drm_mode_modeinfo* b);
void drm_mode_probed_add(struct drm_connector* connector, struct drm_display_mode* mode);
// The usual sizes, for monitors that say nothing. Returns how many.
int drm_add_modes_noedid(struct drm_connector* connector, u32 max_width, u32 max_height);
// The description that a monitor has of itself: checks it, makes it a property, and takes the
// modes and size from there. NULL if there is none.
int drm_connector_update_edid(struct drm_connector* connector, const u8* edid, usize size);

// Framebuffers -------------------------------------------------------------------------------

struct drm_format_info {
    u32 format;                         // DRM_FORMAT_*
    u8 depth;                           // of the old interface, or 0
    u8 num_planes;
    u8 cpp[3];                          // bytes for each pixel
    u8 hsub, vsub;                      // how much smaller the other planes are
    bool has_alpha;
};

const struct drm_format_info* drm_format_info(u32 format);

struct drm_framebuffer {
    struct drm_mode_object base;
    struct drm_device* dev;
    struct list_head node;              // mode_config->fbs
    struct list_head file_node;         // of the program that has made it
    const struct drm_format_info* format;
    u64 modifier;                       // how the pixels are arranged
    u32 width, height, flags;
    u32 pitches[4], offsets[4];
    struct drm_gem_object* obj[4];
};

static inline struct drm_framebuffer* obj_to_fb(struct drm_mode_object* obj) {
    return container_of(obj, struct drm_framebuffer, base);
}

int drm_framebuffer_create(struct drm_device* dev, struct drm_file* file, const struct drm_mode_fb_cmd2* cmd,
                           struct drm_framebuffer** out);
struct drm_framebuffer* drm_framebuffer_get(struct drm_framebuffer* fb);
void drm_framebuffer_put(struct drm_framebuffer* fb);

// States ----------------------------------------------------------------------------------------

struct drm_rect { int x1, y1, x2, y2; };    // x2 and y2 are outside

static inline int drm_rect_width(const struct drm_rect* r) { return r->x2 - r->x1; }
static inline int drm_rect_height(const struct drm_rect* r) { return r->y2 - r->y1; }
static inline bool drm_rect_visible(const struct drm_rect* r) { return r->x2 > r->x1 && r->y2 > r->y1; }

struct drm_plane_state {
    struct drm_plane* plane;
    struct drm_crtc* crtc;              // both or none
    struct drm_framebuffer* fb;
    struct dma_fence* fence;            // the picture is ready then
    i32 crtc_x, crtc_y;                 // where it is on the screen
    u32 crtc_w, crtc_h;
    u32 src_x, src_y, src_w, src_h;     // which part of it, 16.16
    i32 hotspot_x, hotspot_y;           // of a cursor
    struct drm_property_blob* damage;   // the parts that have changed, or NULL for unknown

    // Set by drm_atomic_helper_check_plane_state()
    struct drm_rect src, dst;           // without what is outside of the screen
    bool visible;
};

// One change of a CRTC, so that the next one can wait for it. mode_config->commit_wait is
// woken for all three.
struct drm_crtc_commit {
    u32 count;
    bool hw_done;                       // the hardware has everything
    bool flip_done;                     // the picture is on the screen
};

struct drm_pending_vblank_event {
    struct drm_pending_event base;
    u32 pipe;
    u64 sequence;
    union {
        struct drm_event base;
        struct drm_event_vblank vbl;
        struct drm_event_crtc_sequence seq;
    } event;
};

struct drm_crtc_state {
    struct drm_crtc* crtc;
    bool enable;                        // has a mode and connectors, so everything it needs is reserved
    bool active;                        // and is really switched on
    bool planes_changed, mode_changed, active_changed, connectors_changed, color_mgmt_changed;
    bool async_flip;                    // do not wait for the vblank
    u32 plane_mask, connector_mask, encoder_mask;
    struct drm_mode_modeinfo mode;
    struct drm_property_blob* mode_blob;
    struct drm_property_blob* gamma_lut;    // struct drm_color_lut[], or NULL
    // Sent when the picture is on the screen. A driver that knows when that is takes it in
    // atomic_flush(), and sets this to NULL. Otherwise, the next vblank is taken.
    struct drm_pending_vblank_event* event;
};

static inline bool drm_atomic_crtc_needs_modeset(const struct drm_crtc_state* state) {
    return state->mode_changed || state->active_changed || state->connectors_changed;
}

struct drm_connector_state {
    struct drm_connector* connector;
    struct drm_crtc* crtc;
    struct drm_encoder* best_encoder;
    u32 link_status;
};

struct drm_atomic_state {
    u32 count;
    struct drm_device* dev;
    bool allow_modeset;
    bool legacy_cursor_update;          // cursors do not wait for vblanks

    // By index. `state` is the one that is not in use: first the new one, later the old one.
    struct { struct drm_plane_state *state, *old_state, *new_state; } planes[DRM_MAX_PIPES];
    struct { struct drm_connector_state *state, *old_state, *new_state; } connectors[DRM_MAX_PIPES];
    struct {
        struct drm_crtc_state *state, *old_state, *new_state;
        struct drm_crtc_commit* commit;
        struct drm_crtc_commit *previous, *previous_flip;
        i32* out_fence_ptr;             // of the program
    } crtcs[DRM_MAX_PIPES];

    struct work_struct commit_work;
};

// Functions of drivers ----------------------------------------------------------------------------
// All that change something are called one after another for a CRTC, in a task that can
// sleep, and between drm_dev_enter() and drm_dev_exit(). The checks must not change anything.
// They are called with mode_config->mutex.

struct drm_plane_funcs {
    int (*atomic_check)(struct drm_plane* plane, struct drm_atomic_state* state);
    // Gets the buffer ready, which can fail, and the opposite, when it is not shown any more
    int (*prepare_fb)(struct drm_plane* plane, struct drm_plane_state* state);
    void (*cleanup_fb)(struct drm_plane* plane, struct drm_plane_state* state);
    void (*atomic_update)(struct drm_plane* plane, struct drm_atomic_state* state);
    void (*atomic_disable)(struct drm_plane* plane, struct drm_atomic_state* state);    // NULL: atomic_update()
};

struct drm_crtc_funcs {
    bool (*mode_valid)(struct drm_crtc* crtc, const struct drm_mode_modeinfo* mode);
    int (*atomic_check)(struct drm_crtc* crtc, struct drm_atomic_state* state);
    void (*atomic_enable)(struct drm_crtc* crtc, struct drm_atomic_state* state);
    void (*atomic_disable)(struct drm_crtc* crtc, struct drm_atomic_state* state);
    // Around the planes
    void (*atomic_begin)(struct drm_crtc* crtc, struct drm_atomic_state* state);
    void (*atomic_flush)(struct drm_crtc* crtc, struct drm_atomic_state* state);
    // Interrupts for vblanks: from now on drm_crtc_handle_vblank() is called. With interrupts off.
    int (*enable_vblank)(struct drm_crtc* crtc);
    void (*disable_vblank)(struct drm_crtc* crtc);
    // For the timer that is there instead of interrupts, if the hardware can be asked. Both are
    // optional, and called with interrupts off. When the last vblank was, or 0; and whether the
    // last picture is on the screen, as it can take longer than the next vblank.
    i64 (*vblank_time)(struct drm_crtc* crtc);
    bool (*flip_done)(struct drm_crtc* crtc);
};

struct drm_encoder_funcs {
    void (*atomic_enable)(struct drm_encoder* encoder, struct drm_atomic_state* state);
    void (*atomic_disable)(struct drm_encoder* encoder, struct drm_atomic_state* state);
};

enum drm_connector_status {
    connector_status_connected = 1, connector_status_disconnected = 2, connector_status_unknown = 3,
};

struct drm_connector_funcs {
    enum drm_connector_status (*detect)(struct drm_connector* connector);
    int (*get_modes)(struct drm_connector* connector);      // calls drm_mode_probed_add(); returns how many
    bool (*mode_valid)(struct drm_connector* connector, const struct drm_mode_modeinfo* mode);
};

struct drm_plane {
    struct drm_mode_object base;
    struct drm_device* dev;
    u32 index;
    u32 type;                           // DRM_PLANE_TYPE_*
    u32 possible_crtcs;
    const u32* formats;
    u32 format_count;
    const u64* modifiers;               // or NULL, if the driver has none
    u32 modifier_count;
    struct drm_property_blob* in_formats;
    const struct drm_plane_funcs* funcs;
    struct drm_plane_state* state;
};

struct drm_crtc {
    struct drm_mode_object base;
    struct drm_device* dev;
    u32 index;
    struct drm_plane *primary, *cursor;     // for the older ioctls
    const struct drm_crtc_funcs* funcs;
    u32 gamma_size;
    i32 cursor_x, cursor_y;                 // from the older ioctl
    struct drm_crtc_state* state;
    struct drm_crtc_commit* commit;         // the last one, and the last with a vblank
    struct drm_crtc_commit* flip_commit;
    struct workqueue_struct* wq;            // for changes that nobody waits for
    u64 fence_context, fence_seqno;
};

struct drm_encoder {
    struct drm_mode_object base;
    struct drm_device* dev;
    u32 index;
    u32 encoder_type;                   // DRM_MODE_ENCODER_*
    u32 possible_crtcs, possible_clones;
    const struct drm_encoder_funcs* funcs;      // or NULL
};

struct drm_connector {
    struct drm_mode_object base;
    struct drm_device* dev;
    u32 index;
    char name[32];                      // such as "HDMI-A-1"
    u32 connector_type, connector_type_id;
    u32 possible_encoders;              // set of their indexes
    const struct drm_connector_funcs* funcs;
    struct drm_connector_state* state;
    struct device* kdev;                // in /sys

    // What is connected, with mode_config->mutex
    enum drm_connector_status status, force;    // force is 0, or what the user says
    struct list_head modes, probed_modes;
    u32 width_mm, height_mm;
    struct drm_property_blob* edid;
    int dpms;
};

struct drm_mode_config {
    // Protects all states and what is connected. It is not held while the hardware is
    // programmed: changes wait for each other instead.
    mutex_t mutex;
    wait_queue_head_t commit_wait;

    mutex_t idr_mutex;
    struct idr objects;
    struct list_head properties;

    struct drm_crtc* crtcs[DRM_MAX_PIPES];
    struct drm_plane* planes[DRM_MAX_PIPES];
    struct drm_encoder* encoders[DRM_MAX_PIPES];
    struct drm_connector* connectors[DRM_MAX_PIPES];
    u32 num_crtc, num_plane, num_encoder, num_connector;

    mutex_t fb_lock;
    struct list_head fbs;
    u32 num_fb;

    // Set by the driver
    u32 min_width, min_height, max_width, max_height;
    u32 cursor_width, cursor_height;
    u32 preferred_depth;
    bool prefer_shadow;                 // reading from buffers is slow
    bool async_page_flip;
    bool fb_modifiers_not_supported;    // only linear buffers, and there is no way to ask
    // Whether changes in a framebuffer are seen without DIRTYFB, which programs like to know. Optional.
    bool (*is_live)(const struct drm_framebuffer* fb);

    // Properties that all drivers have
    struct drm_property *plane_type, *in_formats;
    struct drm_property *src_x, *src_y, *src_w, *src_h, *crtc_x, *crtc_y, *crtc_w, *crtc_h;
    struct drm_property *fb_id, *in_fence_fd, *out_fence_ptr, *crtc_id, *active, *mode_id, *fb_damage_clips;
    struct drm_property *hotspot_x, *hotspot_y;
    struct drm_property *gamma_lut, *gamma_lut_size;
    struct drm_property *edid, *dpms, *link_status, *non_desktop;
};

// Setting up ---------------------------------------------------------------------------------------
// Everything is made before drm_dev_register(), as parts of structures of the driver, and
// stays until driver->release, which calls drm_mode_config_cleanup() first.

int drm_mode_config_init(struct drm_device* dev);
void drm_mode_config_cleanup(struct drm_device* dev);

// The formats and modifiers are not copied. Without modifiers, there is only DRM_FORMAT_MOD_LINEAR.
int drm_plane_init(struct drm_device* dev, struct drm_plane* plane, u32 type, u32 possible_crtcs,
                   const struct drm_plane_funcs* funcs, const u32* formats, u32 format_count,
                   const u64* modifiers, u32 modifier_count);
void drm_plane_enable_fb_damage_clips(struct drm_plane* plane);
int drm_crtc_init(struct drm_device* dev, struct drm_crtc* crtc, struct drm_plane* primary, struct drm_plane* cursor,
                  const struct drm_crtc_funcs* funcs);
int drm_crtc_enable_color_mgmt(struct drm_crtc* crtc, u32 gamma_size);
int drm_encoder_init(struct drm_device* dev, struct drm_encoder* encoder, u32 type, u32 possible_crtcs,
                     const struct drm_encoder_funcs* funcs);
int drm_connector_init(struct drm_device* dev, struct drm_connector* connector, u32 type,
                       const struct drm_connector_funcs* funcs);
void drm_connector_attach_encoder(struct drm_connector* connector, struct drm_encoder* encoder);

// Something was plugged in or out: finds out what, and tells programs. In a task, without locks.
void drm_helper_hpd_irq_event(struct drm_device* dev);

// Changes ---------------------------------------------------------------------------------------------
// With mode_config->mutex, up to drm_atomic_commit()

struct drm_atomic_state* drm_atomic_state_alloc(struct drm_device* dev);
void drm_atomic_state_put(struct drm_atomic_state* state);

// The new state of something, which can be changed, or an error in the pointer: see IS_ERR()
struct drm_crtc_state* drm_atomic_get_crtc_state(struct drm_atomic_state* state, struct drm_crtc* crtc);
struct drm_plane_state* drm_atomic_get_plane_state(struct drm_atomic_state* state, struct drm_plane* plane);
struct drm_connector_state* drm_atomic_get_connector_state(struct drm_atomic_state* state,
                                                           struct drm_connector* connector);

int drm_atomic_set_mode_for_crtc(struct drm_crtc_state* state, const struct drm_mode_modeinfo* mode);
int drm_atomic_set_crtc_for_plane(struct drm_atomic_state* state, struct drm_plane_state* plane_state,
                                  struct drm_crtc* crtc);
void drm_atomic_set_fb_for_plane(struct drm_plane_state* state, struct drm_framebuffer* fb);
int drm_atomic_set_crtc_for_connector(struct drm_atomic_state* state, struct drm_connector_state* conn_state,
                                      struct drm_crtc* crtc);

int drm_atomic_check_only(struct drm_atomic_state* state);
// Checks and does it. This releases mode_config->mutex, always. `state` still belongs to the
// caller. With `nonblock`, it returns before the hardware is programmed, and -EBUSY if the last
// change is not on the screen yet.
int drm_atomic_commit(struct drm_atomic_state* state, bool nonblock);

// Switches everything off, for example before the driver goes away. Without locks.
void drm_atomic_helper_shutdown(struct drm_device* dev);

// In checks of a plane: cuts off what is outside of the screen, and sets src, dst and visible.
// The pixels cannot be scaled.
int drm_atomic_helper_check_plane_state(struct drm_plane_state* plane_state, const struct drm_crtc_state* crtc_state,
                                        bool can_position, bool can_update_disabled);
// In updates: the smallest rectangle of the framebuffer with everything that has changed.
// False if nothing has.
bool drm_atomic_helper_damage_merged(const struct drm_plane_state* old_state, const struct drm_plane_state* state,
                                     struct drm_rect* rect);

// Vertical blanks: the time between two pictures --------------------------------------------------------

struct drm_vblank_crtc {
    struct drm_device* dev;
    spinlock_t lock;                    // protects the rest
    wait_queue_head_t queue;
    struct list_head events;            // event_lock too
    u64 count;
    i64 time;                           // of the last one, in ns
    u32 framedur_ns;
    u32 refcount;
    bool on;                            // the CRTC produces some
    bool enabled;                       // and the interrupts are on
    struct timer_list disable_timer;

    // For hardware without interrupts
    struct timer_list timer;
};

int drm_vblank_init(struct drm_device* dev, u32 num_crtcs);
void drm_vblank_cleanup(struct drm_device* dev);
void drm_crtc_handle_vblank(struct drm_crtc* crtc);     // there was one. In an interrupt.
void drm_crtc_vblank_on(struct drm_crtc* crtc);         // in atomic_enable()
void drm_crtc_vblank_off(struct drm_crtc* crtc);        // in atomic_disable(). Sends all events.
int drm_crtc_vblank_get(struct drm_crtc* crtc);         // keeps the interrupts on
void drm_crtc_vblank_put(struct drm_crtc* crtc);
u64 drm_crtc_vblank_count(struct drm_crtc* crtc);

// Sends an event now, or with the next vblank. The latter needs a reference by
// drm_crtc_vblank_get(), and drops it. With event_lock.
void drm_crtc_send_vblank_event(struct drm_crtc* crtc, struct drm_pending_vblank_event* event);
void drm_crtc_arm_vblank_event(struct drm_crtc* crtc, struct drm_pending_vblank_event* event);

// For enable_vblank and disable_vblank of hardware that does not tell: a timer pretends
int drm_crtc_vblank_start_timer(struct drm_crtc* crtc);
void drm_crtc_vblank_cancel_timer(struct drm_crtc* crtc);

// The console and /dev/fbN on this card. Also for programs that only know framebuffers.
#ifdef CONFIG_DRM_FBDEV_EMULATION
void drm_fbdev_setup(struct drm_device* dev);       // after drm_dev_register()
#else
static inline void drm_fbdev_setup(struct drm_device* dev) { (void)dev; }
#endif

#endif // _DRM_KMS_H

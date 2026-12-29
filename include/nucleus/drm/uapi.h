#ifndef _DRM_UAPI_H
#define _DRM_UAPI_H

#include <nucleus/kernel.h>

// What programs see of graphics cards: numbers and structures as in Linux

#define DRM_MAJOR 226

#define DRM_IOCTL_BASE 'd'
#define DRM_COMMAND_BASE 0x40       // those of the driver
#define DRM_COMMAND_END  0xA0

#define DRM_IOC_NR(cmd)   ((cmd) & 0xFF)
#define DRM_IOC_TYPE(cmd) ((cmd) >> 8 & 0xFF)
#define DRM_IOC_SIZE(cmd) ((cmd) >> 16 & 0x3FFF)
#define DRM_IOC_WRITE 1             // the program gives something
#define DRM_IOC_READ  2             // and gets something
#define DRM_IOC(dir, type, nr, size) ((u32)(dir) << 30 | (u32)(size) << 16 | (u32)(type) << 8 | (nr))
#define DRM_IO(nr)         DRM_IOC(0, DRM_IOCTL_BASE, nr, 0)
#define DRM_IOR(nr, type)  DRM_IOC(DRM_IOC_READ, DRM_IOCTL_BASE, nr, sizeof(type))
#define DRM_IOW(nr, type)  DRM_IOC(DRM_IOC_WRITE, DRM_IOCTL_BASE, nr, sizeof(type))
#define DRM_IOWR(nr, type) DRM_IOC(DRM_IOC_READ | DRM_IOC_WRITE, DRM_IOCTL_BASE, nr, sizeof(type))

// Pointers of programs are u64 here

struct drm_version {
    i32 version_major, version_minor, version_patchlevel;
    u64 name_len, name;
    u64 date_len, date;
    u64 desc_len, desc;
};

struct drm_unique { u64 unique_len, unique; };
struct drm_client { i32 idx, auth; u64 pid, uid, magic, iocs; };
struct drm_auth { u32 magic; };
struct drm_set_version { i32 drm_di_major, drm_di_minor, drm_dd_major, drm_dd_minor; };
struct drm_gem_close { u32 handle, pad; };
struct drm_gem_flink { u32 handle, name; };
struct drm_gem_open { u32 name, handle; u64 size; };
struct drm_get_cap { u64 capability, value; };
struct drm_set_client_cap { u64 capability, value; };
struct drm_prime_handle { u32 handle, flags; i32 fd; };
struct drm_set_client_name { u64 name_len, name; };

#define DRM_CLOEXEC 02000000
#define DRM_RDWR    02

#define DRM_CAP_DUMB_BUFFER          0x1
#define DRM_CAP_VBLANK_HIGH_CRTC     0x2
#define DRM_CAP_DUMB_PREFERRED_DEPTH 0x3
#define DRM_CAP_DUMB_PREFER_SHADOW   0x4
#define DRM_CAP_PRIME                0x5
#define DRM_CAP_TIMESTAMP_MONOTONIC  0x6
#define DRM_CAP_ASYNC_PAGE_FLIP      0x7
#define DRM_CAP_CURSOR_WIDTH         0x8
#define DRM_CAP_CURSOR_HEIGHT        0x9
#define DRM_CAP_ADDFB2_MODIFIERS     0x10
#define DRM_CAP_PAGE_FLIP_TARGET     0x11
#define DRM_CAP_CRTC_IN_VBLANK_EVENT 0x12
#define DRM_CAP_SYNCOBJ              0x13
#define DRM_CAP_SYNCOBJ_TIMELINE     0x14
#define DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP 0x15

#define DRM_PRIME_CAP_IMPORT 1
#define DRM_PRIME_CAP_EXPORT 2

#define DRM_CLIENT_CAP_STEREO_3D            1
#define DRM_CLIENT_CAP_UNIVERSAL_PLANES     2
#define DRM_CLIENT_CAP_ATOMIC               3
#define DRM_CLIENT_CAP_ASPECT_RATIO         4
#define DRM_CLIENT_CAP_WRITEBACK_CONNECTORS 5
#define DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT 6

// Vertical blanks

#define DRM_VBLANK_ABSOLUTE   0x0
#define DRM_VBLANK_RELATIVE   0x1
#define DRM_VBLANK_HIGH_CRTC_SHIFT 1
#define DRM_VBLANK_HIGH_CRTC_MASK  0x3E
#define DRM_VBLANK_EVENT      0x4000000
#define DRM_VBLANK_FLIP       0x8000000
#define DRM_VBLANK_NEXTONMISS 0x10000000
#define DRM_VBLANK_SECONDARY  0x20000000
#define DRM_VBLANK_SIGNAL     0x40000000

union drm_wait_vblank {
    struct { u32 type, sequence; u64 signal; } request;
    struct { u32 type, sequence; i64 tval_sec, tval_usec; } reply;
};

struct drm_crtc_get_sequence { u32 crtc_id, active; u64 sequence; i64 sequence_ns; };
struct drm_crtc_queue_sequence { u32 crtc_id, flags; u64 sequence, user_data; };

#define DRM_CRTC_SEQUENCE_RELATIVE     1
#define DRM_CRTC_SEQUENCE_NEXT_ON_MISS 2

struct drm_event { u32 type, length; };

#define DRM_EVENT_VBLANK        1
#define DRM_EVENT_FLIP_COMPLETE 2
#define DRM_EVENT_CRTC_SEQUENCE 3

struct drm_event_vblank {
    struct drm_event base;
    u64 user_data;
    u32 tv_sec, tv_usec, sequence, crtc_id;
};

struct drm_event_crtc_sequence {
    struct drm_event base;
    u64 user_data;
    i64 time_ns;
    u64 sequence;
};

// Objects for synchronisation

struct drm_syncobj_create { u32 handle, flags; };
struct drm_syncobj_destroy { u32 handle, pad; };
struct drm_syncobj_handle { u32 handle, flags; i32 fd; u32 pad; u64 point; };
struct drm_syncobj_transfer { u32 src_handle, dst_handle; u64 src_point, dst_point; u32 flags, pad; };
struct drm_syncobj_wait {
    u64 handles;
    i64 timeout_nsec;
    u32 count_handles, flags, first_signaled, pad;
    u64 deadline_nsec;
};
struct drm_syncobj_timeline_wait {
    u64 handles, points;
    i64 timeout_nsec;
    u32 count_handles, flags, first_signaled, pad;
    u64 deadline_nsec;
};
struct drm_syncobj_eventfd { u32 handle, flags; u64 point; i32 fd; u32 pad; };
struct drm_syncobj_array { u64 handles; u32 count_handles, pad; };
struct drm_syncobj_timeline_array { u64 handles, points; u32 count_handles, flags; };

#define DRM_SYNCOBJ_CREATE_SIGNALED 1
#define DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE 1
#define DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_TIMELINE         2
#define DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE 1
#define DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_TIMELINE         2
#define DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL        1
#define DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT 2
#define DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE  4
#define DRM_SYNCOBJ_WAIT_FLAGS_WAIT_DEADLINE   8
#define DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED 1

// Screens

#define DRM_DISPLAY_MODE_LEN 32
#define DRM_PROP_NAME_LEN    32

#define DRM_MODE_TYPE_PREFERRED 0x08
#define DRM_MODE_TYPE_USERDEF   0x20
#define DRM_MODE_TYPE_DRIVER    0x40

#define DRM_MODE_FLAG_PHSYNC    0x0001
#define DRM_MODE_FLAG_NHSYNC    0x0002
#define DRM_MODE_FLAG_PVSYNC    0x0004
#define DRM_MODE_FLAG_NVSYNC    0x0008
#define DRM_MODE_FLAG_INTERLACE 0x0010
#define DRM_MODE_FLAG_DBLSCAN   0x0020
#define DRM_MODE_FLAG_ALL       0x07FF3FFF      // what programs may give

struct drm_mode_modeinfo {
    u32 clock;                      // kHz
    u16 hdisplay, hsync_start, hsync_end, htotal, hskew;
    u16 vdisplay, vsync_start, vsync_end, vtotal, vscan;
    u32 vrefresh, flags, type;
    char name[DRM_DISPLAY_MODE_LEN];
};

struct drm_mode_card_res {
    u64 fb_id_ptr, crtc_id_ptr, connector_id_ptr, encoder_id_ptr;
    u32 count_fbs, count_crtcs, count_connectors, count_encoders;
    u32 min_width, max_width, min_height, max_height;
};

struct drm_mode_crtc {
    u64 set_connectors_ptr;
    u32 count_connectors, crtc_id, fb_id, x, y, gamma_size, mode_valid;
    struct drm_mode_modeinfo mode;
};

struct drm_mode_set_plane {
    u32 plane_id, crtc_id, fb_id, flags;
    i32 crtc_x, crtc_y;
    u32 crtc_w, crtc_h;
    u32 src_x, src_y, src_h, src_w;     // 16.16, and really in this order
};

struct drm_mode_get_plane {
    u32 plane_id, crtc_id, fb_id, possible_crtcs, gamma_size, count_format_types;
    u64 format_type_ptr;
};

struct drm_mode_get_plane_res { u64 plane_id_ptr; u32 count_planes; };

#define DRM_MODE_ENCODER_NONE    0
#define DRM_MODE_ENCODER_DAC     1
#define DRM_MODE_ENCODER_TMDS    2
#define DRM_MODE_ENCODER_LVDS    3
#define DRM_MODE_ENCODER_VIRTUAL 5

struct drm_mode_get_encoder { u32 encoder_id, encoder_type, crtc_id, possible_crtcs, possible_clones; };

enum {
    DRM_MODE_SUBCONNECTOR_UNKNOWN,
    DRM_MODE_CONNECTOR_Unknown = 0, DRM_MODE_CONNECTOR_VGA, DRM_MODE_CONNECTOR_DVII, DRM_MODE_CONNECTOR_DVID,
    DRM_MODE_CONNECTOR_DVIA, DRM_MODE_CONNECTOR_Composite, DRM_MODE_CONNECTOR_SVIDEO, DRM_MODE_CONNECTOR_LVDS,
    DRM_MODE_CONNECTOR_Component, DRM_MODE_CONNECTOR_9PinDIN, DRM_MODE_CONNECTOR_DisplayPort,
    DRM_MODE_CONNECTOR_HDMIA, DRM_MODE_CONNECTOR_HDMIB, DRM_MODE_CONNECTOR_TV, DRM_MODE_CONNECTOR_eDP,
    DRM_MODE_CONNECTOR_VIRTUAL, DRM_MODE_CONNECTOR_DSI, DRM_MODE_CONNECTOR_DPI, DRM_MODE_CONNECTOR_WRITEBACK,
    DRM_MODE_CONNECTOR_SPI, DRM_MODE_CONNECTOR_USB,
};

struct drm_mode_get_connector {
    u64 encoders_ptr, modes_ptr, props_ptr, prop_values_ptr;
    u32 count_modes, count_props, count_encoders;
    u32 encoder_id, connector_id, connector_type, connector_type_id;
    u32 connection, mm_width, mm_height, subpixel, pad;
};

#define DRM_MODE_PROP_PENDING   0x01
#define DRM_MODE_PROP_RANGE     0x02
#define DRM_MODE_PROP_IMMUTABLE 0x04
#define DRM_MODE_PROP_ENUM      0x08
#define DRM_MODE_PROP_BLOB      0x10
#define DRM_MODE_PROP_BITMASK   0x20
#define DRM_MODE_PROP_OBJECT       (1 << 6)
#define DRM_MODE_PROP_SIGNED_RANGE (2 << 6)
#define DRM_MODE_PROP_ATOMIC    0x80000000

struct drm_mode_property_enum { u64 value; char name[DRM_PROP_NAME_LEN]; };
struct drm_mode_get_property {
    u64 values_ptr, enum_blob_ptr;
    u32 prop_id, flags;
    char name[DRM_PROP_NAME_LEN];
    u32 count_values, count_enum_blobs;
};
struct drm_mode_connector_set_property { u64 value; u32 prop_id, connector_id; };

#define DRM_MODE_OBJECT_ANY       0
#define DRM_MODE_OBJECT_CRTC      0xCCCCCCCC
#define DRM_MODE_OBJECT_CONNECTOR 0xC0C0C0C0
#define DRM_MODE_OBJECT_ENCODER   0xE0E0E0E0
#define DRM_MODE_OBJECT_PROPERTY  0xB0B0B0B0
#define DRM_MODE_OBJECT_FB        0xFBFBFBFB
#define DRM_MODE_OBJECT_BLOB      0xBBBBBBBB
#define DRM_MODE_OBJECT_PLANE     0xEEEEEEEE

struct drm_mode_obj_get_properties { u64 props_ptr, prop_values_ptr; u32 count_props, obj_id, obj_type; };
struct drm_mode_obj_set_property { u64 value; u32 prop_id, obj_id, obj_type; };
struct drm_mode_get_blob { u32 blob_id, length; u64 data; };
struct drm_mode_create_blob { u64 data; u32 length, blob_id; };
struct drm_mode_destroy_blob { u32 blob_id; };

struct drm_mode_fb_cmd { u32 fb_id, width, height, pitch, bpp, depth, handle; };

#define DRM_MODE_FB_INTERLACED 1
#define DRM_MODE_FB_MODIFIERS  2

struct drm_mode_fb_cmd2 {
    u32 fb_id, width, height, pixel_format, flags;
    u32 handles[4], pitches[4], offsets[4];
    u64 modifier[4];
};

struct drm_mode_closefb { u32 fb_id, pad; };

#define DRM_MODE_FB_DIRTY_ANNOTATE_COPY 1
#define DRM_MODE_FB_DIRTY_ANNOTATE_FILL 2
#define DRM_MODE_FB_DIRTY_MAX_CLIPS     256

struct drm_clip_rect { u16 x1, y1, x2, y2; };
struct drm_mode_rect { i32 x1, y1, x2, y2; };
struct drm_mode_fb_dirty_cmd { u32 fb_id, flags, color, num_clips; u64 clips_ptr; };

#define DRM_MODE_CURSOR_BO   1
#define DRM_MODE_CURSOR_MOVE 2

struct drm_mode_cursor { u32 flags, crtc_id; i32 x, y; u32 width, height, handle; };
struct drm_mode_cursor2 { u32 flags, crtc_id; i32 x, y; u32 width, height, handle; i32 hot_x, hot_y; };
struct drm_mode_crtc_lut { u32 crtc_id, gamma_size; u64 red, green, blue; };
struct drm_color_lut { u16 red, green, blue, reserved; };

#define DRM_MODE_PAGE_FLIP_EVENT           0x01
#define DRM_MODE_PAGE_FLIP_ASYNC           0x02
#define DRM_MODE_PAGE_FLIP_TARGET_ABSOLUTE 0x04
#define DRM_MODE_PAGE_FLIP_TARGET_RELATIVE 0x08
#define DRM_MODE_PAGE_FLIP_FLAGS           0x0F

struct drm_mode_crtc_page_flip { u32 crtc_id, fb_id, flags, reserved; u64 user_data; };

struct drm_mode_create_dumb { u32 height, width, bpp, flags, handle, pitch; u64 size; };
struct drm_mode_map_dumb { u32 handle, pad; u64 offset; };
struct drm_mode_destroy_dumb { u32 handle; };

#define DRM_MODE_ATOMIC_TEST_ONLY     0x0100
#define DRM_MODE_ATOMIC_NONBLOCK      0x0200
#define DRM_MODE_ATOMIC_ALLOW_MODESET 0x0400
#define DRM_MODE_ATOMIC_FLAGS (DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_PAGE_FLIP_ASYNC | DRM_MODE_ATOMIC_TEST_ONLY | \
                               DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_ATOMIC_ALLOW_MODESET)

struct drm_mode_atomic {
    u32 flags, count_objs;
    u64 objs_ptr, count_props_ptr, props_ptr, prop_values_ptr;
    u64 reserved, user_data;
};

#define DRM_MODE_DPMS_ON      0
#define DRM_MODE_DPMS_STANDBY 1
#define DRM_MODE_DPMS_SUSPEND 2
#define DRM_MODE_DPMS_OFF     3

#define DRM_MODE_LINK_STATUS_GOOD 0
#define DRM_MODE_LINK_STATUS_BAD  1

#define DRM_PLANE_TYPE_OVERLAY 0
#define DRM_PLANE_TYPE_PRIMARY 1
#define DRM_PLANE_TYPE_CURSOR  2

// The property IN_FORMATS: which formats a plane has with which modifiers
struct drm_format_modifier_blob {
    u32 version, flags, count_formats, formats_offset, count_modifiers, modifiers_offset;
};
struct drm_format_modifier { u64 formats; u32 offset, pad; u64 modifier; };

// Formats of pixels

#define fourcc_code(a, b, c, d) ((u32)(a) | (u32)(b) << 8 | (u32)(c) << 16 | (u32)(d) << 24)

#define DRM_FORMAT_C8          fourcc_code('C', '8', ' ', ' ')
#define DRM_FORMAT_XRGB1555    fourcc_code('X', 'R', '1', '5')
#define DRM_FORMAT_ARGB1555    fourcc_code('A', 'R', '1', '5')
#define DRM_FORMAT_RGB565      fourcc_code('R', 'G', '1', '6')
#define DRM_FORMAT_BGR565      fourcc_code('B', 'G', '1', '6')
#define DRM_FORMAT_RGB888      fourcc_code('R', 'G', '2', '4')
#define DRM_FORMAT_BGR888      fourcc_code('B', 'G', '2', '4')
#define DRM_FORMAT_XRGB8888    fourcc_code('X', 'R', '2', '4')
#define DRM_FORMAT_XBGR8888    fourcc_code('X', 'B', '2', '4')
#define DRM_FORMAT_RGBX8888    fourcc_code('R', 'X', '2', '4')
#define DRM_FORMAT_BGRX8888    fourcc_code('B', 'X', '2', '4')
#define DRM_FORMAT_ARGB8888    fourcc_code('A', 'R', '2', '4')
#define DRM_FORMAT_ABGR8888    fourcc_code('A', 'B', '2', '4')
#define DRM_FORMAT_RGBA8888    fourcc_code('R', 'A', '2', '4')
#define DRM_FORMAT_BGRA8888    fourcc_code('B', 'A', '2', '4')
#define DRM_FORMAT_XRGB2101010 fourcc_code('X', 'R', '3', '0')
#define DRM_FORMAT_ARGB2101010 fourcc_code('A', 'R', '3', '0')
#define DRM_FORMAT_XBGR2101010 fourcc_code('X', 'B', '3', '0')
#define DRM_FORMAT_ABGR2101010 fourcc_code('A', 'B', '3', '0')
#define DRM_FORMAT_XRGB16161616F fourcc_code('X', 'R', '4', 'H')
#define DRM_FORMAT_ARGB16161616F fourcc_code('A', 'R', '4', 'H')
#define DRM_FORMAT_XBGR16161616F fourcc_code('X', 'B', '4', 'H')
#define DRM_FORMAT_ABGR16161616F fourcc_code('A', 'B', '4', 'H')
#define DRM_FORMAT_YUYV        fourcc_code('Y', 'U', 'Y', 'V')
#define DRM_FORMAT_UYVY        fourcc_code('U', 'Y', 'V', 'Y')
#define DRM_FORMAT_NV12        fourcc_code('N', 'V', '1', '2')
#define DRM_FORMAT_NV21        fourcc_code('N', 'V', '2', '1')
#define DRM_FORMAT_P010        fourcc_code('P', '0', '1', '0')
#define DRM_FORMAT_YUV420      fourcc_code('Y', 'U', '1', '2')
#define DRM_FORMAT_YVU420      fourcc_code('Y', 'V', '1', '2')
#define DRM_FORMAT_BIG_ENDIAN  (1U << 31)

#define DRM_FORMAT_MOD_LINEAR  0ULL
#define DRM_FORMAT_MOD_INVALID 0x00FFFFFFFFFFFFFFULL

#define DRM_IOCTL_VERSION             DRM_IOWR(0x00, struct drm_version)
#define DRM_IOCTL_GET_UNIQUE          DRM_IOWR(0x01, struct drm_unique)
#define DRM_IOCTL_GET_MAGIC           DRM_IOR(0x02, struct drm_auth)
#define DRM_IOCTL_GET_CLIENT          DRM_IOWR(0x05, struct drm_client)
#define DRM_IOCTL_SET_VERSION         DRM_IOWR(0x07, struct drm_set_version)
#define DRM_IOCTL_GEM_CLOSE           DRM_IOW(0x09, struct drm_gem_close)
#define DRM_IOCTL_GEM_FLINK           DRM_IOWR(0x0A, struct drm_gem_flink)
#define DRM_IOCTL_GEM_OPEN            DRM_IOWR(0x0B, struct drm_gem_open)
#define DRM_IOCTL_GET_CAP             DRM_IOWR(0x0C, struct drm_get_cap)
#define DRM_IOCTL_SET_CLIENT_CAP      DRM_IOW(0x0D, struct drm_set_client_cap)
#define DRM_IOCTL_AUTH_MAGIC          DRM_IOW(0x11, struct drm_auth)
#define DRM_IOCTL_SET_MASTER          DRM_IO(0x1E)
#define DRM_IOCTL_DROP_MASTER         DRM_IO(0x1F)
#define DRM_IOCTL_PRIME_HANDLE_TO_FD  DRM_IOWR(0x2D, struct drm_prime_handle)
#define DRM_IOCTL_PRIME_FD_TO_HANDLE  DRM_IOWR(0x2E, struct drm_prime_handle)
#define DRM_IOCTL_WAIT_VBLANK         DRM_IOWR(0x3A, union drm_wait_vblank)
#define DRM_IOCTL_CRTC_GET_SEQUENCE   DRM_IOWR(0x3B, struct drm_crtc_get_sequence)
#define DRM_IOCTL_CRTC_QUEUE_SEQUENCE DRM_IOWR(0x3C, struct drm_crtc_queue_sequence)
#define DRM_IOCTL_MODE_GETRESOURCES   DRM_IOWR(0xA0, struct drm_mode_card_res)
#define DRM_IOCTL_MODE_GETCRTC        DRM_IOWR(0xA1, struct drm_mode_crtc)
#define DRM_IOCTL_MODE_SETCRTC        DRM_IOWR(0xA2, struct drm_mode_crtc)
#define DRM_IOCTL_MODE_CURSOR         DRM_IOWR(0xA3, struct drm_mode_cursor)
#define DRM_IOCTL_MODE_GETGAMMA       DRM_IOWR(0xA4, struct drm_mode_crtc_lut)
#define DRM_IOCTL_MODE_SETGAMMA       DRM_IOWR(0xA5, struct drm_mode_crtc_lut)
#define DRM_IOCTL_MODE_GETENCODER     DRM_IOWR(0xA6, struct drm_mode_get_encoder)
#define DRM_IOCTL_MODE_GETCONNECTOR   DRM_IOWR(0xA7, struct drm_mode_get_connector)
#define DRM_IOCTL_MODE_GETPROPERTY    DRM_IOWR(0xAA, struct drm_mode_get_property)
#define DRM_IOCTL_MODE_SETPROPERTY    DRM_IOWR(0xAB, struct drm_mode_connector_set_property)
#define DRM_IOCTL_MODE_GETPROPBLOB    DRM_IOWR(0xAC, struct drm_mode_get_blob)
#define DRM_IOCTL_MODE_GETFB          DRM_IOWR(0xAD, struct drm_mode_fb_cmd)
#define DRM_IOCTL_MODE_ADDFB          DRM_IOWR(0xAE, struct drm_mode_fb_cmd)
#define DRM_IOCTL_MODE_RMFB           DRM_IOWR(0xAF, u32)
#define DRM_IOCTL_MODE_PAGE_FLIP      DRM_IOWR(0xB0, struct drm_mode_crtc_page_flip)
#define DRM_IOCTL_MODE_DIRTYFB        DRM_IOWR(0xB1, struct drm_mode_fb_dirty_cmd)
#define DRM_IOCTL_MODE_CREATE_DUMB    DRM_IOWR(0xB2, struct drm_mode_create_dumb)
#define DRM_IOCTL_MODE_MAP_DUMB       DRM_IOWR(0xB3, struct drm_mode_map_dumb)
#define DRM_IOCTL_MODE_DESTROY_DUMB   DRM_IOWR(0xB4, struct drm_mode_destroy_dumb)
#define DRM_IOCTL_MODE_GETPLANERESOURCES DRM_IOWR(0xB5, struct drm_mode_get_plane_res)
#define DRM_IOCTL_MODE_GETPLANE       DRM_IOWR(0xB6, struct drm_mode_get_plane)
#define DRM_IOCTL_MODE_SETPLANE       DRM_IOWR(0xB7, struct drm_mode_set_plane)
#define DRM_IOCTL_MODE_ADDFB2         DRM_IOWR(0xB8, struct drm_mode_fb_cmd2)
#define DRM_IOCTL_MODE_OBJ_GETPROPERTIES DRM_IOWR(0xB9, struct drm_mode_obj_get_properties)
#define DRM_IOCTL_MODE_OBJ_SETPROPERTY   DRM_IOWR(0xBA, struct drm_mode_obj_set_property)
#define DRM_IOCTL_MODE_CURSOR2        DRM_IOWR(0xBB, struct drm_mode_cursor2)
#define DRM_IOCTL_MODE_ATOMIC         DRM_IOWR(0xBC, struct drm_mode_atomic)
#define DRM_IOCTL_MODE_CREATEPROPBLOB DRM_IOWR(0xBD, struct drm_mode_create_blob)
#define DRM_IOCTL_MODE_DESTROYPROPBLOB DRM_IOWR(0xBE, struct drm_mode_destroy_blob)
#define DRM_IOCTL_SYNCOBJ_CREATE      DRM_IOWR(0xBF, struct drm_syncobj_create)
#define DRM_IOCTL_SYNCOBJ_DESTROY     DRM_IOWR(0xC0, struct drm_syncobj_destroy)
#define DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD DRM_IOWR(0xC1, struct drm_syncobj_handle)
#define DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE DRM_IOWR(0xC2, struct drm_syncobj_handle)
#define DRM_IOCTL_SYNCOBJ_WAIT        DRM_IOWR(0xC3, struct drm_syncobj_wait)
#define DRM_IOCTL_SYNCOBJ_RESET       DRM_IOWR(0xC4, struct drm_syncobj_array)
#define DRM_IOCTL_SYNCOBJ_SIGNAL      DRM_IOWR(0xC5, struct drm_syncobj_array)
#define DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT   DRM_IOWR(0xCA, struct drm_syncobj_timeline_wait)
#define DRM_IOCTL_SYNCOBJ_QUERY       DRM_IOWR(0xCB, struct drm_syncobj_timeline_array)
#define DRM_IOCTL_SYNCOBJ_TRANSFER    DRM_IOWR(0xCC, struct drm_syncobj_transfer)
#define DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL DRM_IOWR(0xCD, struct drm_syncobj_timeline_array)
#define DRM_IOCTL_MODE_GETFB2         DRM_IOWR(0xCE, struct drm_mode_fb_cmd2)
#define DRM_IOCTL_SYNCOBJ_EVENTFD     DRM_IOWR(0xCF, struct drm_syncobj_eventfd)
#define DRM_IOCTL_MODE_CLOSEFB        DRM_IOWR(0xD0, struct drm_mode_closefb)
#define DRM_IOCTL_SET_CLIENT_NAME     DRM_IOWR(0xD1, struct drm_set_client_name)

#endif // _DRM_UAPI_H

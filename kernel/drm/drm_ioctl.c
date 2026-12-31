#include "internal.h"

// The ioctls of cards: finds the function, checks who may call it, and copies the structure

#define STACK_SIZE 128

static int copy_text(u64 user, u64* length, cstr text) {
    usize real = strlen(text);
    usize count = *length < real ? *length : real;

    *length = real;

    return count && user && copy_to_user(user_ptr(user), text, count) ? -EFAULT : 0;
}

static int drm_version_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_version* version = data;

    (void)file;
    version->version_major = dev->driver->major;
    version->version_minor = dev->driver->minor;
    version->version_patchlevel = dev->driver->patchlevel;

    int error = copy_text(version->name, &version->name_len, dev->driver->name);

    if (!error)
        error = copy_text(version->date, &version->date_len, "0");

    return error ? error : copy_text(version->desc, &version->desc_len, dev->driver->desc);
}

static int drm_getunique(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_unique* unique = data;

    // Programs that look for a card take a name as a sign that somebody uses it already
    mutex_lock(&dev->master_mutex);
    usize length = file->master && file->master->has_unique ? strlen(dev->unique) : 0;
    mutex_unlock(&dev->master_mutex);

    if (unique->unique_len >= length && copy_to_user(user_ptr(unique->unique), dev->unique, length)) return -EFAULT;

    unique->unique_len = length;

    return 0;
}

static int drm_getclient(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_client* client = data;

    (void)dev;

    // Only the one who asks, so programs find out whether they have the trust of the master
    if (client->idx) return -EINVAL;

    client->auth = file->authenticated;
    client->pid = pid_vnr(file->pid);
    client->uid = file->uid;
    client->magic = client->iocs = 0;

    return 0;
}

static int drm_setversion(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_set_version* version = data;
    int error = 0;

    if (version->drm_di_major != -1 &&
        (version->drm_di_major != 1 || version->drm_di_minor < 0 || version->drm_di_minor > 4))
        error = -EINVAL;
    if (version->drm_dd_major != -1 &&
        (version->drm_dd_major != dev->driver->major || version->drm_dd_minor < 0 ||
         version->drm_dd_minor > dev->driver->minor))
        error = -EINVAL;

    if (!error && version->drm_di_major != -1 && version->drm_di_minor >= 1) {
        mutex_lock(&dev->master_mutex);
        file->master->has_unique = true;
        mutex_unlock(&dev->master_mutex);
    }

    version->drm_di_major = 1;
    version->drm_di_minor = 4;
    version->drm_dd_major = dev->driver->major;
    version->drm_dd_minor = dev->driver->minor;

    return error;
}

static int drm_getcap(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_get_cap* cap = data;
    const struct drm_mode_config* config = dev->mode_config;

    (void)file;
    cap->value = 0;

    // Those that do not need screens
    switch (cap->capability) {
    case DRM_CAP_TIMESTAMP_MONOTONIC:
        cap->value = 1;
        return 0;
    case DRM_CAP_PRIME:
        cap->value = DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT;
        return 0;
    case DRM_CAP_SYNCOBJ:
        cap->value = drm_core_check_feature(dev, DRIVER_SYNCOBJ);
        cap->value = !!cap->value;
        return 0;
    case DRM_CAP_SYNCOBJ_TIMELINE:
        cap->value = !!(dev->driver->features & DRIVER_SYNCOBJ_TIMELINE);
        return 0;
    }

    if (!drm_core_check_feature(dev, DRIVER_MODESET)) return -EOPNOTSUPP;

    switch (cap->capability) {
    case DRM_CAP_DUMB_BUFFER:
        cap->value = !!dev->driver->dumb_create;
        break;
    case DRM_CAP_VBLANK_HIGH_CRTC:
    case DRM_CAP_CRTC_IN_VBLANK_EVENT:
        cap->value = 1;
        break;
    case DRM_CAP_DUMB_PREFERRED_DEPTH:
        cap->value = config->preferred_depth;
        break;
    case DRM_CAP_DUMB_PREFER_SHADOW:
        cap->value = config->prefer_shadow;
        break;
    case DRM_CAP_ASYNC_PAGE_FLIP:
    case DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP:
        cap->value = config->async_page_flip;
        break;
    case DRM_CAP_PAGE_FLIP_TARGET:
        break;
    case DRM_CAP_CURSOR_WIDTH:
        cap->value = config->cursor_width ? config->cursor_width : 64;
        break;
    case DRM_CAP_CURSOR_HEIGHT:
        cap->value = config->cursor_height ? config->cursor_height : 64;
        break;
    case DRM_CAP_ADDFB2_MODIFIERS:
        cap->value = !config->fb_modifiers_not_supported;
        break;
    default:
        return -EINVAL;
    }

    return 0;
}

static int drm_setclientcap(struct drm_device* dev, void* data, struct drm_file* file) {
    const struct drm_set_client_cap* cap = data;

    if (!drm_core_check_feature(dev, DRIVER_MODESET)) return -EOPNOTSUPP;

    switch (cap->capability) {
    case DRM_CLIENT_CAP_STEREO_3D:
        if (cap->value > 1) return -EINVAL;
        file->stereo_allowed = cap->value;
        break;
    case DRM_CLIENT_CAP_UNIVERSAL_PLANES:
        if (cap->value > 1) return -EINVAL;
        file->universal_planes = cap->value;
        break;
    case DRM_CLIENT_CAP_ATOMIC:
        if (cap->value > 2) return -EINVAL;
        file->atomic = file->universal_planes = cap->value;
        file->aspect_ratio_allowed = cap->value;
        break;
    case DRM_CLIENT_CAP_ASPECT_RATIO:
        if (cap->value > 1) return -EINVAL;
        file->aspect_ratio_allowed = cap->value;
        break;
    case DRM_CLIENT_CAP_WRITEBACK_CONNECTORS:
        if (!file->atomic || cap->value > 1) return -EINVAL;
        file->writeback_connectors = cap->value;
        break;
    case DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT:
        if (!drm_core_check_feature(dev, DRIVER_CURSOR_HOTSPOT)) return -EOPNOTSUPP;
        if (!file->atomic || cap->value > 1) return -EINVAL;
        file->cursor_hotspot = cap->value;
        break;
    default:
        return -EINVAL;
    }

    return 0;
}

static int drm_set_client_name_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    const struct drm_set_client_name* arg = data;
    char name[sizeof(file->client_name)] = "";

    (void)dev;

    if (arg->name_len > sizeof(name) - 1) return -EINVAL;
    if (arg->name_len && copy_from_user(name, user_ptr(arg->name), arg->name_len)) return -EFAULT;
    if (strlen(name) != arg->name_len) return -EINVAL;

    // Only what can be printed
    for (cstr c = name; *c; c++) {
        if (*c <= ' ' || *c > '~') return -EINVAL;
    }

    memcpy(file->client_name, name, sizeof(name));

    return 0;
}

static const struct drm_ioctl_desc core_ioctls[] = {
    DRM_IOCTL_DEF(VERSION, drm_version_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(GET_UNIQUE, drm_getunique, 0),
    DRM_IOCTL_DEF(GET_MAGIC, drm_getmagic, 0),
    DRM_IOCTL_DEF(GET_CLIENT, drm_getclient, 0),
    DRM_IOCTL_DEF(SET_VERSION, drm_setversion, DRM_MASTER),
    DRM_IOCTL_DEF(GET_CAP, drm_getcap, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(SET_CLIENT_CAP, drm_setclientcap, 0),
    DRM_IOCTL_DEF(AUTH_MAGIC, drm_authmagic, DRM_MASTER),
    DRM_IOCTL_DEF(SET_MASTER, drm_setmaster_ioctl, 0),
    DRM_IOCTL_DEF(DROP_MASTER, drm_dropmaster_ioctl, 0),
    DRM_IOCTL_DEF(SET_CLIENT_NAME, drm_set_client_name_ioctl, DRM_RENDER_ALLOW),

    DRM_IOCTL_DEF(GEM_CLOSE, drm_gem_close_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(GEM_FLINK, drm_gem_flink_ioctl, DRM_AUTH),
    DRM_IOCTL_DEF(GEM_OPEN, drm_gem_open_ioctl, DRM_AUTH),
    DRM_IOCTL_DEF(PRIME_HANDLE_TO_FD, drm_prime_handle_to_fd_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(PRIME_FD_TO_HANDLE, drm_prime_fd_to_handle_ioctl, DRM_RENDER_ALLOW),

    DRM_IOCTL_DEF(WAIT_VBLANK, drm_wait_vblank_ioctl, 0),
    DRM_IOCTL_DEF(CRTC_GET_SEQUENCE, drm_crtc_get_sequence_ioctl, 0),
    DRM_IOCTL_DEF(CRTC_QUEUE_SEQUENCE, drm_crtc_queue_sequence_ioctl, 0),

    DRM_IOCTL_DEF(MODE_GETRESOURCES, drm_mode_getresources, 0),
    DRM_IOCTL_DEF(MODE_GETPLANERESOURCES, drm_mode_getplane_res, 0),
    DRM_IOCTL_DEF(MODE_GETCRTC, drm_mode_getcrtc, 0),
    DRM_IOCTL_DEF(MODE_SETCRTC, drm_mode_setcrtc, DRM_MASTER),
    DRM_IOCTL_DEF(MODE_GETPLANE, drm_mode_getplane, 0),
    DRM_IOCTL_DEF(MODE_SETPLANE, drm_mode_setplane, DRM_MASTER),
    DRM_IOCTL_DEF(MODE_CURSOR, drm_mode_cursor_ioctl, DRM_MASTER),
    DRM_IOCTL_DEF(MODE_CURSOR2, drm_mode_cursor2_ioctl, DRM_MASTER),
    DRM_IOCTL_DEF(MODE_GETGAMMA, drm_mode_gamma_get_ioctl, 0),
    DRM_IOCTL_DEF(MODE_SETGAMMA, drm_mode_gamma_set_ioctl, DRM_MASTER),
    DRM_IOCTL_DEF(MODE_GETENCODER, drm_mode_getencoder, 0),
    DRM_IOCTL_DEF(MODE_GETCONNECTOR, drm_mode_getconnector, 0),
    DRM_IOCTL_DEF(MODE_GETPROPERTY, drm_mode_getproperty_ioctl, 0),
    DRM_IOCTL_DEF(MODE_SETPROPERTY, drm_connector_property_set_ioctl, DRM_MASTER),
    DRM_IOCTL_DEF(MODE_GETPROPBLOB, drm_mode_getblob_ioctl, 0),
    DRM_IOCTL_DEF(MODE_GETFB, drm_mode_getfb, 0),
    DRM_IOCTL_DEF(MODE_GETFB2, drm_mode_getfb2_ioctl, 0),
    DRM_IOCTL_DEF(MODE_ADDFB, drm_mode_addfb_ioctl, 0),
    DRM_IOCTL_DEF(MODE_ADDFB2, drm_mode_addfb2_ioctl, 0),
    DRM_IOCTL_DEF(MODE_RMFB, drm_mode_rmfb_ioctl, 0),
    DRM_IOCTL_DEF(MODE_CLOSEFB, drm_mode_closefb_ioctl, 0),
    DRM_IOCTL_DEF(MODE_PAGE_FLIP, drm_mode_page_flip_ioctl, DRM_MASTER),
    DRM_IOCTL_DEF(MODE_DIRTYFB, drm_mode_dirtyfb_ioctl, DRM_MASTER),
    DRM_IOCTL_DEF(MODE_CREATE_DUMB, drm_mode_create_dumb_ioctl, 0),
    DRM_IOCTL_DEF(MODE_MAP_DUMB, drm_mode_map_dumb_ioctl, 0),
    DRM_IOCTL_DEF(MODE_DESTROY_DUMB, drm_mode_destroy_dumb_ioctl, 0),
    DRM_IOCTL_DEF(MODE_OBJ_GETPROPERTIES, drm_mode_obj_get_properties_ioctl, 0),
    DRM_IOCTL_DEF(MODE_OBJ_SETPROPERTY, drm_mode_obj_set_property_ioctl, DRM_MASTER),
    DRM_IOCTL_DEF(MODE_ATOMIC, drm_mode_atomic_ioctl, DRM_MASTER),
    DRM_IOCTL_DEF(MODE_CREATEPROPBLOB, drm_mode_createblob_ioctl, 0),
    DRM_IOCTL_DEF(MODE_DESTROYPROPBLOB, drm_mode_destroyblob_ioctl, 0),

    DRM_IOCTL_DEF(SYNCOBJ_CREATE, drm_syncobj_create_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(SYNCOBJ_DESTROY, drm_syncobj_destroy_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(SYNCOBJ_HANDLE_TO_FD, drm_syncobj_handle_to_fd_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(SYNCOBJ_FD_TO_HANDLE, drm_syncobj_fd_to_handle_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(SYNCOBJ_TRANSFER, drm_syncobj_transfer_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(SYNCOBJ_WAIT, drm_syncobj_wait_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(SYNCOBJ_TIMELINE_WAIT, drm_syncobj_timeline_wait_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(SYNCOBJ_EVENTFD, drm_syncobj_eventfd_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(SYNCOBJ_RESET, drm_syncobj_reset_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(SYNCOBJ_SIGNAL, drm_syncobj_signal_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(SYNCOBJ_TIMELINE_SIGNAL, drm_syncobj_timeline_signal_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(SYNCOBJ_QUERY, drm_syncobj_query_ioctl, DRM_RENDER_ALLOW),
};

#define CORE_IOCTLS (sizeof(core_ioctls) / sizeof(core_ioctls[0]))

static const struct drm_ioctl_desc* find_ioctl(const struct drm_device* dev, u32 number) {
    const struct drm_ioctl_desc* desc = NULL;

    if (number >= DRM_COMMAND_BASE && number < DRM_COMMAND_END) {
        if (number - DRM_COMMAND_BASE < dev->driver->num_ioctls)
            desc = &dev->driver->ioctls[number - DRM_COMMAND_BASE];
    } else if (number < CORE_IOCTLS) {
        desc = &core_ioctls[number];
    }

    return desc && desc->func ? desc : NULL;
}

static int check_permission(struct drm_file* file, u32 flags) {
    bool render = file->minor == DRM_MINOR_RENDER;

    if ((flags & DRM_ROOT_ONLY) && !capable(CAP_SYS_ADMIN)) return -EACCES;
    if ((flags & DRM_AUTH) && !render && !file->authenticated) return -EACCES;
    if ((flags & DRM_MASTER) && !drm_is_current_master(file)) return -EACCES;

    return render && !(flags & DRM_RENDER_ALLOW) ? -EACCES : 0;
}

// Screens and objects for synchronisation are only there if the driver has them
static int check_feature(const struct drm_device* dev, u32 number) {
    bool syncobj = (number >= 0xBF && number <= 0xC5) || (number >= 0xCA && number <= 0xCD) || number == 0xCF;
    bool vblank = number >= 0x3A && number <= 0x3C;

    if (syncobj) return drm_core_check_feature(dev, DRIVER_SYNCOBJ) ? 0 : -EOPNOTSUPP;
    if ((vblank || (number >= 0xA0 && number != 0xD1)) && !drm_core_check_feature(dev, DRIVER_MODESET))
        return -EOPNOTSUPP;

    return 0;
}

int drm_ioctl(struct file* filp, u64 cmd, void* arg) {
    struct drm_file* file = filp->private_data;
    struct drm_device* dev = file->dev;
    u8 stack[STACK_SIZE] __attribute__((aligned(8)));

    if (__atomic_load_n(&dev->unplugged, __ATOMIC_ACQUIRE)) return -ENODEV;
    if (DRM_IOC_TYPE(cmd) != DRM_IOCTL_BASE) return -ENOTTY;

    const struct drm_ioctl_desc* desc = find_ioctl(dev, DRM_IOC_NR(cmd));

    if (!desc) return -EINVAL;

    // The program can be older or newer than the kernel, and have a smaller or larger structure.
    // What is missing is zero.
    u32 user_size = DRM_IOC_SIZE(cmd), own_size = DRM_IOC_SIZE(desc->cmd);
    u32 direction = (u32)cmd >> 30 & desc->cmd >> 30;
    u32 in = direction & DRM_IOC_WRITE ? user_size : 0, out = direction & DRM_IOC_READ ? user_size : 0;
    u32 size = user_size > own_size ? user_size : own_size;
    u8* data = size <= sizeof(stack) ? stack : kmalloc(size);

    if (!data) return -ENOMEM;

    int result = in && copy_from_user(data, arg, in) ? -EFAULT : 0;

    if (!result) {
        memset(data + in, 0, size - in);
        result = check_permission(file, desc->flags);

        if (!result)
            result = check_feature(dev, DRM_IOC_NR(cmd));
        if (!result)
            result = desc->func(dev, data, file);
        if (out && copy_to_user(arg, data, out))
            result = -EFAULT;
    }

    if (data != stack)
        kfree(data);

    return result;
}

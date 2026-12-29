#include "internal.h"
#include <nucleus/fs/sysfs.h>

// Connectors: what is plugged in, and how it is shown in /sys

static cstr type_name(u32 type) {
    static const cstr names[] = {
        "Unknown", "VGA", "DVI-I", "DVI-D", "DVI-A", "Composite", "SVIDEO", "LVDS", "Component", "DIN", "DP",
        "HDMI-A", "HDMI-B", "TV", "eDP", "Virtual", "DSI", "DPI", "Writeback", "SPI", "USB",
    };

    return type < sizeof(names) / sizeof(names[0]) ? names[type] : names[0];
}

int drm_connector_init(struct drm_device* dev, struct drm_connector* connector, u32 type,
                       const struct drm_connector_funcs* funcs) {
    struct drm_mode_config* config = dev->mode_config;

    if (config->num_connector == DRM_MAX_PIPES) return -ENOSPC;

    connector->dev = dev;
    connector->connector_type = type;
    connector->connector_type_id = 1;
    connector->funcs = funcs;
    connector->status = connector_status_unknown;
    connector->dpms = DRM_MODE_DPMS_ON;
    INIT_LIST_HEAD(&connector->modes);
    INIT_LIST_HEAD(&connector->probed_modes);
    connector->state = kzalloc(sizeof(*connector->state));

    if (!connector->state) return -ENOMEM;

    connector->state->connector = connector;

    int error = drm_mode_object_add(dev, &connector->base, DRM_MODE_OBJECT_CONNECTOR, NULL);

    if (error) {
        kfree(connector->state);
        return error;
    }

    for (u32 i = 0; i < config->num_connector; i++) {
        if (config->connectors[i]->connector_type == type)
            connector->connector_type_id++;
    }

    snprintf(connector->name, sizeof(connector->name), "%s-%u", type_name(type), connector->connector_type_id);
    connector->index = config->num_connector;
    config->connectors[config->num_connector++] = connector;

    drm_object_attach_property(&connector->base, config->edid, 0);
    drm_object_attach_property(&connector->base, config->dpms, 0);
    drm_object_attach_property(&connector->base, config->link_status, 0);
    drm_object_attach_property(&connector->base, config->non_desktop, 0);
    drm_object_attach_property(&connector->base, config->crtc_id, 0);

    return 0;
}

void drm_connector_attach_encoder(struct drm_connector* connector, struct drm_encoder* encoder) {
    connector->possible_encoders |= 1U << encoder->index;
}

bool drm_connector_can_use_crtc(struct drm_connector* connector, struct drm_crtc* crtc) {
    struct drm_mode_config* config = connector->dev->mode_config;

    for (u32 i = 0; i < config->num_encoder; i++) {
        if ((connector->possible_encoders & 1U << i) && (config->encoders[i]->possible_crtcs & 1U << crtc->index))
            return true;
    }

    return false;
}

// Finding out what is there --------------------------------------------------------------------

static void free_list(struct list_head* list) {
    while (!list_empty(list)) {
        struct drm_display_mode* mode = list_entry(list->next, struct drm_display_mode, node);

        list_del(&mode->node);
        kfree(mode);
    }
}

void drm_connector_free_modes(struct drm_connector* connector) {
    free_list(&connector->modes);
    free_list(&connector->probed_modes);
}

// The preferred one first, and then the largest
static bool goes_before(const struct drm_mode_modeinfo* a, const struct drm_mode_modeinfo* b) {
    bool a_preferred = a->type & DRM_MODE_TYPE_PREFERRED, b_preferred = b->type & DRM_MODE_TYPE_PREFERRED;
    u32 a_size = a->hdisplay * a->vdisplay, b_size = b->hdisplay * b->vdisplay;

    if (a_preferred != b_preferred) return a_preferred;
    if (a_size != b_size) return a_size > b_size;
    if (a->vrefresh != b->vrefresh) return a->vrefresh > b->vrefresh;

    return a->clock > b->clock;
}

static bool mode_is_possible(struct drm_connector* connector, const struct drm_mode_modeinfo* mode) {
    const struct drm_mode_config* config = connector->dev->mode_config;

    if (drm_mode_validate(mode) || mode->hdisplay > config->max_width || mode->vdisplay > config->max_height)
        return false;
    if (connector->funcs->mode_valid && !connector->funcs->mode_valid(connector, mode)) return false;

    // Any CRTC will do
    for (u32 i = 0; i < config->num_crtc; i++) {
        struct drm_crtc* crtc = config->crtcs[i];

        if (drm_connector_can_use_crtc(connector, crtc) &&
            (!crtc->funcs->mode_valid || crtc->funcs->mode_valid(crtc, mode))) return true;
    }

    return false;
}

static void sort_in(struct list_head* list, struct drm_display_mode* mode) {
    struct drm_display_mode* one;
    struct list_head* place = list;

    list_for_each_entry(one, list, node) {
        // Several sources often have the same one
        if (drm_mode_equal(&one->info, &mode->info)) {
            one->info.type |= mode->info.type;
            kfree(mode);
            return;
        }

        if (place == list && goes_before(&mode->info, &one->info))
            place = &one->node;
    }

    list_add_tail(&mode->node, place);
}

bool drm_connector_probe(struct drm_connector* connector) {
    enum drm_connector_status old_status = connector->status;
    struct drm_property_blob* old_edid = drm_property_blob_get(connector->edid);
    struct drm_mode_modeinfo old_mode = { 0 }, first = { 0 };
    int count = 0;

    if (!list_empty(&connector->modes))
        old_mode = list_entry(connector->modes.next, struct drm_display_mode, node)->info;

    if (connector->force)
        connector->status = connector->force;
    else
        connector->status = connector->funcs->detect ? connector->funcs->detect(connector)
                                                     : connector_status_connected;

    drm_connector_free_modes(connector);

    if (connector->status == connector_status_disconnected)
        drm_connector_update_edid(connector, NULL, 0);
    else
        count = connector->funcs->get_modes(connector);

    if (!count && connector->status == connector_status_connected)
        drm_add_modes_noedid(connector, 1024, 768);

    while (!list_empty(&connector->probed_modes)) {
        struct drm_display_mode* mode = list_entry(connector->probed_modes.next, struct drm_display_mode, node);

        list_del(&mode->node);

        if (mode_is_possible(connector, &mode->info))
            sort_in(&connector->modes, mode);
        else
            kfree(mode);
    }

    if (!list_empty(&connector->modes))
        first = list_entry(connector->modes.next, struct drm_display_mode, node)->info;

    bool changed = old_status != connector->status || old_edid != connector->edid ||
                   !drm_mode_equal(&old_mode, &first);

    drm_property_blob_put(old_edid);

    return changed;
}

static void tell_changed(struct drm_device* dev) {
    drm_sysfs_hotplug_event(dev);
    drm_fbdev_hotplug(dev);
}

void drm_helper_hpd_irq_event(struct drm_device* dev) {
    struct drm_mode_config* config = dev->mode_config;
    bool changed = false;

    mutex_lock(&config->mutex);

    for (u32 i = 0; i < config->num_connector; i++)
        changed |= drm_connector_probe(config->connectors[i]);

    mutex_unlock(&config->mutex);

    if (changed)
        tell_changed(dev);
}

int drm_mode_getconnector(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_mode_get_connector* args = data;
    struct drm_mode_config* config = dev->mode_config;
    struct drm_connector* connector = drm_connector_find(dev, args->connector_id);
    u32 encoders = 0, modes = 0;
    int error = 0;

    if (!connector) return -ENOENT;

    // Asking the monitor takes a while, and disturbs some. Only for the one who decides.
    bool probe = !args->count_modes && drm_is_current_master(file);

    mutex_lock(&config->mutex);

    if (probe)
        drm_connector_probe(connector);

    u32 encoder_count = 0;

    for (u32 bits = connector->possible_encoders; bits; bits &= bits - 1)
        encoder_count++;

    for (u32 i = 0; !error && args->count_encoders >= encoder_count && i < config->num_encoder; i++) {
        if (!(connector->possible_encoders & 1U << i)) continue;

        error = put_user(config->encoders[i]->base.id, (u32*)user_ptr(args->encoders_ptr) + encoders++);
    }

    struct drm_display_mode* mode;

    list_for_each_entry(mode, &connector->modes, node)
        modes++;

    if (args->count_modes >= modes) {
        struct drm_mode_modeinfo* user = user_ptr(args->modes_ptr);

        list_for_each_entry(mode, &connector->modes, node) {
            if (!error && copy_to_user(user++, &mode->info, sizeof(mode->info)))
                error = -EFAULT;
        }
    }

    if (!error)
        error = drm_mode_object_get_properties(&connector->base, file, args->props_ptr, args->prop_values_ptr,
                                               &args->count_props);

    const struct drm_encoder* encoder = connector->state->best_encoder;

    args->count_encoders = encoder_count;
    args->count_modes = modes;
    args->connector_type = connector->connector_type;
    args->connector_type_id = connector->connector_type_id;
    args->connection = connector->status;
    args->mm_width = connector->width_mm;
    args->mm_height = connector->height_mm;
    args->subpixel = 0;
    args->encoder_id = encoder ? encoder->base.id : 0;
    mutex_unlock(&config->mutex);

    return error;
}

// /sys/class/drm/cardN-NAME ---------------------------------------------------------------------------

static ssize_t status_show(struct device* dev, const struct device_attribute* attr, char* buf) {
    static const cstr names[] = { "", "connected", "disconnected", "unknown" };
    struct drm_connector* connector = dev->driver_data;

    (void)attr;

    return sysfs_emit(buf, "%s\n", names[connector->status]);
}

// The user knows better: "on", "off", or "detect" again
static ssize_t status_store(struct device* dev, const struct device_attribute* attr, const char* buf, usize count) {
    struct drm_connector* connector = dev->driver_data;
    struct drm_mode_config* config = connector->dev->mode_config;
    enum drm_connector_status force;
    usize length = count && buf[count - 1] == '\n' ? count - 1 : count;

    (void)attr;

    if (length == 6 && !memcmp(buf, "detect", 6))
        force = 0;
    else if ((length == 2 && !memcmp(buf, "on", 2)) || (length == 10 && !memcmp(buf, "on-digital", 10)))
        force = connector_status_connected;
    else if (length == 3 && !memcmp(buf, "off", 3))
        force = connector_status_disconnected;
    else
        return -EINVAL;

    mutex_lock(&config->mutex);
    connector->force = force;
    bool changed = drm_connector_probe(connector);
    mutex_unlock(&config->mutex);

    if (changed)
        tell_changed(connector->dev);

    return count;
}

static ssize_t enabled_show(struct device* dev, const struct device_attribute* attr, char* buf) {
    struct drm_connector* connector = dev->driver_data;

    (void)attr;

    return sysfs_emit(buf, "%s\n", connector->state->best_encoder ? "enabled" : "disabled");
}

static ssize_t dpms_show(struct device* dev, const struct device_attribute* attr, char* buf) {
    static const cstr names[] = { "On", "Standby", "Suspend", "Off" };
    struct drm_connector* connector = dev->driver_data;

    (void)attr;

    return sysfs_emit(buf, "%s\n", names[connector->dpms]);
}

static ssize_t modes_show(struct device* dev, const struct device_attribute* attr, char* buf) {
    struct drm_connector* connector = dev->driver_data;
    struct drm_mode_config* config = connector->dev->mode_config;
    struct drm_display_mode* mode;
    int length = 0;

    (void)attr;
    mutex_lock(&config->mutex);

    list_for_each_entry(mode, &connector->modes, node)
        length += sysfs_emit_at(buf, length, "%s\n", mode->info.name);

    mutex_unlock(&config->mutex);

    return length;
}

static ssize_t connector_id_show(struct device* dev, const struct device_attribute* attr, char* buf) {
    struct drm_connector* connector = dev->driver_data;

    (void)attr;

    return sysfs_emit(buf, "%u\n", connector->base.id);
}

static ssize_t edid_read(struct file* file, struct kobject* kobj, const struct bin_attribute* attr, char* buf,
                         off_t offset, usize count) {
    struct drm_connector* connector = kobj_to_dev(kobj)->driver_data;
    struct drm_mode_config* config = connector->dev->mode_config;

    (void)file;
    (void)attr;
    mutex_lock(&config->mutex);

    usize size = connector->edid ? connector->edid->length : 0;

    if ((usize)offset >= size)
        count = 0;
    else if (count > size - offset)
        count = size - offset;
    if (count)
        memcpy(buf, connector->edid->data + offset, count);

    mutex_unlock(&config->mutex);

    return count;
}

DEVICE_ATTR_RW(status);
DEVICE_ATTR_RO(enabled);
DEVICE_ATTR_RO(dpms);
DEVICE_ATTR_RO(modes);
DEVICE_ATTR_RO(connector_id);

static const struct bin_attribute edid_attr = { .attr = { .name = "edid", .mode = 0444 }, .read = edid_read };

static const struct attribute* const connector_attrs[] = {
    &dev_attr_status.attr, &dev_attr_enabled.attr, &dev_attr_dpms.attr, &dev_attr_modes.attr,
    &dev_attr_connector_id.attr, NULL,
};
static const struct bin_attribute* const connector_bin_attrs[] = { &edid_attr, NULL };
static const struct attribute_group connector_group = { .attrs = connector_attrs, .bin_attrs = connector_bin_attrs };
static const struct attribute_group* const connector_groups[] = { &connector_group, NULL };

static void connector_device_release(struct device* dev) {
    kfree(dev);
}

int drm_connector_register_all(struct drm_device* dev) {
    struct drm_mode_config* config = dev->mode_config;
    struct device* card = dev->minors[DRM_MINOR_PRIMARY];

    for (u32 i = 0; i < config->num_connector; i++) {
        struct drm_connector* connector = config->connectors[i];
        struct device* kdev = kzalloc(sizeof(*kdev));

        if (!kdev) return -ENOMEM;

        snprintf(kdev->name, sizeof(kdev->name), "%s-%s", card->name, connector->name);
        kdev->cls = &drm_class;
        kdev->parent = card;
        kdev->groups = connector_groups;
        kdev->driver_data = connector;
        kdev->release = connector_device_release;
        device_initialize(kdev);

        int error = device_add(kdev);

        if (error) {
            put_device(kdev);
            return error;
        }

        connector->kdev = kdev;
        sysfs_create_link(&kdev->kobj, &card->kobj, "device");
    }

    return 0;
}

void drm_connector_unregister_all(struct drm_device* dev) {
    struct drm_mode_config* config = dev->mode_config;

    for (u32 i = 0; i < config->num_connector; i++) {
        struct drm_connector* connector = config->connectors[i];

        if (connector->kdev)
            device_unregister(connector->kdev);

        connector->kdev = NULL;
    }
}

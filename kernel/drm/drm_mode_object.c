#include "internal.h"

// Numbers for everything about screens, and the properties and blobs that belong to it

// Objects --------------------------------------------------------------------------------------

int drm_mode_object_add(struct drm_device* dev, struct drm_mode_object* obj, u32 type,
                        void (*free)(struct drm_mode_object*)) {
    struct drm_mode_config* config = dev->mode_config;

    obj->type = type;
    obj->free = free;
    obj->count = 1;

    mutex_lock(&config->idr_mutex);
    int id = idr_alloc(&config->objects, obj);

    if (id > 0)
        obj->id = id;

    mutex_unlock(&config->idr_mutex);

    return id < 0 ? id : 0;
}

void drm_mode_object_remove(struct drm_device* dev, struct drm_mode_object* obj) {
    struct drm_mode_config* config = dev->mode_config;

    if (!obj->id) return;

    mutex_lock(&config->idr_mutex);
    idr_remove(&config->objects, obj->id);
    mutex_unlock(&config->idr_mutex);
    obj->id = 0;
}

struct drm_mode_object* drm_mode_object_get(struct drm_mode_object* obj) {
    if (obj->free)
        __atomic_add_fetch(&obj->count, 1, __ATOMIC_RELAXED);

    return obj;
}

void drm_mode_object_put(struct drm_mode_object* obj) {
    if (obj && obj->free && !__atomic_sub_fetch(&obj->count, 1, __ATOMIC_ACQ_REL))
        obj->free(obj);
}

struct drm_mode_object* drm_mode_object_find(struct drm_device* dev, u32 id, u32 type) {
    struct drm_mode_config* config = dev->mode_config;

    mutex_lock(&config->idr_mutex);

    struct drm_mode_object* obj = idr_find(&config->objects, id);

    if (obj && type != DRM_MODE_OBJECT_ANY && obj->type != type)
        obj = NULL;

    // Without references, it is about to be removed
    if (obj && obj->free) {
        u32 count = __atomic_load_n(&obj->count, __ATOMIC_RELAXED);

        while (count && !__atomic_compare_exchange_n(&obj->count, &count, count + 1, false, __ATOMIC_ACQUIRE,
                                                     __ATOMIC_RELAXED)) { }

        if (!count)
            obj = NULL;
    }

    mutex_unlock(&config->idr_mutex);

    return obj;
}

// Properties --------------------------------------------------------------------------------------

struct drm_property* drm_property_create(struct drm_device* dev, u32 flags, cstr name) {
    struct drm_property* property = kzalloc(sizeof(*property));

    if (!property) return NULL;

    property->flags = flags;
    snprintf(property->name, sizeof(property->name), "%s", name);

    if (drm_mode_object_add(dev, &property->base, DRM_MODE_OBJECT_PROPERTY, NULL)) {
        kfree(property);
        return NULL;
    }

    list_add_tail(&property->node, &dev->mode_config->properties);

    return property;
}

struct drm_property* drm_property_create_range(struct drm_device* dev, u32 flags, cstr name, u64 min, u64 max) {
    if (!(flags & DRM_MODE_PROP_SIGNED_RANGE))
        flags |= DRM_MODE_PROP_RANGE;

    struct drm_property* property = drm_property_create(dev, flags, name);

    if (!property) return NULL;

    property->num_values = 2;
    property->values[0] = min;
    property->values[1] = max;

    return property;
}

struct drm_property* drm_property_create_enum(struct drm_device* dev, u32 flags, cstr name,
                                              const struct drm_prop_enum_list* enums, u32 count) {
    struct drm_property* property = drm_property_create(dev, flags | DRM_MODE_PROP_ENUM, name);

    if (!property) return NULL;

    property->num_values = count;
    property->enums = enums;

    return property;
}

static struct drm_property* create_object(struct drm_device* dev, cstr name, u32 type) {
    struct drm_property* property = drm_property_create(dev, DRM_MODE_PROP_OBJECT | DRM_MODE_PROP_ATOMIC, name);

    if (!property) return NULL;

    property->num_values = 1;
    property->values[0] = type;

    return property;
}

void drm_property_destroy_all(struct drm_device* dev) {
    struct list_head* list = &dev->mode_config->properties;

    while (!list_empty(list)) {
        struct drm_property* property = list_entry(list->next, struct drm_property, node);

        list_del(&property->node);
        drm_mode_object_remove(dev, &property->base);
        kfree(property);
    }
}

void drm_object_attach_property(struct drm_mode_object* obj, struct drm_property* property, u64 value) {
    if (obj->property_count == DRM_MAX_PROPERTIES) {
        pr_warn("drm: too many properties, %s is missing\n", property->name);
        return;
    }

    obj->properties[obj->property_count] = property;
    obj->values[obj->property_count++] = value;
}

struct drm_property* drm_mode_obj_find_property(struct drm_mode_object* obj, u32 id) {
    for (u32 i = 0; i < obj->property_count; i++) {
        if (obj->properties[i]->base.id == id) return obj->properties[i];
    }

    return NULL;
}

void drm_object_set_value(struct drm_mode_object* obj, struct drm_property* property, u64 value) {
    for (u32 i = 0; i < obj->property_count; i++) {
        if (obj->properties[i] == property)
            obj->values[i] = value;
    }
}

int drm_mode_create_standard_properties(struct drm_device* dev) {
    static const struct drm_prop_enum_list plane_types[] = {
        { DRM_PLANE_TYPE_OVERLAY, "Overlay" }, { DRM_PLANE_TYPE_PRIMARY, "Primary" },
        { DRM_PLANE_TYPE_CURSOR, "Cursor" },
    };
    static const struct drm_prop_enum_list dpms[] = {
        { DRM_MODE_DPMS_ON, "On" }, { DRM_MODE_DPMS_STANDBY, "Standby" },
        { DRM_MODE_DPMS_SUSPEND, "Suspend" }, { DRM_MODE_DPMS_OFF, "Off" },
    };
    static const struct drm_prop_enum_list link_status[] = {
        { DRM_MODE_LINK_STATUS_GOOD, "Good" }, { DRM_MODE_LINK_STATUS_BAD, "Bad" },
    };
    const u32 atomic = DRM_MODE_PROP_ATOMIC, fixed = DRM_MODE_PROP_IMMUTABLE, blob = DRM_MODE_PROP_BLOB;
    const u32 with_sign = DRM_MODE_PROP_SIGNED_RANGE;
    struct drm_mode_config* c = dev->mode_config;

    c->edid = drm_property_create(dev, blob | fixed, "EDID");
    c->dpms = drm_property_create_enum(dev, 0, "DPMS", dpms, 4);
    c->link_status = drm_property_create_enum(dev, 0, "link-status", link_status, 2);
    c->non_desktop = drm_property_create_range(dev, fixed, "non-desktop", 0, 1);
    c->plane_type = drm_property_create_enum(dev, fixed, "type", plane_types, 3);
    c->in_formats = drm_property_create(dev, blob | fixed, "IN_FORMATS");
    c->src_x = drm_property_create_range(dev, atomic, "SRC_X", 0, 0xFFFFFFFF);
    c->src_y = drm_property_create_range(dev, atomic, "SRC_Y", 0, 0xFFFFFFFF);
    c->src_w = drm_property_create_range(dev, atomic, "SRC_W", 0, 0xFFFFFFFF);
    c->src_h = drm_property_create_range(dev, atomic, "SRC_H", 0, 0xFFFFFFFF);
    c->crtc_x = drm_property_create_range(dev, atomic | with_sign, "CRTC_X", (u64)INT32_MIN, INT32_MAX);
    c->crtc_y = drm_property_create_range(dev, atomic | with_sign, "CRTC_Y", (u64)INT32_MIN, INT32_MAX);
    c->crtc_w = drm_property_create_range(dev, atomic, "CRTC_W", 0, INT32_MAX);
    c->crtc_h = drm_property_create_range(dev, atomic, "CRTC_H", 0, INT32_MAX);
    c->fb_id = create_object(dev, "FB_ID", DRM_MODE_OBJECT_FB);
    c->in_fence_fd = drm_property_create_range(dev, atomic | with_sign, "IN_FENCE_FD", (u64)-1, INT32_MAX);
    c->out_fence_ptr = drm_property_create_range(dev, atomic, "OUT_FENCE_PTR", 0, ~0ULL);
    c->crtc_id = create_object(dev, "CRTC_ID", DRM_MODE_OBJECT_CRTC);
    c->fb_damage_clips = drm_property_create(dev, atomic | blob, "FB_DAMAGE_CLIPS");
    c->active = drm_property_create_range(dev, atomic, "ACTIVE", 0, 1);
    c->mode_id = drm_property_create(dev, atomic | blob, "MODE_ID");
    c->gamma_lut = drm_property_create(dev, blob, "GAMMA_LUT");
    c->gamma_lut_size = drm_property_create_range(dev, fixed, "GAMMA_LUT_SIZE", 0, 0xFFFFFFFF);
    c->hotspot_x = drm_property_create_range(dev, with_sign, "HOTSPOT_X", (u64)INT32_MIN, INT32_MAX);
    c->hotspot_y = drm_property_create_range(dev, with_sign, "HOTSPOT_Y", (u64)INT32_MIN, INT32_MAX);

    // They are next to each other
    for (struct drm_property** p = &c->plane_type; p <= &c->non_desktop; p++) {
        if (!*p) return -ENOMEM;
    }

    return 0;
}

bool drm_property_change_valid_get(struct drm_device* dev, struct drm_property* property, u64 value,
                                   struct drm_mode_object** ref) {
    *ref = NULL;

    if (property->flags & (DRM_MODE_PROP_IMMUTABLE | DRM_MODE_PROP_PENDING)) return false;

    if (property->flags & DRM_MODE_PROP_RANGE)
        return value >= property->values[0] && value <= property->values[1];

    if ((property->flags & 0xFFC0) == DRM_MODE_PROP_SIGNED_RANGE)
        return (i64)value >= (i64)property->values[0] && (i64)value <= (i64)property->values[1];

    if (property->flags & DRM_MODE_PROP_ENUM) {
        for (u32 i = 0; i < property->num_values; i++) {
            if (property->enums[i].value == value) return true;
        }

        return false;
    }

    if (!value) return true;
    if (value > 0xFFFFFFFF) return false;

    *ref = drm_mode_object_find(dev, value, property->flags & DRM_MODE_PROP_BLOB ? DRM_MODE_OBJECT_BLOB
                                                                                : (u32)property->values[0]);

    return *ref;
}

int drm_mode_getproperty_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_mode_get_property* args = data;
    struct drm_mode_object* obj = drm_mode_object_find(dev, args->prop_id, DRM_MODE_OBJECT_PROPERTY);

    (void)file;

    if (!obj) return -ENOENT;

    const struct drm_property* property = container_of(obj, struct drm_property, base);
    bool is_enum = property->flags & DRM_MODE_PROP_ENUM;
    bool give_values = args->count_values >= property->num_values;
    bool give_enums = is_enum && args->count_enum_blobs >= property->num_values;

    memcpy(args->name, property->name, sizeof(args->name));
    args->flags = property->flags;

    for (u32 i = 0; i < property->num_values; i++) {
        struct drm_mode_property_enum entry = { 0 };

        entry.value = is_enum ? property->enums[i].value : property->values[i];

        if (give_values && put_user(entry.value, (u64*)user_ptr(args->values_ptr) + i)) return -EFAULT;
        if (!give_enums) continue;

        snprintf(entry.name, sizeof(entry.name), "%s", property->enums[i].name);

        if (copy_to_user((struct drm_mode_property_enum*)user_ptr(args->enum_blob_ptr) + i, &entry, sizeof(entry)))
            return -EFAULT;
    }

    args->count_values = property->num_values;

    if (is_enum || property->flags & DRM_MODE_PROP_BLOB)
        args->count_enum_blobs = is_enum ? property->num_values : 0;

    return 0;
}

int drm_mode_object_get_properties(struct drm_mode_object* obj, struct drm_file* file, u64 ids, u64 values,
                                   u32* count) {
    u32 room = *count, total = 0;

    for (u32 i = 0; i < obj->property_count; i++) {
        struct drm_property* property = obj->properties[i];
        u64 value;

        if ((property->flags & DRM_MODE_PROP_ATOMIC) && !file->atomic) continue;

        if (total < room) {
            drm_atomic_get_property(obj, property, &value);

            if (put_user(property->base.id, (u32*)user_ptr(ids) + total) ||
                put_user(value, (u64*)user_ptr(values) + total)) return -EFAULT;
        }

        total++;
    }

    *count = total;

    return 0;
}

int drm_mode_obj_get_properties_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_mode_obj_get_properties* args = data;
    struct drm_mode_object* obj = drm_mode_object_find(dev, args->obj_id, args->obj_type);

    if (!obj) return -ENOENT;

    mutex_lock(&dev->mode_config->mutex);
    int error = -EINVAL;

    if (obj->property_count)
        error = drm_mode_object_get_properties(obj, file, args->props_ptr, args->prop_values_ptr, &args->count_props);

    mutex_unlock(&dev->mode_config->mutex);
    drm_mode_object_put(obj);

    return error;
}

static int set_property(struct drm_device* dev, struct drm_file* file, struct drm_mode_object* obj,
                        struct drm_property* property, u64 value) {
    struct drm_mode_config* config = dev->mode_config;

    if (property == config->dpms) {
        mutex_lock(&config->mutex);
        return drm_connector_set_dpms(obj_to_connector(obj), value);
    }

    struct drm_atomic_state* state = drm_atomic_state_alloc(dev);

    if (!state) return -ENOMEM;

    mutex_lock(&config->mutex);

    int error = drm_atomic_set_property(state, file, obj, property, value);

    if (error)
        mutex_unlock(&config->mutex);
    else
        error = drm_atomic_commit(state, false);

    drm_atomic_state_put(state);

    return error;
}

int drm_mode_obj_set_property_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    const struct drm_mode_obj_set_property* args = data;
    struct drm_mode_object* obj = drm_mode_object_find(dev, args->obj_id, args->obj_type);
    struct drm_mode_object* ref = NULL;

    if (!obj) return -ENOENT;

    struct drm_property* property = drm_mode_obj_find_property(obj, args->prop_id);
    int error = -EINVAL;

    // Everything but "on" is off for this one, as on Linux
    bool any = property && property == dev->mode_config->dpms;

    if (any || (property && drm_property_change_valid_get(dev, property, args->value, &ref)))
        error = set_property(dev, file, obj, property, args->value);

    drm_mode_object_put(ref);
    drm_mode_object_put(obj);

    return error;
}

int drm_connector_property_set_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    const struct drm_mode_connector_set_property* args = data;
    struct drm_mode_obj_set_property set = {
        .value = args->value, .prop_id = args->prop_id, .obj_id = args->connector_id,
        .obj_type = DRM_MODE_OBJECT_CONNECTOR,
    };

    return drm_mode_obj_set_property_ioctl(dev, &set, file);
}

// Blobs: pieces of data as the value of a property ------------------------------------------------------

#define MAX_BLOB (1U << 20)

static void free_blob(struct drm_mode_object* obj) {
    struct drm_property_blob* blob = obj_to_blob(obj);

    drm_mode_object_remove(blob->dev, obj);
    kvfree(blob);
}

struct drm_property_blob* drm_property_create_blob(struct drm_device* dev, usize length, const void* data) {
    if (!length || length > MAX_BLOB) return ERR_PTR(-EINVAL);

    struct drm_property_blob* blob = kvzalloc(sizeof(*blob) + length);

    if (!blob) return ERR_PTR(-ENOMEM);

    blob->dev = dev;
    blob->length = length;
    INIT_LIST_HEAD(&blob->file_node);

    if (data)
        memcpy(blob->data, data, length);

    int error = drm_mode_object_add(dev, &blob->base, DRM_MODE_OBJECT_BLOB, free_blob);

    if (error) {
        kvfree(blob);
        return ERR_PTR(error);
    }

    return blob;
}

struct drm_property_blob* drm_property_blob_get(struct drm_property_blob* blob) {
    if (blob)
        drm_mode_object_get(&blob->base);

    return blob;
}

void drm_property_blob_put(struct drm_property_blob* blob) {
    if (blob)
        drm_mode_object_put(&blob->base);
}

struct drm_property_blob* drm_property_lookup_blob(struct drm_device* dev, u32 id) {
    struct drm_mode_object* obj = drm_mode_object_find(dev, id, DRM_MODE_OBJECT_BLOB);

    return obj ? obj_to_blob(obj) : NULL;
}

int drm_mode_getblob_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_mode_get_blob* args = data;
    struct drm_property_blob* blob = drm_property_lookup_blob(dev, args->blob_id);
    int error = 0;

    (void)file;

    if (!blob) return -ENOENT;

    if (args->length == blob->length && copy_to_user(user_ptr(args->data), blob->data, blob->length))
        error = -EFAULT;

    args->length = blob->length;
    drm_property_blob_put(blob);

    return error;
}

int drm_mode_createblob_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_mode_create_blob* args = data;
    struct drm_property_blob* blob = drm_property_create_blob(dev, args->length, NULL);

    if (IS_ERR(blob)) return PTR_ERR(blob);

    if (copy_from_user(blob->data, user_ptr(args->data), args->length)) {
        drm_property_blob_put(blob);
        return -EFAULT;
    }

    mutex_lock(&dev->mode_config->fb_lock);
    list_add_tail(&blob->file_node, &file->blobs);
    args->blob_id = blob->base.id;
    mutex_unlock(&dev->mode_config->fb_lock);

    return 0;
}

int drm_mode_destroyblob_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    const struct drm_mode_destroy_blob* args = data;
    struct drm_property_blob* blob = drm_property_lookup_blob(dev, args->blob_id);
    struct drm_property_blob* one;
    bool found = false;

    if (!blob) return -ENOENT;

    mutex_lock(&dev->mode_config->fb_lock);

    list_for_each_entry(one, &file->blobs, file_node)
        found |= one == blob;

    if (found)
        list_del(&blob->file_node);

    mutex_unlock(&dev->mode_config->fb_lock);

    if (found)
        drm_property_blob_put(blob);

    drm_property_blob_put(blob);

    return found ? 0 : -EPERM;
}

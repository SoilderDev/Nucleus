#ifndef _KOBJECT_H
#define _KOBJECT_H

#include <nucleus/fs/sysfs.h>

struct sysfs_node;

struct kobj_type {
    void (*release)(struct kobject* kobj);          // the last reference is gone
    const struct sysfs_ops* sysfs_ops;
};

// An object with a name, a parent and a number of references. Usually a part of
// something larger, such as struct device. Each one is a directory in /sys.
struct kobject {
    char* name;
    struct kobject* parent;
    const struct kobj_type* ktype;
    struct sysfs_node* sd;
    u32 count;
};

void kobject_init(struct kobject* kobj, const struct kobj_type* ktype);     // with one reference
int kobject_add(struct kobject* kobj, struct kobject* parent, cstr fmt, ...);
int kobject_rename(struct kobject* kobj, cstr name);
void kobject_del(struct kobject* kobj);
struct kobject* kobject_get(struct kobject* kobj);
void kobject_put(struct kobject* kobj);

// A directory without anything behind it. Its attributes are of this type:
struct kobj_attribute {
    struct attribute attr;
    ssize_t (*show)(struct kobject* kobj, const struct kobj_attribute* attr, char* buf);
    ssize_t (*store)(struct kobject* kobj, const struct kobj_attribute* attr, const char* buf, usize count);
};

struct kobject* kobject_create_and_add(cstr name, struct kobject* parent);
extern const struct sysfs_ops kobj_sysfs_ops;       // for own types with such attributes

// Writes the path below /sys, and returns its length or an error
int kobject_get_path(struct kobject* kobj, char* buf, usize size);

// /sys/devices, /sys/kernel, /sys/fs and /sys/firmware
extern struct kobject* devices_kobj;
extern struct kobject* kernel_kobj;
extern struct kobject* fs_kobj;
extern struct kobject* firmware_kobj;

int kobject_core_init(void);

#endif // _KOBJECT_H

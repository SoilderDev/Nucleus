#ifndef _SYSFS_H
#define _SYSFS_H

#include <nucleus/fs/vfs.h>

// Files in /sys. A directory stands for an object (struct kobject), and a file for
// one of its attributes: a single value as text. The functions that make files
// also exist without CONFIG_SYSFS, and then do nothing.

struct kobject;
struct sysfs_node;

struct attribute {
    cstr name;
    mode_t mode;
};

// A file with any contents, that is read in pieces
struct bin_attribute {
    struct attribute attr;
    usize size;
    ssize_t (*read)(struct file* file, struct kobject* kobj, const struct bin_attribute* attr, char* buf,
                    off_t offset, usize count);
    ssize_t (*write)(struct file* file, struct kobject* kobj, const struct bin_attribute* attr, char* buf,
                     off_t offset, usize count);
};

struct attribute_group {
    cstr name;                      // of a directory for them, or NULL
    // The mode of a file, or 0 to leave it out. Optional.
    mode_t (*is_visible)(struct kobject* kobj, const struct attribute* attr, int index);
    const struct attribute* const* attrs;               // up to NULL, like the next one
    const struct bin_attribute* const* bin_attrs;
};

// How the attributes of a kind of object are read and written. show() fills a page
// and returns the length. store() gets text with a zero byte at the end, and
// returns how much of it was used.
//
// Removing a file waits until nobody is in these functions any more. So they must
// not take a lock that is held while the object is removed.
struct sysfs_ops {
    ssize_t (*show)(struct kobject* kobj, const struct attribute* attr, char* buf);
    ssize_t (*store)(struct kobject* kobj, const struct attribute* attr, const char* buf, usize count);
};

#define __ATTR(_name, _mode, _show, _store) \
    { .attr = { .name = #_name, .mode = _mode }, .show = _show, .store = _store }
#define __ATTR_RO(_name) __ATTR(_name, 0444, _name##_show, NULL)
#define __ATTR_RW(_name) __ATTR(_name, 0644, _name##_show, _name##_store)
#define __ATTR_WO(_name) __ATTR(_name, 0200, NULL, _name##_store)

// Makes name_groups from a list name_attrs
#define ATTRIBUTE_GROUPS(_name)                                             \
    static const struct attribute_group _name##_group = { .attrs = _name##_attrs }; \
    static const struct attribute_group* const _name##_groups[] = { &_name##_group, NULL }

// Writes to the page of a show() function
int sysfs_emit(char* buf, cstr fmt, ...);
int sysfs_emit_at(char* buf, int at, cstr fmt, ...);

#ifdef CONFIG_SYSFS

int sysfs_create_dir(struct kobject* kobj);
int sysfs_rename_dir(struct kobject* kobj, cstr name);
void sysfs_remove_dir(struct kobject* kobj);        // with everything in it
int sysfs_create_file(struct kobject* kobj, const struct attribute* attr);
void sysfs_remove_file(struct kobject* kobj, const struct attribute* attr);
int sysfs_create_bin_file(struct kobject* kobj, const struct bin_attribute* attr);
void sysfs_remove_bin_file(struct kobject* kobj, const struct bin_attribute* attr);
int sysfs_create_group(struct kobject* kobj, const struct attribute_group* group);
void sysfs_remove_group(struct kobject* kobj, const struct attribute_group* group);
int sysfs_create_groups(struct kobject* kobj, const struct attribute_group* const* groups);
int sysfs_create_link(struct kobject* kobj, struct kobject* target, cstr name);
void sysfs_remove_link(struct kobject* kobj, cstr name);

// The value has changed: wakes those who wait for that with poll()
void sysfs_notify(struct kobject* kobj, cstr dir, cstr attr);

// For attributes that remove their own object when they are written to. Removing waits for
// calls of store() that are running, but not for one between these two. The object needs a
// reference meanwhile.
struct sysfs_node* sysfs_break_active_protection(struct kobject* kobj, const struct attribute* attr);
void sysfs_unbreak_active_protection(struct sysfs_node* node);

#else

static inline struct sysfs_node* sysfs_break_active_protection(struct kobject* kobj, const struct attribute* attr) {
    (void)kobj;
    (void)attr;
    return NULL;
}

static inline void sysfs_unbreak_active_protection(struct sysfs_node* node) {
    (void)node;
}

static inline int sysfs_rename_dir(struct kobject* kobj, cstr name) {
    (void)kobj;
    (void)name;
    return 0;
}

static inline int sysfs_create_dir(struct kobject* kobj) {
    (void)kobj;
    return 0;
}

static inline void sysfs_remove_dir(struct kobject* kobj) {
    (void)kobj;
}

static inline int sysfs_create_file(struct kobject* kobj, const struct attribute* attr) {
    (void)kobj;
    (void)attr;
    return 0;
}

static inline void sysfs_remove_file(struct kobject* kobj, const struct attribute* attr) {
    (void)kobj;
    (void)attr;
}

static inline int sysfs_create_bin_file(struct kobject* kobj, const struct bin_attribute* attr) {
    (void)kobj;
    (void)attr;
    return 0;
}

static inline void sysfs_remove_bin_file(struct kobject* kobj, const struct bin_attribute* attr) {
    (void)kobj;
    (void)attr;
}

static inline int sysfs_create_group(struct kobject* kobj, const struct attribute_group* group) {
    (void)kobj;
    (void)group;
    return 0;
}

static inline void sysfs_remove_group(struct kobject* kobj, const struct attribute_group* group) {
    (void)kobj;
    (void)group;
}

static inline int sysfs_create_groups(struct kobject* kobj, const struct attribute_group* const* groups) {
    (void)kobj;
    (void)groups;
    return 0;
}

static inline int sysfs_create_link(struct kobject* kobj, struct kobject* target, cstr name) {
    (void)kobj;
    (void)target;
    (void)name;
    return 0;
}

static inline void sysfs_remove_link(struct kobject* kobj, cstr name) {
    (void)kobj;
    (void)name;
}

static inline void sysfs_notify(struct kobject* kobj, cstr dir, cstr attr) {
    (void)kobj;
    (void)dir;
    (void)attr;
}

#endif

#endif // _SYSFS_H

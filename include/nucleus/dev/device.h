#ifndef _DEVICE_H
#define _DEVICE_H

#include <nucleus/dev/kobject.h>
#include <nucleus/fs/vfs.h>

#define DEVICE_NAME_MAX 64

#define MEM_MAJOR    1
#define TTYAUX_MAJOR 5
#define MISC_MAJOR   10
#define BLKEXT_MAJOR 259

struct device;
struct device_driver;
struct glue_dir;

// An attribute of a device in /sys. DEVICE_ATTR_RO(size) makes dev_attr_size, which
// calls size_show().
struct device_attribute {
    struct attribute attr;
    ssize_t (*show)(struct device* dev, const struct device_attribute* attr, char* buf);
    ssize_t (*store)(struct device* dev, const struct device_attribute* attr, const char* buf, usize count);
};

#define DEVICE_ATTR(_name, _mode, _show, _store) \
    static const struct device_attribute dev_attr_##_name = __ATTR(_name, _mode, _show, _store)
#define DEVICE_ATTR_RO(_name) static const struct device_attribute dev_attr_##_name = __ATTR_RO(_name)
#define DEVICE_ATTR_RW(_name) static const struct device_attribute dev_attr_##_name = __ATTR_RW(_name)
#define DEVICE_ATTR_WO(_name) static const struct device_attribute dev_attr_##_name = __ATTR_WO(_name)

struct bus_type {
    cstr name;
    bool (*match)(struct device* dev, struct device_driver* drv);
    const struct attribute_group* const* dev_groups;    // files of its devices
    usize (*uevent)(struct device* dev, char* buf, usize size);     // like that of a class
    void (*shutdown)(struct device* dev);   // instead of the one of the driver
    struct list_head devices;
    struct list_head drivers;
    struct kobject* dir;            // /sys/bus/NAME
    struct kobject* devices_dir;
    struct kobject* drivers_dir;
};

struct device_driver {
    cstr name;
    struct bus_type* bus;
    int (*probe)(struct device* dev);
    void (*remove)(struct device* dev);
    void (*shutdown)(struct device* dev);   // the power goes off or the system restarts
    struct list_head node;
    struct kobject* dir;            // /sys/bus/BUS/drivers/NAME
};

struct device_class {
    cstr name;
    mode_t mode;
    // Adds lines to the messages about its devices, each with a zero byte at the
    // end. Returns their total length.
    usize (*uevent)(struct device* dev, char* buf, usize size);
    const struct attribute_group* const* dev_groups;    // files of its devices
    struct kobject* dir;            // /sys/class/NAME, made for the first device
};

struct device {
    struct kobject kobj;
    char name[DEVICE_NAME_MAX];     // also the path in /dev, if there is no other
    cstr devnode;                   // another path in /dev
    cstr match_name;
    struct device* parent;
    struct bus_type* bus;
    struct device_class* cls;
    struct device_driver* driver;
    struct device_driver* tried;
    mutex_t lock;                   // held while a driver is bound or unbound
    bool gone;                      // no driver gets it any more
    bool shut_down;
    dev_t devt;
    mode_t mode;
    bool is_block;
    void* platform_data;
    void* driver_data;
    void (*release)(struct device* dev);
    const struct attribute_group* const* groups;        // files of this one only
    struct glue_dir* glue;
    struct list_head bus_node;
    struct list_head all_node;
};

extern struct bus_type platform_bus;

int device_init(void);

int bus_register(struct bus_type* bus);
int driver_register(struct device_driver* drv);
void driver_unregister(struct device_driver* drv);

// For drivers that need several devices: the first one is found with probe(), which
// takes the others with device_claim(). Their probe() is not called, but remove() is.
int device_claim(struct device* dev, struct device_driver* drv);
void device_release_driver(struct device* dev, struct device_driver* drv);
void device_attach(struct device* dev);         // looks for a driver once more

enum system_state { SYSTEM_RUNNING, SYSTEM_HALT, SYSTEM_RESTART, SYSTEM_POWER_OFF };

extern enum system_state system_state;

// Finishes all writes and stops the devices, before the system goes into this state. There
// is no way back: a second caller waits forever.
void device_shutdown(enum system_state state);

// The first device on a bus for which the function returns something else than 0, with
// a reference, or NULL
struct device* bus_find_device(struct bus_type* bus, int (*match)(struct device* dev, void* arg), void* arg);

// Fill in a device that is all zeros. device_register() is the same as
// device_initialize(), which gives it one reference, and device_add(). If it fails,
// drop the reference with put_device().
void device_initialize(struct device* dev);
int device_add(struct device* dev);
int device_register(struct device* dev);
void device_unregister(struct device* dev);
int device_rename(struct device* dev, cstr name);       // only for those without a file in /dev
struct device* get_device(struct device* dev);
void put_device(struct device* dev);

struct device* device_create(struct device_class* cls, struct device* parent, dev_t devt,
                             void* driver_data, cstr fmt, ...);
void device_destroy(dev_t devt);

static inline struct device* kobj_to_dev(struct kobject* kobj) {
    return container_of(kobj, struct device, kobj);
}

static inline int device_create_file(struct device* dev, const struct device_attribute* attr) {
    return sysfs_create_file(&dev->kobj, &attr->attr);
}

// What describes a device in messages and in its file "uevent": lines like
// "MAJOR=8", each with a zero byte at the end. Returns their total length.
usize device_uevent_env(struct device* dev, char* buf, usize size);
// Adds one such line
usize uevent_add(char* buf, usize pos, usize size, cstr fmt, ...);

// The classes that are used in several places
extern struct device_class mem_class;

static inline void* dev_get_drvdata(struct device* dev) {
    return dev->driver_data;
}

static inline void dev_set_drvdata(struct device* dev, void* data) {
    dev->driver_data = data;
}

struct cdev {
    cstr name;                  // for /proc/devices
    dev_t devt;
    u32 count;
    const struct file_operations* fops;
    void* private_data;
    struct list_head node;
};

extern const struct file_operations def_chr_fops;
extern const struct file_operations def_blk_fops;

int cdev_add(struct cdev* cdev);
void cdev_del(struct cdev* cdev);
int register_chrdev(u32 major, cstr name, const struct file_operations* fops, void* private_data);
void unregister_chrdev(u32 major);
int chrdev_init(void);
void char_devices_show(struct seq_file* m);

// Whether mapping it means anonymous memory
bool is_dev_zero(struct file* file);

struct miscdevice {
    u32 minor;
    cstr name;
    mode_t mode;
    const struct file_operations* fops;
    void* private_data;
    struct cdev cdev;
    struct device* device;
};

int misc_register(struct miscdevice* misc);
void misc_deregister(struct miscdevice* misc);
void misc_show(struct seq_file* m);

#endif // _DEVICE_H

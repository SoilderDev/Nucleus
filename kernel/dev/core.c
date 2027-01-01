#include <nucleus/kernel.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/mem/slab.h>
#include <nucleus/block/blkdev.h>
#include <nucleus/dev/device.h>
#include <nucleus/net/netlink.h>

static mutex_t device_lock = MUTEX_INIT;
static LIST_HEAD(all_devices);

static struct kobject* class_kobj;
static struct kobject* bus_kobj;
static struct kobject* block_kobj;          // all disks, for old programs
static struct kobject* dev_block_kobj;      // by number
static struct kobject* dev_char_kobj;
static struct kobject* virtual_kobj;        // devices without hardware
static struct kobject* platform_kobj;

// Below their parent, devices are sorted by class: PARENT/block/sda. These
// directories exist as long as there is something in them.
struct glue_dir {
    struct kobject* kobj;
    struct kobject* parent;
    struct device_class* cls;
    u32 users;
    struct list_head node;
};

static mutex_t dirs_lock = MUTEX_INIT;      // glue_dirs and the directories of classes
static LIST_HEAD(glue_dirs);

static bool platform_match(struct device* dev, struct device_driver* drv) {
    return !strcmp(dev->match_name ? dev->match_name : dev->name, drv->name);
}

struct bus_type platform_bus = { .name = "platform", .match = platform_match };

int bus_register(struct bus_type* bus) {
    if (!bus || !bus->name || !bus->match) return -EINVAL;

    INIT_LIST_HEAD(&bus->devices);
    INIT_LIST_HEAD(&bus->drivers);
    bus->dir = kobject_create_and_add(bus->name, bus_kobj);

    if (!bus->dir) return -ENOMEM;

    bus->devices_dir = kobject_create_and_add("devices", bus->dir);
    bus->drivers_dir = kobject_create_and_add("drivers", bus->dir);

    return bus->devices_dir && bus->drivers_dir ? 0 : -ENOMEM;
}

// Attributes ------------------------------------------------------------------------

static ssize_t dev_attr_show(struct kobject* kobj, const struct attribute* attr, char* buf) {
    const struct device_attribute* da = container_of(attr, struct device_attribute, attr);

    return da->show ? da->show(kobj_to_dev(kobj), da, buf) : -EIO;
}

static ssize_t dev_attr_store(struct kobject* kobj, const struct attribute* attr, const char* buf, usize count) {
    const struct device_attribute* da = container_of(attr, struct device_attribute, attr);

    return da->store ? da->store(kobj_to_dev(kobj), da, buf, count) : -EIO;
}

static const struct sysfs_ops dev_sysfs_ops = { .show = dev_attr_show, .store = dev_attr_store };

usize uevent_add(char* buf, usize pos, usize size, cstr fmt, ...) {
    if (pos + 1 >= size) return pos;

    va_list args;

    va_start(args, fmt);
    usize length = kvprintf(buf + pos, size - pos, fmt, args);
    va_end(args);

    return pos + length + 1 < size ? pos + length + 1 : size;
}

static cstr node_name(struct device* dev) {
    return dev->devnode ? dev->devnode : dev->name;
}

usize device_uevent_env(struct device* dev, char* buf, usize size) {
    usize pos = 0;

    if (dev->devt) {
        pos = uevent_add(buf, pos, size, "MAJOR=%u", MAJOR(dev->devt));
        pos = uevent_add(buf, pos, size, "MINOR=%u", MINOR(dev->devt));
        pos = uevent_add(buf, pos, size, "DEVNAME=%s", node_name(dev));
    }

    struct device_driver* driver = __atomic_load_n(&dev->driver, __ATOMIC_ACQUIRE);

    if (driver)
        pos = uevent_add(buf, pos, size, "DRIVER=%s", driver->name);

    if (dev->bus && dev->bus->uevent)
        pos += dev->bus->uevent(dev, buf + pos, size - pos);

    if (dev->cls && dev->cls->uevent)
        pos += dev->cls->uevent(dev, buf + pos, size - pos);

    return pos;
}

static ssize_t uevent_show(struct device* dev, const struct device_attribute* attr, char* buf) {
    usize length = device_uevent_env(dev, buf, PAGE_SIZE - 1);

    (void)attr;

    for (usize i = 0; i < length; i++) {
        if (!buf[i])
            buf[i] = '\n';
    }

    return length;
}

// Sends the message once more, for programs that were not there the first time
static ssize_t uevent_store(struct device* dev, const struct device_attribute* attr, const char* buf, usize count) {
    (void)attr;

#ifdef CONFIG_NETLINK
    int error = kobject_synth_uevent(dev, buf);
#else
    int error = 0;
    (void)dev;
    (void)buf;
#endif

    return error ? error : (ssize_t)count;
}

static ssize_t dev_show(struct device* dev, const struct device_attribute* attr, char* buf) {
    (void)attr;

    return sysfs_emit(buf, "%u:%u\n", MAJOR(dev->devt), MINOR(dev->devt));
}

DEVICE_ATTR_RW(uevent);
DEVICE_ATTR_RO(dev);

// References ------------------------------------------------------------------------

struct device* get_device(struct device* dev) {
    kobject_get(&dev->kobj);
    return dev;
}

void put_device(struct device* dev) {
    if (dev)
        kobject_put(&dev->kobj);
}

static void device_release(struct kobject* kobj) {
    struct device* dev = kobj_to_dev(kobj);
    struct device* parent = dev->parent;

    if (dev->release)
        dev->release(dev);

    put_device(parent);
}

static const struct kobj_type device_ktype = { .release = device_release, .sysfs_ops = &dev_sysfs_ops };

void device_initialize(struct device* dev) {
    kobject_init(&dev->kobj, &device_ktype);
    INIT_LIST_HEAD(&dev->bus_node);
    INIT_LIST_HEAD(&dev->all_node);
}

// Drivers ---------------------------------------------------------------------------

static void link_driver(struct device* dev, struct device_driver* drv) {
    sysfs_create_link(&dev->kobj, drv->dir, "driver");
    sysfs_create_link(drv->dir, &dev->kobj, dev->kobj.name);
}

static void unlink_driver(struct device* dev, struct device_driver* drv) {
    sysfs_remove_link(&dev->kobj, "driver");
    sysfs_remove_link(drv->dir, dev->kobj.name);
}

static void set_driver(struct device* dev, struct device_driver* drv) {
    mutex_lock(&device_lock);
    __atomic_store_n(&dev->driver, drv, __ATOMIC_RELEASE);
    mutex_unlock(&device_lock);
}

// The caller has set dev->driver, so that nobody else tries the same device
static void probe_device(struct device* dev, struct device_driver* drv) {
    mutex_lock(&dev->lock);

    // It may have been removed in the meantime
    int result = dev->gone || dev->driver != drv ? -ENODEV : drv->probe ? drv->probe(dev) : 0;

    if (!result)
        link_driver(dev, drv);
    else if (dev->driver == drv)
        set_driver(dev, NULL);

    mutex_unlock(&dev->lock);

    if (!result)
        pr_info("dev: %s: uses the driver %s\n", dev->name, drv->name);

    // -ENODEV: the driver does not want this one after all
    if (result < 0 && result != -ENODEV)
        pr_warn("dev: %s: probe by %s failed (%d)\n", dev->name, drv->name, result);
}

int device_claim(struct device* dev, struct device_driver* drv) {
    mutex_lock(&dev->lock);
    mutex_lock(&device_lock);

    int result = dev->gone ? -ENODEV : dev->driver ? -EBUSY : 0;

    if (!result)
        __atomic_store_n(&dev->driver, drv, __ATOMIC_RELEASE);

    mutex_unlock(&device_lock);

    // If it is not there yet, device_add() does that
    if (!result && !list_empty(&dev->all_node))
        link_driver(dev, drv);

    mutex_unlock(&dev->lock);

    return result;
}

static void release_driver_locked(struct device* dev, struct device_driver* drv) {
    if (!drv || dev->driver != drv) return;

    unlink_driver(dev, drv);

    if (drv->remove)
        drv->remove(dev);

    set_driver(dev, NULL);
}

void device_release_driver(struct device* dev, struct device_driver* drv) {
    mutex_lock(&dev->lock);
    release_driver_locked(dev, drv);
    mutex_unlock(&dev->lock);
}

int driver_register(struct device_driver* drv) {
    if (!drv || !drv->name || !drv->bus) return -EINVAL;

    drv->dir = kobject_create_and_add(drv->name, drv->bus->drivers_dir);

    if (!drv->dir) return -ENOMEM;

    mutex_lock(&device_lock);
    list_add_tail(&drv->node, &drv->bus->drivers);
    mutex_unlock(&device_lock);

    for (;;) {
        struct device* found = NULL;
        struct device* dev;

        mutex_lock(&device_lock);

        list_for_each_entry(dev, &drv->bus->devices, bus_node) {
            if (!dev->driver && dev->tried != drv && drv->bus->match(dev, drv)) {
                dev->driver = drv;
                dev->tried = drv;
                found = get_device(dev);
                break;
            }
        }

        mutex_unlock(&device_lock);

        if (!found) return 0;

        probe_device(found, drv);
        put_device(found);
    }
}

void driver_unregister(struct device_driver* drv) {
    if (!drv || !drv->bus) return;

    mutex_lock(&device_lock);
    list_del(&drv->node);
    mutex_unlock(&device_lock);

    for (;;) {
        struct device* found = NULL;
        struct device* dev;

        mutex_lock(&device_lock);

        list_for_each_entry(dev, &drv->bus->devices, bus_node) {
            if (dev->tried == drv)
                dev->tried = NULL;

            if (dev->driver == drv) {
                found = get_device(dev);
                break;
            }
        }

        mutex_unlock(&device_lock);

        if (!found) break;

        device_release_driver(found, drv);
        put_device(found);
    }

    kobject_del(drv->dir);
    kobject_put(drv->dir);
    drv->dir = NULL;
}

void device_attach(struct device* dev) {
    for (usize index = 0;; index++) {
        struct device_driver* found = NULL;
        struct device_driver* drv;
        usize current = 0;

        mutex_lock(&device_lock);

        list_for_each_entry(drv, &dev->bus->drivers, node) {
            if (current++ == index) {
                found = drv;
                break;
            }
        }

        bool claim = found && !dev->driver && dev->bus->match(dev, found);

        if (claim)
            dev->driver = found;

        mutex_unlock(&device_lock);

        if (!found) return;

        if (claim)
            probe_device(dev, found);
    }
}

struct device* bus_find_device(struct bus_type* bus, int (*match)(struct device* dev, void* arg), void* arg) {
    struct device* found = NULL;
    struct device* dev;

    mutex_lock(&device_lock);

    list_for_each_entry(dev, &bus->devices, bus_node) {
        if (match(dev, arg)) {
            found = get_device(dev);
            break;
        }
    }

    mutex_unlock(&device_lock);

    return found;
}

// The place in /sys -------------------------------------------------------------------

static struct glue_dir* get_glue_dir(struct kobject* parent, struct device_class* cls) {
    struct glue_dir* glue;

    mutex_lock(&dirs_lock);

    list_for_each_entry(glue, &glue_dirs, node) {
        if (glue->parent == parent && glue->cls == cls) {
            glue->users++;
            mutex_unlock(&dirs_lock);
            return glue;
        }
    }

    glue = kmalloc(sizeof(*glue));

    if (glue) {
        *glue = (struct glue_dir) { .parent = parent, .cls = cls, .users = 1 };
        glue->kobj = kobject_create_and_add(cls->name, parent);

        if (glue->kobj) {
            list_add_tail(&glue->node, &glue_dirs);
        } else {
            kfree(glue);
            glue = NULL;
        }
    }

    mutex_unlock(&dirs_lock);

    return glue;
}

static void put_glue_dir(struct glue_dir* glue) {
    if (!glue) return;

    mutex_lock(&dirs_lock);

    if (!--glue->users) {
        list_del(&glue->node);
        kobject_del(glue->kobj);
        kobject_put(glue->kobj);
        kfree(glue);
    }

    mutex_unlock(&dirs_lock);
}

static struct kobject* class_dir(struct device_class* cls) {
    mutex_lock(&dirs_lock);

    if (!cls->dir)
        cls->dir = kobject_create_and_add(cls->name, class_kobj);

    mutex_unlock(&dirs_lock);

    return cls->dir;
}

static bool is_disk(struct device* dev) {
    // The parent of a partition is the disk
    return dev->is_block && (!dev->parent || dev->parent->cls != dev->cls);
}

static int add_to_tree(struct device* dev) {
    cstr slash = strrchr(dev->name, '/');
    struct kobject* parent = dev->parent ? &dev->parent->kobj : NULL;

    if (dev->cls && !(dev->parent && dev->parent->cls)) {
        dev->glue = get_glue_dir(parent ? parent : virtual_kobj, dev->cls);

        if (!dev->glue) return -ENOMEM;

        parent = dev->glue->kobj;
    } else if (!parent) {
        parent = dev->bus == &platform_bus ? platform_kobj : devices_kobj;
    }

    int error = kobject_add(&dev->kobj, parent, "%s", slash ? slash + 1 : dev->name);

    if (error) {
        put_glue_dir(dev->glue);
        dev->glue = NULL;
    }

    return error;
}

static void number_name(struct device* dev, char* out, usize size) {
    snprintf(out, size, "%u:%u", MAJOR(dev->devt), MINOR(dev->devt));
}

// Files that are missing are no reason to do without the device
static void add_files(struct device* dev) {
    struct kobject* kobj = &dev->kobj;

    device_create_file(dev, &dev_attr_uevent);

    if (dev->devt) {
        char number[24];

        number_name(dev, number, sizeof(number));
        device_create_file(dev, &dev_attr_dev);
        sysfs_create_link(dev->is_block ? dev_block_kobj : dev_char_kobj, kobj, number);
    }

    if (dev->cls) {
        struct kobject* dir = class_dir(dev->cls);

        if (dir) {
            sysfs_create_link(kobj, dir, "subsystem");
            sysfs_create_link(dir, kobj, kobj->name);
        }

        // Not for parts of a device of the same kind, such as partitions
        if (dev->parent && dev->parent->cls != dev->cls)
            sysfs_create_link(kobj, &dev->parent->kobj, "device");

        if (is_disk(dev))
            sysfs_create_link(block_kobj, kobj, kobj->name);

        sysfs_create_groups(kobj, dev->cls->dev_groups);
    }

    if (dev->bus) {
        sysfs_create_link(kobj, dev->bus->dir, "subsystem");
        sysfs_create_link(dev->bus->devices_dir, kobj, kobj->name);
        sysfs_create_groups(kobj, dev->bus->dev_groups);
    }

    sysfs_create_groups(kobj, dev->groups);
}

static void remove_from_tree(struct device* dev) {
    cstr name = dev->kobj.name;

    if (dev->devt) {
        char number[24];

        number_name(dev, number, sizeof(number));
        sysfs_remove_link(dev->is_block ? dev_block_kobj : dev_char_kobj, number);
    }

    if (dev->cls && dev->cls->dir)
        sysfs_remove_link(dev->cls->dir, name);

    if (is_disk(dev))
        sysfs_remove_link(block_kobj, name);

    if (dev->bus)
        sysfs_remove_link(dev->bus->devices_dir, name);

    kobject_del(&dev->kobj);
    put_glue_dir(dev->glue);
    dev->glue = NULL;
}

// Devices ---------------------------------------------------------------------------

int device_add(struct device* dev) {
    if (!dev || !dev->name[0]) return -EINVAL;

    if (dev->devt) {
        mode_t mode = dev->mode ? dev->mode : dev->cls && dev->cls->mode ? dev->cls->mode : 0600;

        int result = devtmpfs_create(node_name(dev), (dev->is_block ? S_IFBLK : S_IFCHR) | mode, dev->devt);
        if (result < 0) return result;
    }

    int error = add_to_tree(dev);

    if (error) {
        if (dev->devt)
            devtmpfs_delete(node_name(dev));

        return error;
    }

    if (dev->parent)
        get_device(dev->parent);

    add_files(dev);
    mutex_lock(&device_lock);

    list_add_tail(&dev->all_node, &all_devices);

    if (dev->bus)
        list_add_tail(&dev->bus_node, &dev->bus->devices);

    mutex_unlock(&device_lock);

    if (dev->driver)
        link_driver(dev, dev->driver);

#ifdef CONFIG_NETLINK
    kobject_uevent(dev, "add");
#endif

    if (dev->bus)
        device_attach(dev);

    return 0;
}

int device_register(struct device* dev) {
    if (!dev) return -EINVAL;

    device_initialize(dev);

    int error = device_add(dev);

    // It has no reference to the parent then
    if (error)
        dev->parent = NULL;

    return error;
}

void device_unregister(struct device* dev) {
    if (!dev) return;

    // Waits for a probe() that is running, and prevents another one
    mutex_lock(&dev->lock);
    dev->gone = true;
    release_driver_locked(dev, dev->driver);
    mutex_unlock(&dev->lock);

    mutex_lock(&device_lock);
    list_del(&dev->all_node);

    if (dev->bus)
        list_del(&dev->bus_node);

    mutex_unlock(&device_lock);

    if (dev->devt)
        devtmpfs_delete(node_name(dev));

#ifdef CONFIG_NETLINK
    kobject_uevent(dev, "remove");
#endif

    remove_from_tree(dev);
    put_device(dev);
}

int device_rename(struct device* dev, cstr name) {
    char old[DEVICE_NAME_MAX];
    int error = kobject_rename(&dev->kobj, name);

    if (error) return error;

    strncpy(old, dev->name, sizeof(old));
    strncpy(dev->name, name, sizeof(dev->name) - 1);

    if (dev->cls && dev->cls->dir) {
        sysfs_remove_link(dev->cls->dir, old);
        sysfs_create_link(dev->cls->dir, &dev->kobj, name);
    }

#ifdef CONFIG_NETLINK
    kobject_uevent(dev, "move");
#endif

    return 0;
}

static void release_created(struct device* dev) {
    kfree(dev);
}

struct device* device_create(struct device_class* cls, struct device* parent, dev_t devt,
                             void* driver_data, cstr fmt, ...) {
    struct device* dev = kzalloc(sizeof(*dev));
    if (!dev) return NULL;

    va_list args;
    va_start(args, fmt);
    kvprintf(dev->name, sizeof(dev->name), fmt, args);
    va_end(args);

    dev->cls = cls;
    dev->parent = parent;
    dev->devt = devt;
    dev->driver_data = driver_data;
    dev->release = release_created;

    if (device_register(dev) < 0) {
        put_device(dev);
        return NULL;
    }

    return dev;
}

void device_destroy(dev_t devt) {
    struct device* found = NULL;
    struct device* dev;

    mutex_lock(&device_lock);

    list_for_each_entry(dev, &all_devices, all_node) {
        if (dev->devt == devt && !dev->is_block && dev->release == release_created) {
            found = dev;
            break;
        }
    }

    mutex_unlock(&device_lock);

    device_unregister(found);
}

enum system_state system_state = SYSTEM_RUNNING;

static void (*shutdown_of(struct device* dev))(struct device*) {
    if (dev->bus && dev->bus->shutdown) return dev->bus->shutdown;

    return dev->driver ? dev->driver->shutdown : NULL;
}

void device_shutdown(enum system_state state) {
    static mutex_t once = MUTEX_INIT;

    mutex_lock(&once);
    __atomic_store_n(&system_state, state, __ATOMIC_RELEASE);
    blk_shutdown();

    for (;;) {
        struct device* found = NULL;
        struct device* dev;

        mutex_lock(&device_lock);

        // The last ones first, because they can depend on others
        list_for_each_entry(dev, &all_devices, all_node) {
            if (!dev->shut_down && shutdown_of(dev))
                found = dev;
        }

        if (found) {
            found->shut_down = true;
            get_device(found);
        }

        mutex_unlock(&device_lock);

        if (!found) return;

        mutex_lock(&found->lock);

        void (*shutdown)(struct device*) = shutdown_of(found);

        if (shutdown)
            shutdown(found);

        mutex_unlock(&found->lock);
        put_device(found);
    }
}

static int make_directories(void) {
    int result = kobject_core_init();
    if (result < 0) return result;

    struct kobject* dev_kobj = kobject_create_and_add("dev", NULL);

    if (!dev_kobj) return -ENOMEM;

    class_kobj = kobject_create_and_add("class", NULL);
    bus_kobj = kobject_create_and_add("bus", NULL);
    block_kobj = kobject_create_and_add("block", NULL);
    dev_block_kobj = kobject_create_and_add("block", dev_kobj);
    dev_char_kobj = kobject_create_and_add("char", dev_kobj);
    virtual_kobj = kobject_create_and_add("virtual", devices_kobj);
    platform_kobj = kobject_create_and_add("platform", devices_kobj);

    return class_kobj && bus_kobj && block_kobj && dev_block_kobj && dev_char_kobj && virtual_kobj &&
           platform_kobj ? 0 : -ENOMEM;
}

int device_init(void) {
    int result = make_directories();
    if (result < 0) return result;

    result = bus_register(&platform_bus);
    if (result < 0) return result;

    result = chrdev_init();
    if (result < 0) return result;

    pr_notice("dev: ready\n");
    return 0;
}

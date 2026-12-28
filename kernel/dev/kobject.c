#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/dev/device.h>
#include <nucleus/dev/kobject.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/mem/slab.h>
#include <nucleus/util/rcu.h>

struct kobject* devices_kobj;
struct kobject* kernel_kobj;
struct kobject* fs_kobj;
struct kobject* firmware_kobj;

void kobject_init(struct kobject* kobj, const struct kobj_type* ktype) {
    *kobj = (struct kobject) { .ktype = ktype, .count = 1 };
}

struct kobject* kobject_get(struct kobject* kobj) {
    if (kobj)
        __atomic_add_fetch(&kobj->count, 1, __ATOMIC_RELAXED);

    return kobj;
}

void kobject_put(struct kobject* kobj) {
    if (!kobj || __atomic_sub_fetch(&kobj->count, 1, __ATOMIC_ACQ_REL)) return;

    char* name = kobj->name;

    if (kobj->ktype && kobj->ktype->release)
        kobj->ktype->release(kobj);

    kfree(name);
}

static int add(struct kobject* kobj, struct kobject* parent, cstr fmt, va_list args) {
    char name[VFS_NAME_MAX + 1];

    kvprintf(name, sizeof(name), fmt, args);

    if (!name[0]) return -EINVAL;

    kfree(kobj->name);
    kobj->name = kstrdup(name);

    if (!kobj->name) return -ENOMEM;

    kobj->parent = kobject_get(parent);

    int error = sysfs_create_dir(kobj);

    if (error) {
        kobj->parent = NULL;
        kobject_put(parent);
    }

    return error;
}

int kobject_add(struct kobject* kobj, struct kobject* parent, cstr fmt, ...) {
    va_list args;

    va_start(args, fmt);
    int error = add(kobj, parent, fmt, args);
    va_end(args);

    return error;
}

int kobject_rename(struct kobject* kobj, cstr name) {
    char* copy = kstrdup(name);
    char* old = kobj->name;

    if (!copy) return -ENOMEM;

    int error = sysfs_rename_dir(kobj, name);

    if (error) {
        kfree(copy);
        return error;
    }

    rcu_assign_pointer(kobj->name, copy);
    synchronize_rcu();          // somebody may be building a path of it
    kfree(old);

    return 0;
}

void kobject_del(struct kobject* kobj) {
    if (!kobj) return;

    struct kobject* parent = kobj->parent;

    sysfs_remove_dir(kobj);
    kobj->parent = NULL;
    kobject_put(parent);
}

int kobject_get_path(struct kobject* kobj, char* buf, usize size) {
    usize length = 0;

    for (struct kobject* k = kobj; k; k = k->parent)
        length += strlen(k->name) + 1;

    if (length + 1 > size) return -ENAMETOOLONG;

    usize at = length;

    buf[length] = '\0';

    for (struct kobject* k = kobj; k; k = k->parent) {
        usize part = strlen(k->name);

        at -= part;
        memcpy(buf + at, k->name, part);
        buf[--at] = '/';
    }

    return length;
}

// Directories without a meaning of their own ----------------------------------

static ssize_t kobj_attr_show(struct kobject* kobj, const struct attribute* attr, char* buf) {
    const struct kobj_attribute* ka = container_of(attr, struct kobj_attribute, attr);

    return ka->show ? ka->show(kobj, ka, buf) : -EIO;
}

static ssize_t kobj_attr_store(struct kobject* kobj, const struct attribute* attr, const char* buf, usize count) {
    const struct kobj_attribute* ka = container_of(attr, struct kobj_attribute, attr);

    return ka->store ? ka->store(kobj, ka, buf, count) : -EIO;
}

const struct sysfs_ops kobj_sysfs_ops = { .show = kobj_attr_show, .store = kobj_attr_store };

static void dynamic_release(struct kobject* kobj) {
    kfree(kobj);
}

static const struct kobj_type dynamic_ktype = { .release = dynamic_release, .sysfs_ops = &kobj_sysfs_ops };

struct kobject* kobject_create_and_add(cstr name, struct kobject* parent) {
    struct kobject* kobj = kmalloc(sizeof(*kobj));
    if (!kobj) return NULL;

    kobject_init(kobj, &dynamic_ktype);

    if (kobject_add(kobj, parent, "%s", name)) {
        kobject_put(kobj);
        return NULL;
    }

    return kobj;
}

int kobject_core_init(void) {
    static struct {
        cstr name;
        struct kobject** kobj;
    } const roots[] = {
        { "devices", &devices_kobj }, { "kernel", &kernel_kobj }, { "fs", &fs_kobj }, { "firmware", &firmware_kobj },
    };
    static const cstr empty[] = { "module", "power" };

    for (usize i = 0; i < sizeof(roots) / sizeof(roots[0]); i++) {
        *roots[i].kobj = kobject_create_and_add(roots[i].name, NULL);
        if (!*roots[i].kobj) return -ENOMEM;
    }

    // Programs expect them, but there is nothing to show yet
    for (usize i = 0; i < sizeof(empty) / sizeof(empty[0]); i++)
        kobject_create_and_add(empty[i], NULL);

    return 0;
}

// Text for show() ----------------------------------------------------------------

static int emit(char* buf, int at, cstr fmt, va_list args) {
    if (at < 0 || at >= (int)PAGE_SIZE) return 0;

    int length = kvprintf(buf + at, PAGE_SIZE - at, fmt, args);
    int room = PAGE_SIZE - at - 1;

    return length > room ? room : length;
}

int sysfs_emit(char* buf, cstr fmt, ...) {
    va_list args;

    va_start(args, fmt);
    int length = emit(buf, 0, fmt, args);
    va_end(args);

    return length;
}

int sysfs_emit_at(char* buf, int at, cstr fmt, ...) {
    va_list args;

    va_start(args, fmt);
    int length = emit(buf, at, fmt, args);
    va_end(args);

    return length;
}

#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/dev/kobject.h>
#include <nucleus/mem/slab.h>
#include <nucleus/smp/smp.h>

// /sys/devices/system/cpu. Like /proc/cpuinfo, this shows each CPU as a core of the
// same processor.

struct cpu_object {
    struct kobject kobj;
    usize id;
};

enum { CPUS_ALL, CPUS_ONLINE, CPUS_OFFLINE };

static bool is_in_set(usize id, int set) {
    return set == CPUS_ALL || smp_get_cpu(id)->online == (set == CPUS_ONLINE);
}

// As in "0-2,5"
static ssize_t show_list(char* buf, int set) {
    usize count = smp_cpu_count();
    int length = 0;

    for (usize i = 0; i < count; i++) {
        if (!is_in_set(i, set)) continue;

        usize last = i;

        while (last + 1 < count && is_in_set(last + 1, set))
            last++;

        length += sysfs_emit_at(buf, length, last > i ? "%s%llu-%llu" : "%s%llu", length ? "," : "", (u64)i, (u64)last);
        i = last;
    }

    return length + sysfs_emit_at(buf, length, "\n");
}

// The same as groups of 32 bits, highest first
static ssize_t show_mask(char* buf, u64 mask) {
    if (smp_cpu_count() > 32) return sysfs_emit(buf, "%08x,%08x\n", (u32)(mask >> 32), (u32)mask);

    return sysfs_emit(buf, "%0*x\n", (int)(smp_cpu_count() + 3) / 4, (u32)mask);
}

#define CPU_ATTR(name, call)                                                                    \
    static ssize_t name##_show(struct kobject* kobj, const struct kobj_attribute* attr, char* buf) { \
        usize id = container_of(kobj, struct cpu_object, kobj)->id;                             \
        (void)attr;                                                                             \
        (void)id;                                                                               \
        return call;                                                                            \
    }                                                                                           \
    static const struct kobj_attribute name##_attr = __ATTR_RO(name)

#define ALL_CPUS (smp_cpu_count() >= 64 ? ~0ULL : (1ULL << smp_cpu_count()) - 1)

CPU_ATTR(physical_package_id, sysfs_emit(buf, "0\n"));
CPU_ATTR(die_id, sysfs_emit(buf, "0\n"));
CPU_ATTR(core_id, sysfs_emit(buf, "%llu\n", (u64)id));
CPU_ATTR(thread_siblings, show_mask(buf, 1ULL << id));
CPU_ATTR(thread_siblings_list, sysfs_emit(buf, "%llu\n", (u64)id));
CPU_ATTR(core_cpus, show_mask(buf, 1ULL << id));
CPU_ATTR(core_cpus_list, sysfs_emit(buf, "%llu\n", (u64)id));
CPU_ATTR(core_siblings, show_mask(buf, ALL_CPUS));
CPU_ATTR(core_siblings_list, show_list(buf, CPUS_ALL));
CPU_ATTR(package_cpus, show_mask(buf, ALL_CPUS));
CPU_ATTR(package_cpus_list, show_list(buf, CPUS_ALL));

static const struct attribute* const topology_attrs[] = {
    &physical_package_id_attr.attr, &die_id_attr.attr, &core_id_attr.attr, &thread_siblings_attr.attr,
    &thread_siblings_list_attr.attr, &core_cpus_attr.attr, &core_cpus_list_attr.attr, &core_siblings_attr.attr,
    &core_siblings_list_attr.attr, &package_cpus_attr.attr, &package_cpus_list_attr.attr, NULL
};
static const struct attribute_group topology_group = { .name = "topology", .attrs = topology_attrs };

#define SET_ATTR(name, call)                                                                    \
    static ssize_t name##_show(struct kobject* kobj, const struct kobj_attribute* attr, char* buf) { \
        (void)kobj;                                                                             \
        (void)attr;                                                                             \
        return call;                                                                            \
    }                                                                                           \
    static const struct kobj_attribute name##_attr = __ATTR_RO(name)

SET_ATTR(online, show_list(buf, CPUS_ONLINE));
SET_ATTR(offline, show_list(buf, CPUS_OFFLINE));
SET_ATTR(possible, show_list(buf, CPUS_ALL));
SET_ATTR(present, show_list(buf, CPUS_ALL));
SET_ATTR(kernel_max, sysfs_emit(buf, "%d\n", SMP_MAX_CPUS - 1));

static const struct attribute* const cpu_attrs[] = {
    &online_attr.attr, &offline_attr.attr, &possible_attr.attr, &present_attr.attr, &kernel_max_attr.attr, NULL
};
static const struct attribute_group cpu_group = { .attrs = cpu_attrs };

static void release(struct kobject* kobj) {
    kfree(container_of(kobj, struct cpu_object, kobj));
}

static const struct kobj_type cpu_ktype = { .release = release, .sysfs_ops = &kobj_sysfs_ops };

static int cpu_init(void) {
    struct kobject* system = kobject_create_and_add("system", devices_kobj);
    struct kobject* dir = system ? kobject_create_and_add("cpu", system) : NULL;

    if (!dir) return -ENOMEM;

    int error = sysfs_create_group(dir, &cpu_group);

    for (usize i = 0; !error && i < smp_cpu_count(); i++) {
        struct cpu_object* cpu = kzalloc(sizeof(*cpu));
        if (!cpu) return -ENOMEM;

        kobject_init(&cpu->kobj, &cpu_ktype);
        cpu->id = i;
        error = kobject_add(&cpu->kobj, dir, "cpu%llu", (u64)i);

        if (error)
            kobject_put(&cpu->kobj);
        else
            error = sysfs_create_group(&cpu->kobj, &topology_group);
    }

    return error;
}

subsys_initcall(cpu_init);

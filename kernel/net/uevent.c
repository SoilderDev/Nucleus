#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/dev/device.h>
#include <nucleus/mem/slab.h>
#include <nucleus/net/net_namespace.h>
#include <nucleus/net/netlink.h>

#define UEVENT_SIZE 2048
#define PATH_SIZE   512
#define UUID_LENGTH 36

static u64 sequence = 0;

// `extra` are more lines, each with a zero byte at the end
static int send(struct device* dev, cstr action, const char* extra, usize extra_size) {
    char* buf = kmalloc(UEVENT_SIZE + PATH_SIZE);
    if (!buf) return -ENOMEM;

    cstr subsystem = dev->cls ? dev->cls->name : dev->bus ? dev->bus->name : NULL;
    char* path = buf + UEVENT_SIZE;
    int error = kobject_get_path(&dev->kobj, path, PATH_SIZE);

    // As on Linux, there are no messages for devices that belong to nothing
    if (error < 0 || !subsystem) {
        kfree(buf);
        return error < 0 ? error : 0;
    }

    usize pos = uevent_add(buf, 0, UEVENT_SIZE, "%s@%s", action, path);

    pos = uevent_add(buf, pos, UEVENT_SIZE, "ACTION=%s", action);
    pos = uevent_add(buf, pos, UEVENT_SIZE, "DEVPATH=%s", path);
    pos = uevent_add(buf, pos, UEVENT_SIZE, "SUBSYSTEM=%s", subsystem);

    if (extra_size <= UEVENT_SIZE - pos) {
        memcpy(buf + pos, extra, extra_size);
        pos += extra_size;
    }

    pos += device_uevent_env(dev, buf + pos, UEVENT_SIZE - pos);
    pos = uevent_add(buf, pos, UEVENT_SIZE, "SEQNUM=%llu", __atomic_add_fetch(&sequence, 1, __ATOMIC_RELAXED));
    netlink_broadcast(&init_net, NETLINK_KOBJECT_UEVENT, 1, buf, pos);
    kfree(buf);

    return 0;
}

void kobject_uevent(struct device* dev, cstr action) {
    send(dev, action, "", 0);
}

void kobject_uevent_env(struct device* dev, cstr action, const char* lines, usize size) {
    send(dev, action, lines, size);
}

static cstr find_action(cstr text, usize length) {
    static const cstr actions[] = { "add", "remove", "change", "move", "online", "offline", "bind", "unbind" };

    for (usize i = 0; i < sizeof(actions) / sizeof(actions[0]); i++) {
        if (strlen(actions[i]) == length && !strncmp(actions[i], text, length)) return actions[i];
    }

    return NULL;
}

static bool is_alnum(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static usize word_length(cstr text) {
    usize length = 0;

    while (text[length] && text[length] != ' ' && text[length] != '\n')
        length++;

    return length;
}

int kobject_synth_uevent(struct device* dev, cstr text) {
    usize length = word_length(text);
    cstr action = find_action(text, length);

    if (!action) return -EINVAL;

    char* extra = kmalloc(UEVENT_SIZE);
    if (!extra) return -ENOMEM;

    usize pos = 0;
    int error = 0;

    text += length;

    // Programs recognize their own messages by this
    for (int word = 0; *text == ' ' && !error; word++) {
        length = word_length(++text);

        if (!word) {
            for (usize i = 0; i < length; i++) {
                bool dash = i == 8 || i == 13 || i == 18 || i == 23;

                if (dash ? text[i] != '-' : !is_alnum(text[i]))
                    error = -EINVAL;
            }

            if (length != UUID_LENGTH)
                error = -EINVAL;

            pos = uevent_add(extra, pos, UEVENT_SIZE, "SYNTH_UUID=%.*s", (int)length, text);
        } else {
            usize equals = 0;

            while (equals < length && is_alnum(text[equals]))
                equals++;

            if (!equals || equals >= length || text[equals] != '=')
                error = -EINVAL;

            pos = uevent_add(extra, pos, UEVENT_SIZE, "SYNTH_ARG_%.*s", (int)length, text);
        }

        text += length;
    }

    if (!pos)
        pos = uevent_add(extra, pos, UEVENT_SIZE, "SYNTH_UUID=0");

    if (!error)
        error = send(dev, action, extra, pos);

    kfree(extra);

    return error;
}

static ssize_t uevent_seqnum_show(struct kobject* kobj, const struct kobj_attribute* attr, char* buf) {
    (void)kobj;
    (void)attr;

    return sysfs_emit(buf, "%llu\n", __atomic_load_n(&sequence, __ATOMIC_RELAXED));
}

static const struct kobj_attribute seqnum_attr = __ATTR_RO(uevent_seqnum);

static struct netlink_protocol uevent = {
    .protocol = NETLINK_KOBJECT_UEVENT,
    .groups = 1,
    .user_multicast = true,
};

static int uevent_init(void) {
    sysfs_create_file(kernel_kobj, &seqnum_attr.attr);

    return netlink_register(&uevent);
}

subsys_initcall(uevent_init);

#include <nucleus/net/net_namespace.h>
#include <nucleus/errno.h>
#include <nucleus/stdio.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>
#include "core.h"

// /sys/class/net

#define SHOW(name, fmt, value)                                                                        \
    static ssize_t name##_show(struct device* d, const struct device_attribute* attr, char* buf) {    \
        struct net_device* dev = to_net_dev(d);                                                       \
        (void)attr;                                                                                   \
        return sprintf(buf, fmt "\n", value);                                                         \
    }

// Files with a number that can be changed
#define STORE(name, call)                                                                             \
    static ssize_t name##_store(struct device* d, const struct device_attribute* attr, const char* buf, \
                                usize count) {                                                        \
        struct net_device* dev = to_net_dev(d);                                                       \
        u32 value;                                                                                    \
        (void)attr;                                                                                   \
        if (!capable(CAP_NET_ADMIN)) return -EPERM;                                                                \
        int error = kstrtou32(buf, 0, &value);                                                        \
        if (error) return error;                                                                      \
        rtnl_lock();                                                                                  \
        error = dev->state & __LINK_STATE_DYING ? -ENODEV : (call);                                   \
        rtnl_unlock();                                                                                \
        return error ? error : (ssize_t)count;                                                        \
    }

static int set_queue_len(struct net_device* dev, u32 length) {
    // Without a queue there is no lock either, so that cannot change
    if (!length != !dev->tx_queue_len) return -EINVAL;

    dev->tx_queue_len = length;

    return 0;
}

SHOW(ifindex, "%d", dev->ifindex)
SHOW(iflink, "%d", dev->ifindex)
SHOW(type, "%u", dev->type)
SHOW(addr_len, "%u", dev->addr_len)
SHOW(addr_assign_type, "%d", 0)
SHOW(dev_id, "0x%x", 0)
SHOW(dev_port, "%d", 0)
SHOW(link_mode, "%d", 0)
SHOW(dormant, "%d", 0)
SHOW(testing, "%d", 0)
SHOW(carrier_changes, "%u", dev->carrier_changes)
SHOW(flags, "0x%x", dev->flags & ~(IFF_RUNNING | IFF_LOWER_UP))
SHOW(mtu, "%u", dev->mtu)
SHOW(tx_queue_len, "%u", dev->tx_queue_len)
SHOW(netdev_group, "%u", dev->group)
STORE(flags, dev_change_flags(dev, value))
STORE(mtu, dev_set_mtu(dev, value))
STORE(tx_queue_len, set_queue_len(dev, value))

static ssize_t show_address(const struct net_device* dev, const u8* address, char* buf) {
    int length = 0;

    for (int i = 0; i < dev->addr_len; i++)
        length += sprintf(buf + length, i ? ":%02x" : "%02x", address[i]);

    return length + sprintf(buf + length, "\n");
}

static ssize_t address_show(struct device* d, const struct device_attribute* attr, char* buf) {
    (void)attr;
    return show_address(to_net_dev(d), to_net_dev(d)->dev_addr, buf);
}

static ssize_t broadcast_show(struct device* d, const struct device_attribute* attr, char* buf) {
    (void)attr;
    return show_address(to_net_dev(d), to_net_dev(d)->broadcast, buf);
}

static ssize_t carrier_show(struct device* d, const struct device_attribute* attr, char* buf) {
    (void)attr;
    // Nobody knows while it is off
    return netif_running(to_net_dev(d)) ? sprintf(buf, "%d\n", netif_carrier_ok(to_net_dev(d))) : -EINVAL;
}

static ssize_t operstate_show(struct device* d, const struct device_attribute* attr, char* buf) {
    struct net_device* dev = to_net_dev(d);

    (void)attr;
    return sprintf(buf, "%s\n", !netif_running(dev) || !netif_carrier_ok(dev) ? "down" :
                                dev->flags & IFF_LOOPBACK ? "unknown" : "up");
}

static int link_speed(struct net_device* dev, u8* duplex) {
    *duplex = 0xFF;

    if (!netif_running(dev) || !dev->ethtool_ops || !dev->ethtool_ops->get_link_speed) return -EINVAL;

    return dev->ethtool_ops->get_link_speed(dev, duplex);
}

static ssize_t speed_show(struct device* d, const struct device_attribute* attr, char* buf) {
    u8 duplex;
    int speed = link_speed(to_net_dev(d), &duplex);

    (void)attr;
    return speed == -EINVAL ? speed : sprintf(buf, "%d\n", speed < 0 ? -1 : speed);
}

static ssize_t duplex_show(struct device* d, const struct device_attribute* attr, char* buf) {
    u8 duplex;
    int speed = link_speed(to_net_dev(d), &duplex);

    (void)attr;
    return speed == -EINVAL ? speed : sprintf(buf, "%s\n", duplex == 1 ? "full" : duplex ? "unknown" : "half");
}

static ssize_t ifalias_show(struct device* d, const struct device_attribute* attr, char* buf) {
    (void)attr;
    rtnl_lock();

    cstr alias = to_net_dev(d)->ifalias;
    ssize_t length = alias ? sprintf(buf, "%s\n", alias) : 0;

    rtnl_unlock();

    return length;
}

static ssize_t ifalias_store(struct device* d, const struct device_attribute* attr, const char* buf, usize count) {
    usize length = strnlen(buf, count);

    (void)attr;

    if (!capable(CAP_NET_ADMIN)) return -EPERM;
    if (length && buf[length - 1] == '\n')
        length--;
    if (length > 255) return -EINVAL;

    char* alias = length ? kzalloc(length + 1) : NULL;

    if (length && !alias) return -ENOMEM;
    if (length)
        memcpy(alias, buf, length);

    rtnl_lock();
    kfree(to_net_dev(d)->ifalias);
    to_net_dev(d)->ifalias = alias;
    rtnl_unlock();

    return count;
}

DEVICE_ATTR_RO(ifindex);
DEVICE_ATTR_RO(iflink);
DEVICE_ATTR_RO(type);
DEVICE_ATTR_RO(addr_len);
DEVICE_ATTR_RO(addr_assign_type);
DEVICE_ATTR_RO(dev_id);
DEVICE_ATTR_RO(dev_port);
DEVICE_ATTR_RO(link_mode);
DEVICE_ATTR_RO(dormant);
DEVICE_ATTR_RO(testing);
DEVICE_ATTR_RO(carrier_changes);
DEVICE_ATTR_RO(address);
DEVICE_ATTR_RO(broadcast);
DEVICE_ATTR_RO(carrier);
DEVICE_ATTR_RO(operstate);
DEVICE_ATTR_RO(speed);
DEVICE_ATTR_RO(duplex);
DEVICE_ATTR_RO(netdev_group);
DEVICE_ATTR_RW(flags);
DEVICE_ATTR_RW(mtu);
DEVICE_ATTR_RW(tx_queue_len);
DEVICE_ATTR_RW(ifalias);

static const struct attribute* const net_attrs[] = {
    &dev_attr_ifindex.attr, &dev_attr_iflink.attr, &dev_attr_type.attr, &dev_attr_addr_len.attr,
    &dev_attr_addr_assign_type.attr, &dev_attr_dev_id.attr, &dev_attr_dev_port.attr, &dev_attr_link_mode.attr,
    &dev_attr_dormant.attr, &dev_attr_testing.attr, &dev_attr_carrier_changes.attr, &dev_attr_address.attr,
    &dev_attr_broadcast.attr, &dev_attr_carrier.attr, &dev_attr_operstate.attr, &dev_attr_speed.attr,
    &dev_attr_duplex.attr, &dev_attr_netdev_group.attr, &dev_attr_flags.attr, &dev_attr_mtu.attr,
    &dev_attr_tx_queue_len.attr, &dev_attr_ifalias.attr, NULL
};

// One file for each counter
#define STAT(name)                                                                                    \
    static ssize_t name##_show(struct device* d, const struct device_attribute* attr, char* buf) {    \
        struct rtnl_link_stats64 stats;                                                               \
        (void)attr;                                                                                   \
        dev_get_stats(to_net_dev(d), &stats);                                                         \
        return sprintf(buf, "%llu\n", stats.name);                                                    \
    }                                                                                                 \
    DEVICE_ATTR_RO(name);

#define ALL_STATS(X) \
    X(rx_packets) X(tx_packets) X(rx_bytes) X(tx_bytes) X(rx_errors) X(tx_errors) X(rx_dropped) X(tx_dropped) \
    X(multicast) X(collisions) X(rx_length_errors) X(rx_over_errors) X(rx_crc_errors) X(rx_frame_errors) \
    X(rx_fifo_errors) X(rx_missed_errors) X(tx_aborted_errors) X(tx_carrier_errors) X(tx_fifo_errors) \
    X(tx_heartbeat_errors) X(tx_window_errors) X(rx_compressed) X(tx_compressed) X(rx_nohandler)

ALL_STATS(STAT)

#define STAT_ATTR(name) &dev_attr_##name.attr,
static const struct attribute* const stat_attrs[] = { ALL_STATS(STAT_ATTR) NULL };

static const struct attribute_group net_group = { .attrs = net_attrs };
static const struct attribute_group stat_group = { .name = "statistics", .attrs = stat_attrs };
static const struct attribute_group* const net_groups[] = { &net_group, &stat_group, NULL };

static usize net_uevent(struct device* d, char* buf, usize size) {
    usize pos = uevent_add(buf, 0, size, "INTERFACE=%s", to_net_dev(d)->name);

    return uevent_add(buf, pos, size, "IFINDEX=%d", to_net_dev(d)->ifindex);
}

static struct device_class net_class = { .name = "net", .uevent = net_uevent, .dev_groups = net_groups };

static void release_netdev(struct device* d) {
    struct net_device* dev = to_net_dev(d);

    kfree(dev->ifalias);
    kfree(dev);
}

void netdev_sysfs_init(struct net_device* dev) {
    device_initialize(&dev->dev);
    dev->dev.release = release_netdev;
    dev->dev.cls = &net_class;
}

// /sys only shows the first namespace, where every name exists once
int netdev_sysfs_add(struct net_device* dev) {
    if (dev->net != &init_net) return 0;

    strncpy(dev->dev.name, dev->name, IFNAMSIZ);

    return device_add(&dev->dev);
}

void device_del_netdev(struct net_device* dev) {
    if (dev->net != &init_net) return;

    get_device(&dev->dev);          // the memory stays until free_netdev()
    device_unregister(&dev->dev);
}

int netdev_sysfs_rename(struct net_device* dev, cstr name) {
    return dev->net == &init_net ? device_rename(&dev->dev, name) : 0;
}

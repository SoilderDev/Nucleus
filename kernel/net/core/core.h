#ifndef _NET_CORE_H
#define _NET_CORE_H

#include <nucleus/net/netdevice.h>
#include <nucleus/net/rtnetlink.h>
#include <nucleus/util/mutex.h>
#include <nucleus/util/workqueue.h>

// The directory in /sys/class/net
void netdev_sysfs_init(struct net_device* dev);
int netdev_sysfs_add(struct net_device* dev);
void device_del_netdev(struct net_device* dev);
int netdev_sysfs_rename(struct net_device* dev, cstr name);

#endif // _NET_CORE_H

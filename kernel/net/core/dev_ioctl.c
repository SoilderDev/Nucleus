#include <nucleus/errno.h>
#include <nucleus/net/ip.h>
#include <nucleus/net/net_namespace.h>
#include <nucleus/proc/sched.h>
#include <nucleus/uaccess.h>
#include "core.h"

// The old way to look at interfaces and to change them, which ifconfig still uses

#define SIOCGIFNAME      0x8910
#define SIOCGIFFLAGS     0x8913
#define SIOCSIFFLAGS     0x8914
#define SIOCGIFMETRIC    0x891D
#define SIOCSIFMETRIC    0x891E
#define SIOCGIFMTU       0x8921
#define SIOCSIFMTU       0x8922
#define SIOCSIFNAME      0x8923
#define SIOCSIFHWADDR    0x8924
#define SIOCGIFHWADDR    0x8927
#define SIOCADDMULTI     0x8931
#define SIOCDELMULTI     0x8932
#define SIOCGIFINDEX     0x8933
#define SIOCGIFTXQLEN    0x8942
#define SIOCSIFTXQLEN    0x8943
#define SIOCETHTOOL      0x8946
#define SIOCGIFMAP       0x8970

#define ETHTOOL_GSET     0x01
#define ETHTOOL_GDRVINFO 0x03
#define ETHTOOL_GLINK    0x0A
#define SPEED_UNKNOWN    (-1)
#define DUPLEX_UNKNOWN   0xFF

struct ifreq {
    char name[IFNAMSIZ];
    union {
        struct sockaddr hwaddr;
        i16 flags;
        i32 number;
        char newname[IFNAMSIZ];
        void* data;
        u8 bytes[24];
    };
};

struct ethtool_cmd {
    u32 cmd, supported, advertising;
    u16 speed;
    u8 duplex, port, phy_address, transceiver, autoneg, mdio_support;
    u32 maxtxpkt, maxrxpkt;
    u16 speed_hi;
    u8 eth_tp_mdix, eth_tp_mdix_ctrl;
    u32 lp_advertising, reserved[2];
};

static int dev_ethtool(struct net_device* dev, void* data) {
    const struct ethtool_ops* ops = dev->ethtool_ops;
    u32 cmd;

    if (get_user(cmd, (u32*)data)) return -EFAULT;

    switch (cmd) {
    case ETHTOOL_GDRVINFO: {
        struct ethtool_drvinfo info = { .cmd = cmd };

        if (!ops || !ops->get_drvinfo) return -EOPNOTSUPP;

        ops->get_drvinfo(dev, &info);

        return copy_to_user(data, &info, sizeof(info)) ? -EFAULT : 0;
    }
    case ETHTOOL_GLINK: {
        u32 answer[2] = { cmd, netif_running(dev) && netif_carrier_ok(dev) };

        return copy_to_user(data, answer, sizeof(answer)) ? -EFAULT : 0;
    }
    case ETHTOOL_GSET: {
        u8 duplex = DUPLEX_UNKNOWN;
        int speed = ops && ops->get_link_speed ? ops->get_link_speed(dev, &duplex) : SPEED_UNKNOWN;
        struct ethtool_cmd answer = { .cmd = cmd, .speed = speed, .speed_hi = speed >> 16, .duplex = duplex, .port = 0xFF };

        if (!ops || !ops->get_link_speed) return -EOPNOTSUPP;

        return copy_to_user(data, &answer, sizeof(answer)) ? -EFAULT : 0;
    }
    default:
        return -EOPNOTSUPP;
    }
}

static int get(struct net_device* dev, u64 cmd, struct ifreq* ifr) {
    switch (cmd) {
    case SIOCGIFFLAGS:
        ifr->flags = dev_get_flags(dev);
        return 0;
    case SIOCGIFMETRIC:
        ifr->number = 0;
        return 0;
    case SIOCGIFMTU:
        ifr->number = dev->mtu;
        return 0;
    case SIOCGIFHWADDR:
        memset(&ifr->hwaddr, 0, sizeof(ifr->hwaddr));
        ifr->hwaddr.sa_family = dev->type;
        memcpy(ifr->hwaddr.sa_data, dev->dev_addr, dev->addr_len < 14 ? dev->addr_len : 14);
        return 0;
    case SIOCGIFINDEX:
        ifr->number = dev->ifindex;
        return 0;
    case SIOCGIFTXQLEN:
        ifr->number = dev->tx_queue_len;
        return 0;
    default:                                // SIOCGIFMAP: there are no addresses to tell
        memset(ifr->bytes, 0, sizeof(ifr->bytes));
        return 0;
    }
}

static int set(struct net_device* dev, u64 cmd, struct ifreq* ifr) {
    switch (cmd) {
    case SIOCSIFFLAGS:
        return dev_change_flags(dev, (u16)ifr->flags | (dev->flags & ~0xFFFFU));
    case SIOCSIFMETRIC:
        return -EOPNOTSUPP;
    case SIOCSIFMTU:
        return ifr->number < 0 ? -EINVAL : dev_set_mtu(dev, ifr->number);
    case SIOCSIFNAME:
        ifr->newname[IFNAMSIZ - 1] = '\0';
        return dev_change_name(dev, ifr->newname);
    case SIOCSIFHWADDR:
        return ifr->hwaddr.sa_family != dev->type ? -EINVAL : dev_set_mac_address(dev, (u8*)ifr->hwaddr.sa_data);
    case SIOCADDMULTI:
        return dev_mc_add(dev, (u8*)ifr->hwaddr.sa_data);
    case SIOCDELMULTI:
        dev_mc_del(dev, (u8*)ifr->hwaddr.sa_data);
        return 0;
    default:                                // SIOCSIFTXQLEN
        if (ifr->number < 0 || !ifr->number != !dev->tx_queue_len) return -EINVAL;
        dev->tx_queue_len = ifr->number;
        return 0;
    }
}

static int others(struct net* net, u64 cmd, void* arg) {
    int result = devinet_ioctl(net, cmd, arg);

    if (result == -ENOIOCTLCMD)
        result = arp_ioctl(net, cmd, arg);

    return result == -ENOIOCTLCMD ? ip_rt_ioctl(net, cmd, arg) : result;
}

int dev_ioctl(struct net* net, u64 cmd, void* arg) {
    struct ifreq ifr;
    bool change = false;
    int error;

    switch (cmd) {
    case SIOCGIFNAME: case SIOCGIFFLAGS: case SIOCGIFMETRIC: case SIOCGIFMTU: case SIOCGIFHWADDR: case SIOCGIFINDEX:
    case SIOCGIFTXQLEN: case SIOCGIFMAP: case SIOCETHTOOL:
        break;
    case SIOCSIFFLAGS: case SIOCSIFMETRIC: case SIOCSIFMTU: case SIOCSIFNAME: case SIOCSIFHWADDR: case SIOCADDMULTI:
    case SIOCDELMULTI: case SIOCSIFTXQLEN:
        change = true;
        break;
    default:
        return others(net, cmd, arg);
    }

    if (change && !net_capable(net, CAP_NET_ADMIN)) return -EPERM;
    if (copy_from_user(&ifr, arg, sizeof(ifr))) return -EFAULT;

    ifr.name[IFNAMSIZ - 1] = '\0';

    // "eth0:1" is another address of eth0
    char name[IFNAMSIZ];

    memcpy(name, ifr.name, IFNAMSIZ);

    char* colon = strchr(name, ':');

    if (colon)
        *colon = '\0';

    rtnl_lock();

    struct net_device* dev = cmd == SIOCGIFNAME ? __dev_get_by_index(net, ifr.number) : __dev_get_by_name(net, name);

    if (!dev) {
        error = -ENODEV;
    } else if (cmd == SIOCGIFNAME) {
        strncpy(ifr.name, dev->name, IFNAMSIZ);
        error = 0;
    } else if (cmd == SIOCETHTOOL) {
        error = dev_ethtool(dev, ifr.data);
    } else {
        error = change ? set(dev, cmd, &ifr) : get(dev, cmd, &ifr);
    }

    rtnl_unlock();

    if (!error && !change && cmd != SIOCETHTOOL && copy_to_user(arg, &ifr, sizeof(ifr)))
        error = -EFAULT;

    return error;
}

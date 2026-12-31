#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/mem/slab.h>
#include <nucleus/net/netlink.h>
#include <nucleus/proc/sched.h>
#include <nucleus/time/timer.h>
#include "core.h"

// NETLINK_ROUTE: how programs such as ip look at interfaces, addresses, routes and
// neighbours, change them, and hear about changes.

#define IFLA_ADDRESS        1
#define IFLA_BROADCAST      2
#define IFLA_IFNAME         3
#define IFLA_MTU            4
#define IFLA_QDISC          6
#define IFLA_STATS          7
#define IFLA_TXQLEN         13
#define IFLA_OPERSTATE      16
#define IFLA_LINKMODE       17
#define IFLA_LINKINFO       18
#define IFLA_IFALIAS        20
#define IFLA_STATS64        23
#define IFLA_GROUP          27
#define IFLA_PROMISCUITY    30
#define IFLA_NUM_TX_QUEUES  31
#define IFLA_NUM_RX_QUEUES  32
#define IFLA_CARRIER        33
#define IFLA_CARRIER_CHANGES 35
#define IFLA_MIN_MTU        50
#define IFLA_MAX_MTU        51
#define IFLA_ALT_IFNAME     53
#define IFLA_PERM_ADDRESS   54

struct ifinfomsg {
    u8 ifi_family, pad;
    u16 ifi_type;
    i32 ifi_index;
    u32 ifi_flags, ifi_change;
};

#define IFA_ADDRESS    1
#define IFA_LOCAL      2
#define IFA_LABEL      3
#define IFA_BROADCAST  4
#define IFA_CACHEINFO  6
#define IFA_FLAGS      8
#define IFA_PROTO      11

struct ifaddrmsg {
    u8 ifa_family, ifa_prefixlen, ifa_flags, ifa_scope;
    u32 ifa_index;
};

struct ifa_cacheinfo {
    u32 prefered, valid, cstamp, tstamp;
};

#define RTA_DST       1
#define RTA_SRC       2
#define RTA_IIF       3
#define RTA_OIF       4
#define RTA_GATEWAY   5
#define RTA_PRIORITY  6
#define RTA_PREFSRC   7
#define RTA_METRICS   8
#define RTA_MULTIPATH 9
#define RTA_CACHEINFO 12
#define RTA_TABLE     15
#define RTA_MARK      16
#define RTA_PREF      20
#define RTA_EXPIRES   23
#define RTAX_MTU      2
#define RTAX_ADVMSS   8
#define RTAX_HOPLIMIT 10

#define RTM_F_CLONED  0x200

struct rtmsg {
    u8 rtm_family, rtm_dst_len, rtm_src_len, rtm_tos, rtm_table, rtm_protocol, rtm_scope, rtm_type;
    u32 rtm_flags;
};

struct rta_cacheinfo {
    u32 clntref, lastuse;
    i32 expires;
    u32 error, used, id, ts, tsage;
};

struct rtnexthop {
    u16 len;
    u8 flags, hops;
    i32 ifindex;
};

#define NDA_DST       1
#define NDA_LLADDR    2
#define NDA_CACHEINFO 3
#define NDA_PROBES    4
#define NDA_IFINDEX   8
#define NTF_PROXY     0x08

struct ndmsg {
    u8 ndm_family, pad1;
    u16 pad2;
    i32 ndm_ifindex;
    u16 ndm_state;
    u8 ndm_flags, ndm_type;
};

struct nda_cacheinfo {
    u32 confirmed, used, updated, refcnt;
};

#define FRA_PRIORITY 6
#define FRA_TABLE    15

struct fib_rule_hdr {
    u8 family, dst_len, src_len, tos, table, res1, res2, action;
    u32 flags;
};

// Messages for everybody -------------------------------------------------------------------
//
// They come from softirqs, too, where nobody can wait for the lock of netlink. So they are
// built at once, while everything is stable, and sent by a thread.

#define MESSAGE_SIZE 1400

struct rt_message {
    struct list_head node;
    struct net* net;
    u32 group;
    usize length;
    u8 data[MESSAGE_SIZE];
};

static LIST_HEAD(messages);
static spinlock_t messages_lock = SPINLOCK_INIT;
static struct work_struct messages_work;

static void send_messages(struct work_struct* work) {
    (void)work;

    for (;;) {
        struct rt_message* m = NULL;

        spin_lock_bh(&messages_lock);

        if (!list_empty(&messages)) {
            m = list_entry(messages.next, struct rt_message, node);
            list_del(&m->node);
        }

        spin_unlock_bh(&messages_lock);

        if (!m) return;

        netlink_broadcast(m->net, NETLINK_ROUTE, m->group, m->data, m->length);
        put_net(m->net);
        kfree(m);
    }
}

static struct rt_message* new_message(struct nl_buffer* buf, struct net* net, u32 group) {
    // Nobody listens any more when it is going away
    if (!maybe_get_net(net)) return NULL;

    struct rt_message* m = kmalloc(sizeof(*m));

    if (!m) {
        put_net(net);
        return NULL;
    }

    INIT_LIST_HEAD(&m->node);
    m->net = net;
    m->group = group;
    *buf = (struct nl_buffer) { .data = m->data, .size = sizeof(m->data) };

    return m;
}

static void queue_message(struct rt_message* m, const struct nl_buffer* buf) {
    if (buf->overflow) {
        put_net(m->net);
        kfree(m);
        return;
    }

    m->length = buf->length;
    spin_lock_bh(&messages_lock);
    list_add_tail(&m->node, &messages);
    spin_unlock_bh(&messages_lock);
    schedule_work(&messages_work);
}

// Attributes ----------------------------------------------------------------------------------

static usize addr_size(int family) {
    return family == AF_INET ? 4 : 16;
}

static void put_addr(struct nl_buffer* buf, u16 type, const struct in6_addr* address, int family) {
    nl_put(buf, type, family == AF_INET ? (const void*)&address->s6_addr32[3] : address, addr_size(family));
}

// Returns whether it is there
static bool get_addr(const struct nl_request* request, usize header, u16 type, int family, struct in6_addr* out) {
    const void* data = nl_find(request, header, type, addr_size(family));

    if (!data) return false;

    if (family == AF_INET) {
        be32_t address;

        memcpy(&address, data, sizeof(address));
        *out = v4_to_in6(address);
    } else {
        memcpy(out, data, sizeof(*out));
    }

    return true;
}

static u32 get_u32(const struct nl_request* request, usize header, u16 type, u32 otherwise) {
    const void* data = nl_find(request, header, type, sizeof(u32));

    if (data)
        memcpy(&otherwise, data, sizeof(otherwise));

    return otherwise;
}

// A name that ends within its attribute
static bool get_name(const struct nl_request* request, usize header, u16 type, char out[IFNAMSIZ]) {
    const char* text = nl_find(request, header, type, 1);

    if (!text) return false;

    usize size = ((const struct nlattr*)text - 1)->nla_len - sizeof(struct nlattr);

    memset(out, 0, IFNAMSIZ);
    memcpy(out, text, size < IFNAMSIZ - 1 ? size : IFNAMSIZ - 1);

    return true;
}

// Ticks in hundredths of a second
static u32 to_clock(u64 ticks) {
    return ticks * 100 / TIMER_HZ;
}

static bool is_dump(const struct nl_request* request) {
    return request->dump;
}

// Interfaces -------------------------------------------------------------------------------------

static void put_link(struct nl_buffer* buf, const struct nlmsghdr* request, u16 type, u16 flags, struct net_device* dev,
                     u32 change) {
    struct ifinfomsg* info = nl_start(buf, request, type, flags, sizeof(*info));
    struct rtnl_link_stats64 stats;
    u32 stats32[24];
    bool up = netif_running(dev);

    info->ifi_type = dev->type;
    info->ifi_index = dev->ifindex;
    info->ifi_flags = dev_get_flags(dev);
    info->ifi_change = change;

    nl_put_string(buf, IFLA_IFNAME, dev->name);
    nl_put_u32(buf, IFLA_TXQLEN, dev->tx_queue_len);
    nl_put_u8(buf, IFLA_OPERSTATE, dev->flags & IFF_LOOPBACK && up ? IF_OPER_UNKNOWN :
              up && netif_carrier_ok(dev) ? IF_OPER_UP : IF_OPER_DOWN);
    nl_put_u8(buf, IFLA_LINKMODE, 0);
    nl_put_u32(buf, IFLA_MTU, dev->mtu);
    nl_put_u32(buf, IFLA_MIN_MTU, dev->min_mtu);
    nl_put_u32(buf, IFLA_MAX_MTU, dev->max_mtu);
    nl_put_u32(buf, IFLA_GROUP, dev->group);
    nl_put_u32(buf, IFLA_PROMISCUITY, dev->promiscuity);
    nl_put_u32(buf, IFLA_NUM_TX_QUEUES, 1);
    nl_put_u32(buf, IFLA_NUM_RX_QUEUES, 1);
    nl_put_u8(buf, IFLA_CARRIER, netif_carrier_ok(dev));
    nl_put_u32(buf, IFLA_CARRIER_CHANGES, dev->carrier_changes);
    nl_put_string(buf, IFLA_QDISC, !up ? "noop" : dev->tx_queue_len ? "pfifo_fast" : "noqueue");

    if (dev->ifalias)
        nl_put_string(buf, IFLA_IFALIAS, dev->ifalias);

    if (dev->addr_len) {
        nl_put(buf, IFLA_ADDRESS, dev->dev_addr, dev->addr_len);
        nl_put(buf, IFLA_BROADCAST, dev->broadcast, dev->addr_len);

        if (dev->type == ARPHRD_ETHER)
            nl_put(buf, IFLA_PERM_ADDRESS, dev->perm_addr, dev->addr_len);
    }

    dev_get_stats(dev, &stats);

    for (u32 i = 0; i < 24; i++)
        stats32[i] = ((u64*)&stats)[i];

    nl_put(buf, IFLA_STATS64, &stats, sizeof(stats));
    nl_put(buf, IFLA_STATS, stats32, sizeof(stats32));
    nl_end(buf);
}

void rtmsg_ifinfo(u16 type, struct net_device* dev, u32 change) {
    struct nl_buffer buf;
    struct rt_message* m = new_message(&buf, dev->net, RTNLGRP_LINK);

    if (!m) return;

    put_link(&buf, NULL, type, 0, dev, change);
    queue_message(m, &buf);
}

static struct net_device* find_link(const struct nl_request* request, int* error) {
    const struct ifinfomsg* info = request->data;
    char name[IFNAMSIZ];
    struct net_device* dev;

    if (info->ifi_index > 0) {
        dev = __dev_get_by_index(request->net, info->ifi_index);
    } else if (get_name(request, sizeof(*info), IFLA_IFNAME, name) ||
               get_name(request, sizeof(*info), IFLA_ALT_IFNAME, name)) {
        dev = __dev_get_by_name(request->net, name);
    } else {
        *error = -EINVAL;
        return NULL;
    }

    if (!dev)
        *error = -ENODEV;

    return dev;
}

static int get_link(struct nl_request* request) {
    struct net_device* dev;
    int error = 0;

    if (is_dump(request)) {
        for_each_netdev(request->net, dev)
            put_link(request->reply, request->header, RTM_NEWLINK, NLM_F_MULTI, dev, 0);
        return 0;
    }

    if (request->length < sizeof(struct ifinfomsg)) return -EINVAL;

    dev = find_link(request, &error);

    if (dev)
        put_link(request->reply, request->header, RTM_NEWLINK, 0, dev, 0);

    return error;
}

static int set_alias(struct net_device* dev, const char* text) {
    usize size = ((const struct nlattr*)text - 1)->nla_len - sizeof(struct nlattr);
    char* alias = NULL;

    while (size && !text[size - 1])
        size--;

    if (size >= 256) return -EINVAL;

    if (size) {
        alias = kzalloc(size + 1);
        if (!alias) return -ENOMEM;

        memcpy(alias, text, size);
    }

    char* old = dev->ifalias;

    rcu_assign_pointer(dev->ifalias, alias);
    synchronize_rcu();
    kfree(old);
    rtmsg_ifinfo(RTM_NEWLINK, dev, 0);

    return 0;
}

static int set_link(struct nl_request* request) {
    const struct ifinfomsg* info = request->data;
    usize header = sizeof(*info);
    char name[IFNAMSIZ];
    int error = 0;

    if (request->length < header) return -EINVAL;

    struct net_device* dev = find_link(request, &error);

    if (!dev) {
        // There are no kinds of interfaces that programs could create
        return request->header->nlmsg_type == RTM_NEWLINK && (request->header->nlmsg_flags & NLM_F_CREATE) ?
               -EOPNOTSUPP : error;
    }

    if (request->header->nlmsg_flags & NLM_F_EXCL) return -EEXIST;

    const u8* address = nl_find(request, header, IFLA_ADDRESS, dev->addr_len ? dev->addr_len : 1);
    const void* broadcast = nl_find(request, header, IFLA_BROADCAST, dev->addr_len ? dev->addr_len : 1);
    const char* alias = nl_find(request, header, IFLA_IFALIAS, 0);

    if (address)
        error = dev_set_mac_address(dev, address);
    if (!error)
        error = dev_set_mtu(dev, get_u32(request, header, IFLA_MTU, dev->mtu));
    if (!error && info->ifi_index > 0 && get_name(request, header, IFLA_IFNAME, name) && name[0])
        error = dev_change_name(dev, name);
    if (!error && alias)
        error = set_alias(dev, alias);
    if (error) return error;

    if (broadcast && dev->addr_len)
        memcpy(dev->broadcast, broadcast, dev->addr_len);

    u32 length = get_u32(request, header, IFLA_TXQLEN, dev->tx_queue_len);

    // Without a queue there is no lock either, so that cannot change
    if (!length != !dev->tx_queue_len) return -EINVAL;

    dev->tx_queue_len = length;
    dev->group = get_u32(request, header, IFLA_GROUP, dev->group);

    if (info->ifi_flags || info->ifi_change) {
        u32 mask = info->ifi_change ? info->ifi_change : ~0U;

        error = dev_change_flags(dev, (info->ifi_flags & mask) | (dev->flags & ~mask));
    }

    return error;
}

// Addresses -----------------------------------------------------------------------------------------

static void put_ifaddr(struct nl_buffer* buf, const struct nlmsghdr* request, u16 type, u16 flags,
                       const struct inet_ifaddr* ifa) {
    struct ifaddrmsg* msg = nl_start(buf, request, type, flags, sizeof(*msg));
    u32 passed = (timer_ticks() - ifa->tstamp) / TIMER_HZ;
    bool v4 = ifa->family == AF_INET;
    struct ifa_cacheinfo info = {
        .prefered = ifa->preferred_lft, .valid = ifa->valid_lft, .cstamp = to_clock(ifa->cstamp),
        .tstamp = to_clock(ifa->tstamp),
    };

    if (info.prefered != INFINITY_LIFE_TIME)
        info.prefered = info.prefered > passed ? info.prefered - passed : 0;
    if (info.valid != INFINITY_LIFE_TIME)
        info.valid = info.valid > passed ? info.valid - passed : 0;

    msg->ifa_family = ifa->family;
    msg->ifa_prefixlen = ifa->prefix_len;
    msg->ifa_flags = ifa->flags;
    msg->ifa_scope = ifa->scope;
    msg->ifa_index = ifa->dev->ifindex;

    put_addr(buf, IFA_ADDRESS, &ifa->address, ifa->family);

    if (v4 || !ipv6_addr_equal(&ifa->address, &ifa->local))
        put_addr(buf, IFA_LOCAL, &ifa->local, ifa->family);
    if (v4 && ifa->broadcast)
        nl_put_u32(buf, IFA_BROADCAST, ifa->broadcast);
    if (v4 && ifa->label[0])
        nl_put_string(buf, IFA_LABEL, ifa->label);
    if (ifa->proto)
        nl_put_u8(buf, IFA_PROTO, ifa->proto);

    nl_put_u32(buf, IFA_FLAGS, ifa->flags);
    nl_put(buf, IFA_CACHEINFO, &info, sizeof(info));
    nl_end(buf);
}

void rtmsg_ifa(u16 type, struct inet_ifaddr* ifa) {
    struct nl_buffer buf;
    struct rt_message* m = new_message(&buf, ifa->dev->net, ifa->family == AF_INET ? RTNLGRP_IPV4_IFADDR : RTNLGRP_IPV6_IFADDR);

    if (!m) return;

    put_ifaddr(&buf, NULL, type, 0, ifa);
    queue_message(m, &buf);
}

static void dump_addrs(struct nl_request* request, int family, u32 ifindex) {
    struct net_device* dev;
    struct inet_ifaddr* ifa;

    for_each_netdev(request->net, dev) {
        if (!dev->ip_ptr || (ifindex && (u32)dev->ifindex != ifindex)) continue;

        list_for_each_entry(ifa, &dev->ip_ptr->addrs, node) {
            if (ifa->family == family)
                put_ifaddr(request->reply, request->header, RTM_NEWADDR, NLM_F_MULTI, ifa);
        }
    }
}

static int get_addrs(struct nl_request* request) {
    const struct ifaddrmsg* msg = request->data;
    int family = request->length ? msg->ifa_family : AF_UNSPEC;
    u32 ifindex = request->length >= sizeof(*msg) ? msg->ifa_index : 0;
    struct in6_addr address;

    if (is_dump(request)) {
        if (family == AF_UNSPEC || family == AF_INET)
            dump_addrs(request, AF_INET, ifindex);
        if (family == AF_UNSPEC || family == AF_INET6)
            dump_addrs(request, AF_INET6, ifindex);
        return 0;
    }

    if (request->length < sizeof(*msg)) return -EINVAL;
    if (family != AF_INET6) return -EOPNOTSUPP;
    if (!get_addr(request, sizeof(*msg), IFA_LOCAL, family, &address) &&
        !get_addr(request, sizeof(*msg), IFA_ADDRESS, family, &address)) return -EINVAL;

    struct net_device* dev;

    for_each_netdev(request->net, dev) {
        struct inet_ifaddr* ifa = ifindex && (u32)dev->ifindex != ifindex ? NULL : inet_find_ifaddr(dev, &address, -1);

        if (ifa) {
            put_ifaddr(request->reply, request->header, RTM_NEWADDR, 0, ifa);
            return 0;
        }
    }

    return -EADDRNOTAVAIL;
}

static int read_ifaddr(struct nl_request* request, struct net_device** dev, struct in6_addr* local,
                       struct in6_addr* address, bool* has_address) {
    const struct ifaddrmsg* msg = request->data;

    if (request->length < sizeof(*msg)) return -EINVAL;
    if (msg->ifa_family != AF_INET && msg->ifa_family != AF_INET6) return -EOPNOTSUPP;
    if (msg->ifa_prefixlen > addr_size(msg->ifa_family) * 8) return -EINVAL;

    *dev = __dev_get_by_index(request->net, msg->ifa_index);

    if (!*dev) return -ENODEV;

    bool has_local = get_addr(request, sizeof(*msg), IFA_LOCAL, msg->ifa_family, local);

    *has_address = get_addr(request, sizeof(*msg), IFA_ADDRESS, msg->ifa_family, address);

    if (!has_local && !*has_address) return -EINVAL;
    if (!has_local && msg->ifa_family == AF_INET && request->header->nlmsg_type == RTM_NEWADDR) return -EINVAL;

    if (!has_local)
        *local = *address;
    if (!*has_address)
        *address = *local;

    return 0;
}

static void set_lifetime(struct inet_ifaddr* ifa, const struct ifa_cacheinfo* info) {
    ifa->tstamp = timer_ticks();
    ifa->valid_lft = info->valid;
    ifa->preferred_lft = info->prefered;
    ifa->flags &= ~(IFA_F_PERMANENT | IFA_F_DEPRECATED);

    if (info->valid == INFINITY_LIFE_TIME)
        ifa->flags |= IFA_F_PERMANENT;
    if (!info->prefered)
        ifa->flags |= IFA_F_DEPRECATED;
}

static int new_addr(struct nl_request* request) {
    const struct ifaddrmsg* msg = request->data;
    u16 nlflags = request->header->nlmsg_flags;
    struct in6_addr local, address;
    struct ifa_cacheinfo info = { INFINITY_LIFE_TIME, INFINITY_LIFE_TIME, 0, 0 };
    struct net_device* dev;
    bool has_address;
    int error = read_ifaddr(request, &dev, &local, &address, &has_address);

    if (error) return error;

    const void* times = nl_find(request, sizeof(*msg), IFA_CACHEINFO, sizeof(info));

    if (times)
        memcpy(&info, times, sizeof(info));
    if (!info.valid || info.prefered > info.valid) return -EINVAL;
    if (inet_addr_any(&local) || inet_addr_is_multicast(&local)) return msg->ifa_family == AF_INET ? -EINVAL : -EADDRNOTAVAIL;

    u32 flags = get_u32(request, sizeof(*msg), IFA_FLAGS, msg->ifa_flags) & (IFA_F_NODAD | IFA_F_NOPREFIXROUTE |
                                                                             IFA_F_HOMEADDRESS | IFA_F_OPTIMISTIC);
    struct inet_ifaddr* ifa = inet_find_ifaddr(dev, &local, msg->ifa_prefixlen);

    if (ifa) {
        if ((nlflags & NLM_F_EXCL) || !(nlflags & NLM_F_REPLACE)) return -EEXIST;

        set_lifetime(ifa, &info);
        inet_ifaddr_changed(ifa);
        return 0;
    }

    ifa = inet_alloc_ifaddr(dev, msg->ifa_family);

    if (!ifa) return -ENOBUFS;

    ifa->local = local;
    ifa->address = address;
    ifa->prefix_len = msg->ifa_prefixlen;
    ifa->flags |= flags;
    ifa->scope = msg->ifa_scope;
    set_lifetime(ifa, &info);

    // For IPv6 it follows from the address
    if (msg->ifa_family == AF_INET6) {
        ifa->scope = ipv6_addr_is_loopback(&local) ? RT_SCOPE_HOST : ipv6_addr_is_linklocal(&local) ? RT_SCOPE_LINK :
                     RT_SCOPE_UNIVERSE;
    } else {
        ifa->broadcast = get_u32(request, sizeof(*msg), IFA_BROADCAST, 0);
        get_name(request, sizeof(*msg), IFA_LABEL, ifa->label);
    }

    return inet_insert_ifaddr(ifa);
}

static int del_addr(struct nl_request* request) {
    const struct ifaddrmsg* msg = request->data;
    struct in6_addr local, address;
    struct net_device* dev;
    struct inet_ifaddr* ifa;
    char label[IFNAMSIZ];
    bool has_address;
    int error = read_ifaddr(request, &dev, &local, &address, &has_address);

    if (error) return error;
    if (!dev->ip_ptr) return -EADDRNOTAVAIL;

    bool has_label = get_name(request, sizeof(*msg), IFA_LABEL, label);

    list_for_each_entry(ifa, &dev->ip_ptr->addrs, node) {
        if (ifa->family != msg->ifa_family || !ipv6_addr_equal(&ifa->local, &local)) continue;
        if (has_label && ifa->family == AF_INET && strcmp(ifa->label, label)) continue;
        if (has_address && ifa->prefix_len != msg->ifa_prefixlen) continue;

        inet_del_ifaddr(ifa);

        return 0;
    }

    return -EADDRNOTAVAIL;
}

// Routes ----------------------------------------------------------------------------------------------

static void put_metrics(struct nl_buffer* buf, const struct fib_info* f) {
    if (!f->mtu && !f->advmss && !f->hoplimit) return;

    usize start = buf->length;

    nl_put(buf, RTA_METRICS | 0x8000, NULL, 0);

    if (f->mtu)
        nl_put_u32(buf, RTAX_MTU, f->mtu);
    if (f->advmss)
        nl_put_u32(buf, RTAX_ADVMSS, f->advmss);
    if (f->hoplimit)
        nl_put_u32(buf, RTAX_HOPLIMIT, f->hoplimit);

    // Its length is that of all that is inside
    if (!buf->overflow)
        ((struct nlattr*)(buf->data + start))->nla_len = buf->length - start;
}

static void put_route(struct nl_buffer* buf, const struct nlmsghdr* request, u16 type, u16 flags,
                      const struct fib_info* f) {
    struct rtmsg* msg = nl_start(buf, request, type, flags, sizeof(*msg));

    msg->rtm_family = f->family;
    msg->rtm_dst_len = f->dst_len;
    msg->rtm_tos = f->tos;
    msg->rtm_table = f->table < 256 ? f->table : RT_TABLE_UNSPEC;
    msg->rtm_protocol = f->protocol;
    msg->rtm_scope = f->family == AF_INET ? f->scope : RT_SCOPE_UNIVERSE;
    msg->rtm_type = f->type;
    msg->rtm_flags = f->flags;

    if (f->dev && !netif_carrier_ok(f->dev))
        msg->rtm_flags |= RTNH_F_LINKDOWN;

    nl_put_u32(buf, RTA_TABLE, f->table);

    if (f->dst_len)
        put_addr(buf, RTA_DST, &f->dst, f->family);
    if (f->metric)
        nl_put_u32(buf, RTA_PRIORITY, f->metric);
    if (!inet_addr_any(&f->prefsrc))
        put_addr(buf, RTA_PREFSRC, &f->prefsrc, f->family);
    if (!inet_addr_any(&f->gateway))
        put_addr(buf, RTA_GATEWAY, &f->gateway, f->family);
    if (f->dev)
        nl_put_u32(buf, RTA_OIF, f->dev->ifindex);
    else if (f->family == AF_INET6 && f->net->loopback_dev)
        nl_put_u32(buf, RTA_OIF, f->net->loopback_dev->ifindex);

    put_metrics(buf, f);

    if (f->family == AF_INET6) {
        struct rta_cacheinfo info = { 0 };

        if (f->expires)
            info.expires = f->expires > timer_ticks() ? to_clock(f->expires - timer_ticks()) : 0;

        nl_put(buf, RTA_CACHEINFO, &info, sizeof(info));
        nl_put_u8(buf, RTA_PREF, 0);
    }

    nl_end(buf);
}

void rtmsg_fib(u16 type, struct fib_info* f) {
    struct nl_buffer buf;
    struct rt_message* m = new_message(&buf, f->net, f->family == AF_INET ? RTNLGRP_IPV4_ROUTE : RTNLGRP_IPV6_ROUTE);

    if (!m) return;

    put_route(&buf, NULL, type, 0, f);
    queue_message(m, &buf);
}

static void dump_routes(struct nl_request* request, int family, u32 table) {
    struct fib_info* f;

    list_for_each_entry(f, &fib_list, node) {
        if (f->net == request->net && f->family == family && (!table || f->table == table))
            put_route(request->reply, request->header, RTM_NEWROUTE, NLM_F_MULTI, f);
    }
}

// Which way a packet would go
static int find_route(struct nl_request* request) {
    const struct rtmsg* msg = request->data;
    usize header = sizeof(*msg);
    int family = msg->rtm_family;
    struct flowi fl = { .net = request->net, .tos = msg->rtm_tos };
    struct dst_entry* dst;

    if (family != AF_INET && family != AF_INET6) return -EOPNOTSUPP;

    fl.saddr = fl.daddr = family == AF_INET ? v4_to_in6(0) : in6addr_any;
    get_addr(request, header, RTA_DST, family, &fl.daddr);
    get_addr(request, header, RTA_SRC, family, &fl.saddr);
    fl.oif = get_u32(request, header, RTA_OIF, 0);
    fl.mark = get_u32(request, header, RTA_MARK, 0);

    if (fl.oif && !__dev_get_by_index(request->net, fl.oif)) return -ENODEV;

    int error = route_output(&fl, &dst);

    if (error) return error;

    struct nl_buffer* buf = request->reply;
    struct rtmsg* answer = nl_start(buf, request->header, RTM_NEWROUTE, 0, sizeof(*answer));

    answer->rtm_family = family;
    answer->rtm_dst_len = addr_size(family) * 8;
    answer->rtm_tos = fl.tos;
    answer->rtm_table = dst->type == RTN_LOCAL ? RT_TABLE_LOCAL : RT_TABLE_MAIN;
    answer->rtm_type = dst->type;
    answer->rtm_flags = family == AF_INET ? RTM_F_CLONED : 0;
    nl_put_u32(buf, RTA_TABLE, answer->rtm_table);
    put_addr(buf, RTA_DST, &fl.daddr, family);
    nl_put_u32(buf, RTA_OIF, dst->dev->ifindex);
    put_addr(buf, RTA_PREFSRC, &fl.saddr, family);

    if (!inet_addr_any(&dst->gateway))
        put_addr(buf, RTA_GATEWAY, &dst->gateway, family);

    struct fib_info learned = { .mtu = dst->mtu, .advmss = dst->advmss, .hoplimit = dst->hoplimit };
    struct rta_cacheinfo info = { 0 };

    put_metrics(buf, &learned);

    if (dst->mtu_expires > timer_ticks())
        info.expires = to_clock(dst->mtu_expires - timer_ticks());

    nl_put(buf, RTA_CACHEINFO, &info, sizeof(info));
    nl_end(buf);
    dst_release(dst);

    return 0;
}

static int get_route(struct nl_request* request) {
    const struct rtmsg* msg = request->data;
    int family = request->length ? msg->rtm_family : AF_UNSPEC;
    bool complete = request->length >= sizeof(*msg);
    u32 table = complete ? get_u32(request, sizeof(*msg), RTA_TABLE, msg->rtm_table) : 0;

    if (is_dump(request)) {
        // The cache, which does not exist any more
        if (complete && (msg->rtm_flags & RTM_F_CLONED)) return 0;

        if (family == AF_UNSPEC || family == AF_INET)
            dump_routes(request, AF_INET, table);
        if (family == AF_UNSPEC || family == AF_INET6)
            dump_routes(request, AF_INET6, table);
        return 0;
    }

    return complete ? find_route(request) : -EINVAL;
}

static int change_route(struct nl_request* request) {
    const struct rtmsg* msg = request->data;
    usize header = sizeof(*msg);
    bool add = request->header->nlmsg_type == RTM_NEWROUTE;

    if (request->length < header) return -EINVAL;

    int family = msg->rtm_family;

    if (family != AF_INET && family != AF_INET6) return -EOPNOTSUPP;
    if (msg->rtm_dst_len > addr_size(family) * 8 || msg->rtm_type > RTN_MAX) return -EINVAL;
    if (msg->rtm_src_len) return -EOPNOTSUPP;

    struct fib_info f = {
        .net = request->net, .family = family, .dst_len = msg->rtm_dst_len, .tos = msg->rtm_tos, .protocol = msg->rtm_protocol,
        .scope = msg->rtm_scope, .type = msg->rtm_type, .flags = msg->rtm_flags & RTNH_F_ONLINK,
        .dst = family == AF_INET ? v4_to_in6(0) : in6addr_any,
    };
    int oif = get_u32(request, header, RTA_OIF, 0);
    const struct rtnexthop* hop = nl_find(request, header, RTA_MULTIPATH, sizeof(*hop));

    f.table = get_u32(request, header, RTA_TABLE, msg->rtm_table);
    f.metric = get_u32(request, header, RTA_PRIORITY, 0);
    get_addr(request, header, RTA_DST, family, &f.dst);
    get_addr(request, header, RTA_GATEWAY, family, &f.gateway);
    get_addr(request, header, RTA_PREFSRC, family, &f.prefsrc);

    if (hop) {
        usize size = ((const struct nlattr*)hop - 1)->nla_len - sizeof(struct nlattr);

        // Only one way to each place
        if (hop->len < sizeof(*hop) || hop->len > size) return -EINVAL;
        if (NLMSG_ALIGN(hop->len) < size) return -EOPNOTSUPP;

        struct nl_request inner = { request->net, request->header, hop, hop->len, NULL };

        get_addr(&inner, sizeof(*hop), RTA_GATEWAY, family, &f.gateway);
        oif = hop->ifindex;
        f.flags |= hop->flags & RTNH_F_ONLINK;
    }

    const struct nlattr* metrics = nl_find(request, header, RTA_METRICS, 0);

    if (metrics) {
        struct nl_request inner = { request->net, request->header, metrics, (metrics - 1)->nla_len - sizeof(*metrics), NULL };

        f.mtu = get_u32(&inner, 0, RTAX_MTU, 0);
        f.advmss = get_u32(&inner, 0, RTAX_ADVMSS, 0);
        f.hoplimit = get_u32(&inner, 0, RTAX_HOPLIMIT, 0);
    }

    if (oif) {
        f.dev = __dev_get_by_index(request->net, oif);

        if (!f.dev) return -ENODEV;
    }

    if (!add) return fib_del(&f);

    u32 expires = get_u32(request, header, RTA_EXPIRES, 0);

    if (expires && expires != INFINITY_LIFE_TIME)
        f.expires = timer_ticks() + (u64)expires * TIMER_HZ;
    if (!f.type)
        f.type = RTN_UNICAST;

    // The way to a gateway can say which interface it is
    return fib_add(&f, request->header->nlmsg_flags & (NLM_F_CREATE | NLM_F_EXCL | NLM_F_REPLACE | NLM_F_APPEND));
}

// Neighbours ----------------------------------------------------------------------------------------------

static void put_neigh(struct nl_buffer* buf, const struct nlmsghdr* request, u16 type, u16 flags,
                      const struct neighbour* n) {
    struct ndmsg* msg = nl_start(buf, request, type, flags, sizeof(*msg));
    int family = ipv6_addr_v4mapped(&n->key) ? AF_INET : AF_INET6;
    u64 now = timer_ticks();
    struct nda_cacheinfo info = {
        .confirmed = to_clock(now - n->confirmed), .used = to_clock(now - n->used),
        .updated = to_clock(now - n->updated), .refcnt = n->refs - 1,
    };

    msg->ndm_family = family;
    msg->ndm_ifindex = n->dev->ifindex;
    msg->ndm_state = n->state;
    msg->ndm_flags = n->flags;
    msg->ndm_type = n->state & NUD_NOARP ? RTN_LOCAL : RTN_UNICAST;
    put_addr(buf, NDA_DST, &n->key, family);

    if (n->state & NUD_VALID)
        nl_put(buf, NDA_LLADDR, n->ha, n->dev->addr_len);

    nl_put_u32(buf, NDA_PROBES, n->probes);
    nl_put(buf, NDA_CACHEINFO, &info, sizeof(info));
    nl_end(buf);
}

void rtmsg_neigh(u16 type, struct neighbour* n) {
    struct nl_buffer buf;
    struct rt_message* m = new_message(&buf, n->dev->net, RTNLGRP_NEIGH);

    if (!m) return;

    put_neigh(&buf, NULL, type, 0, n);
    queue_message(m, &buf);
}

struct neigh_dump {
    struct nl_request* request;
    int family, ifindex;
};

static void dump_neigh(struct neighbour* n, void* arg) {
    struct neigh_dump* dump = arg;

    if (dump->family && dump->family != (ipv6_addr_v4mapped(&n->key) ? AF_INET : AF_INET6)) return;
    if (dump->request->net != n->dev->net) return;
    if (dump->ifindex && dump->ifindex != n->dev->ifindex) return;

    put_neigh(dump->request->reply, dump->request->header, RTM_NEWNEIGH, NLM_F_MULTI, n);
}

static int change_neigh(struct nl_request* request) {
    const struct ndmsg* msg = request->data;
    u16 type = request->header->nlmsg_type;
    struct in6_addr key;

    if (request->length < sizeof(*msg)) return -EINVAL;

    int family = msg->ndm_family;
    struct net_device* dev = __dev_get_by_index(request->net, msg->ndm_ifindex);

    if (family != AF_INET && family != AF_INET6) return -EOPNOTSUPP;
    if (!dev) return msg->ndm_ifindex ? -ENODEV : -EINVAL;
    if (!get_addr(request, sizeof(*msg), NDA_DST, family, &key)) return -EINVAL;
    if (msg->ndm_flags & NTF_PROXY) return -EOPNOTSUPP;
    if (type == RTM_DELNEIGH) return neigh_delete(&key, dev);

    struct neighbour* n = neigh_lookup(&key, dev, false);

    if (type == RTM_GETNEIGH) {
        if (!n) return -ENOENT;

        put_neigh(request->reply, request->header, RTM_NEWNEIGH, 0, n);
        neigh_release(n);
        return 0;
    }

    u16 flags = request->header->nlmsg_flags;
    const u8* ha = nl_find(request, sizeof(*msg), NDA_LLADDR, dev->addr_len);

    if (n && (flags & NLM_F_EXCL)) {
        neigh_release(n);
        return -EEXIST;
    }

    if (!n && !(flags & NLM_F_CREATE)) return -ENOENT;
    if (!n)
        n = neigh_lookup(&key, dev, true);
    if (!n) return -ENOBUFS;

    neigh_update(n, ha, msg->ndm_state, NEIGH_UPDATE_F_ADMIN | (flags & NLM_F_REPLACE || !(n->state & NUD_VALID) ?
                                                                NEIGH_UPDATE_F_OVERRIDE : 0));
    neigh_release(n);

    return 0;
}

static int get_neigh(struct nl_request* request) {
    const struct ndmsg* msg = request->data;
    struct neigh_dump dump = { .request = request };

    if (!is_dump(request)) return change_neigh(request);

    if (request->length)
        dump.family = msg->ndm_family;

    if (request->length >= sizeof(*msg)) {
        if (msg->ndm_flags & NTF_PROXY) return 0;

        dump.ifindex = get_u32(request, sizeof(*msg), NDA_IFINDEX, msg->ndm_ifindex);
    }

    neigh_for_each(dump_neigh, &dump);

    return 0;
}

// The order of the tables is fixed, but tools want to see it ---------------------------------------------------

static int get_rules(struct nl_request* request) {
    static const u32 rules[][2] = { { 0, RT_TABLE_LOCAL }, { 32766, RT_TABLE_MAIN }, { 32767, RT_TABLE_DEFAULT } };
    int family = request->length ? *(const u8*)request->data : AF_UNSPEC;

    if (!is_dump(request)) return -EOPNOTSUPP;

    for (int f = AF_INET; f <= AF_INET6; f += AF_INET6 - AF_INET) {
        if (family && family != f) continue;

        for (int i = 0; i < (f == AF_INET ? 3 : 2); i++) {
            struct fib_rule_hdr* rule = nl_start(request->reply, request->header, RTM_GETRULE - 2, NLM_F_MULTI,
                                                 sizeof(*rule));

            rule->family = f;
            rule->table = rules[i][1];
            rule->action = 1;       // look it up there
            nl_put_u32(request->reply, FRA_TABLE, rules[i][1]);
            nl_put_u32(request->reply, FRA_PRIORITY, rules[i][0]);
            nl_end(request->reply);
        }
    }

    return 0;
}

static int run(struct nl_request* request) {
    // Types come in groups of NEW, DEL, GET and SET. For GET, one of the two flags is enough for a
    // list; for the others, they mean something else.
    request->dump = (request->header->nlmsg_type & 3) == 2 && (request->header->nlmsg_flags & NLM_F_DUMP);

    switch (request->header->nlmsg_type) {
    case RTM_GETLINK:  return get_link(request);
    case RTM_NEWLINK:
    case RTM_SETLINK:  return set_link(request);
    case RTM_GETADDR:  return get_addrs(request);
    case RTM_NEWADDR:  return new_addr(request);
    case RTM_DELADDR:  return del_addr(request);
    case RTM_GETROUTE: return get_route(request);
    case RTM_NEWROUTE:
    case RTM_DELROUTE: return change_route(request);
    case RTM_GETNEIGH: return get_neigh(request);
    case RTM_NEWNEIGH:
    case RTM_DELNEIGH: return change_neigh(request);
    case RTM_GETRULE:  return get_rules(request);
    // Of everything else there is nothing
    default:           return is_dump(request) ? 0 : -EOPNOTSUPP;
    }
}

static int rtnetlink_request(struct nl_request* request) {
    u16 type = request->header->nlmsg_type;

    if (type > RTM_MAX) return -EOPNOTSUPP;

    // The two lowest bits tell NEW, DEL, GET and SET apart
    if ((type & 3) != 2 && !net_capable(request->net, CAP_NET_ADMIN)) return -EPERM;

    rtnl_lock();

    int error = run(request);

    rtnl_unlock();

    return error;
}

static struct netlink_protocol route = {
    .protocol = NETLINK_ROUTE,
    .groups = RTNLGRP_MAX,
    .user_multicast = true,
    .request = rtnetlink_request,
};

static int rtnetlink_init(void) {
    init_work(&messages_work, send_messages);

    return netlink_register(&route);
}

// Before the first interface
subsys_initcall(rtnetlink_init);

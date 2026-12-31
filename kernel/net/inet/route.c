#include <nucleus/mem/slab.h>
#include <nucleus/net/ip.h>
#include <nucleus/time/timer.h>

// Decides where packets go, from the list of routes and what is known about the paths

#define PMTU_BUCKETS 64
#define PMTU_MAX     1024           // paths to remember
#define PMTU_EXPIRES (600 * TIMER_HZ)

// Rises with every change of routes or addresses, and makes old results worthless
static u32 genid = 1;

struct path_mtu {
    struct list_head node;
    u64 net;                        // number of the namespace, which can be gone
    struct in6_addr daddr;
    u32 mtu;
    u64 expires;
};

static struct list_head paths[PMTU_BUCKETS];
static u32 nr_paths = 0;
static spinlock_t paths_lock = SPINLOCK_INIT;

void rt_cache_flush(void) {
    __atomic_add_fetch(&genid, 1, __ATOMIC_ACQ_REL);
}

struct dst_entry* dst_alloc(struct net_device* dev, u8 type) {
    struct dst_entry* dst = kzalloc(sizeof(*dst));

    if (!dst) return NULL;

    dst->refs = 1;
    dst->dev = dev_hold(dev);
    dst->type = type;
    dst->genid = __atomic_load_n(&genid, __ATOMIC_ACQUIRE);

    return dst;
}

void dst_release(struct dst_entry* dst) {
    if (!dst || __atomic_sub_fetch(&dst->refs, 1, __ATOMIC_ACQ_REL)) return;

    dev_put(dst->dev);
    kfree(dst);
}

bool dst_check(const struct dst_entry* dst) {
    return dst->genid == __atomic_load_n(&genid, __ATOMIC_ACQUIRE) &&
           (!dst->mtu || !dst->mtu_expires || (i64)(timer_ticks() - dst->mtu_expires) < 0);
}

u32 dst_mtu(const struct dst_entry* dst) {
    return dst->mtu && dst->mtu < dst->dev->mtu ? dst->mtu : dst->dev->mtu;
}

// The MTU of paths -----------------------------------------------------------------------

static struct list_head* path_bucket(const struct in6_addr* daddr) {
    u32 hash = (daddr->s6_addr32[0] ^ daddr->s6_addr32[1] ^ daddr->s6_addr32[2] ^ daddr->s6_addr32[3]) * 0x9E3779B1U;
    struct list_head* bucket = &paths[hash >> 26];

    if (!bucket->next)
        INIT_LIST_HEAD(bucket);

    return bucket;
}

static struct path_mtu* find_path(const struct net* net, const struct in6_addr* daddr) {
    struct list_head* bucket = path_bucket(daddr);
    struct path_mtu* p;
    struct path_mtu* tmp;

    list_for_each_entry_safe(p, tmp, bucket, node) {
        if ((i64)(timer_ticks() - p->expires) >= 0) {
            list_del(&p->node);
            nr_paths--;
            kfree(p);
        } else if (p->net == net->ns.id && ipv6_addr_equal(&p->daddr, daddr)) {
            return p;
        }
    }

    return NULL;
}

void ip_update_pmtu(const struct net* net, const struct in6_addr* daddr, u32 mtu) {
    u32 min = ipv6_addr_v4mapped(daddr) ? 552 : IPV6_MIN_MTU;

    if (mtu < min)
        mtu = min;

    spin_lock_bh(&paths_lock);

    struct path_mtu* p = find_path(net, daddr);

    if (!p && nr_paths < PMTU_MAX && (p = kzalloc(sizeof(*p)))) {
        p->net = net->ns.id;
        p->daddr = *daddr;
        list_add(&p->node, path_bucket(daddr));
        nr_paths++;
    }

    // Only down, until it is forgotten
    if (p && (!p->mtu || mtu < p->mtu)) {
        p->mtu = mtu;
        p->expires = timer_ticks() + PMTU_EXPIRES;
    }

    spin_unlock_bh(&paths_lock);
    rt_cache_flush();
}

static void set_mtu(struct dst_entry* dst, const struct in6_addr* daddr, const struct fib_info* f) {
    struct in_device* in_dev = in_dev_get_rcu(dst->dev);
    const struct net* net = dst->dev->net;

    dst->mtu = f ? f->mtu : 0;
    dst->advmss = f ? f->advmss : 0;
    dst->hoplimit = f ? f->hoplimit : 0;

    if (in_dev && in_dev->cnf6.mtu6 && !ipv6_addr_v4mapped(daddr) && (!dst->mtu || dst->mtu > in_dev->cnf6.mtu6))
        dst->mtu = in_dev->cnf6.mtu6;

    if (!nr_paths) return;

    spin_lock_bh(&paths_lock);

    struct path_mtu* p = find_path(net, daddr);

    if (p && (!dst->mtu || p->mtu < dst->mtu)) {
        dst->mtu = p->mtu;
        dst->mtu_expires = p->expires;
    }

    spin_unlock_bh(&paths_lock);
}

// Routes -------------------------------------------------------------------------------------

static struct net_device* any_multicast_dev(const struct net* net) {
    struct net_device* dev;

    for_each_netdev_rcu(net, dev) {
        if (netif_running(dev) && (dev->flags & IFF_MULTICAST) && !(dev->flags & IFF_LOOPBACK)) return dev;
    }

    return netif_running(net->loopback_dev) ? net->loopback_dev : NULL;
}

// The interface for packets to a group or to everybody
static struct net_device* choose_dev(const struct flowi* fl, bool multicast) {
    struct fib_info* f;

    if (fl->oif) return __dev_get_by_index(fl->net, fl->oif);

    if (!inet_addr_any(&fl->saddr)) {
        struct net_device* dev = inet_addr_dev(fl->net, &fl->saddr, NULL);

        if (dev) return dev;
    }

    if (!fib_table_lookup(RT_TABLE_MAIN, fl, &f) && f->dev) return f->dev;

    return multicast && flow_family(fl) == AF_INET6 ? any_multicast_dev(fl->net) : NULL;
}

static int choose_source(struct flowi* fl, struct net_device* dev, const struct in6_addr* next, u8 scope) {
    if (!inet_addr_any(&fl->saddr)) return 0;

    if (flow_family(fl) == AF_INET6) return ipv6_dev_get_saddr(dev, &fl->daddr, &fl->saddr);

    fl->saddr = v4_to_in6(inet_select_addr(dev, in6_to_v4(next), scope));

    return 0;
}

int route_output(struct flowi* fl, struct dst_entry** out) {
    bool v4 = flow_family(fl) == AF_INET;
    struct fib_info* f = NULL;
    struct net_device* dev = NULL;
    struct in6_addr gateway = { 0 };
    u8 type = RTN_UNICAST;
    int error;

    // To nowhere means to this machine
    if (inet_addr_any(&fl->daddr)) {
        fl->daddr = !inet_addr_any(&fl->saddr) ? fl->saddr : v4 ? v4_to_in6(htonl(0x7F000001)) : in6addr_loopback;
        fl->oif = 0;
    }

    bool broadcast = v4 && in6_to_v4(&fl->daddr) == INADDR_BROADCAST;

    if (inet_addr_is_multicast(&fl->daddr) || broadcast) {
        dev = choose_dev(fl, !broadcast);
        type = broadcast ? RTN_BROADCAST : RTN_MULTICAST;

        if (!dev) return fl->oif ? -ENODEV : -ENETUNREACH;
        if (!netif_running(dev)) return -ENETDOWN;
    } else {
        error = fib_lookup(fl, &f);

        // With an interface, everybody is assumed to be there
        if (error == -ENETUNREACH && v4 && fl->oif) {
            f = NULL;
            dev = __dev_get_by_index(fl->net, fl->oif);

            if (!dev) return -ENODEV;
            if (!netif_running(dev)) return -ENETDOWN;
        } else if (error) {
            SNMP_INC(IP_OUTNOROUTES);
            return error;
        } else {
            type = f->type;
            dev = f->dev;
            gateway = f->gateway;
        }
    }

    if (type == RTN_LOCAL) {
        if (inet_addr_any(&fl->saddr))
            fl->saddr = f && !inet_addr_any(&f->prefsrc) ? f->prefsrc : fl->daddr;
    } else {
        if (f && !inet_addr_any(&f->prefsrc) && inet_addr_any(&fl->saddr))
            fl->saddr = f->prefsrc;

        error = choose_source(fl, dev, inet_addr_any(&gateway) ? &fl->daddr : &gateway,
                              f && f->scope < RT_SCOPE_LINK ? RT_SCOPE_UNIVERSE : RT_SCOPE_LINK);

        if (error) return error;
    }

    struct dst_entry* dst = dst_alloc(type == RTN_LOCAL ? fl->net->loopback_dev : dev, type);

    if (!dst) return -ENOMEM;

    // An address with a scope only makes sense together with its interface
    if (type == RTN_LOCAL && !v4 && ipv6_addr_is_linklocal(&fl->daddr))
        dst->loop_iif = dev->ifindex;

    dst->gateway = gateway;
    set_mtu(dst, &fl->daddr, f);
    *out = dst;

    return 0;
}

// Addresses that must not be the sender of a packet from outside
static bool is_martian(const struct sk_buff* skb, const struct in6_addr* saddr) {
    if (inet_addr_is_multicast(saddr)) return true;
    if (skb->dev->flags & IFF_LOOPBACK) return false;

    if (ipv6_addr_v4mapped(saddr))
        return in6_to_v4(saddr) == INADDR_BROADCAST || ipv4_is_loopback(in6_to_v4(saddr));

    return ipv6_addr_is_loopback(saddr);
}

int route_input(struct sk_buff* skb, const struct in6_addr* saddr, const struct in6_addr* daddr, u8 tos,
                struct dst_entry** out) {
    struct flowi fl = { .net = skb->dev->net, .saddr = *saddr, .daddr = *daddr, .tos = tos };
    struct net_device* dev = skb->dev;
    struct fib_info* f = NULL;
    bool v4 = ipv6_addr_v4mapped(daddr);
    u8 type;

    if (is_martian(skb, saddr)) return -EINVAL;

    if (v4 && (in6_to_v4(daddr) == INADDR_BROADCAST || !in6_to_v4(daddr))) {
        type = RTN_BROADCAST;
    } else if (inet_addr_is_multicast(daddr)) {
        // Programs that see everything get it from somewhere else
        if (!ip_check_mc(dev, daddr)) return -EHOSTUNREACH;

        type = RTN_MULTICAST;
    } else {
        if (!v4 && ipv6_addr_is_linklocal(daddr))
            fl.oif = skb->loop_iif ? skb->loop_iif : dev->ifindex;

        type = fib_table_lookup(RT_TABLE_LOCAL, &fl, &f) ? RTN_UNICAST : f->type;

        // Addresses of the loopback network are not reachable from outside
        if (type == RTN_LOCAL && !(dev->flags & IFF_LOOPBACK) &&
            (v4 ? ipv4_is_loopback(in6_to_v4(daddr)) : ipv6_addr_is_loopback(daddr))) return -EINVAL;
    }

    if (type == RTN_UNICAST) {
        struct in_device* in_dev = in_dev_get_rcu(dev);
        bool forward = v4 ? net_sysctls.ip_forward : in_dev && in_dev->cnf6.forwarding;

        if (!forward || skb->pkt_type != PACKET_HOST) return -EHOSTUNREACH;
        if (!v4 && (ipv6_addr_is_linklocal(daddr) || ipv6_addr_is_linklocal(saddr))) return -EHOSTUNREACH;

        int error = fib_lookup(&fl, &f);

        if (error) {
            SNMP_INC(IP_INADDRERRORS);
            icmp_send_error(skb, ICMP_ERR_NOROUTE, 0);
            return error;
        }

        dev = f->dev;
    }

    struct dst_entry* dst = dst_alloc(dev, type);

    if (!dst) return -ENOMEM;

    if (type == RTN_UNICAST) {
        dst->gateway = f->gateway;
        set_mtu(dst, daddr, f);
    }

    *out = dst;

    return 0;
}

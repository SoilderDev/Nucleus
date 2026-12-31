#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/net/rtnetlink.h>
#include <nucleus/time/timer.h>
#include <nucleus/util/workqueue.h>

// How interfaces get IPv6 addresses on their own [RFC 4862]: one for the link, made from the
// hardware address, and one for each prefix that a router announces. Before an address is
// used, we ask whether somebody else has it (duplicate address detection, DAD).

#define DAD_TIME     TIMER_HZ
#define RS_COUNT     3
#define RS_INTERVAL  (4 * TIMER_HZ)
#define MIN_VALID    7200           // seconds, so that nobody can take addresses away

#define ND_OPT_PREFIX 3
#define ND_OPT_MTU    5

struct ra_msg {
    struct icmphdr icmp;            // hop limit, flags and lifetime are in un.bytes
    be32_t reachable_time, retrans_timer;
};

struct prefix_info {
    u8 type, length;
    u8 prefix_len;
    u8 flags;                       // 0x80: on this link, 0x40: for addresses
    be32_t valid, preferred, reserved;
    struct in6_addr prefix;
};

static struct sk_buff_head adverts;
static struct work_struct advert_work;

static bool ready(const struct net_device* dev) {
    return netif_running(dev) && netif_carrier_ok(dev);
}

static struct in6_addr solicited_group(const struct in6_addr* address) {
    struct in6_addr group = { .s6_addr = { 0xFF, 0x02, [11] = 1, 0xFF } };

    memcpy(group.s6_addr + 13, address->s6_addr + 13, 3);

    return group;
}

void addrconf_join_solicited(struct net_device* dev, const struct in6_addr* address) {
    struct in6_addr group = solicited_group(address);

    if (!(dev->flags & IFF_LOOPBACK))
        ip_mc_join(dev, &group);
}

void addrconf_leave_solicited(struct net_device* dev, const struct in6_addr* address) {
    struct in6_addr group = solicited_group(address);

    if (!(dev->flags & IFF_LOOPBACK))
        ip_mc_leave(dev, &group);
}

// The second half of an address, from the hardware address (EUI-64)
static void put_interface_id(const struct net_device* dev, struct in6_addr* address) {
    const u8* ha = dev->dev_addr;
    u8 id[8] = { ha[0] ^ 2, ha[1], ha[2], 0xFF, 0xFE, ha[3], ha[4], ha[5] };

    memcpy(address->s6_addr + 8, id, sizeof(id));
}

// Duplicate address detection ---------------------------------------------------------------

void addrconf_dad_start(struct inet_ifaddr* ifa) {
    struct in_device* in_dev = ifa->dev->ip_ptr;

    if ((ifa->dev->flags & (IFF_LOOPBACK | IFF_NOARP)) || (ifa->flags & IFA_F_NODAD) || !in_dev->cnf6.accept_dad) return;

    ifa->flags = (ifa->flags & ~IFA_F_DADFAILED) | IFA_F_TENTATIVE;
    ifa->dad_probes = 1;
    ifa->dad_next = ready(ifa->dev) ? timer_ticks() + 1 : 0;

    if (ifa->dad_next)
        inet_verify_work(ifa->dad_next);
}

void addrconf_dad_failed(struct net_device* dev, const struct in6_addr* address) {
    struct inet_ifaddr* ifa = inet_find_ifaddr(dev, address, -1);
    char text[INET_ADDR_TEXT];

    if (!ifa || !(ifa->flags & IFA_F_TENTATIVE) || (ifa->flags & IFA_F_DADFAILED)) return;

    __atomic_or_fetch(&ifa->flags, IFA_F_DADFAILED, __ATOMIC_ACQ_REL);
    pr_warn("%s: the address %s is used by somebody else\n", dev->name, inet_ntop(address, text));
    inet_verify_work(timer_ticks());
}

static void start_solicitation(struct in_device* in_dev) {
    if (!in_dev->cnf6.accept_ra || in_dev->cnf6.forwarding || (in_dev->dev->flags & (IFF_LOOPBACK | IFF_NOARP))) return;

    in_dev->rs_probes = RS_COUNT;
    in_dev->ra_received = false;
    in_dev->rs_next = timer_ticks() + 1;
    inet_verify_work(in_dev->rs_next);
}

static void dad_step(struct inet_ifaddr* ifa, u64 now, u64* next) {
    if (ifa->flags & IFA_F_DADFAILED) {
        // It stays as a sign of what went wrong, but is not used
        ifa->dad_next = 0;
        rtmsg_ifa(RTM_NEWADDR, ifa);
        return;
    }

    if (ifa->dad_probes) {
        struct in6_addr group = solicited_group(&ifa->local);

        ifa->dad_probes--;
        ifa->dad_next = now + DAD_TIME;
        ndisc_send_ns(ifa->dev, &ifa->local, &group, &in6addr_any, NULL);

        if (ifa->dad_next < *next)
            *next = ifa->dad_next;
        return;
    }

    ifa->dad_next = 0;
    __atomic_and_fetch(&ifa->flags, ~IFA_F_TENTATIVE, __ATOMIC_ACQ_REL);
    inet_ifaddr_changed(ifa);

    if (ipv6_addr_is_linklocal(&ifa->local))
        start_solicitation(ifa->dev->ip_ptr);
}

void addrconf_work(struct in_device* in_dev, u64 now, u64* next) {
    struct inet_ifaddr* ifa;

    list_for_each_entry(ifa, &in_dev->addrs, node) {
        if (!ifa->dad_next) continue;

        if (now >= ifa->dad_next || (ifa->flags & IFA_F_DADFAILED))
            dad_step(ifa, now, next);
        else if (ifa->dad_next < *next)
            *next = ifa->dad_next;
    }

    if (!in_dev->rs_next) return;

    if (now >= in_dev->rs_next) {
        in_dev->rs_next = 0;

        if (in_dev->rs_probes && !in_dev->ra_received && ready(in_dev->dev)) {
            ndisc_send_rs(in_dev->dev);

            if (--in_dev->rs_probes)
                in_dev->rs_next = now + RS_INTERVAL;
        }
    }

    if (in_dev->rs_next && in_dev->rs_next < *next)
        *next = in_dev->rs_next;
}

// Interfaces ----------------------------------------------------------------------------------

static void add_address(struct net_device* dev, const struct in6_addr* address, u32 length, u8 scope) {
    if (inet_find_ifaddr(dev, address, -1)) return;

    struct inet_ifaddr* ifa = inet_alloc_ifaddr(dev, AF_INET6);

    if (!ifa) return;

    ifa->local = ifa->address = *address;
    ifa->prefix_len = length;
    ifa->scope = scope;
    inet_insert_ifaddr(ifa);
}

static void configure(struct in_device* in_dev) {
    struct net_device* dev = in_dev->dev;
    struct inet_ifaddr* ifa;

    if (in_dev->cnf6.disable_ipv6) return;

    if (dev->flags & IFF_LOOPBACK) {
        add_address(dev, &in6addr_loopback, 128, RT_SCOPE_HOST);
        return;
    }

    if (!ready(dev)) return;

    // Those that could not be checked without a cable
    list_for_each_entry(ifa, &in_dev->addrs, node) {
        if (ifa->family == AF_INET6 && (ifa->flags & IFA_F_TENTATIVE) && !ifa->dad_next)
            addrconf_dad_start(ifa);
    }

    if (dev->type == ARPHRD_ETHER && !in_dev->cnf6.addr_gen_mode) {
        struct in6_addr address = { .s6_addr = { 0xFE, 0x80 } };
        struct in6_addr old;
        bool had = !ipv6_get_lladdr(dev, &old);

        put_interface_id(dev, &address);
        add_address(dev, &address, 64, RT_SCOPE_LINK);

        // Perhaps it is another network now
        if (had)
            start_solicitation(in_dev);
    }
}

static void remove_addresses(struct in_device* in_dev) {
    struct inet_ifaddr* ifa;
    bool found;

    do {
        found = false;

        list_for_each_entry(ifa, &in_dev->addrs, node) {
            if (ifa->family == AF_INET6) {
                inet_del_ifaddr(ifa);
                found = true;
                break;
            }
        }
    } while (found);
}

static void multicast_route(struct net_device* dev, bool add) {
    struct fib_info f = {
        .family = AF_INET6, .table = RT_TABLE_LOCAL, .dst = { .s6_addr = { 0xFF } }, .dst_len = 8, .dev = dev,
        .type = RTN_MULTICAST, .protocol = RTPROT_KERNEL, .metric = 256,
    };

    if (add)
        fib_add(&f, 0);
    else
        fib_del(&f);
}

void addrconf_dev_event(struct in_device* in_dev, enum netdev_event event) {
    struct net_device* dev = in_dev->dev;

    switch (event) {
    case NETDEV_UP:
        ip_mc_join(dev, &in6addr_allnodes);

        if (dev->flags & IFF_MULTICAST)
            multicast_route(dev, true);
        configure(in_dev);
        break;
    case NETDEV_CHANGE:
        if (dev->flags & IFF_UP)
            configure(in_dev);
        break;
    case NETDEV_DOWN:
        ip_mc_leave(dev, &in6addr_allnodes);
        in_dev->rs_next = 0;
        in_dev->cnf6.mtu6 = 0;
        break;
    case NETDEV_CHANGEADDR:
        if (dev->flags & IFF_UP) {
            remove_addresses(in_dev);
            configure(in_dev);
        }
        break;
    case NETDEV_CHANGEMTU:
        in_dev->cnf6.mtu6 = 0;
        break;
    default:
        break;
    }
}

void addrconf_disable(struct in_device* in_dev, bool disable) {
    in_dev->cnf6.disable_ipv6 = disable;

    if (disable)
        remove_addresses(in_dev);
    else if (in_dev->dev->flags & IFF_UP)
        configure(in_dev);
}

// /proc/sys/net/ipv6/conf/all: takes over what is new for every interface
void addrconf_all_changed(void) {
    static struct ipv6_devconf last;
    static bool known = false;
    struct net_device* dev;

    rtnl_lock();

    // Until now it was as at the start
    if (!known) {
        last = (struct ipv6_devconf) {
            .accept_ra = 1, .accept_dad = 1, .autoconf = 1, .hop_limit = 64, .accept_ra_defrtr = 1, .accept_ra_pinfo = 1,
        };
        known = true;
    }

    int* old = (int*)&last;
    int* new = (int*)&net_sysctls.all6;

    for (usize i = 0; i < __builtin_offsetof(struct ipv6_devconf, mtu6) / sizeof(int); i++) {
        if (old[i] == new[i]) continue;

        old[i] = new[i];
        ((int*)&net_sysctls.conf6)[i] = new[i];

        for_each_netdev(NULL, dev) {
            if (!dev->ip_ptr) continue;

            if (new + i == &net_sysctls.all6.disable_ipv6)
                addrconf_disable(dev->ip_ptr, new[i]);
            else
                ((int*)&dev->ip_ptr->cnf6)[i] = new[i];
        }
    }

    rtnl_unlock();
}

// Router advertisements ------------------------------------------------------------------------------

static void handle_prefix(struct in_device* in_dev, const struct prefix_info* info) {
    struct net_device* dev = in_dev->dev;
    u32 valid = ntohl(info->valid), preferred = ntohl(info->preferred);
    struct in6_addr prefix = ipv6_addr_prefix(&info->prefix, info->prefix_len);

    if (info->prefix_len > 128 || ipv6_addr_is_linklocal(&prefix) || ipv6_addr_is_multicast(&prefix) || preferred > valid)
        return;

    if (info->flags & 0x80) {
        struct fib_info f = {
            .family = AF_INET6, .table = RT_TABLE_MAIN, .dst = prefix, .dst_len = info->prefix_len, .dev = dev,
            .type = RTN_UNICAST, .protocol = RTPROT_KERNEL, .metric = 256,
            .expires = valid == INFINITY_LIFE_TIME ? 0 : timer_ticks() + (u64)valid * TIMER_HZ,
        };

        if (valid)
            fib_add(&f, 0);
        else
            fib_del(&f);
    }

    if (!(info->flags & 0x40) || info->prefix_len != 64 || !in_dev->cnf6.autoconf) return;

    struct in6_addr address = prefix;

    put_interface_id(dev, &address);

    struct inet_ifaddr* ifa = inet_find_ifaddr(dev, &address, -1);

    if (!ifa) {
        if (!valid || !(ifa = inet_alloc_ifaddr(dev, AF_INET6))) return;

        ifa->local = ifa->address = address;
        ifa->prefix_len = 64;
        ifa->flags = (valid == INFINITY_LIFE_TIME ? IFA_F_PERMANENT : 0) | (info->flags & 0x80 ? 0 : IFA_F_NOPREFIXROUTE);
        ifa->valid_lft = valid;
        ifa->preferred_lft = preferred;
        inet_insert_ifaddr(ifa);
        return;
    }

    if (ifa->flags & IFA_F_PERMANENT && ifa->valid_lft == INFINITY_LIFE_TIME && valid != INFINITY_LIFE_TIME &&
        ifa->preferred_lft == INFINITY_LIFE_TIME) return;       // set by the user

    u64 passed = (timer_ticks() - ifa->tstamp) / TIMER_HZ;
    u64 left = ifa->valid_lft == INFINITY_LIFE_TIME ? ~0ULL : ifa->valid_lft > passed ? ifa->valid_lft - passed : 0;

    // Less than two hours could come from somebody who wants to do harm
    if (valid < MIN_VALID && valid < left)
        valid = left < MIN_VALID ? left : MIN_VALID;

    ifa->valid_lft = valid;
    ifa->preferred_lft = preferred < valid ? preferred : valid;
    ifa->tstamp = timer_ticks();
    ifa->flags &= ~IFA_F_DEPRECATED;
    inet_verify_work(timer_ticks());
}

static void handle_advert(struct in_device* in_dev, struct sk_buff* skb) {
    const struct ra_msg* ra = (const struct ra_msg*)skb->data;
    struct net_device* dev = in_dev->dev;

    if (!in_dev->cnf6.accept_ra || (in_dev->cnf6.forwarding && in_dev->cnf6.accept_ra < 2) || !(dev->flags & IFF_UP)) return;

    in_dev->ra_received = true;

    if (ra->icmp.un.bytes[0])
        in_dev->cnf6.hop_limit = ra->icmp.un.bytes[0];
    if (ntohl(ra->reachable_time) && ntohl(ra->reachable_time) <= 3600000)
        in_dev->reachable_time = ntohl(ra->reachable_time);
    if (ntohl(ra->retrans_timer) >= 10 && ntohl(ra->retrans_timer) <= 3600000)
        in_dev->retrans_time = ntohl(ra->retrans_timer);

    if (in_dev->cnf6.accept_ra_defrtr) {
        u32 lifetime = get_be16(ra->icmp.un.bytes + 2);
        struct fib_info f = {
            .family = AF_INET6, .table = RT_TABLE_MAIN, .gateway = IPCB(skb)->saddr, .dev = dev, .type = RTN_UNICAST,
            .protocol = RTPROT_RA, .metric = 1024, .expires = timer_ticks() + (u64)lifetime * TIMER_HZ,
        };

        if (lifetime)
            fib_add(&f, 0);
        else
            fib_del(&f);
    }

    const u8* p = (const u8*)(ra + 1);

    while (skb->tail - p >= 8 && p[1] && p[1] * 8 <= skb->tail - p) {
        if (p[0] == ND_OPT_PREFIX && p[1] == 4 && in_dev->cnf6.accept_ra_pinfo) {
            handle_prefix(in_dev, (const struct prefix_info*)p);
        } else if (p[0] == ND_OPT_MTU && p[1] == 1) {
            u32 mtu = get_be32(p + 4);

            if (mtu >= IPV6_MIN_MTU && mtu <= dev->mtu) {
                in_dev->cnf6.mtu6 = mtu;
                rt_cache_flush();
            }
        }

        p += p[1] * 8;
    }
}

static void advert_worker(struct work_struct* work) {
    (void)work;

    for (;;) {
        spin_lock_bh(&adverts.lock);

        struct sk_buff* skb = __skb_dequeue(&adverts);

        spin_unlock_bh(&adverts.lock);

        if (!skb) return;

        rtnl_lock();

        struct net_device* dev = __dev_get_by_index(NULL, skb->skb_iif);

        if (dev && dev->ip_ptr)
            handle_advert(dev->ip_ptr, skb);

        rtnl_unlock();
        kfree_skb(skb);
    }
}

void addrconf_router_adv(struct sk_buff* skb) {
    spin_lock_bh(&adverts.lock);

    bool room = adverts.qlen < 32;

    if (room)
        __skb_queue_tail(&adverts, skb);

    spin_unlock_bh(&adverts.lock);

    if (room)
        schedule_work(&advert_work);
    else
        kfree_skb(skb);
}

static int addrconf_init(void) {
    skb_queue_head_init(&adverts);
    init_work(&advert_work, advert_worker);

    return 0;
}

subsys_initcall(addrconf_init);

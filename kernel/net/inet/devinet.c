#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/mem/slab.h>
#include <nucleus/net/rtnetlink.h>
#include <nucleus/proc/sched.h>
#include <nucleus/uaccess.h>

// The IP addresses of interfaces, and the routes that come with them

static struct timer_list verify_timer;
static struct work_struct verify_work;
static u64 verify_at;               // tick, or 0
static spinlock_t verify_lock = SPINLOCK_INIT;

// Routes ----------------------------------------------------------------------------------

static u32 full_length(const struct inet_ifaddr* ifa) {
    return ifa->family == AF_INET ? 96 + ifa->prefix_len : ifa->prefix_len;
}

static bool same_subnet(const struct inet_ifaddr* a, const struct inet_ifaddr* b) {
    return a->family == b->family && a->prefix_len == b->prefix_len &&
           ipv6_prefix_equal(&a->address, &b->address, full_length(a));
}

static void change(const struct fib_info* f, bool add) {
    if (add)
        fib_add(f, 0);
    else
        fib_del(f);
}

static void broadcast_route(struct inet_ifaddr* ifa, be32_t address, bool add) {
    struct fib_info f = {
        .family = AF_INET, .table = RT_TABLE_LOCAL, .dst = v4_to_in6(address), .dst_len = 32, .dev = ifa->dev,
        .prefsrc = ifa->local, .type = RTN_BROADCAST, .scope = RT_SCOPE_LINK, .protocol = RTPROT_KERNEL,
    };

    change(&f, add);
}

// While it is tentative, an address does not belong to us yet
static bool has_local_route(const struct inet_ifaddr* ifa) {
    return !(ifa->flags & (IFA_F_TENTATIVE | IFA_F_DADFAILED));
}

static void local_route(struct inet_ifaddr* ifa, bool add) {
    struct fib_info f = {
        .family = ifa->family, .table = RT_TABLE_LOCAL, .dst = ifa->local,
        .dst_len = ifa->family == AF_INET ? 32 : 128, .dev = ifa->dev, .prefsrc = ifa->local, .type = RTN_LOCAL,
        .scope = RT_SCOPE_HOST, .protocol = RTPROT_KERNEL,
    };

    change(&f, add);
}

static void prefix_route(struct inet_ifaddr* ifa, bool add) {
    bool v4 = ifa->family == AF_INET;
    bool loopback = v4 && (ifa->dev->flags & IFF_LOOPBACK);
    struct in6_addr prefix = ipv6_addr_prefix(&ifa->address, full_length(ifa));

    if ((ifa->flags & (IFA_F_NOPREFIXROUTE | (v4 ? IFA_F_SECONDARY : 0))) || ifa->prefix_len == (v4 ? 32 : 128)) return;

    struct fib_info f = {
        .family = ifa->family, .table = loopback ? RT_TABLE_LOCAL : RT_TABLE_MAIN, .dst = prefix,
        .dst_len = ifa->prefix_len, .dev = ifa->dev, .type = loopback ? RTN_LOCAL : RTN_UNICAST,
        .scope = loopback ? RT_SCOPE_HOST : v4 ? RT_SCOPE_LINK : RT_SCOPE_UNIVERSE, .protocol = RTPROT_KERNEL,
        .metric = v4 ? 0 : 256,
    };

    if (v4)
        f.prefsrc = ifa->local;
    else if (ifa->valid_lft != INFINITY_LIFE_TIME)
        f.expires = ifa->tstamp + (u64)ifa->valid_lft * TIMER_HZ;

    if (!add) {
        struct inet_ifaddr* other;

        // Still needed for another address?
        list_for_each_entry(other, &ifa->dev->ip_ptr->addrs, node) {
            if (!v4 && other != ifa && same_subnet(ifa, other) && !(other->flags & IFA_F_NOPREFIXROUTE)) return;
        }
    }

    change(&f, add);

    if (!v4) return;

    if (ifa->prefix_len < 31)
        broadcast_route(ifa, in6_to_v4(&prefix) | ~inet_make_mask(ifa->prefix_len), add);
}

static void ifa_routes(struct inet_ifaddr* ifa, bool add) {
    be32_t usual = in6_to_v4(&ifa->address) | ~inet_make_mask(ifa->prefix_len);

    if (has_local_route(ifa) || !add)
        local_route(ifa, add);

    prefix_route(ifa, add);

    if (ifa->family == AF_INET && ifa->broadcast && ifa->broadcast != INADDR_BROADCAST && ifa->broadcast != usual)
        broadcast_route(ifa, ifa->broadcast, add);
}

// Addresses ----------------------------------------------------------------------------------

struct inet_ifaddr* inet_alloc_ifaddr(struct net_device* dev, int family) {
    struct inet_ifaddr* ifa = kzalloc(sizeof(*ifa));

    if (!ifa) return NULL;

    INIT_LIST_HEAD(&ifa->node);
    ifa->dev = dev;
    ifa->family = family;
    ifa->prefix_len = family == AF_INET ? 32 : 128;
    ifa->valid_lft = ifa->preferred_lft = INFINITY_LIFE_TIME;
    ifa->cstamp = ifa->tstamp = timer_ticks();
    ifa->flags = IFA_F_PERMANENT;

    if (family == AF_INET)
        strncpy(ifa->label, dev->name, IFNAMSIZ);

    return ifa;
}

struct inet_ifaddr* inet_find_ifaddr(struct net_device* dev, const struct in6_addr* local, int prefix_len) {
    struct in_device* in_dev = in_dev_get_rcu(dev);
    struct inet_ifaddr* ifa;

    if (!in_dev) return NULL;

    list_for_each_entry_rcu(ifa, &in_dev->addrs, node) {
        if (ipv6_addr_equal(&ifa->local, local) && (prefix_len < 0 || ifa->prefix_len == (u32)prefix_len)) return ifa;
    }

    return NULL;
}

int inet_insert_ifaddr(struct inet_ifaddr* ifa) {
    struct in_device* in_dev = ifa->dev->ip_ptr;
    struct inet_ifaddr* other;

    if (!in_dev || (ifa->family == AF_INET6 && in_dev->cnf6.disable_ipv6)) {
        kfree(ifa);
        return in_dev ? -EACCES : -ENOBUFS;
    }

    ifa->flags &= ~IFA_F_SECONDARY;

    list_for_each_entry(other, &in_dev->addrs, node) {
        if (ifa->family != other->family) continue;

        if (ipv6_addr_equal(&ifa->local, &other->local) && (ifa->family == AF_INET6 || same_subnet(ifa, other))) {
            kfree(ifa);
            return -EEXIST;
        }

        if (ifa->family == AF_INET && same_subnet(ifa, other) && !(other->flags & IFA_F_SECONDARY))
            ifa->flags |= IFA_F_SECONDARY;
    }

    list_add_tail_rcu(&ifa->node, &in_dev->addrs);

    if (ifa->family == AF_INET6) {
        addrconf_join_solicited(ifa->dev, &ifa->local);

        if (ifa->dev->flags & IFF_UP)
            addrconf_dad_start(ifa);
    }

    if (ifa->dev->flags & IFF_UP)
        ifa_routes(ifa, true);

    if (ifa->valid_lft != INFINITY_LIFE_TIME || ifa->preferred_lft != INFINITY_LIFE_TIME)
        inet_verify_work(timer_ticks());

    if (!(ifa->flags & IFA_F_TENTATIVE))
        rtmsg_ifa(RTM_NEWADDR, ifa);

    rt_cache_flush();

    return 0;
}

static void free_ifaddr(struct rcu_head* head) {
    struct inet_ifaddr* ifa = container_of(head, struct inet_ifaddr, rcu);

    dev_put(ifa->dev);
    kfree(ifa);
}

static void delete_one(struct inet_ifaddr* ifa) {
    if (ifa->dev->flags & IFF_UP)
        ifa_routes(ifa, false);

    list_del_rcu(&ifa->node);

    if (ifa->family == AF_INET6)
        addrconf_leave_solicited(ifa->dev, &ifa->local);

    rtmsg_ifa(RTM_DELADDR, ifa);
    dev_hold(ifa->dev);
    call_rcu(&ifa->rcu, free_ifaddr);
    rt_cache_flush();
}

void inet_del_ifaddr(struct inet_ifaddr* ifa) {
    struct in_device* in_dev = ifa->dev->ip_ptr;
    struct inet_ifaddr* other;
    struct inet_ifaddr* tmp;

    // As on Linux, the others of the same network go with the first one
    if (ifa->family == AF_INET && !(ifa->flags & IFA_F_SECONDARY)) {
        list_for_each_entry_safe(other, tmp, &in_dev->addrs, node) {
            if (other != ifa && (other->flags & IFA_F_SECONDARY) && same_subnet(ifa, other))
                delete_one(other);
        }
    }

    struct net_device* dev = ifa->dev;
    struct in6_addr local = ifa->local;
    bool is_v4 = ifa->family == AF_INET;

    delete_one(ifa);

    if (!is_v4) return;

    // Routes that use it as their source go, too, and without any address all of the interface
    bool any = false;

    list_for_each_entry(other, &in_dev->addrs, node)
        any |= other->family == AF_INET;

    fib_flush_addr(dev, any ? &local : NULL);
}

void inet_ifaddr_changed(struct inet_ifaddr* ifa) {
    if (ifa->dev->flags & IFF_UP) {
        // Fails if it is there already
        if (has_local_route(ifa))
            local_route(ifa, true);
        if (ifa->family == AF_INET6 && ifa->valid_lft)
            prefix_route(ifa, true);
    }

    rtmsg_ifa(RTM_NEWADDR, ifa);

    if (ifa->valid_lft != INFINITY_LIFE_TIME || ifa->preferred_lft != INFINITY_LIFE_TIME)
        inet_verify_work(timer_ticks());

    rt_cache_flush();
}

struct net_device* inet_addr_dev(const struct net* net, const struct in6_addr* address, struct net_device* only) {
    struct net_device* dev;

    for_each_netdev_rcu(net, dev) {
        struct inet_ifaddr* ifa = only && dev != only ? NULL : inet_find_ifaddr(dev, address, -1);

        if (ifa && has_local_route(ifa)) return dev;
    }

    return NULL;
}

be32_t inet_select_addr(struct net_device* dev, be32_t dst, u8 scope) {
    struct in6_addr dst6 = v4_to_in6(dst);
    struct net_device* other;
    be32_t found = 0;

    // First those of the interface, then of any other
    for (int pass = 0; pass < 2 && !found; pass++) {
        for_each_netdev_rcu(dev->net, other) {
            struct in_device* in_dev = in_dev_get_rcu(other);
            struct inet_ifaddr* ifa;

            if ((other == dev) != !pass || !in_dev || !netif_running(other)) continue;

            list_for_each_entry_rcu(ifa, &in_dev->addrs, node) {
                if (ifa->family != AF_INET || (ifa->flags & IFA_F_SECONDARY) || ifa->scope > scope ||
                    (pass && ifa->scope == RT_SCOPE_LINK)) continue;

                if (dst && ipv6_prefix_equal(&ifa->address, &dst6, full_length(ifa))) return in6_to_v4(&ifa->local);
                if (!found)
                    found = in6_to_v4(&ifa->local);
            }
        }
    }

    return found;
}

static int ipv6_scope(const struct in6_addr* a) {
    if (ipv6_addr_is_multicast(a)) return a->s6_addr[1] & 0xF;

    return ipv6_addr_is_loopback(a) || ipv6_addr_is_linklocal(a) ? 2 : 14;
}

static u32 common_prefix(const struct in6_addr* a, const struct in6_addr* b) {
    for (u32 i = 0; i < 4; i++) {
        u32 diff = ntohl(a->s6_addr32[i] ^ b->s6_addr32[i]);

        if (diff) return i * 32 + __builtin_clz(diff);
    }

    return 128;
}

// The rules of RFC 6724, as far as they matter here
int ipv6_dev_get_saddr(struct net_device* dev, const struct in6_addr* daddr, struct in6_addr* saddr) {
    int scope = ipv6_scope(daddr);
    struct net_device* other;
    u32 best = 0;

    for_each_netdev_rcu(dev->net, other) {
        struct in_device* in_dev = in_dev_get_rcu(other);
        struct inet_ifaddr* ifa;

        if (!in_dev || !netif_running(other) || (scope <= 2 && other != dev)) continue;

        list_for_each_entry_rcu(ifa, &in_dev->addrs, node) {
            if (ifa->family != AF_INET6 || !has_local_route(ifa)) continue;

            int own = ipv6_scope(&ifa->local);

            // From the most to the least important rule
            u32 score = 1 + (ipv6_addr_equal(&ifa->local, daddr) ? 1U << 20 : 0) +
                        (own >= scope ? (1U << 19) - ((u32)(own - scope) << 14) : (u32)own << 14) +
                        (ifa->flags & IFA_F_DEPRECATED ? 0 : 1U << 9) + (other == dev ? 1U << 8 : 0) +
                        common_prefix(&ifa->local, daddr);

            if (score > best) {
                best = score;
                *saddr = ifa->local;
            }
        }
    }

    return best ? 0 : -EADDRNOTAVAIL;
}

int ipv6_get_lladdr(struct net_device* dev, struct in6_addr* address) {
    struct in_device* in_dev = in_dev_get_rcu(dev);
    struct inet_ifaddr* ifa;

    if (!in_dev) return -EADDRNOTAVAIL;

    list_for_each_entry_rcu(ifa, &in_dev->addrs, node) {
        if (ifa->family == AF_INET6 && ipv6_addr_is_linklocal(&ifa->local) && has_local_route(ifa)) {
            *address = ifa->local;
            return 0;
        }
    }

    return -EADDRNOTAVAIL;
}

// What ends or comes with time ------------------------------------------------------------------

static void verify_expired(struct timer_list* timer) {
    (void)timer;
    schedule_work(&verify_work);
}

void inet_verify_work(u64 when) {
    u64 flags = lock_acquire_irqsave(&verify_lock);
    u64 now = timer_ticks();

    if ((i64)(when - now) <= 0)
        when = now + 1;

    if (!verify_at || when < verify_at) {
        verify_at = when;
        mod_timer(&verify_timer, when);
    }

    lock_release_irqrestore(&verify_lock, flags);
}

static void check_lifetime(struct inet_ifaddr* ifa, u64 now, u64* next) {
    u64 valid = ifa->tstamp + (u64)ifa->valid_lft * TIMER_HZ;
    u64 preferred = ifa->tstamp + (u64)ifa->preferred_lft * TIMER_HZ;

    if (ifa->valid_lft != INFINITY_LIFE_TIME) {
        if (now >= valid) {
            inet_del_ifaddr(ifa);
            return;
        }

        if (valid < *next)
            *next = valid;
    }

    if (ifa->preferred_lft != INFINITY_LIFE_TIME && !(ifa->flags & IFA_F_DEPRECATED)) {
        if (now >= preferred) {
            ifa->flags |= IFA_F_DEPRECATED;
            rtmsg_ifa(RTM_NEWADDR, ifa);
        } else if (preferred < *next) {
            *next = preferred;
        }
    }
}

static void verify(struct work_struct* work) {
    struct net_device* dev;
    u64 next = ~0ULL;

    (void)work;

    rtnl_lock();

    u64 flags = lock_acquire_irqsave(&verify_lock);

    verify_at = 0;
    lock_release_irqrestore(&verify_lock, flags);

    u64 now = timer_ticks();

    for_each_netdev(NULL, dev) {
        struct inet_ifaddr* ifa;

        if (!dev->ip_ptr) continue;

        addrconf_work(dev->ip_ptr, now, &next);

    again:
        list_for_each_entry(ifa, &dev->ip_ptr->addrs, node) {
            bool ends = ifa->valid_lft != INFINITY_LIFE_TIME && now >= ifa->tstamp + (u64)ifa->valid_lft * TIMER_HZ;

            check_lifetime(ifa, now, &next);

            // Others can be gone together with it
            if (ends) goto again;
        }
    }

    fib_expire(now, &next);
    rtnl_unlock();

    if (next != ~0ULL)
        inet_verify_work(next);
}

// Interfaces come and go ----------------------------------------------------------------------------

static void create_in_dev(struct net_device* dev) {
    struct in_device* in_dev = kzalloc(sizeof(*in_dev));

    if (!in_dev) return;

    in_dev->dev = dev;
    in_dev->cnf6 = net_sysctls.conf6;
    in_dev->reachable_time = 30000;
    in_dev->retrans_time = 1000;
    INIT_LIST_HEAD(&in_dev->addrs);
    INIT_LIST_HEAD(&in_dev->mc_list);
    rcu_assign_pointer(dev->ip_ptr, in_dev);
}

static void free_in_dev(struct rcu_head* head) {
    kfree(container_of(head, struct in_device, rcu));
}

static void flush_addrs(struct net_device* dev, bool all) {
    struct inet_ifaddr* ifa;
    struct inet_ifaddr* tmp;

    list_for_each_entry_safe(ifa, tmp, &dev->ip_ptr->addrs, node) {
        if (all || ifa->family == AF_INET6)
            delete_one(ifa);
    }
}

static void add_loopback_address(struct net_device* dev) {
    struct inet_ifaddr* ifa;

    list_for_each_entry(ifa, &dev->ip_ptr->addrs, node) {
        if (ifa->family == AF_INET) return;
    }

    ifa = inet_alloc_ifaddr(dev, AF_INET);

    if (!ifa) return;

    ifa->local = ifa->address = v4_to_in6(htonl(0x7F000001));
    ifa->prefix_len = 8;
    ifa->scope = RT_SCOPE_HOST;
    inet_insert_ifaddr(ifa);
}

static void dev_up(struct net_device* dev) {
    struct inet_ifaddr* ifa;

    list_for_each_entry(ifa, &dev->ip_ptr->addrs, node) {
        if (ifa->family == AF_INET6)
            addrconf_dad_start(ifa);

        ifa_routes(ifa, true);

        // Others may still know an old hardware address
        if (ifa->family == AF_INET && !(dev->flags & (IFF_LOOPBACK | IFF_NOARP)) && netif_carrier_ok(dev))
            arp_send_gratuitous(dev, in6_to_v4(&ifa->local));
    }

    if (dev->flags & IFF_LOOPBACK)
        add_loopback_address(dev);
}

static void inetdev_event(struct net_device* dev, enum netdev_event event) {
    struct in6_addr all_hosts = v4_to_in6(htonl(0xE0000001));

    if (event == NETDEV_REGISTER) {
        create_in_dev(dev);
        return;
    }

    struct in_device* in_dev = dev->ip_ptr;

    if (!in_dev) return;

    switch (event) {
    case NETDEV_UP:
        ip_mc_join(dev, &all_hosts);
        dev_up(dev);
        break;
    case NETDEV_DOWN:
        ip_mc_leave(dev, &all_hosts);
        neigh_flush_dev(dev);
        fib_flush_dev(dev, true);
        flush_addrs(dev, false);
        break;
    case NETDEV_CHANGEADDR:
        neigh_flush_dev(dev);
        if (dev->flags & IFF_UP)
            dev_up(dev);
        break;
    case NETDEV_CHANGENAME: {
        struct inet_ifaddr* ifa;

        list_for_each_entry(ifa, &in_dev->addrs, node) {
            if (ifa->family == AF_INET)
                strncpy(ifa->label, dev->name, IFNAMSIZ);
        }
        break;
    }
    default:
        break;
    }

    addrconf_dev_event(in_dev, event);

    if (event == NETDEV_UNREGISTER) {
        flush_addrs(dev, true);
        ip_frag_flush(dev);
        rcu_assign_pointer(dev->ip_ptr, NULL);
        call_rcu(&in_dev->rcu, free_in_dev);
    }

    rt_cache_flush();
}

static struct notifier_block inetdev_notifier = { .call = inetdev_event };

// The old interface with ioctl() ------------------------------------------------------------------------

#define SIOCGIFADDR    0x8915
#define SIOCSIFADDR    0x8916
#define SIOCGIFDSTADDR 0x8917
#define SIOCSIFDSTADDR 0x8918
#define SIOCGIFBRDADDR 0x8919
#define SIOCSIFBRDADDR 0x891A
#define SIOCGIFNETMASK 0x891B
#define SIOCSIFNETMASK 0x891C
#define SIOCDIFADDR    0x8936
#define SIOCGIFCONF    0x8912
#define SIOCADDRT      0x890B
#define SIOCDELRT      0x890C

struct ifreq {
    char name[IFNAMSIZ];
    union {
        struct sockaddr_in addr;
        u8 bytes[24];
    };
};

struct ifconf {
    int len;
    struct ifreq* buf;
};

struct in6_ifreq {
    struct in6_addr addr;
    u32 prefixlen;
    int ifindex;
};

static int gifconf(const struct net* net, void* arg) {
    struct ifconf conf;
    struct net_device* dev;
    int total = 0;
    int error = 0;

    if (copy_from_user(&conf, arg, sizeof(conf))) return -EFAULT;

    rtnl_lock();

    for_each_netdev(net, dev) {
        struct inet_ifaddr* ifa;

        if (!dev->ip_ptr) continue;

        list_for_each_entry(ifa, &dev->ip_ptr->addrs, node) {
            struct ifreq ifr = { .addr = { .sin_family = AF_INET, .sin_addr = { in6_to_v4(&ifa->local) } } };

            if (ifa->family != AF_INET) continue;

            // Without a buffer it only counts
            if (conf.buf) {
                if (total + (int)sizeof(ifr) > conf.len) goto out;

                strncpy(ifr.name, ifa->label, IFNAMSIZ);

                if (copy_to_user((u8*)conf.buf + total, &ifr, sizeof(ifr)))
                    error = -EFAULT;
            }

            total += sizeof(ifr);
        }
    }

out:
    rtnl_unlock();

    return error ? error : put_user(total, &((struct ifconf*)arg)->len);
}

// An alias has the name of the interface, a colon and something more
static struct inet_ifaddr* find_label(struct net_device* dev, cstr label) {
    struct inet_ifaddr* ifa;

    list_for_each_entry(ifa, &dev->ip_ptr->addrs, node) {
        if (ifa->family == AF_INET && !strcmp(ifa->label, label)) return ifa;
    }

    return NULL;
}

static u32 class_prefix(be32_t address) {
    u32 host = ntohl(address);

    return !(host >> 31) ? 8 : (host >> 30) == 2 ? 16 : (host >> 29) == 6 ? 24 : 32;
}

static struct inet_ifaddr* copy_ifaddr(const struct inet_ifaddr* ifa) {
    struct inet_ifaddr* copy = inet_alloc_ifaddr(ifa->dev, AF_INET);

    if (!copy) return NULL;

    copy->local = ifa->local;
    copy->address = ifa->address;
    copy->broadcast = ifa->broadcast;
    copy->prefix_len = ifa->prefix_len;
    copy->scope = ifa->scope;
    strncpy(copy->label, ifa->label, IFNAMSIZ);

    return copy;
}

static int set_ifaddr(struct net_device* dev, struct inet_ifaddr* old, u64 cmd, const struct ifreq* ifr) {
    be32_t value = ifr->addr.sin_addr.s_addr;
    struct inet_ifaddr* new = old ? copy_ifaddr(old) : inet_alloc_ifaddr(dev, AF_INET);

    if (!new) return -ENOMEM;

    if (cmd == SIOCSIFADDR) {
        if (!value || !strchr(ifr->name, ':')) {
            // 0.0.0.0 removes it
            if (old)
                inet_del_ifaddr(old);

            old = NULL;

            if (!value) {
                kfree(new);
                return 0;
            }
        }

        strncpy(new->label, ifr->name, IFNAMSIZ);
        new->local = new->address = v4_to_in6(value);
        new->prefix_len = dev->flags & IFF_POINTOPOINT ? 32 : class_prefix(value);
        new->scope = ipv4_is_loopback(value) ? RT_SCOPE_HOST : RT_SCOPE_UNIVERSE;
        new->broadcast = (dev->flags & IFF_BROADCAST) && new->prefix_len < 31 ?
                         value | ~inet_make_mask(new->prefix_len) : 0;
    } else if (cmd == SIOCSIFNETMASK) {
        u32 mask = ntohl(value);

        if (~mask & (~mask + 1)) {
            kfree(new);
            return -EINVAL;
        }

        be32_t usual = in6_to_v4(&old->local) | ~inet_make_mask(old->prefix_len);

        new->prefix_len = mask ? 32 - __builtin_ctz(mask) : 0;

        if ((dev->flags & IFF_BROADCAST) && new->prefix_len < 31 && old->broadcast == usual)
            new->broadcast = in6_to_v4(&new->local) | ~inet_make_mask(new->prefix_len);
    } else if (cmd == SIOCSIFBRDADDR) {
        new->broadcast = value;
    } else {
        new->address = v4_to_in6(value);
        new->prefix_len = 32;
    }

    if (old)
        inet_del_ifaddr(old);

    return inet_insert_ifaddr(new);
}

int devinet_ioctl(struct net* net, u64 cmd, void* arg) {
    struct ifreq ifr;

    if (cmd == SIOCGIFCONF) return gifconf(net, arg);
    if (cmd < SIOCGIFADDR || cmd > SIOCSIFNETMASK) return -ENOIOCTLCMD;

    bool set = cmd == SIOCSIFADDR || cmd == SIOCSIFDSTADDR || cmd == SIOCSIFBRDADDR || cmd == SIOCSIFNETMASK;

    if (set && !net_capable(net, CAP_NET_ADMIN)) return -EPERM;
    if (copy_from_user(&ifr, arg, sizeof(ifr))) return -EFAULT;
    if (set && ifr.addr.sin_family != AF_INET && ifr.addr.sin_family) return -EINVAL;

    char name[IFNAMSIZ];
    char* colon;

    ifr.name[IFNAMSIZ - 1] = '\0';
    memcpy(name, ifr.name, IFNAMSIZ);
    colon = strchr(name, ':');

    if (colon)
        *colon = '\0';

    rtnl_lock();

    struct net_device* dev = __dev_get_by_name(net, name);
    struct inet_ifaddr* ifa = dev && dev->ip_ptr ? find_label(dev, ifr.name) : NULL;
    int error = 0;

    if (!dev) {
        error = -ENODEV;
    } else if (!ifa && cmd != SIOCSIFADDR) {
        error = -EADDRNOTAVAIL;
    } else if (set) {
        error = set_ifaddr(dev, ifa, cmd, &ifr);
    } else {
        be32_t value = cmd == SIOCGIFADDR ? in6_to_v4(&ifa->local) : cmd == SIOCGIFDSTADDR ? in6_to_v4(&ifa->address) :
                       cmd == SIOCGIFBRDADDR ? ifa->broadcast : inet_make_mask(ifa->prefix_len);

        ifr.addr = (struct sockaddr_in) { .sin_family = AF_INET, .sin_addr = { value } };
    }

    rtnl_unlock();

    if (!error && !set && copy_to_user(arg, &ifr, sizeof(ifr)))
        error = -EFAULT;

    return error;
}

int inet6_ioctl(struct net* net, u64 cmd, void* arg) {
    struct in6_ifreq ifr;

    if (cmd == SIOCADDRT || cmd == SIOCDELRT) return inet6_rt_ioctl(net, cmd, arg);
    if (cmd != SIOCSIFADDR && cmd != SIOCDIFADDR) return -ENOIOCTLCMD;
    if (!net_capable(net, CAP_NET_ADMIN)) return -EPERM;
    if (copy_from_user(&ifr, arg, sizeof(ifr))) return -EFAULT;
    if (ifr.prefixlen > 128 || inet_addr_is_multicast(&ifr.addr)) return -EINVAL;

    rtnl_lock();

    struct net_device* dev = __dev_get_by_index(net, ifr.ifindex);
    int error = dev ? 0 : -ENODEV;

    if (dev && cmd == SIOCSIFADDR) {
        struct inet_ifaddr* ifa = inet_alloc_ifaddr(dev, AF_INET6);

        if (ifa) {
            ifa->local = ifa->address = ifr.addr;
            ifa->prefix_len = ifr.prefixlen;
            ifa->scope = ipv6_addr_is_linklocal(&ifr.addr) ? RT_SCOPE_LINK : RT_SCOPE_UNIVERSE;
        }

        error = ifa ? inet_insert_ifaddr(ifa) : -ENOMEM;
    } else if (dev) {
        struct inet_ifaddr* ifa = dev->ip_ptr ? inet_find_ifaddr(dev, &ifr.addr, ifr.prefixlen) : NULL;

        if (ifa)
            inet_del_ifaddr(ifa);
        else
            error = -EADDRNOTAVAIL;
    }

    rtnl_unlock();

    return error;
}

// /proc/net/if_inet6
void if_inet6_seq_show(struct seq_file* m) {
    struct net_device* dev;

    rtnl_lock();

    for_each_netdev(current_net(), dev) {
        struct inet_ifaddr* ifa;

        if (!dev->ip_ptr) continue;

        list_for_each_entry(ifa, &dev->ip_ptr->addrs, node) {
            if (ifa->family != AF_INET6) continue;

            for (int i = 0; i < 16; i++)
                seq_printf(m, "%02x", ifa->local.s6_addr[i]);

            // Here the scope has its own numbers
            u32 scope = ifa->scope == RT_SCOPE_HOST ? 0x10 : ifa->scope == RT_SCOPE_LINK ? 0x20 : 0;

            seq_printf(m, " %02x %02x %02x %02x %8s\n", dev->ifindex, ifa->prefix_len, scope, ifa->flags & 0xFF, dev->name);
        }
    }

    rtnl_unlock();
}

static int devinet_init(void) {
    timer_setup(&verify_timer, verify_expired);
    init_work(&verify_work, verify);
    register_netdevice_notifier(&inetdev_notifier);

    return 0;
}

// Before the first interface
subsys_initcall(devinet_init);

#include <nucleus/stdio.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/mem/slab.h>
#include <nucleus/net/netlink.h>
#include <nucleus/net/rtnetlink.h>
#include <nucleus/proc/sched.h>
#include <nucleus/uaccess.h>

// The routes of both families, in one list. It is sorted so that the first one that fits is
// the right one: by table, then the longest prefix, then the lowest metric. Changes need
// rtnl_lock(), and packets read it with RCU.


#define IP6_RT_PRIO_USER 1024

LIST_HEAD(fib_list);

// Length of a prefix within an IPv6 address
static u32 full_length(const struct fib_info* f) {
    return f->family == AF_INET ? 96 + f->dst_len : f->dst_len;
}

static bool comes_before(const struct fib_info* a, const struct fib_info* b) {
    if (a->table != b->table) return a->table > b->table;
    if (full_length(a) != full_length(b)) return full_length(a) > full_length(b);
    if (a->tos != b->tos) return a->tos > b->tos;

    return a->metric < b->metric;
}

static bool same_target(const struct fib_info* a, const struct fib_info* b) {
    return a->net == b->net && a->family == b->family && a->table == b->table && a->dst_len == b->dst_len && a->tos == b->tos &&
           ipv6_addr_equal(&a->dst, &b->dst);
}

static bool usable(const struct fib_info* f, const struct flowi* fl) {
    if (f->tos && f->tos != fl->tos) return false;
    if (f->expires && (i64)(timer_ticks() - f->expires) >= 0) return false;
    if (!f->dev) return true;
    if (fl->oif && f->dev->ifindex != fl->oif) return false;

    return netif_running(f->dev);
}

static int route_error(const struct fib_info* f) {
    switch (f->type) {
    case RTN_BLACKHOLE:   return -EINVAL;
    case RTN_UNREACHABLE: return -EHOSTUNREACH;
    case RTN_PROHIBIT:    return -EACCES;
    default:              return 0;
    }
}

static int lookup(u32 table, const struct flowi* fl, struct fib_info** out) {
    int family = flow_family(fl);
    struct fib_info* f;

    list_for_each_entry_rcu(f, &fib_list, node) {
        // Tables with other numbers are only used by rules, and there are none
        if (f->net != fl->net || f->family != family || (table ? f->table != table : f->table < RT_TABLE_DEFAULT || f->table > RT_TABLE_LOCAL))
            continue;

        if (ipv6_prefix_equal(&f->dst, &fl->daddr, full_length(f)) && usable(f, fl)) {
            *out = f;
            return route_error(f);
        }
    }

    return -ENETUNREACH;
}

int fib_lookup(const struct flowi* fl, struct fib_info** out) {
    return lookup(0, fl, out);
}

int fib_table_lookup(u32 table, const struct flowi* fl, struct fib_info** out) {
    return lookup(table, fl, out);
}

u8 inet_addr_type(struct net* net, const struct in6_addr* address, struct net_device* dev) {
    struct flowi fl = { .net = net, .daddr = *address, .oif = dev ? dev->ifindex : 0 };
    struct fib_info* f;

    if (inet_addr_is_multicast(address)) return RTN_MULTICAST;
    if (ipv6_addr_v4mapped(address) && (!in6_to_v4(address) || in6_to_v4(address) == INADDR_BROADCAST))
        return RTN_BROADCAST;

    return fib_table_lookup(RT_TABLE_LOCAL, &fl, &f) ? RTN_UNICAST : f->type;
}

static void free_route(struct rcu_head* head) {
    struct fib_info* f = container_of(head, struct fib_info, rcu);

    dev_put(f->dev);
    kfree(f);
}

static void remove(struct fib_info* f, bool tell) {
    list_del_rcu(&f->node);

    if (tell)
        rtmsg_fib(RTM_DELROUTE, f);

    call_rcu(&f->rcu, free_route);
}

// Whether the next machine is reachable, and through which interface
static int check_gateway(struct fib_info* f) {
    struct flowi fl = { .net = f->net, .daddr = f->gateway, .oif = f->dev ? f->dev->ifindex : 0 };
    struct fib_info* found;

    if (f->family == AF_INET6 && ipv6_addr_is_linklocal(&f->gateway)) return f->dev ? 0 : -EINVAL;
    if ((f->flags & RTNH_F_ONLINK) && f->dev) return 0;

    if (inet_addr_type(f->net, &f->gateway, NULL) != RTN_UNICAST) return -EINVAL;

    int error = fib_table_lookup(RT_TABLE_MAIN, &fl, &found);

    if (error || !inet_addr_any(&found->gateway)) return f->family == AF_INET ? -ENETUNREACH : -EHOSTUNREACH;

    f->dev = found->dev;

    return 0;
}

static struct fib_info* find_place(const struct fib_info* new) {
    struct fib_info* f;

    list_for_each_entry(f, &fib_list, node) {
        if (comes_before(new, f)) return f;
    }

    return NULL;
}

int fib_add(const struct fib_info* config, u16 nlflags) {
    struct fib_info* new = kmalloc(sizeof(*new));
    struct fib_info* f;
    struct fib_info* replaced = NULL;
    int error = 0;

    if (!new) return -ENOMEM;

    *new = *config;
    INIT_LIST_HEAD(&new->node);

    if (!new->net)
        new->net = new->dev->net;
    if (!new->table)
        new->table = RT_TABLE_MAIN;
    if (new->family == AF_INET6 && !new->metric)
        new->metric = IP6_RT_PRIO_USER;

    struct in6_addr prefix = ipv6_addr_prefix(&new->dst, full_length(new));

    if (!ipv6_addr_equal(&prefix, &new->dst))
        error = -EINVAL;
    else if (new->type == RTN_UNICAST && !inet_addr_any(&new->gateway))
        error = check_gateway(new);

    if (!error && new->type != RTN_BLACKHOLE && new->type != RTN_UNREACHABLE && new->type != RTN_PROHIBIT)
        error = !new->dev ? -ENODEV : !(new->dev->flags & IFF_UP) ? -ENETDOWN : 0;
    else if (!error)
        new->dev = NULL;

    list_for_each_entry(f, &fib_list, node) {
        if (error || !same_target(f, new) || f->metric != new->metric) continue;

        if (nlflags & NLM_F_EXCL) {
            error = -EEXIST;
        } else if (nlflags & NLM_F_REPLACE) {
            replaced = f;
            break;
        } else if (f->dev == new->dev && ipv6_addr_equal(&f->gateway, &new->gateway) && f->type == new->type) {
            // The kernel itself only refreshes it
            if (new->protocol == RTPROT_KERNEL || new->protocol == RTPROT_RA) {
                f->expires = new->expires;
                kfree(new);
                return 0;
            }

            error = -EEXIST;
        }
    }

    if (!error && !replaced && nlflags && !(nlflags & NLM_F_CREATE))
        error = -ENOENT;

    if (error) {
        kfree(new);
        return error;
    }

    if (new->dev)
        dev_hold(new->dev);

    struct fib_info* place = replaced ? replaced : find_place(new);

    // In front of that one, or at the end
    list_add_tail_rcu(&new->node, place ? &place->node : &fib_list);
    rtmsg_fib(RTM_NEWROUTE, new);

    if (replaced)
        remove(replaced, false);

    if (new->expires)
        inet_verify_work(new->expires);

    rt_cache_flush();

    return 0;
}

int fib_del(const struct fib_info* c) {
    struct fib_info key = *c;
    struct fib_info* f;

    if (!key.net)
        key.net = key.dev->net;
    if (!key.table)
        key.table = RT_TABLE_MAIN;

    list_for_each_entry(f, &fib_list, node) {
        if (!same_target(f, &key)) continue;
        if (key.dev && f->dev != key.dev) continue;
        if (key.metric && f->metric != key.metric) continue;
        if (key.type && f->type != key.type) continue;
        if (key.protocol && f->protocol != key.protocol) continue;
        if (!inet_addr_any(&key.gateway) && !ipv6_addr_equal(&key.gateway, &f->gateway)) continue;
        if (!inet_addr_any(&key.prefsrc) && !ipv6_addr_equal(&key.prefsrc, &f->prefsrc)) continue;

        remove(f, true);
        rt_cache_flush();

        return 0;
    }

    return -ESRCH;
}

void fib_flush_net(const struct net* net) {
    struct fib_info* f;
    struct fib_info* tmp;

    list_for_each_entry_safe(f, tmp, &fib_list, node) {
        if (f->net == net)
            remove(f, false);
    }
}

// `all`: otherwise only those of IPv6
void fib_flush_dev(struct net_device* dev, bool all) {
    struct fib_info* f;
    struct fib_info* tmp;

    list_for_each_entry_safe(f, tmp, &fib_list, node) {
        if (f->dev == dev && (all || f->family == AF_INET6))
            remove(f, f->family == AF_INET6);
    }

    rt_cache_flush();
}

// Routes of an interface with this source, or all if `prefsrc` is NULL; only of IPv4
void fib_flush_addr(struct net_device* dev, const struct in6_addr* prefsrc) {
    struct fib_info* f;
    struct fib_info* tmp;

    list_for_each_entry_safe(f, tmp, &fib_list, node) {
        if (f->dev == dev && f->family == AF_INET && (!prefsrc || ipv6_addr_equal(&f->prefsrc, prefsrc)))
            remove(f, false);
    }

    rt_cache_flush();
}

void fib_expire(u64 now, u64* next) {
    struct fib_info* f;
    struct fib_info* tmp;

    list_for_each_entry_safe(f, tmp, &fib_list, node) {
        if (!f->expires) continue;

        if ((i64)(now - f->expires) >= 0)
            remove(f, true);
        else if (f->expires < *next)
            *next = f->expires;
    }
}

// The old interface with ioctl() ---------------------------------------------------------

#define SIOCADDRT 0x890B
#define SIOCDELRT 0x890C

#define RTF_UP        0x0001
#define RTF_GATEWAY   0x0002
#define RTF_HOST      0x0004
#define RTF_MTU       0x0040
#define RTF_REJECT    0x0200
#define RTF_ADDRCONF  0x00040000
#define RTF_EXPIRES   0x00400000
#define RTF_LOCAL     0x80000000

struct rtentry {
    u64 rt_pad1;
    struct sockaddr rt_dst, rt_gateway, rt_genmask;
    u16 rt_flags;
    u16 rt_pad2;
    u64 rt_pad3;
    void* rt_pad4;
    i16 rt_metric;
    char* rt_dev;
    u64 rt_mtu, rt_window;
    u16 rt_irtt;
};

struct in6_rtmsg {
    struct in6_addr dst, src, gateway;
    u32 type;
    u16 dst_len, src_len;
    u32 metric;
    u64 info;
    u32 flags;
    int ifindex;
};

static be32_t sin_addr(const struct sockaddr* addr) {
    return ((const struct sockaddr_in*)addr)->sin_addr.s_addr;
}

static int change_route(u64 cmd, struct fib_info* f) {
    rtnl_lock();

    int error = cmd == SIOCADDRT ? fib_add(f, NLM_F_CREATE | NLM_F_EXCL) : fib_del(f);

    rtnl_unlock();

    return error;
}

int ip_rt_ioctl(struct net* net, u64 cmd, void* arg) {
    struct rtentry rt;
    struct fib_info f = { .net = net, .family = AF_INET, .protocol = RTPROT_BOOT, .type = RTN_UNICAST };

    if (cmd != SIOCADDRT && cmd != SIOCDELRT) return -ENOIOCTLCMD;
    if (!net_capable(net, CAP_NET_ADMIN)) return -EPERM;
    if (copy_from_user(&rt, arg, sizeof(rt))) return -EFAULT;
    if (rt.rt_dst.sa_family != AF_INET) return -EAFNOSUPPORT;

    u32 mask = rt.rt_flags & RTF_HOST ? ~0U : ntohl(sin_addr(&rt.rt_genmask));

    if (~mask & (~mask + 1)) return -EINVAL;

    f.dst = v4_to_in6(sin_addr(&rt.rt_dst));
    f.dst_len = mask ? 32 - __builtin_ctz(mask) : 0;
    f.metric = rt.rt_metric > 0 ? rt.rt_metric - 1 : 0;
    f.scope = RT_SCOPE_LINK;

    if (rt.rt_flags & RTF_MTU)
        f.mtu = rt.rt_mtu;
    if (rt.rt_flags & RTF_REJECT)
        f.type = RTN_UNREACHABLE;

    if ((rt.rt_flags & RTF_GATEWAY) && sin_addr(&rt.rt_gateway)) {
        f.gateway = v4_to_in6(sin_addr(&rt.rt_gateway));
        f.scope = RT_SCOPE_UNIVERSE;
    }

    if (rt.rt_dev) {
        char name[IFNAMSIZ] = "";

        if (strncpy_from_user(name, rt.rt_dev, sizeof(name) - 1) < 0) return -EFAULT;

        f.dev = __dev_get_by_name(net, name);

        if (!f.dev) return -ENODEV;
    }

    if (cmd == SIOCDELRT) {
        f.protocol = 0;
        f.type = 0;
    }

    return change_route(cmd, &f);
}

int inet6_rt_ioctl(struct net* net, u64 cmd, void* arg) {
    struct in6_rtmsg rt;

    if (!net_capable(net, CAP_NET_ADMIN)) return -EPERM;
    if (copy_from_user(&rt, arg, sizeof(rt))) return -EFAULT;
    if (rt.dst_len > 128) return -EINVAL;

    struct fib_info f = {
        .net = net,
        .family = AF_INET6, .protocol = cmd == SIOCADDRT ? RTPROT_BOOT : 0,
        .type = cmd != SIOCADDRT ? 0 : rt.flags & RTF_REJECT ? RTN_UNREACHABLE : RTN_UNICAST,
        .dst = rt.dst, .dst_len = rt.dst_len, .metric = rt.metric,
    };

    if (rt.flags & RTF_GATEWAY)
        f.gateway = rt.gateway;

    if (rt.ifindex) {
        f.dev = __dev_get_by_index(net, rt.ifindex);

        if (!f.dev) return -ENODEV;
    }

    return change_route(cmd, &f);
}

// /proc/net/route and ipv6_route ------------------------------------------------------------

void route_seq_show(struct seq_file* m) {
    struct fib_info* f;

    seq_printf(m, "%-127s\n", "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT");
    rtnl_lock();

    list_for_each_entry(f, &fib_list, node) {
        if (f->net != current_net() || f->family != AF_INET || f->table != RT_TABLE_MAIN) continue;

        be32_t gateway = in6_to_v4(&f->gateway);
        u32 flags = RTF_UP | (gateway ? RTF_GATEWAY : 0) | (f->dst_len == 32 ? RTF_HOST : 0) | (f->dev ? 0 : RTF_REJECT);
        char line[128];

        snprintf(line, sizeof(line), "%s\t%08X\t%08X\t%04X\t%d\t%u\t%d\t%08X\t%d\t%u\t%u", f->dev ? f->dev->name : "*",
                 in6_to_v4(&f->dst), gateway, flags, 0, 0, f->metric, inet_make_mask(f->dst_len), f->mtu, 0, 0);
        seq_printf(m, "%-127s\n", line);
    }

    rtnl_unlock();
}

static void hex_address(struct seq_file* m, const struct in6_addr* a) {
    for (int i = 0; i < 16; i++)
        seq_printf(m, "%02x", a->s6_addr[i]);
}

void ipv6_route_seq_show(struct seq_file* m) {
    struct fib_info* f;

    rtnl_lock();

    list_for_each_entry(f, &fib_list, node) {
        if (f->net != current_net() || f->family != AF_INET6 || f->table < RT_TABLE_MAIN) continue;

        bool gateway = !inet_addr_any(&f->gateway);
        u32 flags = RTF_UP | (gateway ? RTF_GATEWAY : 0) | (f->dst_len == 128 ? RTF_HOST : 0) |
                    (f->type == RTN_LOCAL ? RTF_LOCAL : 0) | (f->dev ? 0 : RTF_REJECT) |
                    (f->protocol == RTPROT_RA ? RTF_ADDRCONF : 0) | (f->expires ? RTF_EXPIRES : 0);

        hex_address(m, &f->dst);
        seq_printf(m, " %02x ", f->dst_len);
        hex_address(m, &in6addr_any);
        seq_puts(m, " 00 ");
        hex_address(m, &f->gateway);
        seq_printf(m, " %08x %08x %08x %08x %8s\n", f->metric, 1, 0, flags, f->dev ? f->dev->name : "lo");
    }

    rtnl_unlock();
}

#include <nucleus/init.h>
#include <nucleus/random.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/mem/slab.h>
#include <nucleus/net/ip.h>
#include <nucleus/time/timer.h>

// Membership in multicast groups. Routers only send a group where somebody wants it, so
// they have to be told: with IGMP version 2 [RFC 2236] for IPv4, and with MLD version 1
// [RFC 2710] for IPv6, which works in the same way.

#define IGMP_QUERY     0x11
#define IGMP_REPORT_V1 0x12
#define IGMP_REPORT_V2 0x16
#define IGMP_LEAVE     0x17
#define IGMP_REPORT_V3 0x22

#define UNSOLICITED          2
#define UNSOLICITED_INTERVAL 10000

struct igmphdr {
    u8 type, code;
    be16_t checksum;
    be32_t group;
};

static void mc_put(struct ip_mc_list* mc) {
    if (!__atomic_sub_fetch(&mc->refs, 1, __ATOMIC_ACQ_REL))
        kfree(mc);
}

// Groups that never leave a link do not need reports
static bool needs_reports(const struct net_device* dev, const struct in6_addr* group) {
    if (dev->flags & IFF_LOOPBACK) return false;
    if (ipv6_addr_v4mapped(group)) return in6_to_v4(group) != htonl(0xE0000001);

    return (group->s6_addr[1] & 0xF) > 1 && !ipv6_addr_equal(group, &in6addr_allnodes);
}

static void send_report(struct ip_mc_list* mc, bool leave) {
    if (ipv6_addr_v4mapped(&mc->addr))
        igmp_send(mc, leave);
    else
        mld_send(mc, leave);
}

static void start_timer(struct ip_mc_list* mc, u32 max_ms) {
    u64 delay = max_ms ? get_random_u64() % max_ms : 0;

    if (mod_soft_timer(&mc->timer, timer_ticks() + delay * TIMER_HZ / 1000 + 1))
        __atomic_add_fetch(&mc->refs, 1, __ATOMIC_RELAXED);
}

static void mc_timer(struct soft_timer* timer) {
    struct ip_mc_list* mc = container_of(timer, struct ip_mc_list, timer);

    if (!__atomic_load_n(&mc->gone, __ATOMIC_ACQUIRE) && netif_running(mc->in_dev->dev)) {
        send_report(mc, false);
        mc->reporter = true;

        if (mc->unsolicited && --mc->unsolicited)
            start_timer(mc, UNSOLICITED_INTERVAL);
    }

    mc_put(mc);
}

static struct ip_mc_list* find(struct in_device* in_dev, const struct in6_addr* group) {
    struct ip_mc_list* mc;

    list_for_each_entry(mc, &in_dev->mc_list, node) {
        if (ipv6_addr_equal(&mc->addr, group)) return mc;
    }

    return NULL;
}

int ip_mc_join(struct net_device* dev, const struct in6_addr* group) {
    struct in_device* in_dev = in_dev_get_rcu(dev);
    struct ip_mc_list* new = kzalloc(sizeof(*new));
    u8 ha[ETH_ALEN];

    if (!in_dev || !new) {
        kfree(new);
        return in_dev ? -ENOMEM : -ENODEV;
    }

    new->addr = *group;
    new->in_dev = in_dev;
    new->users = new->refs = 1;
    soft_timer_setup(&new->timer, mc_timer);
    spin_lock_bh(&in_dev->mc_lock);

    struct ip_mc_list* mc = find(in_dev, group);

    if (mc) {
        mc->users++;
        spin_unlock_bh(&in_dev->mc_lock);
        kfree(new);
        return 0;
    }

    list_add_tail(&new->node, &in_dev->mc_list);

    if (needs_reports(dev, group)) {
        new->unsolicited = UNSOLICITED;
        start_timer(new, 0);
    }

    spin_unlock_bh(&in_dev->mc_lock);

    if (dev->type == ARPHRD_ETHER) {
        ip_mc_map(group, ha);
        dev_mc_add(dev, ha);
    }

    return 0;
}

void ip_mc_leave(struct net_device* dev, const struct in6_addr* group) {
    struct in_device* in_dev = in_dev_get_rcu(dev);
    u8 ha[ETH_ALEN];

    if (!in_dev) return;

    spin_lock_bh(&in_dev->mc_lock);

    struct ip_mc_list* mc = find(in_dev, group);

    if (!mc || --mc->users) {
        spin_unlock_bh(&in_dev->mc_lock);
        return;
    }

    list_del(&mc->node);
    __atomic_store_n(&mc->gone, true, __ATOMIC_RELEASE);

    if (del_soft_timer(&mc->timer))
        mc_put(mc);

    spin_unlock_bh(&in_dev->mc_lock);

    if (mc->reporter && netif_running(dev))
        send_report(mc, true);

    if (dev->type == ARPHRD_ETHER) {
        ip_mc_map(group, ha);
        dev_mc_del(dev, ha);
    }

    mc_put(mc);
}

bool ip_check_mc(struct net_device* dev, const struct in6_addr* group) {
    struct in_device* in_dev = in_dev_get_rcu(dev);

    if (!in_dev) return false;

    // As on Linux, the loopback interface has everything that somebody could want
    spin_lock_bh(&in_dev->mc_lock);

    bool found = find(in_dev, group);

    spin_unlock_bh(&in_dev->mc_lock);

    return found;
}

// A router wants to know who is there: answer after a random time, so that one is enough
void ip_mc_heard_query(struct in_device* in_dev, int family, const struct in6_addr* group, u32 max_ms) {
    struct ip_mc_list* mc;

    spin_lock_bh(&in_dev->mc_lock);

    list_for_each_entry(mc, &in_dev->mc_list, node) {
        bool v4 = ipv6_addr_v4mapped(&mc->addr);

        if (v4 != (family == AF_INET) || !needs_reports(in_dev->dev, &mc->addr)) continue;
        if (group && !ipv6_addr_equal(group, &mc->addr)) continue;

        start_timer(mc, max_ms);
    }

    spin_unlock_bh(&in_dev->mc_lock);
}

void ip_mc_heard_report(struct in_device* in_dev, const struct in6_addr* group) {
    spin_lock_bh(&in_dev->mc_lock);

    struct ip_mc_list* mc = find(in_dev, group);

    if (mc) {
        if (del_soft_timer(&mc->timer))
            mc_put(mc);

        mc->reporter = false;
        mc->unsolicited = 0;
    }

    spin_unlock_bh(&in_dev->mc_lock);
}

// IGMP -------------------------------------------------------------------------------------

void igmp_send(struct ip_mc_list* mc, bool leave) {
    struct net_device* dev = mc->in_dev->dev;
    u32 header = sizeof(struct iphdr) + 4;
    struct sk_buff* skb = alloc_skb(MAX_HEADER + header + sizeof(struct igmphdr));

    if (!skb) return;

    skb_reserve(skb, MAX_HEADER);
    skb_reset_network_header(skb);
    skb->dst = dst_alloc(dev, RTN_MULTICAST);

    if (!skb->dst) {
        kfree_skb(skb);
        return;
    }

    struct iphdr* ip = skb_put_zero(skb, header);

    // With the option "router alert", so that routers look at it
    *ip = (struct iphdr) {
        .version = 4, .ihl = 6, .tos = 0xC0, .frag_off = htons(IP_DF), .id = ip_next_id(), .ttl = 1,
        .protocol = IPPROTO_IGMP, .saddr = inet_select_addr(dev, 0, RT_SCOPE_LINK),
        .daddr = leave ? htonl(0xE0000002) : in6_to_v4(&mc->addr),
    };
    *(be32_t*)(ip + 1) = htonl(0x94040000);

    struct igmphdr* igmp = skb_put_zero(skb, sizeof(*igmp));

    igmp->type = leave ? IGMP_LEAVE : IGMP_REPORT_V2;
    igmp->group = in6_to_v4(&mc->addr);
    igmp->checksum = csum_fold(csum_partial(igmp, sizeof(*igmp), 0));
    skb->protocol = htons(ETH_P_IP);
    skb->dev = dev;
    ip_local_out(skb);
}

static int igmp_rcv(struct sk_buff* skb) {
    struct in_device* in_dev = in_dev_get_rcu(skb->dev);
    const struct igmphdr* igmp = (const struct igmphdr*)skb->data;

    if (!in_dev || skb->len < sizeof(*igmp) || csum_fold(csum_partial(skb->data, skb->len, 0))) goto out;

    struct in6_addr group = v4_to_in6(igmp->group);

    if (igmp->type == IGMP_QUERY) {
        // Version 1 has no time in it, which means 10 seconds
        u32 max_ms = igmp->code ? igmp->code * 100 : 10000;

        ip_mc_heard_query(in_dev, AF_INET, igmp->group ? &group : NULL, max_ms);
    } else if ((igmp->type == IGMP_REPORT_V1 || igmp->type == IGMP_REPORT_V2) && skb->pkt_type != PACKET_LOOPBACK) {
        ip_mc_heard_report(in_dev, &group);
    }

out:
    kfree_skb(skb);

    return 0;
}

// /proc/net/igmp
void igmp_seq_show(struct seq_file* m) {
    struct net_device* dev;

    seq_puts(m, "Idx\tDevice    : Count Querier\tGroup    Users Timer\tReporter\n");
    rtnl_lock();

    for_each_netdev(current_net(), dev) {
        struct ip_mc_list* mc;
        u32 count = 0;

        if (!dev->ip_ptr) continue;

        spin_lock_bh(&dev->ip_ptr->mc_lock);

        list_for_each_entry(mc, &dev->ip_ptr->mc_list, node)
            count += ipv6_addr_v4mapped(&mc->addr);

        if (count)
            seq_printf(m, "%d\t%-10s: %5d %7s\n", dev->ifindex, dev->name, count, "V2");

        list_for_each_entry(mc, &dev->ip_ptr->mc_list, node) {
            if (ipv6_addr_v4mapped(&mc->addr))
                seq_printf(m, "\t\t\t\t%08X %5d %d:%08lX\t\t%d\n", in6_to_v4(&mc->addr), mc->users,
                           timer_pending(&mc->timer.timer), 0UL, mc->reporter);
        }

        spin_unlock_bh(&dev->ip_ptr->mc_lock);
    }

    rtnl_unlock();
}

void igmp6_seq_show(struct seq_file* m) {
    struct net_device* dev;

    rtnl_lock();

    for_each_netdev(current_net(), dev) {
        struct ip_mc_list* mc;

        if (!dev->ip_ptr) continue;

        spin_lock_bh(&dev->ip_ptr->mc_lock);

        list_for_each_entry(mc, &dev->ip_ptr->mc_list, node) {
            if (ipv6_addr_v4mapped(&mc->addr)) continue;

            seq_printf(m, "%-4d %-15s ", dev->ifindex, dev->name);

            for (int i = 0; i < 16; i++)
                seq_printf(m, "%02x", mc->addr.s6_addr[i]);

            seq_printf(m, " %5d %08X %ld\n", mc->users, mc->reporter ? 4 : 0, 0L);
        }

        spin_unlock_bh(&dev->ip_ptr->mc_lock);
    }

    rtnl_unlock();
}

static const struct net_protocol igmp_protocol = { .handler = igmp_rcv };

static int igmp_init(void) {
    inet_add_protocol(&igmp_protocol, IPPROTO_IGMP);

    return 0;
}

fs_initcall(igmp_init);

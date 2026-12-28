#include <nucleus/net/ip.h>

// Neighbour discovery [RFC 4861]: for IPv6, it does what ARP does for IPv4

#define ND_OPT_SOURCE_LL 1
#define ND_OPT_TARGET_LL 2

#define NA_ROUTER    0x80000000U
#define NA_SOLICITED 0x40000000U
#define NA_OVERRIDE  0x20000000U

struct nd_msg {
    struct icmphdr icmp;
    struct in6_addr target;
};

static struct sk_buff* nd_alloc(void) {
    struct sk_buff* skb = alloc_skb(MAX_HEADER + sizeof(struct ipv6hdr) + sizeof(struct nd_msg) + 32);

    if (skb)
        skb_reserve(skb, MAX_HEADER + sizeof(struct ipv6hdr));

    return skb;
}

static void put_address(struct sk_buff* skb, u8 type, const struct net_device* dev) {
    u8* option = skb_put_zero(skb, 8);

    option[0] = type;
    option[1] = 1;
    memcpy(option + 2, dev->dev_addr, ETH_ALEN);
}

// The address in an option, or NULL. `bad` is set if the options make no sense.
static const u8* find_option(const u8* p, const u8* end, u8 type, bool* bad) {
    const u8* found = NULL;

    while (end - p >= 2) {
        u32 length = p[1] * 8;

        if (!length || length > (usize)(end - p)) {
            *bad = true;
            return NULL;
        }

        if (p[0] == type && length == 8)
            found = p + 2;

        p += length;
    }

    return found;
}

void ndisc_send_ns(struct net_device* dev, const struct in6_addr* target, const struct in6_addr* daddr,
                   const struct in6_addr* saddr, const u8* ha) {
    struct sk_buff* skb = nd_alloc();

    (void)ha;

    if (!skb) return;

    struct nd_msg* msg = skb_put_zero(skb, sizeof(*msg));

    msg->icmp.type = NDISC_NEIGHBOUR_SOLICITATION;
    msg->target = *target;

    if (!inet_addr_any(saddr))
        put_address(skb, ND_OPT_SOURCE_LL, dev);

    icmp6_send_packet(dev, skb, saddr, daddr, 255);
}

void ndisc_solicit(struct neighbour* n, const u8* ha) {
    struct in6_addr daddr = n->key;
    struct in6_addr saddr = { 0 };

    if (ipv6_dev_get_saddr(n->dev, &n->key, &saddr) && ipv6_get_lladdr(n->dev, &saddr)) return;

    // To the group of all addresses with the same end
    if (!ha) {
        daddr = (struct in6_addr) { .s6_addr = { 0xFF, 0x02, [11] = 1, 0xFF } };
        memcpy(daddr.s6_addr + 13, n->key.s6_addr + 13, 3);
    }

    ndisc_send_ns(n->dev, &n->key, &daddr, &saddr, ha);
}

void ndisc_send_na(struct net_device* dev, const struct in6_addr* daddr, const struct in6_addr* target,
                   bool solicited, bool override) {
    struct sk_buff* skb = nd_alloc();
    struct in_device* in_dev = in_dev_get_rcu(dev);

    if (!skb) return;

    struct nd_msg* msg = skb_put_zero(skb, sizeof(*msg));

    msg->icmp.type = NDISC_NEIGHBOUR_ADVERTISEMENT;
    msg->icmp.un.info = htonl((in_dev && in_dev->cnf6.forwarding ? NA_ROUTER : 0) | (solicited ? NA_SOLICITED : 0) |
                              (override ? NA_OVERRIDE : 0));
    msg->target = *target;
    put_address(skb, ND_OPT_TARGET_LL, dev);
    icmp6_send_packet(dev, skb, target, daddr, 255);
}

void ndisc_send_rs(struct net_device* dev) {
    struct sk_buff* skb = nd_alloc();
    struct in6_addr saddr = { 0 };

    if (!skb) return;

    struct icmphdr* icmp = skb_put_zero(skb, sizeof(*icmp));

    icmp->type = NDISC_ROUTER_SOLICITATION;

    if (!ipv6_get_lladdr(dev, &saddr))
        put_address(skb, ND_OPT_SOURCE_LL, dev);

    icmp6_send_packet(dev, skb, &saddr, &in6addr_allrouters, 255);
}

static void learn(const struct in6_addr* address, struct net_device* dev, const u8* ha, u8 state, u32 flags, bool create) {
    struct neighbour* n = neigh_lookup(address, dev, create);

    if (!n) return;

    neigh_update(n, ha, state, flags);
    neigh_release(n);
}

static void rcv_ns(struct sk_buff* skb) {
    const struct nd_msg* msg = (const struct nd_msg*)skb->data;
    struct in6_addr saddr = IPCB(skb)->saddr, target = msg->target;
    struct net_device* dev = skb->dev;
    bool bad = false;
    bool dad = inet_addr_any(&saddr);
    const u8* ha = find_option((const u8*)(msg + 1), skb->tail, ND_OPT_SOURCE_LL, &bad);

    if (bad || (dad && ha)) return;

    struct inet_ifaddr* ifa = inet_find_ifaddr(dev, &target, -1);

    if (!ifa) return;

    // Somebody else tries the same address at the same time as we do
    if (ifa->flags & IFA_F_TENTATIVE) {
        if (dad)
            addrconf_dad_failed(dev, &target);
        return;
    }

    if (ifa->flags & IFA_F_DADFAILED) return;

    if (dad) {
        ndisc_send_na(dev, &in6addr_allnodes, &target, false, true);
        return;
    }

    if (ha)
        learn(&saddr, dev, ha, NUD_STALE, NEIGH_UPDATE_F_OVERRIDE, true);

    ndisc_send_na(dev, &saddr, &target, true, true);
}

static void rcv_na(struct sk_buff* skb) {
    const struct nd_msg* msg = (const struct nd_msg*)skb->data;
    struct in6_addr target = msg->target;
    u32 info = ntohl(msg->icmp.un.info);
    struct net_device* dev = skb->dev;
    bool bad = false;
    const u8* ha = find_option((const u8*)(msg + 1), skb->tail, ND_OPT_TARGET_LL, &bad);

    if (bad || ipv6_addr_is_multicast(&target) || ((info & NA_SOLICITED) && ipv6_addr_is_multicast(&IPCB(skb)->daddr)))
        return;

    // The address that we want has an owner already
    if (inet_find_ifaddr(dev, &target, -1)) {
        if (skb->pkt_type != PACKET_LOOPBACK)
            addrconf_dad_failed(dev, &target);
        return;
    }

    learn(&target, dev, ha, info & NA_SOLICITED ? NUD_REACHABLE : NUD_STALE,
          (info & NA_OVERRIDE ? NEIGH_UPDATE_F_OVERRIDE : 0) | NEIGH_UPDATE_F_ISROUTER |
          (info & NA_ROUTER ? NEIGH_UPDATE_F_ROUTER : 0), false);
}

static void rcv_ra(struct sk_buff* skb) {
    bool bad = false;
    const u8* ha = find_option(skb->data + 16, skb->tail, ND_OPT_SOURCE_LL, &bad);

    if (bad || !ipv6_addr_is_linklocal(&IPCB(skb)->saddr)) return;

    if (ha)
        learn(&IPCB(skb)->saddr, skb->dev, ha, NUD_STALE, NEIGH_UPDATE_F_OVERRIDE | NEIGH_UPDATE_F_ISROUTER |
              NEIGH_UPDATE_F_ROUTER, true);

    addrconf_router_adv(skb_get(skb));
}

int ndisc_rcv(struct sk_buff* skb) {
    const struct icmphdr* icmp = (const struct icmphdr*)skb->data;

    // The hop limit proves that it comes from this link
    if (IPCB(skb)->ttl == 255 && !icmp->code) {
        if (icmp->type == NDISC_NEIGHBOUR_SOLICITATION && skb->len >= sizeof(struct nd_msg))
            rcv_ns(skb);
        else if (icmp->type == NDISC_NEIGHBOUR_ADVERTISEMENT && skb->len >= sizeof(struct nd_msg))
            rcv_na(skb);
        else if (icmp->type == NDISC_ROUTER_ADVERTISEMENT && skb->len >= 16)
            rcv_ra(skb);
    }

    kfree_skb(skb);

    return 0;
}

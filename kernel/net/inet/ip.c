#include <nucleus/init.h>
#include <nucleus/random.h>
#include <nucleus/net/inet_sock.h>

// IPv4 [RFC 791], and what both versions have in common on the way out

// The first number of a row, so that nobody can count our packets
be16_t ip_next_id(void) {
    static u32 id = 0;

    if (!id)
        id = (u32)get_random_u64() | 1;

    return htons(__atomic_add_fetch(&id, 1, __ATOMIC_RELAXED));
}

static void set_checksum(struct iphdr* ip) {
    ip->check = 0;
    ip->check = csum_fold(csum_partial(ip, ip->ihl * 4, 0));
}

// Out -----------------------------------------------------------------------------------------

int ip_finish_output(struct sk_buff* skb) {
    struct net_device* dev = skb->dst->dev;
    bool v4 = skb->protocol == htons(ETH_P_IP);
    struct in6_addr next = skb->dst->gateway;
    u8 ha[MAX_ADDR_LEN];

    skb->dev = dev;
    SNMP_INC(IP_OUTREQUESTS);

    if (inet_addr_any(&next))
        next = v4 ? v4_to_in6(ip_hdr(skb)->daddr) : ipv6_hdr(skb)->daddr;

    bool multicast = inet_addr_is_multicast(&next);

    if (dev->addr_len && !(dev->flags & (IFF_LOOPBACK | IFF_NOARP)) && !multicast && skb->dst->type != RTN_BROADCAST) {
        struct neighbour* n = neigh_lookup(&next, dev, true);

        if (!n) {
            kfree_skb(skb);
            return -ENOBUFS;
        }

        int result = neigh_output(n, skb);

        neigh_release(n);

        return result;
    }

    if (skb_cow(skb, dev->hard_header_len)) {
        kfree_skb(skb);
        return -ENOMEM;
    }

    if (multicast)
        ip_mc_map(&next, ha);
    else
        memcpy(ha, dev->flags & IFF_LOOPBACK ? dev->dev_addr : dev->broadcast, sizeof(ha));

    dev_hard_header(skb, dev, ntohs(skb->protocol), ha, NULL);

    return dev_queue_xmit(skb);
}

// Cuts a packet into pieces that fit
static int fragment(struct sk_buff* skb, u32 mtu) {
    const struct iphdr* ip = ip_hdr(skb);
    u32 header = ip->ihl * 4;
    u32 room = (mtu - header) & ~7U;
    u32 start = ntohs(ip->frag_off);
    int error = skb_checksum_help(skb);

    ip = ip_hdr(skb);

    for (u32 pos = header; !error && pos < skb->len; pos += room) {
        u32 size = skb->len - pos < room ? skb->len - pos : room;
        struct sk_buff* part = alloc_skb(MAX_HEADER + header + size);

        if (!part) {
            error = -ENOMEM;
            break;
        }

        skb_reserve(part, MAX_HEADER);
        skb_reset_network_header(part);
        skb_put_data(part, skb->data, header);
        skb_put_data(part, skb->data + pos, size);
        part->protocol = skb->protocol;
        part->priority = skb->priority;
        part->dst = dst_hold(skb->dst);

        if (skb->sk)
            skb_set_owner_w(part, skb->sk);

        struct iphdr* new = ip_hdr(part);
        bool more = pos + size < skb->len || (start & IP_MF);

        new->tot_len = htons(header + size);
        new->frag_off = htons(((start & IP_OFFSET) + (pos - header) / 8) | (more ? IP_MF : 0));
        set_checksum(new);
        SNMP_INC(IP_FRAGCREATES);
        error = ip_finish_output(part);
    }

    if (error)
        SNMP_INC(IP_FRAGFAILS);
    else
        SNMP_INC(IP_FRAGOKS);

    kfree_skb(skb);

    return error;
}

int ip_output(struct sk_buff* skb) {
    u32 mtu = dst_mtu(skb->dst);

    if (skb->len <= mtu) return ip_finish_output(skb);

    if (ip_hdr(skb)->frag_off & htons(IP_DF)) {
        SNMP_INC(IP_FRAGFAILS);
        kfree_skb(skb);
        return -EMSGSIZE;
    }

    return fragment(skb, mtu);
}

int ip_local_out(struct sk_buff* skb) {
    struct iphdr* ip = ip_hdr(skb);

    ip->tot_len = htons(skb->len);
    set_checksum(ip);

    return ip_output(skb);
}

void ip_loop_copy(struct sk_buff* skb) {
    struct sk_buff* copy = skb_copy(skb, MAX_HEADER, 0);

    if (!copy) return;

    skb_dst_drop(copy);
    copy->dev = skb->dst->dev;
    copy->pkt_type = PACKET_LOOPBACK;
    copy->mac_header = copy->network_header;

    if (copy->ip_summed == CHECKSUM_NONE)
        copy->ip_summed = CHECKSUM_UNNECESSARY;

    netif_rx(copy);
}

int ip_xmit(struct sock* sk, struct sk_buff* skb, const struct flowi* fl, struct dst_entry* dst,
            const struct ip_options* opt) {
    bool v4 = flow_family(fl) == AF_INET;
    bool multicast = inet_addr_is_multicast(&fl->daddr);
    int ttl = opt->ttl >= 0 ? opt->ttl : dst->hoplimit ? (int)dst->hoplimit : 0;

    skb_dst_drop(skb);
    skb->dst = dst_hold(dst);
    skb->loop_iif = dst->loop_iif;

    if (sk) {
        skb->priority = sk->priority ? sk->priority : opt->tos >> 1 & 0xF;

        if (!skb->sk)
            skb_set_owner_w(skb, sk);
    }

    if (v4) {
        struct iphdr* ip = skb_push(skb, sizeof(*ip));

        skb_reset_network_header(skb);
        skb->protocol = htons(ETH_P_IP);
        *ip = (struct iphdr) {
            .version = 4, .ihl = 5, .tos = opt->tos, .frag_off = opt->dont_fragment ? htons(IP_DF) : 0,
            .id = ip_next_id(), .ttl = ttl ? ttl : net_sysctls.ip_default_ttl, .protocol = fl->proto,
            .saddr = in6_to_v4(&fl->saddr), .daddr = in6_to_v4(&fl->daddr), .tot_len = htons(skb->len),
        };
        set_checksum(ip);
    } else {
        struct ipv6hdr* ip = skb_push(skb, sizeof(*ip));
        struct in_device* in_dev = in_dev_get_rcu(dst->dev);

        skb_reset_network_header(skb);
        skb->protocol = htons(ETH_P_IPV6);
        *ip = (struct ipv6hdr) {
            .version = 6, .priority = opt->tos >> 4, .flow_lbl = { opt->tos << 4 }, .nexthdr = fl->proto,
            .hop_limit = ttl ? ttl : in_dev ? in_dev->cnf6.hop_limit : IP_DEFAULT_TTL,
            .payload_len = htons(skb->len - sizeof(*ip)), .saddr = fl->saddr, .daddr = fl->daddr,
        };
    }

    // Those who listen on this machine do not hear what goes to the wire
    if (!(dst->dev->flags & IFF_LOOPBACK) &&
        ((multicast && opt->mc_loop && ip_check_mc(dst->dev, &fl->daddr)) || dst->type == RTN_BROADCAST))
        ip_loop_copy(skb);

    if (multicast && !opt->ttl) {
        kfree_skb(skb);
        return 0;
    }

    return v4 ? ip_output(skb) : ip6_local_out(skb);
}

// In -------------------------------------------------------------------------------------------

void ip_deliver(struct sk_buff* skb, u8 proto) {
    bool v4 = IPCB(skb)->family == 4;
    const struct net_protocol* prot = v4 ? rcu_dereference(inet_protos[proto]) : rcu_dereference(inet6_protos[proto]);
    bool raw = raw_rcv(skb, proto);

    if (prot) {
        SNMP_INC(IP_INDELIVERS);
        prot->handler(skb);
        return;
    }

    if (!raw) {
        SNMP_INC(IP_INUNKNOWNPROTOS);

        if (v4)
            icmp_send(skb, ICMP_DEST_UNREACH, ICMP_PROT_UNREACH, 0);
        else
            icmpv6_send(skb, ICMPV6_PARAMPROB, ICMPV6_UNK_NEXTHDR, IPCB(skb)->nhoff);
    }

    kfree_skb(skb);
}

static void local_deliver(struct sk_buff* skb) {
    const struct iphdr* ip = ip_hdr(skb);
    u32 frag_max = 0;

    if (ip->frag_off & htons(IP_MF | IP_OFFSET)) {
        struct frag_key key = {
            .saddr = v4_to_in6(ip->saddr), .daddr = v4_to_in6(ip->daddr), .id = ip->id, .proto = ip->protocol,
        };

        frag_max = skb->len;
        skb_pull(skb, ip->ihl * 4);
        skb = ip_frag_queue(skb, &key, (ntohs(ip->frag_off) & IP_OFFSET) * 8, ip->frag_off & htons(IP_MF));

        if (!skb) return;

        struct iphdr* whole = ip_hdr(skb);

        whole->tot_len = htons(skb->tail - (u8*)whole);
        whole->frag_off = 0;
        set_checksum(whole);
        ip = whole;
    } else {
        skb_pull(skb, ip->ihl * 4);
    }

    skb_reset_transport_header(skb);
    *IPCB(skb) = (struct inet_skb_parm) {
        .saddr = v4_to_in6(ip->saddr), .daddr = v4_to_in6(ip->daddr), .iif = skb->dev->ifindex, .family = 4,
        .ttl = ip->ttl, .tos = ip->tos, .frag_max = frag_max,
    };
    ip_deliver(skb, ip->protocol);
}

static void forward(struct sk_buff* skb) {
    const struct iphdr* old = ip_hdr(skb);

    if (old->ttl <= 1) {
        icmp_send(skb, ICMP_TIME_EXCEEDED, ICMP_EXC_TTL, 0);
        goto drop;
    }

    if (skb->len > dst_mtu(skb->dst) && (old->frag_off & htons(IP_DF))) {
        SNMP_INC(IP_FRAGFAILS);
        icmp_send(skb, ICMP_DEST_UNREACH, ICMP_FRAG_NEEDED, dst_mtu(skb->dst));
        goto drop;
    }

    if (skb_cow(skb, skb->dst->dev->hard_header_len)) goto drop;

    struct iphdr* ip = ip_hdr(skb);

    ip->ttl--;
    set_checksum(ip);
    SNMP_INC(IP_FORWDATAGRAMS);
    ip_output(skb);
    return;

drop:
    kfree_skb(skb);
}

// Routes chosen by the sender could lead around a firewall, so nobody accepts them
static bool has_source_route(const struct iphdr* ip) {
    const u8* option = (const u8*)(ip + 1);
    const u8* end = (const u8*)ip + ip->ihl * 4;

    while (option < end && *option) {
        if (*option == 1) {
            option++;
            continue;
        }

        if (*option == 131 || *option == 137) return true;
        if (end - option < 2 || option[1] < 2) return false;

        option += option[1];
    }

    return false;
}

int ip_rcv(struct sk_buff* skb, struct net_device* dev, struct packet_type* pt) {
    const struct iphdr* ip = (const struct iphdr*)skb->data;

    (void)dev;
    (void)pt;

    if (skb->pkt_type == PACKET_OTHERHOST) goto drop;

    SNMP_INC(IP_INRECEIVES);

    if (skb->len < sizeof(*ip) || ip->version != 4 || ip->ihl < 5 || skb->len < ip->ihl * 4U ||
        ntohs(ip->tot_len) > skb->len || ntohs(ip->tot_len) < ip->ihl * 4U || csum_fold(csum_partial(ip, ip->ihl * 4, 0))) {
        SNMP_INC(IP_INHDRERRORS);
        goto drop;
    }

    // Small frames are filled up with zeros
    skb_trim(skb, ntohs(ip->tot_len));

    if (ip->ihl > 5 && has_source_route(ip)) goto drop;

    struct in6_addr saddr = v4_to_in6(ip->saddr), daddr = v4_to_in6(ip->daddr);

    skb_dst_drop(skb);

    if (route_input(skb, &saddr, &daddr, ip->tos, &skb->dst)) {
        SNMP_INC(IP_INADDRERRORS);
        goto drop;
    }

    if (skb->dst->type == RTN_UNICAST)
        forward(skb);
    else
        local_deliver(skb);

    return 0;

drop:
    kfree_skb(skb);

    return 0;
}

static struct packet_type ip_packet_type = { .type = htons(ETH_P_IP), .func = ip_rcv };

static int ip_init(void) {
    dev_add_pack(&ip_packet_type);

    return 0;
}

fs_initcall(ip_init);

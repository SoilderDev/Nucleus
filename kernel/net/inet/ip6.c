#include <nucleus/init.h>
#include <nucleus/net/inet_sock.h>

// IPv6 [RFC 8200]

// Out -----------------------------------------------------------------------------------------

static int fragment(struct sk_buff* skb, u32 mtu) {
    struct ipv6hdr header;
    u32 room = (mtu - sizeof(header) - sizeof(struct frag_hdr)) & ~7U;
    be32_t id = (be32_t)ip_next_id() << 16 | ip_next_id();
    int error = skb_checksum_help(skb);

    header = *ipv6_hdr(skb);

    for (u32 pos = sizeof(header); !error && pos < skb->len; pos += room) {
        u32 size = skb->len - pos < room ? skb->len - pos : room;
        struct sk_buff* part = alloc_skb(MAX_HEADER + sizeof(header) + sizeof(struct frag_hdr) + size);

        if (!part) {
            error = -ENOMEM;
            break;
        }

        skb_reserve(part, MAX_HEADER);
        skb_reset_network_header(part);

        struct ipv6hdr* ip = skb_put_data(part, &header, sizeof(header));
        struct frag_hdr* frag = skb_put_zero(part, sizeof(*frag));

        ip->payload_len = htons(sizeof(*frag) + size);
        ip->nexthdr = NEXTHDR_FRAGMENT;
        frag->nexthdr = header.nexthdr;
        frag->frag_off = htons((pos - sizeof(header)) | (pos + size < skb->len ? IP6_MF : 0));
        frag->identification = id;
        skb_put_data(part, skb->data + pos, size);
        part->protocol = skb->protocol;
        part->priority = skb->priority;
        part->loop_iif = skb->loop_iif;
        part->dst = dst_hold(skb->dst);

        if (skb->sk)
            skb_set_owner_w(part, skb->sk);

        SNMP_INC(IP_FRAGCREATES);
        error = ip_finish_output(part);
    }

    kfree_skb(skb);

    return error;
}

int ip6_local_out(struct sk_buff* skb) {
    u32 mtu = dst_mtu(skb->dst);

    return skb->len <= mtu ? ip_finish_output(skb) : fragment(skb, mtu < IPV6_MIN_MTU ? IPV6_MIN_MTU : mtu);
}

void icmp6_send_packet(struct net_device* dev, struct sk_buff* skb, const struct in6_addr* saddr,
                       const struct in6_addr* daddr, int hop_limit) {
    struct icmphdr* icmp = (struct icmphdr*)skb->data;
    struct ipv6hdr* ip;

    icmp->checksum = 0;
    icmp->checksum = inet_csum_magic(saddr, daddr, skb->len, IPPROTO_ICMPV6, csum_partial(icmp, skb->len, 0));
    ip = skb_push(skb, sizeof(*ip));
    skb_reset_network_header(skb);
    *ip = (struct ipv6hdr) {
        .version = 6, .payload_len = htons(skb->len - sizeof(*ip)), .nexthdr = IPPROTO_ICMPV6, .hop_limit = hop_limit,
        .saddr = *saddr, .daddr = *daddr,
    };
    skb->protocol = htons(ETH_P_IPV6);
    skb->priority = 7;
    skb->dst = dst_alloc(dev, ipv6_addr_is_multicast(daddr) ? RTN_MULTICAST : RTN_UNICAST);

    if (skb->dst) {
        SNMP_INC(ICMP_OUTMSGS);
        ip_finish_output(skb);
    } else {
        kfree_skb(skb);
    }
}

// In -------------------------------------------------------------------------------------------

// The options in one of the headers that carry them. False if the packet has to go.
static bool parse_options(struct sk_buff* skb, const u8* option, u32 length) {
    const u8* end = option + length;

    while (option < end) {
        if (*option == 0) {
            option++;
            continue;
        }

        if (end - option < 2 || end - option - 2 < option[1]) return false;

        // The two highest bits say what to do with one that is not known. 1 is padding,
        // and 5 wants routers to look at the packet.
        if (*option != 1 && *option != 5 && *option >> 6) {
            if (*option >> 6 == 2 || (*option >> 6 == 3 && skb->pkt_type == PACKET_HOST))
                icmpv6_send(skb, ICMPV6_PARAMPROB, ICMPV6_UNK_OPTION, option - (u8*)skb_network_header(skb));

            return false;
        }

        option += 2 + option[1];
    }

    return true;
}

static struct sk_buff* reassemble(struct sk_buff* skb) {
    const struct ipv6hdr* ip = ipv6_hdr(skb);
    const struct frag_hdr* frag = (const struct frag_hdr*)skb->data;
    u32 offset = ntohs(frag->frag_off) & ~7U;
    bool more = frag->frag_off & htons(IP6_MF);
    struct frag_key key = {
        .saddr = ip->saddr, .daddr = ip->daddr, .id = frag->identification,
        .iif = ipv6_addr_is_linklocal(&ip->saddr) ? skb->dev->ifindex : 0,
    };

    skb_pull(skb, sizeof(*frag));
    IPCB(skb)->frag_max = skb->tail - (u8*)ip;

    // A fragment that is all of it needs no others [RFC 6946]
    if (offset || more)
        skb = ip_frag_queue(skb, &key, offset, more);

    if (!skb) return NULL;

    // The headers move over the one that is not needed any more
    u8* start = skb_network_header(skb);
    u8* gone = skb->data - sizeof(struct frag_hdr);

    if (skb_cloned(skb)) {
        if (skb_cow(skb, 0)) {
            kfree_skb(skb);
            return NULL;
        }

        start = skb_network_header(skb);
        gone = skb->data - sizeof(struct frag_hdr);
    }

    u8 next = gone[0];

    memmove(start + sizeof(struct frag_hdr), start, gone - start);
    skb->network_header += sizeof(struct frag_hdr);
    start += sizeof(struct frag_hdr);
    start[IPCB(skb)->nhoff] = next;
    ipv6_hdr(skb)->payload_len = htons(skb->tail - start - sizeof(struct ipv6hdr));

    return skb;
}

static void local_deliver(struct sk_buff* skb) {
    const struct ipv6hdr* ip = ipv6_hdr(skb);
    u8 next = ip->nexthdr;
    bool first = true;

    *IPCB(skb) = (struct inet_skb_parm) {
        .saddr = ip->saddr, .daddr = ip->daddr, .iif = skb->loop_iif ? skb->loop_iif : skb->dev->ifindex, .family = 6,
        .ttl = ip->hop_limit, .tos = ip->priority << 4 | ip->flow_lbl[0] >> 4,
        .nhoff = __builtin_offsetof(struct ipv6hdr, nexthdr),
    };
    skb_pull(skb, sizeof(*ip));

    // Headers with more information can come before the protocol
    for (;; first = false) {
        const u8* header = skb->data;

        if (next == NEXTHDR_NONE) goto drop;
        if (next != NEXTHDR_HOP && next != NEXTHDR_DEST && next != NEXTHDR_ROUTING && next != NEXTHDR_FRAGMENT) break;
        if (skb->len < 8) goto bad;

        if (next == NEXTHDR_FRAGMENT) {
            // Only the last one may have another length
            if ((get_be16(header + 2) & IP6_MF) && (skb->len & 7)) {
                icmpv6_send(skb, ICMPV6_PARAMPROB, ICMPV6_HDR_FIELD, __builtin_offsetof(struct ipv6hdr, payload_len));
                goto drop;
            }

            skb = reassemble(skb);

            if (!skb) return;

            next = ((u8*)skb_network_header(skb))[IPCB(skb)->nhoff];
            continue;
        }

        u32 length = 8 + header[1] * 8;

        if (skb->len < length) goto bad;

        if (next == NEXTHDR_ROUTING) {
            // Segments that are left would send it on
            if (header[3]) {
                icmpv6_send(skb, ICMPV6_PARAMPROB, ICMPV6_HDR_FIELD, header + 2 - (u8*)skb_network_header(skb));
                goto drop;
            }
        } else if (next == NEXTHDR_HOP && !first) {
            icmpv6_send(skb, ICMPV6_PARAMPROB, ICMPV6_UNK_NEXTHDR, IPCB(skb)->nhoff);
            goto drop;
        } else if (!parse_options(skb, header + 2, length - 2)) {
            goto drop;
        }

        IPCB(skb)->nhoff = header - (u8*)skb_network_header(skb);
        next = header[0];
        skb_pull(skb, length);
    }

    skb_reset_transport_header(skb);
    ip_deliver(skb, next);
    return;

bad:
    SNMP_INC(IP_INHDRERRORS);
drop:
    kfree_skb(skb);
}

static void forward(struct sk_buff* skb) {
    if (ipv6_hdr(skb)->hop_limit <= 1) {
        icmpv6_send(skb, ICMPV6_TIME_EXCEED, ICMPV6_EXC_HOPLIMIT, 0);
    } else if (skb->len > dst_mtu(skb->dst)) {
        icmpv6_send(skb, ICMPV6_PKT_TOOBIG, 0, dst_mtu(skb->dst));
    } else if (!skb_cow(skb, skb->dst->dev->hard_header_len)) {
        ipv6_hdr(skb)->hop_limit--;
        SNMP_INC(IP_FORWDATAGRAMS);
        ip_finish_output(skb);
        return;
    }

    kfree_skb(skb);
}

int ipv6_rcv(struct sk_buff* skb, struct net_device* dev, struct packet_type* pt) {
    const struct ipv6hdr* ip = (const struct ipv6hdr*)skb->data;
    struct in_device* in_dev = in_dev_get_rcu(dev);

    (void)pt;

    if (skb->pkt_type == PACKET_OTHERHOST || !in_dev || in_dev->cnf6.disable_ipv6) goto drop;

    SNMP_INC(IP_INRECEIVES);

    if (skb->len < sizeof(*ip) || ip->version != 6 || ntohs(ip->payload_len) > skb->len - sizeof(*ip)) {
        SNMP_INC(IP_INHDRERRORS);
        goto drop;
    }

    skb_trim(skb, sizeof(*ip) + ntohs(ip->payload_len));

    struct in6_addr saddr = ip->saddr, daddr = ip->daddr;

    // Those would be taken for IPv4 by the rest
    if (ipv6_addr_v4mapped(&saddr) || ipv6_addr_v4mapped(&daddr) || inet_addr_any(&daddr)) goto drop;

    skb_dst_drop(skb);

    if (route_input(skb, &saddr, &daddr, ip->priority << 4 | ip->flow_lbl[0] >> 4, &skb->dst)) {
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

static struct packet_type ipv6_packet_type = { .type = htons(ETH_P_IPV6), .func = ipv6_rcv };

static int ipv6_init(void) {
    dev_add_pack(&ipv6_packet_type);

    return 0;
}

fs_initcall(ipv6_init);

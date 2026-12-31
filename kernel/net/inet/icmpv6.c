#include <nucleus/init.h>
#include <nucleus/net/inet_sock.h>

// ICMPv6 [RFC 4443], with the messages about groups [RFC 2710]

struct mld_msg {
    u8 type, code;
    be16_t checksum;
    be16_t max_delay, reserved;
    struct in6_addr group;
};

static void send_reply(struct sk_buff* skb, struct flowi* fl, u8 tos) {
    struct dst_entry* dst;
    struct ip_options opt = { .ttl = -1, .tos = tos };
    struct icmphdr* icmp = (struct icmphdr*)skb->data;

    if (route_output(fl, &dst)) {
        kfree_skb(skb);
        return;
    }

    icmp->checksum = 0;
    icmp->checksum = inet_csum_magic(&fl->saddr, &fl->daddr, skb->len, IPPROTO_ICMPV6, csum_partial(icmp, skb->len, 0));
    SNMP_INC(ICMP_OUTMSGS);
    ip_xmit(NULL, skb, fl, dst, &opt);
    dst_release(dst);
}

// The protocol at the end of the headers, and where it starts. False for a later fragment.
static bool skip_headers(const u8* start, const u8* end, u8* proto, const u8** where) {
    const u8* p = start + sizeof(struct ipv6hdr);
    u8 next = ((const struct ipv6hdr*)start)->nexthdr;

    while (next == NEXTHDR_HOP || next == NEXTHDR_DEST || next == NEXTHDR_ROUTING || next == NEXTHDR_FRAGMENT) {
        if (end - p < 8) return false;
        if (next == NEXTHDR_FRAGMENT && (get_be16(p + 2) & ~7)) return false;

        u32 length = next == NEXTHDR_FRAGMENT ? 8 : 8 + p[1] * 8;

        next = p[0];
        p += length;
    }

    *proto = next;
    *where = p;

    return p <= end;
}

void icmpv6_send(struct sk_buff* skb, u8 type, u8 code, u32 info) {
    const struct ipv6hdr* ip = ipv6_hdr(skb);
    usize available = skb->tail - (u8*)ip;
    const u8* inner;
    u8 proto;

    // Nobody to tell, or too many
    if (inet_addr_any(&ip->saddr) || ipv6_addr_is_multicast(&ip->saddr)) return;

    if ((ipv6_addr_is_multicast(&ip->daddr) || (skb->pkt_type != PACKET_HOST && skb->pkt_type != PACKET_OUTGOING)) &&
        type != ICMPV6_PKT_TOOBIG && !(type == ICMPV6_PARAMPROB && code == ICMPV6_UNK_OPTION)) return;

    // Never about errors
    if (!skip_headers((const u8*)ip, skb->tail, &proto, &inner)) return;
    if (proto == IPPROTO_ICMPV6 && (inner >= skb->tail || !(*inner & 0x80) || *inner == NDISC_REDIRECT)) return;
    if (!ipv6_addr_is_loopback(&ip->saddr) && !icmp_may_send()) return;

    usize quoted = available < IPV6_MIN_MTU - 48 ? available : IPV6_MIN_MTU - 48;
    struct sk_buff* reply = alloc_skb(MAX_HEADER + sizeof(struct ipv6hdr) + sizeof(struct icmphdr) + quoted);

    if (!reply) return;

    skb_reserve(reply, MAX_HEADER + sizeof(struct ipv6hdr));

    struct icmphdr* icmp = skb_put_zero(reply, sizeof(*icmp));

    icmp->type = type;
    icmp->code = code;
    icmp->un.info = htonl(info);
    skb_put_data(reply, ip, quoted);

    struct flowi fl = { .net = skb->dev->net, .daddr = ip->saddr, .proto = IPPROTO_ICMPV6 };

    if (ipv6_addr_is_linklocal(&ip->saddr))
        fl.oif = skb->loop_iif ? skb->loop_iif : skb->dev->ifindex;
    if (!ipv6_addr_is_multicast(&ip->daddr) && inet_addr_type(skb->dev->net, &ip->daddr, NULL) == RTN_LOCAL)
        fl.saddr = ip->daddr;

    send_reply(reply, &fl, 0);
}

static void echo(struct sk_buff* skb) {
    const struct inet_skb_parm* parm = IPCB(skb);
    struct sk_buff* reply = net_sysctls.icmp_echo_ignore_all ? NULL :
                            alloc_skb(MAX_HEADER + sizeof(struct ipv6hdr) + skb->len);

    if (!reply) return;

    skb_reserve(reply, MAX_HEADER + sizeof(struct ipv6hdr));
    skb_put_data(reply, skb->data, skb->len);
    ((struct icmphdr*)reply->data)->type = ICMPV6_ECHO_REPLY;

    struct flowi fl = { .net = skb->dev->net, .daddr = parm->saddr, .proto = IPPROTO_ICMPV6 };

    if (ipv6_addr_is_linklocal(&parm->saddr))
        fl.oif = parm->iif;
    if (!ipv6_addr_is_multicast(&parm->daddr))
        fl.saddr = parm->daddr;

    send_reply(reply, &fl, parm->tos);
}

static void handle_error(struct sk_buff* skb, const struct icmphdr* icmp) {
    const u8* start = skb_pull(skb, sizeof(*icmp));
    u32 info = ntohl(icmp->un.info);
    const u8* inner;
    u8 proto;

    if (!start || skb->len < sizeof(struct ipv6hdr) || !skip_headers(start, skb->tail, &proto, &inner)) return;

    struct in6_addr saddr = ((const struct ipv6hdr*)start)->saddr, daddr = ((const struct ipv6hdr*)start)->daddr;

    if (inet_addr_type(skb->dev->net, &saddr, ipv6_addr_is_linklocal(&saddr) ? skb->dev : NULL) != RTN_LOCAL) return;

    if (icmp->type == ICMPV6_PKT_TOOBIG)
        ip_update_pmtu(skb->dev->net, &daddr, info);

    skb_pull(skb, inner - start);
    raw_err(skb, &saddr, &daddr, proto, icmp->type, icmp->code, info);

    if (skb->len < 8) return;

    if (proto == IPPROTO_ICMPV6) {
        ping_err(skb, &saddr, &daddr, icmp->type, icmp->code, info);
        return;
    }

    const struct net_protocol* prot = rcu_dereference(inet6_protos[proto]);

    if (prot && prot->err_handler)
        prot->err_handler(skb, &saddr, &daddr, icmp->type, icmp->code, info);
}

// Groups ----------------------------------------------------------------------------------------

void mld_send(struct ip_mc_list* mc, bool leave) {
    // The option "router alert"
    static const u8 alert[8] = { IPPROTO_ICMPV6, 0, 5, 2, 0, 0, 1, 0 };
    struct net_device* dev = mc->in_dev->dev;
    struct in6_addr daddr = leave ? in6addr_allrouters : mc->addr;
    struct in6_addr saddr = { 0 };
    struct sk_buff* skb = alloc_skb(MAX_HEADER + sizeof(struct ipv6hdr) + sizeof(alert) + sizeof(struct mld_msg));

    if (!skb) return;

    // Without an address yet, it comes from ::
    ipv6_get_lladdr(dev, &saddr);
    skb_reserve(skb, MAX_HEADER);
    skb_reset_network_header(skb);

    struct ipv6hdr* ip = skb_put_zero(skb, sizeof(*ip));

    *ip = (struct ipv6hdr) {
        .version = 6, .payload_len = htons(sizeof(alert) + sizeof(struct mld_msg)), .nexthdr = NEXTHDR_HOP,
        .hop_limit = 1, .saddr = saddr, .daddr = daddr,
    };
    skb_put_data(skb, alert, sizeof(alert));

    struct mld_msg* msg = skb_put_zero(skb, sizeof(*msg));

    msg->type = leave ? ICMPV6_MGM_DONE : ICMPV6_MGM_REPORT;
    msg->group = mc->addr;
    msg->checksum = inet_csum_magic(&saddr, &daddr, sizeof(*msg), IPPROTO_ICMPV6, csum_partial(msg, sizeof(*msg), 0));
    skb->protocol = htons(ETH_P_IPV6);
    skb->dst = dst_alloc(dev, RTN_MULTICAST);

    if (skb->dst)
        ip6_local_out(skb);
    else
        kfree_skb(skb);
}

static void mld_rcv(struct sk_buff* skb) {
    const struct mld_msg* msg = (const struct mld_msg*)skb->data;
    struct in_device* in_dev = in_dev_get_rcu(skb->dev);

    if (!in_dev || skb->len < sizeof(*msg) || !ipv6_addr_is_linklocal(&IPCB(skb)->saddr)) return;

    struct in6_addr group = msg->group;

    if (msg->type == ICMPV6_MGM_QUERY)
        ip_mc_heard_query(in_dev, AF_INET6, inet_addr_any(&group) ? NULL : &group, ntohs(msg->max_delay));
    else if (msg->type == ICMPV6_MGM_REPORT && skb->pkt_type != PACKET_LOOPBACK)
        ip_mc_heard_report(in_dev, &group);
}

static int icmpv6_rcv(struct sk_buff* skb) {
    SNMP_INC(ICMP_INMSGS);

    if (skb->len < sizeof(struct icmphdr) || inet_checksum_bad(skb, IPPROTO_ICMPV6)) {
        SNMP_INC(ICMP_INERRORS);
        kfree_skb(skb);
        return 0;
    }

    struct icmphdr icmp = *(struct icmphdr*)skb->data;

    switch (icmp.type) {
    case ICMPV6_ECHO_REQUEST:
        echo(skb);
        break;
    case ICMPV6_ECHO_REPLY:
        ping_rcv(skb);
        break;
    case ICMPV6_DEST_UNREACH:
    case ICMPV6_PKT_TOOBIG:
    case ICMPV6_TIME_EXCEED:
    case ICMPV6_PARAMPROB:
        handle_error(skb, &icmp);
        break;
    case ICMPV6_MGM_QUERY:
    case ICMPV6_MGM_REPORT:
        mld_rcv(skb);
        break;
    case NDISC_ROUTER_SOLICITATION:
    case NDISC_ROUTER_ADVERTISEMENT:
    case NDISC_NEIGHBOUR_SOLICITATION:
    case NDISC_NEIGHBOUR_ADVERTISEMENT:
    case NDISC_REDIRECT:
        return ndisc_rcv(skb);
    default:
        break;
    }

    kfree_skb(skb);

    return 0;
}

static const struct net_protocol icmpv6_protocol = { .handler = icmpv6_rcv };

static int icmpv6_init(void) {
    inet6_add_protocol(&icmpv6_protocol, IPPROTO_ICMPV6);

    return 0;
}

fs_initcall(icmpv6_init);

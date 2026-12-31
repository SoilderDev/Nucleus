#include <nucleus/init.h>
#include <nucleus/net/inet_sock.h>
#include <nucleus/time/timer.h>

// ICMP [RFC 792]: errors about packets, and ping

#define ERRORS_PER_SECOND 1000
#define ERROR_BURST       50

// Errors must not become a flood themselves
bool icmp_may_send(void) {
    static spinlock_t lock = SPINLOCK_INIT;
    static u64 last = 0;
    static u32 credit = ERROR_BURST;

    spin_lock_bh(&lock);

    u64 passed = timer_ticks() - last;
    u64 more = passed * ERRORS_PER_SECOND / TIMER_HZ;

    if (more) {
        credit = credit + more > ERROR_BURST ? ERROR_BURST : credit + more;
        last = timer_ticks();
    }

    bool ok = credit;

    if (ok)
        credit--;

    spin_unlock_bh(&lock);

    return ok;
}

static void send_reply(struct sk_buff* skb, struct flowi* fl, u8 tos) {
    struct dst_entry* dst;
    struct ip_options opt = { .ttl = -1, .tos = tos };
    struct icmphdr* icmp = (struct icmphdr*)skb->data;

    icmp->checksum = 0;
    icmp->checksum = csum_fold(csum_partial(skb->data, skb->len, 0));

    if (route_output(fl, &dst)) {
        kfree_skb(skb);
        return;
    }

    SNMP_INC(ICMP_OUTMSGS);
    ip_xmit(NULL, skb, fl, dst, &opt);
    dst_release(dst);
}

void icmp_send(struct sk_buff* skb, u8 type, u8 code, u32 info) {
    const struct iphdr* ip = ip_hdr(skb);
    struct in6_addr daddr = v4_to_in6(ip->daddr);
    usize available = skb->tail - (u8*)ip;

    // Not about parts of packets, or packets to or from many
    if ((ip->frag_off & htons(IP_OFFSET)) || (skb->pkt_type != PACKET_HOST && skb->pkt_type != PACKET_OUTGOING) ||
        inet_addr_type(skb->dev->net, &daddr, NULL) == RTN_MULTICAST || inet_addr_type(skb->dev->net, &daddr, NULL) == RTN_BROADCAST || !ip->saddr ||
        ipv4_is_multicast(ip->saddr) || ip->saddr == INADDR_BROADCAST) return;

    // And never about errors
    if (ip->protocol == IPPROTO_ICMP) {
        const struct icmphdr* inner = (const struct icmphdr*)((const u8*)ip + ip->ihl * 4);

        if (available < ip->ihl * 4U + sizeof(*inner) || (inner->type != ICMP_ECHO && inner->type != ICMP_ECHOREPLY &&
            inner->type != ICMP_TIMESTAMP)) return;
    }

    if (!ipv4_is_loopback(ip->saddr) && !icmp_may_send()) return;

    usize quoted = available < 576 - 28 ? available : 576 - 28;
    struct sk_buff* reply = alloc_skb(MAX_HEADER + sizeof(struct iphdr) + sizeof(struct icmphdr) + quoted);

    if (!reply) return;

    skb_reserve(reply, MAX_HEADER + sizeof(struct iphdr));

    struct icmphdr* icmp = skb_put_zero(reply, sizeof(*icmp));

    icmp->type = type;
    icmp->code = code;
    icmp->un.info = htonl(info);
    skb_put_data(reply, ip, quoted);

    struct flowi fl = { .net = skb->dev->net, .daddr = v4_to_in6(ip->saddr), .proto = IPPROTO_ICMP };

    // The sender knows us by the address it has used
    if (inet_addr_type(skb->dev->net, &daddr, NULL) == RTN_LOCAL)
        fl.saddr = daddr;

    send_reply(reply, &fl, (ip->tos & 0x1E) | 0xC0);
}

void icmp_send_error(struct sk_buff* skb, enum icmp_error error, u32 mtu) {
    static const struct { u8 type, code, type6, code6; } table[] = {
        [ICMP_ERR_PORT]       = { ICMP_DEST_UNREACH, ICMP_PORT_UNREACH, ICMPV6_DEST_UNREACH, ICMPV6_PORT_UNREACH },
        [ICMP_ERR_HOST]       = { ICMP_DEST_UNREACH, ICMP_HOST_UNREACH, ICMPV6_DEST_UNREACH, ICMPV6_ADDR_UNREACH },
        [ICMP_ERR_TTL]        = { ICMP_TIME_EXCEEDED, ICMP_EXC_TTL, ICMPV6_TIME_EXCEED, ICMPV6_EXC_HOPLIMIT },
        [ICMP_ERR_TOOBIG]     = { ICMP_DEST_UNREACH, ICMP_FRAG_NEEDED, ICMPV6_PKT_TOOBIG, 0 },
        [ICMP_ERR_NOROUTE]    = { ICMP_DEST_UNREACH, ICMP_NET_UNREACH, ICMPV6_DEST_UNREACH, ICMPV6_NOROUTE },
        [ICMP_ERR_REASSEMBLY] = { ICMP_TIME_EXCEEDED, ICMP_EXC_FRAGTIME, ICMPV6_TIME_EXCEED, ICMPV6_EXC_FRAGTIME },
    };

    if (skb->protocol == htons(ETH_P_IP))
        icmp_send(skb, table[error].type, table[error].code, mtu);
    else if (skb->protocol == htons(ETH_P_IPV6))
        icmpv6_send(skb, table[error].type6, table[error].code6, mtu);
}

bool icmp_convert(int family, u8 type, u8 code, int* error) {
    static const struct { int error; bool fatal; } unreach[] = {
        { ENETUNREACH, false }, { EHOSTUNREACH, false }, { ENOPROTOOPT, true }, { ECONNREFUSED, true },
        { EMSGSIZE, false }, { EOPNOTSUPP, false }, { ENETUNREACH, true }, { EHOSTDOWN, true }, { ENONET, true },
        { ENETUNREACH, true }, { EHOSTUNREACH, true }, { ENETUNREACH, false }, { EHOSTUNREACH, false },
        { EHOSTUNREACH, true }, { EHOSTUNREACH, true }, { EHOSTUNREACH, true },
    };
    static const struct { int error; bool fatal; } unreach6[] = {
        { ENETUNREACH, false }, { EACCES, true }, { EHOSTUNREACH, false }, { EHOSTUNREACH, false },
        { ECONNREFUSED, true }, { EACCES, true }, { EACCES, true },
    };

    *error = EPROTO;

    if (family == AF_INET) {
        if (type == ICMP_DEST_UNREACH && code <= NR_ICMP_UNREACH) {
            *error = unreach[code].error;
            return unreach[code].fatal;
        }

        *error = type == ICMP_PARAMETERPROB ? EPROTO : EHOSTUNREACH;

        return type == ICMP_PARAMETERPROB;
    }

    switch (type) {
    case ICMPV6_DEST_UNREACH:
        if (code < sizeof(unreach6) / sizeof(unreach6[0])) {
            *error = unreach6[code].error;
            return unreach6[code].fatal;
        }
        return false;
    case ICMPV6_PKT_TOOBIG:
        *error = EMSGSIZE;
        return false;
    case ICMPV6_PARAMPROB:
        *error = EPROTO;
        return true;
    case ICMPV6_TIME_EXCEED:
        *error = EHOSTUNREACH;
        return false;
    default:
        return false;
    }
}

static void echo(struct sk_buff* skb) {
    const struct inet_skb_parm* parm = IPCB(skb);
    bool many = !skb->dst || skb->dst->type != RTN_LOCAL;

    if (net_sysctls.icmp_echo_ignore_all || (many && net_sysctls.icmp_echo_ignore_broadcasts)) return;

    struct sk_buff* reply = alloc_skb(MAX_HEADER + sizeof(struct iphdr) + skb->len);

    if (!reply) return;

    skb_reserve(reply, MAX_HEADER + sizeof(struct iphdr));
    skb_put_data(reply, skb->data, skb->len);
    ((struct icmphdr*)reply->data)->type = ICMP_ECHOREPLY;

    struct flowi fl = { .net = skb->dev->net, .daddr = parm->saddr, .proto = IPPROTO_ICMP };

    if (!many)
        fl.saddr = parm->daddr;

    send_reply(reply, &fl, parm->tos);
}

static void handle_error(struct sk_buff* skb, const struct icmphdr* icmp) {
    const struct iphdr* inner = skb_pull(skb, sizeof(*icmp));
    u32 info = 0;

    if (!inner || skb->len < sizeof(*inner) || inner->ihl < 5 || skb->len < inner->ihl * 4U + 8) return;

    struct in6_addr saddr = v4_to_in6(inner->saddr), daddr = v4_to_in6(inner->daddr);
    u8 proto = inner->protocol;

    // It has to be about something that we have sent
    if (inet_addr_type(skb->dev->net, &saddr, NULL) != RTN_LOCAL) return;

    if (icmp->type == ICMP_DEST_UNREACH && icmp->code == ICMP_FRAG_NEEDED) {
        info = ntohs(icmp->un.frag.mtu);

        // Old routers do not say how much would fit
        if (!info)
            info = ntohs(inner->tot_len) > 1500 ? 1492 : 576;

        if (inner->frag_off & htons(IP_DF))
            ip_update_pmtu(skb->dev->net, &daddr, info);
    } else if (icmp->type == ICMP_PARAMETERPROB) {
        info = ntohl(icmp->un.info) >> 24;
    }

    skb_pull(skb, inner->ihl * 4);
    raw_err(skb, &saddr, &daddr, proto, icmp->type, icmp->code, info);

    if (proto == IPPROTO_ICMP) {
        ping_err(skb, &saddr, &daddr, icmp->type, icmp->code, info);
        return;
    }

    const struct net_protocol* prot = rcu_dereference(inet_protos[proto]);

    if (prot && prot->err_handler)
        prot->err_handler(skb, &saddr, &daddr, icmp->type, icmp->code, info);
}

static int icmp_rcv(struct sk_buff* skb) {
    SNMP_INC(ICMP_INMSGS);

    if (skb->len < sizeof(struct icmphdr) || (skb->ip_summed == CHECKSUM_NONE && csum_fold(csum_partial(skb->data, skb->len, 0)))) {
        SNMP_INC(ICMP_INERRORS);
        kfree_skb(skb);
        return 0;
    }

    struct icmphdr icmp = *(struct icmphdr*)skb->data;

    switch (icmp.type) {
    case ICMP_ECHO:
        echo(skb);
        break;
    case ICMP_ECHOREPLY:
        ping_rcv(skb);
        break;
    case ICMP_DEST_UNREACH:
    case ICMP_TIME_EXCEEDED:
    case ICMP_PARAMETERPROB:
        handle_error(skb, &icmp);
        break;
    default:
        // Redirects could send our packets anywhere, so they are ignored
        break;
    }

    kfree_skb(skb);

    return 0;
}

static const struct net_protocol icmp_protocol = { .handler = icmp_rcv };

static int icmp_init(void) {
    inet_add_protocol(&icmp_protocol, IPPROTO_ICMP);

    return 0;
}

fs_initcall(icmp_init);

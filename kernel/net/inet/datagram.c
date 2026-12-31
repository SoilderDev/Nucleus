#include <nucleus/net/inet_sock.h>
#include <nucleus/proc/sched.h>

// What UDP, raw and ping sockets do in the same way

#define IP_TOS     1
#define IP_TTL     2
#define IP_PKTINFO 8
#define IP_RECVERR 11
#define IP_ORIGDSTADDR 20
#define IPV6_PKTINFO  50
#define IPV6_HOPLIMIT 52
#define IPV6_2292PKTINFO  2          // from before RFC 3542, but still in use
#define IPV6_2292HOPLIMIT 8
#define IPV6_RECVERR  25
#define IPV6_TCLASS   67
#define IPV6_ORIGDSTADDR 74

struct in_pktinfo {
    int ifindex;
    be32_t spec_dst;
    be32_t addr;
};

struct in6_pktinfo {
    struct in6_addr addr;
    u32 ifindex;
};

// Sending ------------------------------------------------------------------------------------

int inet_send_cmsg(struct sock* sk, const struct socket_msg* msg, struct inet_cookie* cookie) {
    const struct cmsghdr* c = NULL;
    struct in_pktinfo info;
    struct in6_pktinfo info6;
    int value;

    *cookie = (struct inet_cookie) { .oif = sk->bound_dev_if, .ttl = -1, .tos = -1 };

    while ((c = cmsg_next(msg->control, msg->control_len, c))) {
        usize length = c->cmsg_len - sizeof(*c);

        if (c->cmsg_level != IPPROTO_IP && c->cmsg_level != IPPROTO_IPV6) continue;

        value = 0;
        memcpy(&value, c + 1, length < sizeof(value) ? length : sizeof(value));

        if (c->cmsg_level == IPPROTO_IP) {
            switch (c->cmsg_type) {
            case IP_PKTINFO:
                if (length < sizeof(info)) return -EINVAL;

                memcpy(&info, c + 1, sizeof(info));

                if (info.ifindex)
                    cookie->oif = info.ifindex;
                if (info.spec_dst)
                    cookie->saddr = v4_to_in6(info.spec_dst);
                break;
            case IP_TTL:
                if (length < sizeof(value) || value < 1 || value > 255) return -EINVAL;
                cookie->ttl = value;
                break;
            case IP_TOS:
                if (!length) return -EINVAL;
                cookie->tos = value & 0xFF;
                break;
            default:
                return -EINVAL;
            }
        } else if (sk_is_v6(sk)) {
            switch (c->cmsg_type) {
            case IPV6_PKTINFO:
                if (length < sizeof(info6)) return -EINVAL;

                memcpy(&info6, c + 1, sizeof(info6));

                if (info6.ifindex)
                    cookie->oif = info6.ifindex;
                cookie->saddr = info6.addr;
                break;
            case IPV6_HOPLIMIT:
                if (length < sizeof(value) || value < -1 || value > 255) return -EINVAL;
                cookie->ttl = value;
                break;
            case IPV6_TCLASS:
                if (length < sizeof(value) || value < -1 || value > 255) return -EINVAL;
                cookie->tos = value;
                break;
            default:
                return -EINVAL;
            }
        }
    }

    // Only own addresses
    if (!inet_addr_any(&cookie->saddr) && !inet_sk(sk)->freebind) {
        struct net_device* dev = cookie->oif && ipv6_addr_is_linklocal(&cookie->saddr) ?
                                 __dev_get_by_index(sk->net, cookie->oif) : NULL;

        if (inet_addr_type(sk->net, &cookie->saddr, dev) != RTN_LOCAL) return -EINVAL;
    }

    return 0;
}

int inet_msg_route(struct sock* sk, const struct socket_msg* msg, struct inet_cookie* cookie, struct flowi* fl,
                   struct dst_entry** dst) {
    struct inet_sock* inet = inet_sk(sk);
    int oif = 0;
    int error;

    if (msg->name) {
        struct in6_addr address;
        be16_t port;

        error = inet_read_addr(sk, msg->name, msg->name_len, &address, &port, &oif);

        if (error) return error;

        *fl = (struct flowi) { .net = sk->net, .daddr = address, .dport = port };
    } else {
        if (sk->state != TCP_ESTABLISHED) return -EDESTADDRREQ;

        *fl = (struct flowi) { .net = sk->net, .daddr = inet->daddr, .dport = inet->dport };
    }

    bool v4 = ipv6_addr_v4mapped(&fl->daddr);
    bool any = inet_addr_any(&cookie->saddr);

    fl->oif = oif ? oif : cookie->oif;
    fl->saddr = any ? inet->saddr : cookie->saddr;
    fl->sport = inet->sport;
    fl->proto = sk->protocol;
    fl->tos = cookie->tos >= 0 ? cookie->tos : v4 ? inet->tos : inet->tclass;
    fl->mark = sk->mark;

    if (inet_addr_is_multicast(&fl->daddr)) {
        if (!fl->oif)
            fl->oif = inet->mc_index;
        if (inet_addr_any(&fl->saddr) && v4 && inet->mc_addr)
            fl->saddr = v4_to_in6(inet->mc_addr);
    }

    if (!inet_addr_any(&fl->saddr) && ipv6_addr_v4mapped(&fl->saddr) != v4) return -ENETUNREACH;
    if (!v4 && ipv6_addr_needs_scope(&fl->daddr) && !fl->oif && !ipv6_addr_is_multicast(&fl->daddr)) return -EINVAL;

    // The usual case, for which the route is known
    if (!msg->name && any && fl->oif == sk->bound_dev_if) {
        lock_sock(sk);
        error = inet_sk_route(sk, dst);

        if (!error)
            dst_hold(*dst);

        release_sock(sk);
    } else {
        error = route_output(fl, dst);
    }

    if (error) return error;

    if ((*dst)->type == RTN_BROADCAST && !sock_flag(sk, SO_BROADCAST)) {
        dst_release(*dst);
        return -EACCES;
    }

    return 0;
}

void inet_msg_options(struct sock* sk, const struct flowi* fl, const struct inet_cookie* cookie, struct ip_options* opt) {
    const struct inet_sock* inet = inet_sk(sk);
    bool v4 = flow_family(fl) == AF_INET;
    bool multicast = inet_addr_is_multicast(&fl->daddr);

    *opt = (struct ip_options) {
        .ttl = cookie && cookie->ttl >= 0 ? cookie->ttl : multicast ? (v4 ? inet->mc_ttl : inet->mc_hops) :
               v4 ? inet->uc_ttl : inet->hop_limit,
        .tos = fl->tos, .dont_fragment = inet->pmtudisc != IP_PMTUDISC_DONT, .mc_loop = inet->mc_loop,
    };
}

int inet_send_datagram(struct sock* sk, struct sk_buff* skb, const struct flowi* fl, struct dst_entry* dst,
                       const struct ip_options* opt) {
    u32 header = flow_family(fl) == AF_INET ? sizeof(struct iphdr) : sizeof(struct ipv6hdr);
    struct ip_options own = *opt;

    if (skb->len + header > dst_mtu(dst)) {
        if (inet_sk(sk)->pmtudisc >= IP_PMTUDISC_DO) {
            kfree_skb(skb);
            return -EMSGSIZE;
        }

        own.dont_fragment = false;
    }

    int error = ip_xmit(sk, skb, fl, dst, &own);

    // As on Linux, a full queue is only reported to those who want to know
    return error == -ENOBUFS && !inet_sk(sk)->recverr ? 0 : error;
}

// Receiving -----------------------------------------------------------------------------------

void inet_recv_cmsg(struct sock* sk, struct socket_msg* msg, const struct sk_buff* skb) {
    const struct inet_sock* inet = inet_sk(sk);
    const struct inet_skb_parm* parm = IPCB(skb);

    if ((inet->cmsg & INET_CMSG_PKTINFO) && sk_is_v6(sk)) {
        struct in6_pktinfo info = { .addr = parm->daddr, .ifindex = parm->iif };

        put_cmsg(msg, IPPROTO_IPV6, IPV6_PKTINFO, &info, sizeof(info));
    } else if (inet->cmsg & INET_CMSG_PKTINFO) {
        struct in_pktinfo info = { .ifindex = parm->iif, .addr = in6_to_v4(&parm->daddr) };
        struct net_device* dev = __dev_get_by_index(sk->net, parm->iif);

        // The address with which to answer
        info.spec_dst = inet_addr_type(sk->net, &parm->daddr, NULL) == RTN_LOCAL || !dev ? info.addr :
                        inet_select_addr(dev, in6_to_v4(&parm->saddr), RT_SCOPE_LINK);
        put_cmsg(msg, IPPROTO_IP, IP_PKTINFO, &info, sizeof(info));
    }

    if (inet->cmsg & INET_CMSG_TTL) {
        int ttl = parm->ttl;

        put_cmsg(msg, sk_is_v6(sk) ? IPPROTO_IPV6 : IPPROTO_IP, sk_is_v6(sk) ? IPV6_HOPLIMIT : IP_TTL, &ttl, sizeof(ttl));
    }

    if (inet->cmsg & INET_CMSG_OLD_PKTINFO) {
        struct in6_pktinfo info = { .addr = parm->daddr, .ifindex = parm->iif };

        put_cmsg(msg, IPPROTO_IPV6, IPV6_2292PKTINFO, &info, sizeof(info));
    }

    if (inet->cmsg & INET_CMSG_OLD_TTL) {
        int ttl = parm->ttl;

        put_cmsg(msg, IPPROTO_IPV6, IPV6_2292HOPLIMIT, &ttl, sizeof(ttl));
    }

    if (inet->cmsg & INET_CMSG_TOS) {
        int tos = parm->tos;

        if (sk_is_v6(sk))
            put_cmsg(msg, IPPROTO_IPV6, IPV6_TCLASS, &tos, sizeof(tos));
        else
            put_cmsg(msg, IPPROTO_IP, IP_TOS, &parm->tos, sizeof(parm->tos));
    }

    if (inet->cmsg & INET_CMSG_ORIGDST) {
        u8 address[sizeof(struct sockaddr_in6)];
        socklen_t length;

        inet_write_addr(sk, (struct sockaddr*)address, &length, &parm->daddr, inet->sport, parm->iif);
        put_cmsg(msg, sk_is_v6(sk) ? IPPROTO_IPV6 : IPPROTO_IP, sk_is_v6(sk) ? IPV6_ORIGDSTADDR : IP_ORIGDSTADDR,
                 address, length);
    }
}

ssize_t inet_recv_datagram(struct sock* sk, struct socket_msg* msg, struct sk_buff* skb, u32 skip, be16_t port) {
    usize length = skb->len - skip;
    usize count = length < msg->len ? length : msg->len;

    memcpy(msg->data, skb->data + skip, count);

    if (count < length)
        msg->out_flags |= MSG_TRUNC;

    sock_recv_timestamp(sk, msg, skb);

    if (msg->name)
        inet_write_addr(sk, msg->name, &msg->name_len, &IPCB(skb)->saddr, port, IPCB(skb)->iif);
    else
        msg->name_len = 0;

    if (inet_sk(sk)->cmsg)
        inet_recv_cmsg(sk, msg, skb);

    // Who asks for it gets the real length
    return msg->flags & MSG_TRUNC ? length : count;
}

// Errors -----------------------------------------------------------------------------------------

struct error_parm {
    struct in6_addr offender;       // who has sent it
    struct in6_addr daddr;          // where our packet should have gone
    u32 info;
    int error;
    int iif;
    be16_t port;
    u8 type, code;
    u8 origin;
};

struct sock_extended_err {
    u32 ee_errno;
    u8 ee_origin, ee_type, ee_code, ee_pad;
    u32 ee_info, ee_data;
};

#define SO_EE_ORIGIN_ICMP  2
#define SO_EE_ORIGIN_ICMP6 3

static void queue_error(struct sock* sk, struct sk_buff* skb, u32 header, const struct error_parm* parm) {
    struct sk_buff* copy = sk->error_queue.qlen < 64 ? skb_clone(skb) : NULL;

    if (!copy) return;

    skb_dst_drop(copy);
    skb_pull(copy, header < copy->len ? header : copy->len);
    memcpy(copy->cb, parm, sizeof(*parm));
    spin_lock_bh(&sk->error_queue.lock);
    __skb_queue_tail(&sk->error_queue, copy);
    spin_unlock_bh(&sk->error_queue.lock);
}

void inet_datagram_err(struct sock* sk, struct sk_buff* skb, u32 header, be16_t port, u8 type, u8 code, u32 info) {
    const struct inet_sock* inet = inet_sk(sk);
    bool v4 = IPCB(skb)->family == 4;
    int error;
    bool fatal = icmp_convert(v4 ? AF_INET : AF_INET6, type, code, &error);

    if (error == EMSGSIZE)
        fatal = inet->pmtudisc != IP_PMTUDISC_DONT;

    if (inet->recverr) {
        // The inner IP header is still in front of the data
        const u8* ip = skb_transport_header(skb) + sizeof(struct icmphdr);
        struct error_parm parm = {
            .offender = IPCB(skb)->saddr, .info = info, .error = error, .iif = IPCB(skb)->iif, .port = port, .type = type,
            .code = code, .origin = v4 ? SO_EE_ORIGIN_ICMP : SO_EE_ORIGIN_ICMP6,
            .daddr = v4 ? v4_to_in6(((const struct iphdr*)ip)->daddr) : ((const struct ipv6hdr*)ip)->daddr,
        };

        queue_error(sk, skb, header, &parm);
    } else if (!fatal || sk->state != TCP_ESTABLISHED) {
        return;
    }

    sk_error_report(sk, error);
}

int inet_recv_error(struct sock* sk, struct socket_msg* msg) {
    spin_lock_bh(&sk->error_queue.lock);

    struct sk_buff* skb = __skb_dequeue(&sk->error_queue);

    spin_unlock_bh(&sk->error_queue.lock);

    if (!skb) return -EAGAIN;

    struct error_parm* parm = (struct error_parm*)skb->cb;
    struct {
        struct sock_extended_err ee;
        u8 offender[sizeof(struct sockaddr_in6)];
    } data = {
        .ee = { .ee_errno = parm->error, .ee_origin = parm->origin, .ee_type = parm->type, .ee_code = parm->code,
                .ee_info = parm->info },
    };
    usize count = skb->len < msg->len ? skb->len : msg->len;
    socklen_t length;

    memcpy(msg->data, skb->data, count);
    msg->out_flags |= MSG_ERRQUEUE | (count < skb->len ? MSG_TRUNC : 0);
    inet_write_addr(sk, (struct sockaddr*)data.offender, &length, &parm->offender, 0, parm->iif);

    if (msg->name)
        inet_write_addr(sk, msg->name, &msg->name_len, &parm->daddr, parm->port, parm->iif);

    sock_recv_timestamp(sk, msg, skb);
    put_cmsg(msg, sk_is_v6(sk) ? IPPROTO_IPV6 : IPPROTO_IP, sk_is_v6(sk) ? IPV6_RECVERR : IP_RECVERR, &data,
             sizeof(data.ee) + length);

    // The next one is reported by the next call
    spin_lock_bh(&sk->error_queue.lock);

    struct sk_buff* next = skb_peek(&sk->error_queue);

    sk->err = next ? ((struct error_parm*)next->cb)->error : 0;
    spin_unlock_bh(&sk->error_queue.lock);
    kfree_skb(skb);

    return count;
}

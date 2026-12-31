#include <nucleus/mem/slab.h>
#include <nucleus/net/inet_sock.h>
#include <nucleus/proc/sched.h>

// The options of the levels IPPROTO_IP and IPPROTO_IPV6

#define IP_TOS             1
#define IP_TTL             2
#define IP_HDRINCL         3
#define IP_OPTIONS         4
#define IP_PKTINFO         8
#define IP_MTU_DISCOVER    10
#define IP_RETOPTS         7
#define IP_RECVERR         11
#define IP_RECVTTL         12
#define IP_RECVTOS         13
#define IP_MTU             14
#define IP_FREEBIND        15
#define IP_RECVORIGDSTADDR 20
#define IP_MINTTL          21
#define IP_BIND_ADDRESS_NO_PORT 24
#define IP_MULTICAST_IF    32
#define IP_MULTICAST_TTL   33
#define IP_MULTICAST_LOOP  34
#define IP_ADD_MEMBERSHIP  35
#define IP_DROP_MEMBERSHIP 36
#define MCAST_JOIN_GROUP   42
#define MCAST_LEAVE_GROUP  45
#define IP_MULTICAST_ALL   49
#define IP_UNICAST_IF      50

#define IPV6_CHECKSUM        7
#define IPV6_UNICAST_HOPS    16
#define IPV6_MULTICAST_IF    17
#define IPV6_MULTICAST_HOPS  18
#define IPV6_MULTICAST_LOOP  19
#define IPV6_ADD_MEMBERSHIP  20
#define IPV6_DROP_MEMBERSHIP 21
#define IPV6_MTU_DISCOVER    23
#define IPV6_MTU             24
#define IPV6_RECVERR         25
#define IPV6_V6ONLY          26
#define IPV6_MULTICAST_ALL   29
#define IPV6_FLOWINFO_SEND   33
#define IPV6_2292PKTINFO     2           // from before RFC 3542, but still in use
#define IPV6_2292HOPLIMIT    8
#define IPV6_RECVPKTINFO     49
#define IPV6_RECVHOPLIMIT    51
#define IPV6_DONTFRAG        62
#define IPV6_RECVTCLASS      66
#define IPV6_TCLASS          67
#define IPV6_AUTOFLOWLABEL   70
#define IPV6_RECVORIGDSTADDR 74
#define IPV6_FREEBIND        78

struct ip_mreqn {
    be32_t multiaddr, address;
    int ifindex;
};

struct ipv6_mreq {
    struct in6_addr multiaddr;
    int ifindex;
};

struct group_req {
    u32 interface;
    u32 pad;
    u8 group[128];
};

// Groups ---------------------------------------------------------------------------------------

static struct net_device* group_dev(struct net* net, const struct in6_addr* group, be32_t address, int ifindex) {
    if (ifindex) return __dev_get_by_index(net, ifindex);

    if (address) {
        struct in6_addr own = v4_to_in6(address);

        return inet_addr_dev(net, &own, NULL);
    }

    struct flowi fl = { .net = net, .daddr = *group };
    struct dst_entry* dst;
    struct net_device* dev = NULL;

    if (!route_output(&fl, &dst)) {
        dev = dst->dev;
        dst_release(dst);
    }

    return dev;
}

static int join_group(struct sock* sk, const struct in6_addr* group, be32_t address, int ifindex, bool join) {
    struct inet_sock* inet = inet_sk(sk);

    if (!inet_addr_is_multicast(group)) return -EINVAL;

    rtnl_lock();

    struct net_device* dev = group_dev(sk->net, group, address, ifindex);
    struct inet_mc_socklist** place = &inet->mc_list;
    struct inet_mc_socklist* entry = join ? kzalloc(sizeof(*entry)) : NULL;
    int error = dev || !join ? 0 : -ENODEV;

    if (!error && join && !entry)
        error = -ENOMEM;

    lock_sock(sk);

    while (*place && (!ipv6_addr_equal(&(*place)->group, group) || (dev && (*place)->ifindex != dev->ifindex)))
        place = &(*place)->next;

    if (!error && join && *place)
        error = -EADDRINUSE;
    if (!error && !join && !*place)
        error = -EADDRNOTAVAIL;

    if (!error && join) {
        *entry = (struct inet_mc_socklist) { .next = inet->mc_list, .group = *group, .ifindex = dev->ifindex };
        __atomic_store_n(&inet->mc_list, entry, __ATOMIC_RELEASE);
        entry = NULL;
    } else if (!error) {
        entry = *place;
        *place = entry->next;
        dev = __dev_get_by_index(sk->net, entry->ifindex);
    }

    release_sock(sk);

    if (!error && join)
        ip_mc_join(dev, group);
    else if (!error && dev)
        ip_mc_leave(dev, group);

    rtnl_unlock();

    // A packet may be looking at it
    if (entry && !join)
        synchronize_rcu();

    kfree(entry);

    return error;
}

void inet_mc_drop(struct sock* sk) {
    struct inet_sock* inet = inet_sk(sk);

    if (!inet->mc_list) return;

    rtnl_lock();
    lock_sock(sk);

    struct inet_mc_socklist* entry = inet->mc_list;

    inet->mc_list = NULL;
    release_sock(sk);
    synchronize_rcu();

    while (entry) {
        struct inet_mc_socklist* next = entry->next;
        struct net_device* dev = __dev_get_by_index(sk->net, entry->ifindex);

        if (dev)
            ip_mc_leave(dev, &entry->group);

        kfree(entry);
        entry = next;
    }

    rtnl_unlock();
}

// In a softirq, without the lock of the socket: the one of the table is held
bool inet_mc_wanted(struct sock* sk, const struct in6_addr* group, int iif) {
    const struct inet_sock* inet = inet_sk(sk);
    bool wanted = inet->mc_all;

    for (const struct inet_mc_socklist* entry = rcu_dereference(inet->mc_list); entry && !wanted; entry = entry->next)
        wanted = entry->ifindex == iif && ipv6_addr_equal(&entry->group, group);

    return wanted;
}

static int group_request(struct sock* sk, const void* value, socklen_t len, bool v6, bool join) {
    struct group_req req;

    if (len < sizeof(req)) return -EINVAL;

    memcpy(&req, value, sizeof(req));

    const struct sockaddr_in6* sin6 = (const struct sockaddr_in6*)req.group;
    struct in6_addr group = v6 ? sin6->sin6_addr : v4_to_in6(((const struct sockaddr_in*)req.group)->sin_addr.s_addr);

    if (sin6->sin6_family != (v6 ? AF_INET6 : AF_INET)) return -EADDRNOTAVAIL;

    return join_group(sk, &group, 0, req.interface, join);
}

// Setting ----------------------------------------------------------------------------------------

static void set_cmsg(struct inet_sock* inet, u8 bit, int on) {
    inet->cmsg = on ? inet->cmsg | bit : inet->cmsg & ~bit;
}

static int set_ip(struct sock* sk, int name, const void* value, socklen_t len) {
    struct inet_sock* inet = inet_sk(sk);
    struct ip_mreqn mreq = { 0 };
    int number = 0;

    // Most of them can also be a single byte
    if (len >= sizeof(number))
        memcpy(&number, value, sizeof(number));
    else if (len >= 1)
        number = *(const u8*)value;

    switch (name) {
    case IP_TOS:
        inet->tos = number;
        return 0;
    case IP_TTL:
        if (len < 1 || (number != -1 && (number < 1 || number > 255))) return -EINVAL;
        inet->uc_ttl = number;
        return 0;
    case IP_HDRINCL:
        if (sk->type != SOCK_RAW) return -ENOPROTOOPT;
        inet->hdrincl = number;
        return 0;
    case IP_OPTIONS:
        return len ? -EOPNOTSUPP : 0;
    case IP_RETOPTS:
        // Packets with options have none that programs could see
        return 0;
    case IP_PKTINFO:
        set_cmsg(inet, INET_CMSG_PKTINFO, number);
        return 0;
    case IP_RECVTTL:
        set_cmsg(inet, INET_CMSG_TTL, number);
        return 0;
    case IP_RECVTOS:
        set_cmsg(inet, INET_CMSG_TOS, number);
        return 0;
    case IP_RECVORIGDSTADDR:
        set_cmsg(inet, INET_CMSG_ORIGDST, number);
        return 0;
    case IP_MTU_DISCOVER:
        if (number < IP_PMTUDISC_DONT || number > 5) return -EINVAL;
        inet->pmtudisc = number;
        return 0;
    case IP_RECVERR:
        inet->recverr = number;
        return 0;
    case IP_FREEBIND:
        inet->freebind = number;
        return 0;
    case IP_MINTTL:
    case IP_BIND_ADDRESS_NO_PORT:
    case IP_UNICAST_IF:
        return 0;
    case IP_MULTICAST_TTL:
        if (number < -1 || number > 255) return -EINVAL;
        inet->mc_ttl = number < 0 ? 1 : number;
        return 0;
    case IP_MULTICAST_LOOP:
        inet->mc_loop = number;
        return 0;
    case IP_MULTICAST_ALL:
        inet->mc_all = number;
        return 0;
    case IP_MULTICAST_IF:
        if (len < sizeof(be32_t)) return -EINVAL;

        // An address, or one of the structures for groups
        if (len < 8)
            memcpy(&mreq.address, value, sizeof(be32_t));
        else
            memcpy(&mreq, value, len < sizeof(mreq) ? len : sizeof(mreq));

        if (!mreq.ifindex && mreq.address) {
            struct in6_addr own = v4_to_in6(mreq.address);
            struct net_device* dev = inet_addr_dev(sk->net, &own, NULL);

            if (!dev) return -EADDRNOTAVAIL;

            mreq.ifindex = dev->ifindex;
        } else if (mreq.ifindex && !__dev_get_by_index(sk->net, mreq.ifindex)) {
            return -EADDRNOTAVAIL;
        }

        inet->mc_index = mreq.ifindex;
        inet->mc_addr = mreq.address;
        return 0;
    case IP_ADD_MEMBERSHIP:
    case IP_DROP_MEMBERSHIP: {
        if (len < 8) return -EINVAL;

        memcpy(&mreq, value, len < sizeof(mreq) ? len : sizeof(mreq));

        struct in6_addr group = v4_to_in6(mreq.multiaddr);

        return join_group(sk, &group, mreq.address, mreq.ifindex, name == IP_ADD_MEMBERSHIP);
    }
    case MCAST_JOIN_GROUP:
    case MCAST_LEAVE_GROUP:
        return group_request(sk, value, len, false, name == MCAST_JOIN_GROUP);
    default:
        return -ENOPROTOOPT;
    }
}

static int set_ipv6(struct sock* sk, int name, const void* value, socklen_t len) {
    struct inet_sock* inet = inet_sk(sk);
    struct ipv6_mreq mreq;
    int number;

    if (len < sizeof(number)) return -EINVAL;

    memcpy(&number, value, sizeof(number));

    switch (name) {
    case IPV6_V6ONLY:
        if (inet->num && sk->type != SOCK_RAW) return -EINVAL;
        inet->v6only = number;
        return 0;
    case IPV6_UNICAST_HOPS:
        if (number < -1 || number > 255) return -EINVAL;
        inet->hop_limit = number;
        return 0;
    case IPV6_MULTICAST_HOPS:
        if (number < -1 || number > 255) return -EINVAL;
        inet->mc_hops = number < 0 ? 1 : number;
        return 0;
    case IPV6_MULTICAST_LOOP:
        if (number != 0 && number != 1) return -EINVAL;
        inet->mc_loop = number;
        return 0;
    case IPV6_MULTICAST_ALL:
        inet->mc_all = number;
        return 0;
    case IPV6_MULTICAST_IF:
        if (number && !__dev_get_by_index(sk->net, number)) return -ENODEV;
        inet->mc_index = number;
        return 0;
    case IPV6_ADD_MEMBERSHIP:
    case IPV6_DROP_MEMBERSHIP:
        if (len < sizeof(mreq)) return -EINVAL;

        memcpy(&mreq, value, sizeof(mreq));

        return join_group(sk, &mreq.multiaddr, 0, mreq.ifindex, name == IPV6_ADD_MEMBERSHIP);
    case MCAST_JOIN_GROUP:
    case MCAST_LEAVE_GROUP:
        return group_request(sk, value, len, true, name == MCAST_JOIN_GROUP);
    case IPV6_MTU_DISCOVER:
        if (number < IP_PMTUDISC_DONT || number > 5) return -EINVAL;
        inet->pmtudisc = number;
        return 0;
    case IPV6_DONTFRAG:
        inet->pmtudisc = number ? IP_PMTUDISC_DO : IP_PMTUDISC_WANT;
        return 0;
    case IPV6_RECVERR:
        inet->recverr = number;
        return 0;
    case IPV6_RECVPKTINFO:
        set_cmsg(inet, INET_CMSG_PKTINFO, number);
        return 0;
    case IPV6_RECVHOPLIMIT:
        set_cmsg(inet, INET_CMSG_TTL, number);
        return 0;
    case IPV6_2292PKTINFO:
        set_cmsg(inet, INET_CMSG_OLD_PKTINFO, number);
        return 0;
    case IPV6_2292HOPLIMIT:
        set_cmsg(inet, INET_CMSG_OLD_TTL, number);
        return 0;
    case IPV6_RECVTCLASS:
        set_cmsg(inet, INET_CMSG_TOS, number);
        return 0;
    case IPV6_RECVORIGDSTADDR:
        set_cmsg(inet, INET_CMSG_ORIGDST, number);
        return 0;
    case IPV6_TCLASS:
        if (number < -1 || number > 255) return -EINVAL;
        inet->tclass = number < 0 ? 0 : number;
        return 0;
    case IPV6_FREEBIND:
        inet->freebind = number;
        return 0;
    case IPV6_CHECKSUM:
        if (sk->type != SOCK_RAW || sk->protocol == IPPROTO_ICMPV6) return -EINVAL;
        if (number > 0 && (number & 1)) return -EINVAL;
        inet->raw_checksum = number < 0 ? -1 : number;
        return 0;
    case IPV6_FLOWINFO_SEND:
    case IPV6_AUTOFLOWLABEL:
        return 0;
    default:
        return -ENOPROTOOPT;
    }
}

int inet_setsockopt(struct socket* sock, int level, int name, const void* value, socklen_t len) {
    struct sock* sk = sock->sk;

    if (level == SOL_SOCKET) return sock_common_setsockopt(sk, name, value, len);
    if (level == IPPROTO_IP) return set_ip(sk, name, value, len);
    if (level == IPPROTO_IPV6) return sk_is_v6(sk) ? set_ipv6(sk, name, value, len) : -ENOPROTOOPT;

    return sk->prot->setsockopt ? sk->prot->setsockopt(sk, level, name, value, len) : -ENOPROTOOPT;
}

// Getting -----------------------------------------------------------------------------------------

static int path_mtu(struct sock* sk, int* out) {
    struct dst_entry* dst;
    int error = -ENOTCONN;

    lock_sock(sk);

    if (inet_sk(sk)->dst)
        error = inet_sk_route(sk, &dst);
    if (!error)
        *out = dst_mtu(dst);

    release_sock(sk);

    return error;
}

static int get_ip(struct sock* sk, int name, void* value, socklen_t* len) {
    const struct inet_sock* inet = inet_sk(sk);
    int number;
    int error;

    switch (name) {
    case IP_TOS:             number = inet->tos; break;
    case IP_TTL:             number = inet->uc_ttl < 0 ? net_sysctls.ip_default_ttl : inet->uc_ttl; break;
    case IP_HDRINCL:         number = inet->hdrincl; break;
    case IP_PKTINFO:         number = !!(inet->cmsg & INET_CMSG_PKTINFO); break;
    case IP_RECVTTL:         number = !!(inet->cmsg & INET_CMSG_TTL); break;
    case IP_RECVTOS:         number = !!(inet->cmsg & INET_CMSG_TOS); break;
    case IP_RECVORIGDSTADDR: number = !!(inet->cmsg & INET_CMSG_ORIGDST); break;
    case IP_MTU_DISCOVER:    number = inet->pmtudisc; break;
    case IP_RECVERR:         number = inet->recverr; break;
    case IP_FREEBIND:        number = inet->freebind; break;
    case IP_MULTICAST_TTL:   number = inet->mc_ttl; break;
    case IP_MULTICAST_LOOP:  number = inet->mc_loop; break;
    case IP_MULTICAST_ALL:   number = inet->mc_all; break;
    case IP_MINTTL:
    case IP_BIND_ADDRESS_NO_PORT:
    case IP_UNICAST_IF:      number = 0; break;
    case IP_MULTICAST_IF:
        return sock_put_option(value, len, &inet->mc_addr, sizeof(inet->mc_addr));
    case IP_OPTIONS:
        *len = 0;
        return 0;
    case IP_MTU:
        error = path_mtu(sk, &number);

        if (error) return error;
        break;
    default:
        return -ENOPROTOOPT;
    }

    // Small buffers get a byte
    if (*len < sizeof(number) && *len > 0 && number >= 0 && number <= 255) {
        *(u8*)value = number;
        *len = 1;
        return 0;
    }

    return sock_put_option(value, len, &number, sizeof(number));
}

static int get_ipv6(struct sock* sk, int name, void* value, socklen_t* len) {
    const struct inet_sock* inet = inet_sk(sk);
    int number;
    int error;

    switch (name) {
    case IPV6_V6ONLY:          number = inet->v6only; break;
    case IPV6_UNICAST_HOPS:    number = inet->hop_limit < 0 ? net_sysctls.conf6.hop_limit : inet->hop_limit; break;
    case IPV6_MULTICAST_HOPS:  number = inet->mc_hops; break;
    case IPV6_MULTICAST_LOOP:  number = inet->mc_loop; break;
    case IPV6_MULTICAST_ALL:   number = inet->mc_all; break;
    case IPV6_MULTICAST_IF:    number = inet->mc_index; break;
    case IPV6_MTU_DISCOVER:    number = inet->pmtudisc; break;
    case IPV6_DONTFRAG:        number = inet->pmtudisc >= IP_PMTUDISC_DO; break;
    case IPV6_RECVERR:         number = inet->recverr; break;
    case IPV6_RECVPKTINFO:     number = !!(inet->cmsg & INET_CMSG_PKTINFO); break;
    case IPV6_RECVHOPLIMIT:    number = !!(inet->cmsg & INET_CMSG_TTL); break;
    case IPV6_2292PKTINFO:     number = !!(inet->cmsg & INET_CMSG_OLD_PKTINFO); break;
    case IPV6_2292HOPLIMIT:    number = !!(inet->cmsg & INET_CMSG_OLD_TTL); break;
    case IPV6_RECVTCLASS:      number = !!(inet->cmsg & INET_CMSG_TOS); break;
    case IPV6_RECVORIGDSTADDR: number = !!(inet->cmsg & INET_CMSG_ORIGDST); break;
    case IPV6_TCLASS:          number = inet->tclass; break;
    case IPV6_FREEBIND:        number = inet->freebind; break;
    case IPV6_CHECKSUM:        number = inet->raw_checksum; break;
    case IPV6_MTU:
        error = path_mtu(sk, &number);

        if (error) return error;
        break;
    default:
        return -ENOPROTOOPT;
    }

    return sock_put_option(value, len, &number, sizeof(number));
}

int inet_getsockopt(struct socket* sock, int level, int name, void* value, socklen_t* len) {
    struct sock* sk = sock->sk;

    if (level == SOL_SOCKET) {
        if (name == SO_ACCEPTCONN) {
            int listening = sk->type == SOCK_STREAM && sk->state == TCP_LISTEN;

            return sock_put_option(value, len, &listening, sizeof(listening));
        }

        return sock_common_getsockopt(sk, name, value, len);
    }

    if (level == IPPROTO_IP) return get_ip(sk, name, value, len);
    if (level == IPPROTO_IPV6) return sk_is_v6(sk) ? get_ipv6(sk, name, value, len) : -ENOPROTOOPT;

    return sk->prot->getsockopt ? sk->prot->getsockopt(sk, level, name, value, len) : -ENOPROTOOPT;
}

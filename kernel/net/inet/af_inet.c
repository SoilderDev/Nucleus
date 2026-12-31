#include <nucleus/init.h>
#include <nucleus/mem/slab.h>
#include <nucleus/net/inet_sock.h>
#include <nucleus/proc/sched.h>

// The address families AF_INET and AF_INET6. They differ in the form of their addresses;
// everything else is done by the protocols, for both in the same way.

static struct inet_protosw* protosw = NULL;

void inet_register_protosw(struct inet_protosw* p) {
    p->next = protosw;
    protosw = p;
}

// Addresses of programs --------------------------------------------------------------------------

int inet_read_addr(struct sock* sk, const struct sockaddr* addr, socklen_t len, struct in6_addr* out, be16_t* port,
                   int* oif) {
    if (!sk_is_v6(sk)) {
        const struct sockaddr_in* sin = (const struct sockaddr_in*)addr;

        if (len < sizeof(*sin)) return -EINVAL;
        if (sin->sin_family != AF_INET && sin->sin_family != AF_UNSPEC) return -EAFNOSUPPORT;

        *out = v4_to_in6(sin->sin_addr.s_addr);
        *port = sin->sin_port;

        return 0;
    }

    const struct sockaddr_in6* sin6 = (const struct sockaddr_in6*)addr;

    if (len < SIN6_LEN_RFC2133) return -EINVAL;
    if (sin6->sin6_family != AF_INET6) return -EAFNOSUPPORT;

    *out = sin6->sin6_addr;
    *port = sin6->sin6_port;

    if (ipv6_addr_v4mapped(out) && inet_sk(sk)->v6only) return -ENETUNREACH;

    if (len >= sizeof(*sin6) && sin6->sin6_scope_id && ipv6_addr_needs_scope(out)) {
        if (sk->bound_dev_if && sk->bound_dev_if != (int)sin6->sin6_scope_id) return -EINVAL;

        *oif = sin6->sin6_scope_id;
    }

    return 0;
}

void inet_write_addr(const struct sock* sk, struct sockaddr* out, socklen_t* len, const struct in6_addr* address,
                     be16_t port, int iif) {
    if (!sk_is_v6(sk)) {
        struct sockaddr_in* sin = (struct sockaddr_in*)out;

        *sin = (struct sockaddr_in) { .sin_family = AF_INET, .sin_port = port, .sin_addr = { in6_to_v4(address) } };
        *len = sizeof(*sin);
    } else {
        struct sockaddr_in6* sin6 = (struct sockaddr_in6*)out;

        *sin6 = (struct sockaddr_in6) { .sin6_family = AF_INET6, .sin6_port = port, .sin6_addr = *address };

        if (ipv6_addr_needs_scope(address))
            sin6->sin6_scope_id = iif;

        *len = sizeof(*sin6);
    }
}

// Routes of sockets ------------------------------------------------------------------------------

void inet_sk_flow(const struct sock* sk, struct flowi* fl) {
    const struct inet_sock* inet = inet_sk(sk);

    *fl = (struct flowi) {
        .net = sk->net, .saddr = inet->saddr, .daddr = inet->daddr, .oif = sk->bound_dev_if, .proto = sk->protocol,
        .tos = inet_is_v4(inet) ? inet->tos : inet->tclass, .sport = inet->sport, .dport = inet->dport, .mark = sk->mark,
    };

    if (!fl->oif && inet_addr_is_multicast(&fl->daddr))
        fl->oif = inet->mc_index;
}

int inet_sk_route(struct sock* sk, struct dst_entry** out) {
    struct inet_sock* inet = inet_sk(sk);

    if (!inet->dst || !dst_check(inet->dst)) {
        struct flowi fl;
        struct dst_entry* dst;

        inet_sk_flow(sk, &fl);

        int error = route_output(&fl, &dst);

        if (error) return error;

        dst_release(inet->dst);
        inet->dst = dst;
    }

    *out = inet->dst;

    return 0;
}

void inet_sock_destruct(struct sock* sk) {
    struct inet_sock* inet = inet_sk(sk);

    dst_release(inet->dst);
    dst_release(inet->cork_dst);
    kfree_skb(inet->cork);
    __skb_queue_purge(&sk->error_queue);
}

// Calls --------------------------------------------------------------------------------------------

static void inet_release(struct socket* sock) {
    struct sock* sk = sock->sk;

    if (!sk) return;

    inet_mc_drop(sk);
    sock->sk = NULL;
    sk->prot->close(sk);
}

static int inet_bind(struct socket* sock, const struct sockaddr* addr, socklen_t len) {
    struct sock* sk = sock->sk;
    struct inet_sock* inet = inet_sk(sk);
    struct in6_addr address;
    be16_t port;
    int oif = 0;

    if (sk->prot->bind) return sk->prot->bind(sk, addr, len);

    int error = inet_read_addr(sk, addr, len, &address, &port, &oif);

    if (error) return error == -ENETUNREACH ? -EINVAL : error;

    // AF_UNSPEC is only accepted for 0.0.0.0
    if (!sk_is_v6(sk) && !addr->sa_family && in6_to_v4(&address)) return -EAFNOSUPPORT;

    if (!inet_addr_any(&address)) {
        if (!ipv6_addr_v4mapped(&address) && ipv6_addr_is_linklocal(&address) && !oif && !sk->bound_dev_if) return -EINVAL;

        struct net_device* dev = oif ? __dev_get_by_index(sk->net, oif) : NULL;

        if (oif && !dev) return -ENODEV;

        u8 type = inet_addr_type(sk->net, &address, dev);

        if (type != RTN_LOCAL && type != RTN_MULTICAST && type != RTN_BROADCAST && !inet->freebind) return -EADDRNOTAVAIL;
    }

    if (port && ntohs(port) < net_sysctls.unprivileged_port_start && sk->type != SOCK_RAW &&
        !net_capable(sk->net, CAP_NET_BIND_SERVICE)) return -EACCES;

    lock_sock(sk);

    if (sk->state != TCP_CLOSE || (inet->num && sk->type != SOCK_RAW)) {
        release_sock(sk);
        return -EINVAL;
    }

    struct in6_addr old = inet->rcv_saddr;

    inet->rcv_saddr = address;

    // Packets cannot come from a group
    inet->saddr = inet_addr_is_multicast(&address) || in6_to_v4(&address) == INADDR_BROADCAST ? old : address;

    if (sk->prot->get_port)
        error = sk->prot->get_port(sk, ntohs(port));

    if (error) {
        inet->rcv_saddr = inet->saddr = old;
    } else {
        inet->port_locked = port;
        inet->addr_locked = !inet_addr_any(&address);

        if (oif)
            sk->bound_dev_if = oif;

        inet->dport = 0;
        inet->daddr = sk_is_v6(sk) ? in6addr_any : v4_to_in6(0);
        dst_release(inet->dst);
        inet->dst = NULL;
    }

    release_sock(sk);

    return error;
}

// With the socket locked
int inet_autobind(struct sock* sk) {
    return inet_sk(sk)->num || !sk->prot->get_port ? 0 : sk->prot->get_port(sk, 0);
}

int inet_datagram_disconnect(struct sock* sk) {
    struct inet_sock* inet = inet_sk(sk);
    struct in6_addr any = sk_is_v6(sk) ? in6addr_any : v4_to_in6(0);

    sk->state = TCP_CLOSE;
    inet->daddr = any;
    inet->dport = 0;

    if (!inet->addr_locked)
        inet->rcv_saddr = inet->saddr = any;

    if (!inet->port_locked && sk->prot->unhash) {
        sk->prot->unhash(sk);
        inet->sport = 0;
    }

    dst_release(inet->dst);
    inet->dst = NULL;

    return 0;
}

int inet_datagram_connect(struct sock* sk, int flags) {
    struct inet_sock* inet = inet_sk(sk);
    struct dst_entry* dst;
    struct flowi fl;

    (void)flags;

    inet_sk_flow(sk, &fl);
    dst_release(inet->dst);
    inet->dst = NULL;

    int error = route_output(&fl, &dst);

    if (error) return error;

    if (dst->type == RTN_BROADCAST && !sock_flag(sk, SO_BROADCAST)) {
        dst_release(dst);
        return -EACCES;
    }

    inet->daddr = fl.daddr;

    if (inet_addr_any(&inet->saddr))
        inet->saddr = fl.saddr;
    if (inet_addr_any(&inet->rcv_saddr))
        inet->rcv_saddr = fl.saddr;

    inet->dst = dst;
    sk->state = TCP_ESTABLISHED;

    return 0;
}

static int inet_connect(struct socket* sock, const struct sockaddr* addr, socklen_t len, int flags) {
    struct sock* sk = sock->sk;
    struct inet_sock* inet = inet_sk(sk);
    struct in6_addr address;
    be16_t port;
    int oif = 0;

    if (len < sizeof(addr->sa_family)) return -EINVAL;

    if (addr->sa_family == AF_UNSPEC) {
        lock_sock(sk);

        int error = sk->prot->disconnect(sk);

        release_sock(sk);

        return error;
    }

    if (sk->state == TCP_LISTEN) return -EISCONN;

    int error = inet_read_addr(sk, addr, len, &address, &port, &oif);

    if (error) return error;

    if (sk->prot->connect_to) return sk->prot->connect_to(sk, &address, port, oif, flags);

    // An IPv4 packet cannot come from an IPv6 address
    if (!inet_addr_any(&inet->saddr) && ipv6_addr_v4mapped(&inet->saddr) != ipv6_addr_v4mapped(&address))
        return -EINVAL;

    if (!ipv6_addr_v4mapped(&address) && ipv6_addr_is_linklocal(&address) && !oif && !sk->bound_dev_if) return -EINVAL;

    lock_sock(sk);
    error = inet_autobind(sk);

    if (!error) {
        if (sk->state == TCP_ESTABLISHED && !inet->addr_locked)
            inet->rcv_saddr = inet->saddr = sk_is_v6(sk) ? in6addr_any : v4_to_in6(0);

        if (oif)
            sk->bound_dev_if = oif;

        inet->daddr = address;
        inet->dport = port;
        error = sk->prot->connect(sk, flags);
    }

    if (error) {
        inet->daddr = sk_is_v6(sk) ? in6addr_any : v4_to_in6(0);
        inet->dport = 0;
        sk->state = TCP_CLOSE;
    }

    release_sock(sk);

    return error;
}

static int inet_listen(struct socket* sock, int backlog) {
    struct sock* sk = sock->sk;

    return sk->prot->listen ? sk->prot->listen(sk, backlog) : -EOPNOTSUPP;
}

static int inet_accept(struct socket* sock, struct socket* child, int flags) {
    struct sock* sk = sock->sk;

    return sk->prot->accept ? sk->prot->accept(sk, child, flags) : -EOPNOTSUPP;
}

static ssize_t inet_sendmsg(struct socket* sock, struct socket_msg* msg) {
    struct sock* sk = sock->sk;

    if (msg->flags & MSG_OOB && sk->type != SOCK_STREAM) return -EOPNOTSUPP;

    ssize_t result = sk->prot->sendmsg(sk, msg);

    if (result == -EPIPE && sk->type == SOCK_STREAM && !(msg->flags & MSG_NOSIGNAL))
        send_sig(SIGPIPE, current, false);

    return result;
}

static ssize_t inet_recvmsg(struct socket* sock, struct socket_msg* msg) {
    struct sock* sk = sock->sk;

    if (msg->flags & MSG_ERRQUEUE) return inet_recv_error(sk, msg);
    if (msg->flags & MSG_OOB && sk->type != SOCK_STREAM) return -EOPNOTSUPP;

    return sk->prot->recvmsg(sk, msg);
}

static int inet_shutdown(struct socket* sock, int how) {
    struct sock* sk = sock->sk;

    if (how < SHUT_RD || how > SHUT_RDWR) return -EINVAL;

    if (sk->prot->shutdown) return sk->prot->shutdown(sk, how + 1);

    lock_sock(sk);

    int error = sk->state == TCP_ESTABLISHED ? 0 : -ENOTCONN;

    // The bits are one more than the numbers
    sk->shutdown |= how + 1;
    release_sock(sk);
    sk_error_report(sk, 0);

    return error;
}

static int inet_getname(struct socket* sock, struct sockaddr* addr, socklen_t* len, bool peer) {
    struct sock* sk = sock->sk;
    struct inet_sock* inet = inet_sk(sk);

    if (peer) {
        if (!inet->dport || TCPF(sk->state) & (TCPF(TCP_CLOSE) | TCPF(TCP_SYN_SENT))) return -ENOTCONN;

        inet_write_addr(sk, addr, len, &inet->daddr, inet->dport, sk->bound_dev_if);
    } else {
        const struct in6_addr* own = inet_addr_any(&inet->rcv_saddr) ? &inet->saddr : &inet->rcv_saddr;

        inet_write_addr(sk, addr, len, own, inet->sport, sk->bound_dev_if);
    }

    return 0;
}

static short inet_poll(struct socket* sock, struct file* file, poll_table_t* table) {
    struct sock* sk = sock->sk;

    poll_wait(file, &sk->wait, table);

    return sk->prot->poll ? sk->prot->poll(sk) : datagram_poll(sk);
}

static int inet_ioctl(struct socket* sock, u64 cmd, void* arg) {
    struct sock* sk = sock->sk;

    if (sk_is_v6(sk)) {
        int result = inet6_ioctl(sk->net, cmd, arg);

        if (result != -ENOIOCTLCMD) return result;
    }

    return sock_net_ioctl(sk, cmd, arg);
}

static void inet_options_changed(struct socket* sock, int name) {
    struct sock* sk = sock->sk;

    sock_sync_options(sk, sock, name);

    // Some of them need more than a new value
    if (sk->prot->setsockopt)
        sk->prot->setsockopt(sk, SOL_SOCKET, name, NULL, 0);
}

const struct proto_ops inet_ops = {
    .release = inet_release,
    .bind = inet_bind,
    .listen = inet_listen,
    .accept = inet_accept,
    .connect = inet_connect,
    .sendmsg = inet_sendmsg,
    .recvmsg = inet_recvmsg,
    .shutdown = inet_shutdown,
    .getsockopt = inet_getsockopt,
    .setsockopt = inet_setsockopt,
    .getname = inet_getname,
    .poll = inet_poll,
    .ioctl = inet_ioctl,
    .options_changed = inet_options_changed,
};

// Sockets -------------------------------------------------------------------------------------------

static int inet_create(struct socket* sock, int protocol) {
    bool v6 = sock->family == AF_INET6;
    const struct inet_protosw* p = protosw;
    bool type_known = false;

    if (protocol < 0 || protocol >= IPPROTO_MAX) return -EINVAL;
    if (sock->type == SOCK_RAW && !protocol) return -EPROTONOSUPPORT;

    for (; p; p = p->next) {
        if (p->type != sock->type || (v6 ? p->v4_only : p->v6_only)) continue;

        type_known = true;

        // Without a number, each type has a usual one
        if (p->protocol == protocol || (p->protocol == IPPROTO_IP && protocol)) break;
        if (!protocol && (p->protocol == IPPROTO_TCP || p->protocol == IPPROTO_UDP)) break;
    }

    if (!p) return type_known ? -EPROTONOSUPPORT : -ESOCKTNOSUPPORT;
    if (p->privileged && !net_capable(sock->net, CAP_NET_RAW)) return -EPERM;

    sock->protocol = protocol ? protocol : p->protocol;
    sock->ops = &inet_ops;

    struct sock* sk = sk_alloc(sock->net, sock, p->prot, p->prot->obj_size);

    if (!sk) return -ENOMEM;

    struct inet_sock* inet = inet_sk(sk);

    INIT_LIST_HEAD(&inet->bind_node);
    INIT_LIST_HEAD(&inet->hash_node);
    sk->destruct = inet_sock_destruct;
    inet->rcv_saddr = inet->saddr = inet->daddr = v6 ? in6addr_any : v4_to_in6(0);
    inet->uc_ttl = inet->hop_limit = -1;
    inet->mc_ttl = inet->mc_hops = 1;
    inet->mc_loop = inet->mc_all = true;
    inet->pmtudisc = IP_PMTUDISC_WANT;
    inet->raw_checksum = -1;
    inet->v6only = v6 && net_sysctls.bindv6only;

    int error = p->prot->init ? p->prot->init(sk) : 0;

    if (error) {
        sock->sk = NULL;
        sk->socket = NULL;
        sock_put(sk);
    }

    return error;
}

static struct net_proto_family inet_family = { .family = AF_INET, .create = inet_create };
#ifdef CONFIG_IPV6
static struct net_proto_family inet6_family = { .family = AF_INET6, .create = inet_create };
#endif

static int inet_init(void) {
#ifdef CONFIG_IPV6
    sock_register(&inet6_family);
#endif

    return sock_register(&inet_family);
}

fs_initcall(inet_init);

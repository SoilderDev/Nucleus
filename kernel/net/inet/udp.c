#include <nucleus/init.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/net/inet_sock.h>
#include <nucleus/net/sock_diag.h>
#include <nucleus/proc/sched.h>

// UDP [RFC 768]

#define UDP_CORK 1
#define UDP_MAX  65535

struct udphdr {
    be16_t source, dest;
    be16_t len, check;
};

static struct inet_hashinfo udp_table;

// Sending -------------------------------------------------------------------------------------

// The header, once all of the data is there
static int push(struct sock* sk, struct sk_buff* skb, const struct flowi* fl, struct dst_entry* dst,
                const struct ip_options* opt) {
    struct udphdr* uh = skb_push(skb, sizeof(*uh));

    skb_reset_transport_header(skb);
    *uh = (struct udphdr) { .source = fl->sport, .dest = fl->dport, .len = htons(skb->len) };

    if (!sk->no_check || flow_family(fl) == AF_INET6) {
        // Only the addresses; the interface or skb_checksum_help() does the rest
        uh->check = ~inet_csum_magic(&fl->saddr, &fl->daddr, skb->len, IPPROTO_UDP, 0);
        skb->ip_summed = CHECKSUM_PARTIAL;
        skb->csum_start = skb->transport_header;
        skb->csum_offset = __builtin_offsetof(struct udphdr, check);
    }

    SNMP_INC(UDP_OUTDATAGRAMS);

    return inet_send_datagram(sk, skb, fl, dst, opt);
}

// Sends what was held back. With the socket locked.
static int push_cork(struct sock* sk) {
    struct inet_sock* inet = inet_sk(sk);
    struct sk_buff* skb = inet->cork;

    if (!skb) return 0;

    inet->cork = NULL;

    int error = push(sk, skb, &inet->cork_flow, inet->cork_dst, &inet->cork_opt);

    dst_release(inet->cork_dst);
    inet->cork_dst = NULL;

    return error;
}

static struct sk_buff* new_skb(struct sock* sk, usize length, bool nonblock, int* error) {
    struct sk_buff* skb = sock_alloc_send_skb(sk, MAX_HEADER + sizeof(struct udphdr) + length, nonblock, error);

    if (skb)
        skb_reserve(skb, MAX_HEADER + sizeof(struct udphdr));

    return skb;
}

// Adds to a datagram that is not finished
static int cork_append(struct sock* sk, const struct socket_msg* msg, const struct flowi* fl, struct dst_entry* dst,
                  const struct ip_options* opt, bool more) {
    struct inet_sock* inet = inet_sk(sk);
    usize have = inet->cork ? inet->cork->len : 0;
    int error = 0;

    if (have + msg->len > UDP_MAX - 28) return -EMSGSIZE;

    struct sk_buff* skb = new_skb(sk, have + msg->len, true, &error);

    if (!skb) return error;

    lock_sock(sk);

    if (inet->cork) {
        if (inet->cork->len != have) {
            release_sock(sk);
            kfree_skb(skb);
            return -EAGAIN;
        }

        skb_put_data(skb, inet->cork->data, have);
        kfree_skb(inet->cork);
    } else {
        inet->cork_flow = *fl;
        inet->cork_dst = dst_hold(dst);
        inet->cork_opt = *opt;
    }

    skb_put_data(skb, msg->data, msg->len);
    inet->cork = skb;

    if (!more)
        error = push_cork(sk);

    release_sock(sk);

    return error;
}

static ssize_t udp_sendmsg(struct sock* sk, struct socket_msg* msg) {
    struct inet_sock* inet = inet_sk(sk);
    struct inet_cookie cookie;
    struct ip_options opt;
    struct dst_entry* dst;
    struct flowi fl;
    bool more = inet->corked || (msg->flags & MSG_MORE);

    if (msg->len > UDP_MAX - 28) return -EMSGSIZE;

    // The port is at the same place in both kinds of addresses
    if (msg->name && msg->name_len >= sizeof(struct sockaddr_in) && !((const struct sockaddr_in*)msg->name)->sin_port)
        return -EINVAL;

    int error = inet_send_cmsg(sk, msg, &cookie);

    if (error) return error;

    if (!inet->num) {
        lock_sock(sk);
        error = inet_autobind(sk);
        release_sock(sk);

        if (error) return -EAGAIN;
    }

    error = inet_msg_route(sk, msg, &cookie, &fl, &dst);

    if (error) return error;

    inet_msg_options(sk, &fl, &cookie, &opt);

    if (more || inet->cork) {
        error = cork_append(sk, msg, &fl, dst, &opt, more);
    } else {
        struct sk_buff* skb = new_skb(sk, msg->len, msg->flags & MSG_DONTWAIT, &error);

        if (skb) {
            skb_put_data(skb, msg->data, msg->len);
            error = push(sk, skb, &fl, dst, &opt);
        }
    }

    dst_release(dst);

    return error ? error : (ssize_t)msg->len;
}

// Receiving -------------------------------------------------------------------------------------

static bool deliver(struct sock* sk, struct sk_buff* skb) {
    if (!sk_run_filter(sk, skb)) {
        kfree_skb(skb);
        return false;
    }

    if (sock_queue_rcv_skb(sk, skb)) {
        SNMP_INC(UDP_RCVBUFERRORS);
        SNMP_INC(UDP_INERRORS);
        kfree_skb(skb);
        return false;
    }

    return true;
}

// To every socket that wants it
static void deliver_many(struct sk_buff* skb, const struct udphdr* uh) {
    const struct inet_skb_parm* parm = IPCB(skb);
    struct inet_bucket* bucket = &udp_table.bind[ntohs(uh->dest) % INET_HASH_SIZE];
    struct inet_sock* inet;

    spin_lock_bh(&bucket->lock);

    list_for_each_entry(inet, &bucket->list, bind_node) {
        if (inet->sk.net != skb->dev->net) continue;
        if (inet_score(inet, &parm->saddr, uh->source, &parm->daddr, uh->dest, parm->iif) < 0) continue;
        if (inet_addr_is_multicast(&parm->daddr) && !inet_mc_wanted(&inet->sk, &parm->daddr, skb->dev->ifindex)) continue;

        struct sk_buff* copy = skb_clone(skb);

        if (copy)
            deliver(&inet->sk, copy);
    }

    spin_unlock_bh(&bucket->lock);
    kfree_skb(skb);
}

static int udp_rcv(struct sk_buff* skb) {
    const struct inet_skb_parm* parm = IPCB(skb);
    const struct udphdr* uh = (const struct udphdr*)skb->data;

    if (skb->len < sizeof(*uh) || ntohs(uh->len) < sizeof(*uh) || ntohs(uh->len) > skb->len) {
        SNMP_INC(UDP_INERRORS);
        goto drop;
    }

    skb_trim(skb, ntohs(uh->len));

    // IPv4 allows datagrams without a checksum
    if ((uh->check || parm->family == 6) && (!uh->check || inet_checksum_bad(skb, IPPROTO_UDP))) {
        SNMP_INC(UDP_INCSUMERRORS);
        SNMP_INC(UDP_INERRORS);
        goto drop;
    }

    if (skb->dst && skb->dst->type != RTN_LOCAL) {
        deliver_many(skb, uh);
        return 0;
    }

    struct sock* sk = inet_lookup(&udp_table, skb->dev->net, &parm->saddr, uh->source, &parm->daddr, uh->dest, parm->iif, 0);

    if (sk) {
        deliver(sk, skb);
        sock_put(sk);
        return 0;
    }

    SNMP_INC(UDP_NOPORTS);
    icmp_send_error(skb, ICMP_ERR_PORT, 0);

drop:
    kfree_skb(skb);

    return 0;
}

static ssize_t udp_recvmsg(struct sock* sk, struct socket_msg* msg) {
    int error;
    struct sk_buff* skb = skb_recv_datagram(sk, msg->flags, &error);

    if (!skb) return error;

    ssize_t result = inet_recv_datagram(sk, msg, skb, sizeof(struct udphdr), ((struct udphdr*)skb->data)->source);

    if (!(msg->flags & MSG_PEEK))
        SNMP_INC(UDP_INDATAGRAMS);

    skb_free_datagram(sk, skb);

    return result;
}

static void udp_err(struct sk_buff* skb, const struct in6_addr* saddr, const struct in6_addr* daddr, u8 type, u8 code,
                    u32 info) {
    const struct udphdr* uh = (const struct udphdr*)skb->data;
    struct sock* sk = inet_lookup(&udp_table, skb->dev->net, daddr, uh->dest, saddr, uh->source, IPCB(skb)->iif, 0);

    if (!sk) return;

    inet_datagram_err(sk, skb, sizeof(*uh), uh->dest, type, code, info);
    sock_put(sk);
}

// The rest ----------------------------------------------------------------------------------------

static int udp_get_port(struct sock* sk, u16 port) {
    return inet_get_port(&udp_table, sk, port);
}

static void udp_unhash(struct sock* sk) {
    inet_put_port(&udp_table, sk);
}

static void udp_close(struct sock* sk) {
    udp_unhash(sk);
    sock_common_release(sk);
}

static int udp_ioctl(struct sock* sk, u64 cmd, int* value) {
    int result = datagram_ioctl(sk, cmd, value);

    if (cmd == FIONREAD && *value)
        *value -= sizeof(struct udphdr);

    return result;
}

static int udp_setsockopt(struct sock* sk, int level, int name, const void* value, socklen_t len) {
    int number;

    if (level != IPPROTO_UDP || name != UDP_CORK) return -ENOPROTOOPT;
    if (len < sizeof(number)) return -EINVAL;

    memcpy(&number, value, sizeof(number));
    lock_sock(sk);
    inet_sk(sk)->corked = number;

    if (!number)
        push_cork(sk);

    release_sock(sk);

    return 0;
}

static int udp_getsockopt(struct sock* sk, int level, int name, void* value, socklen_t* len) {
    int number = inet_sk(sk)->corked;

    if (level != IPPROTO_UDP || name != UDP_CORK) return -ENOPROTOOPT;

    return sock_put_option(value, len, &number, sizeof(number));
}

static const struct proto udp_prot = {
    .name = "UDP",
    .obj_size = sizeof(struct inet_sock),
    .close = udp_close,
    .get_port = udp_get_port,
    .connect = inet_datagram_connect,
    .disconnect = inet_datagram_disconnect,
    .sendmsg = udp_sendmsg,
    .recvmsg = udp_recvmsg,
    .ioctl = udp_ioctl,
    .setsockopt = udp_setsockopt,
    .getsockopt = udp_getsockopt,
    .unhash = udp_unhash,
};

static void show(struct seq_file* m, bool v6) {
    u32 slot = 0;

    if (v6)
        seq_puts(m, "  sl  local_address                         remote_address                        st tx_queue rx_queue "
                    "tr tm->when retrnsmt   uid  timeout inode ref pointer drops\n");
    else
        seq_puts(m, "   sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode "
                    "ref pointer drops            \n");

    for (u32 i = 0; i < INET_HASH_SIZE; i++) {
        struct inet_sock* inet;

        spin_lock_bh(&udp_table.bind[i].lock);

        list_for_each_entry(inet, &udp_table.bind[i].list, bind_node) {
            if (inet->sk.net != current_net() || sk_is_v6(&inet->sk) != v6) continue;

            inet_seq_sock(m, &inet->sk, slot++, inet->sk.wmem_alloc, inet->sk.rmem_alloc, 0, 0, 0, 0);
            seq_printf(m, " %d %p %d\n", inet->sk.refs + 1, NULL, inet->sk.drops);
        }

        spin_unlock_bh(&udp_table.bind[i].lock);
    }
}

void udp_seq_show(struct seq_file* m) {
    show(m, false);
}

void udp6_seq_show(struct seq_file* m) {
    show(m, true);
}

u32 udp_count(bool v6) {
    u32 count = 0;

    for (u32 i = 0; i < INET_HASH_SIZE; i++) {
        struct inet_sock* inet;

        spin_lock_bh(&udp_table.bind[i].lock);

        list_for_each_entry(inet, &udp_table.bind[i].list, bind_node)
            count += inet->sk.net == current_net() && sk_is_v6(&inet->sk) == v6;

        spin_unlock_bh(&udp_table.bind[i].lock);
    }

    return count;
}

static void diag_fill(struct sock* sk, struct inet_diag_msg* msg) {
    msg->rqueue = sk->rmem_alloc;
    msg->wqueue = sk->wmem_alloc;
}

static struct inet_diag_handler udp_diag = { .protocol = IPPROTO_UDP, .table = &udp_table, .fill = diag_fill };

static const struct net_protocol udp_protocol = { .handler = udp_rcv, .err_handler = udp_err };
static struct inet_protosw udp_sw = { .type = SOCK_DGRAM, .protocol = IPPROTO_UDP, .prot = &udp_prot };

static int udp_init(void) {
    inet_hashinfo_init(&udp_table);
    inet_add_protocol(&udp_protocol, IPPROTO_UDP);
    inet6_add_protocol(&udp_protocol, IPPROTO_UDP);
    inet_register_protosw(&udp_sw);
    inet_diag_register(&udp_diag);

    return 0;
}

fs_initcall(udp_init);

#include <nucleus/init.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/net/inet_sock.h>
#include <nucleus/proc/sched.h>

// Datagram sockets for ICMP, with which everybody can send a ping. The number in the message
// takes the place of the port, so each socket only sees its own answers.

static struct inet_hashinfo ping_table[2];         // for IPv4 and IPv6

static struct inet_hashinfo* table_of(const struct sock* sk) {
    return &ping_table[sk_is_v6(sk)];
}

static int ping_init_sock(struct sock* sk) {
    const int* range = net_sysctls.ping_group_range;
    int egid = current->cred.egid;

    if ((sk->protocol == IPPROTO_ICMPV6) != sk_is_v6(sk)) return -EPROTONOSUPPORT;

    inet_sk(sk)->v6only = sk_is_v6(sk);

    return egid >= range[0] && egid <= range[1] ? 0 : -EACCES;
}

static int ping_get_port(struct sock* sk, u16 port) {
    return inet_get_port(table_of(sk), sk, port);
}

static void ping_unhash(struct sock* sk) {
    inet_put_port(table_of(sk), sk);
}

static void ping_close(struct sock* sk) {
    ping_unhash(sk);
    sock_common_release(sk);
}

static ssize_t ping_sendmsg(struct sock* sk, struct socket_msg* msg) {
    struct inet_sock* inet = inet_sk(sk);
    struct inet_cookie cookie;
    struct ip_options opt;
    struct dst_entry* dst;
    struct flowi fl;
    bool v6 = sk_is_v6(sk);
    const u8* data = msg->data;

    if (msg->len > 65535 - 28) return -EMSGSIZE;
    if (msg->len < sizeof(struct icmphdr) || data[0] != (v6 ? ICMPV6_ECHO_REQUEST : ICMP_ECHO) || data[1]) return -EINVAL;

    int error = inet_send_cmsg(sk, msg, &cookie);

    if (error) return error;

    lock_sock(sk);
    error = inet_autobind(sk);
    release_sock(sk);

    if (!error)
        error = inet_msg_route(sk, msg, &cookie, &fl, &dst);

    if (error) return error;

    struct sk_buff* skb = sock_alloc_send_skb(sk, MAX_HEADER + msg->len, msg->flags & MSG_DONTWAIT, &error);

    if (skb) {
        skb_reserve(skb, MAX_HEADER);

        struct icmphdr* icmp = skb_put_data(skb, msg->data, msg->len);

        icmp->un.echo.id = inet->sport;
        icmp->checksum = 0;

        u32 sum = csum_partial(skb->data, skb->len, 0);

        icmp->checksum = v6 ? inet_csum_magic(&fl.saddr, &fl.daddr, skb->len, IPPROTO_ICMPV6, sum) : csum_fold(sum);
        inet_msg_options(sk, &fl, &cookie, &opt);
        error = inet_send_datagram(sk, skb, &fl, dst, &opt);
    }

    dst_release(dst);

    return error ? error : (ssize_t)msg->len;
}

bool ping_rcv(struct sk_buff* skb) {
    const struct inet_skb_parm* parm = IPCB(skb);
    be16_t id = ((const struct icmphdr*)skb->data)->un.echo.id;
    struct sock* sk = inet_lookup(&ping_table[parm->family == 6], skb->dev->net, &parm->saddr, 0, &parm->daddr, id, parm->iif, 0);

    if (!sk) return false;

    struct sk_buff* copy = skb_clone(skb);

    if (copy && (!sk_run_filter(sk, copy) || sock_queue_rcv_skb(sk, copy)))
        kfree_skb(copy);

    sock_put(sk);

    return true;
}

void ping_err(struct sk_buff* skb, const struct in6_addr* saddr, const struct in6_addr* daddr, u8 type, u8 code,
              u32 info) {
    const struct icmphdr* icmp = (const struct icmphdr*)skb->data;
    bool v6 = IPCB(skb)->family == 6;

    if (skb->len < sizeof(*icmp) || icmp->type != (v6 ? ICMPV6_ECHO_REQUEST : ICMP_ECHO)) return;

    struct sock* sk = inet_lookup(&ping_table[v6], skb->dev->net, daddr, 0, saddr, icmp->un.echo.id, IPCB(skb)->iif, 0);

    if (!sk) return;

    inet_datagram_err(sk, skb, 0, 0, type, code, info);
    sock_put(sk);
}

static ssize_t ping_recvmsg(struct sock* sk, struct socket_msg* msg) {
    int error;
    struct sk_buff* skb = skb_recv_datagram(sk, msg->flags, &error);

    if (!skb) return error;

    ssize_t result = inet_recv_datagram(sk, msg, skb, 0, 0);

    skb_free_datagram(sk, skb);

    return result;
}

// The port of the other end has no meaning
static int ping_connect(struct sock* sk, int flags) {
    inet_sk(sk)->dport = 0;

    return inet_datagram_connect(sk, flags);
}

static const struct proto ping_prot = {
    .name = "PING",
    .obj_size = sizeof(struct inet_sock),
    .init = ping_init_sock,
    .close = ping_close,
    .get_port = ping_get_port,
    .connect = ping_connect,
    .disconnect = inet_datagram_disconnect,
    .sendmsg = ping_sendmsg,
    .recvmsg = ping_recvmsg,
    .ioctl = datagram_ioctl,
    .unhash = ping_unhash,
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
        struct inet_bucket* bucket = &ping_table[v6].bind[i];
        struct inet_sock* inet;

        spin_lock_bh(&bucket->lock);

        list_for_each_entry(inet, &bucket->list, bind_node) {
            if (inet->sk.net != current_net()) continue;

            inet_seq_sock(m, &inet->sk, slot++, inet->sk.wmem_alloc, inet->sk.rmem_alloc, 0, 0, 0, 0);
            seq_printf(m, " %d %p %d\n", inet->sk.refs + 1, NULL, inet->sk.drops);
        }

        spin_unlock_bh(&bucket->lock);
    }
}

void icmp_seq_show(struct seq_file* m) {
    show(m, false);
}

void icmp6_seq_show(struct seq_file* m) {
    show(m, true);
}

static struct inet_protosw ping_sw = {
    .type = SOCK_DGRAM, .protocol = IPPROTO_ICMP, .prot = &ping_prot, .v4_only = true,
};
static struct inet_protosw ping6_sw = {
    .type = SOCK_DGRAM, .protocol = IPPROTO_ICMPV6, .prot = &ping_prot, .v6_only = true,
};

static int ping_init(void) {
    inet_hashinfo_init(&ping_table[0]);
    inet_hashinfo_init(&ping_table[1]);
    inet_register_protosw(&ping_sw);
    inet_register_protosw(&ping6_sw);

    return 0;
}

fs_initcall(ping_init);

#include <nucleus/init.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/net/inet_sock.h>

// Raw sockets get copies of all packets of a protocol, and send packets with any protocol

#define SOL_RAW       255
#define ICMP_FILTER   1
#define ICMPV6_FILTER 1

static LIST_HEAD(raw_socks);
static spinlock_t raw_lock = SPINLOCK_INIT;

static int raw_init_sock(struct sock* sk) {
    struct inet_sock* inet = inet_sk(sk);

    if (sk->protocol == IPPROTO_RAW)
        inet->hdrincl = !sk_is_v6(sk);
    if (sk->protocol == IPPROTO_ICMPV6 && sk_is_v6(sk))
        inet->raw_checksum = 2;

    inet->num = sk->protocol;
    inet->sport = htons(sk->protocol);
    spin_lock_bh(&raw_lock);
    list_add_tail(&inet->bind_node, &raw_socks);
    spin_unlock_bh(&raw_lock);

    return 0;
}

static void raw_close(struct sock* sk) {
    spin_lock_bh(&raw_lock);
    list_del(&inet_sk(sk)->bind_node);
    spin_unlock_bh(&raw_lock);
    sock_common_release(sk);
}

static bool matches(const struct net* net, const struct inet_sock* inet, const struct in6_addr* saddr, const struct in6_addr* daddr, u8 proto,
                    int iif) {
    return inet->sk.net == net && inet->sk.protocol == proto && sk_is_v6(&inet->sk) != ipv6_addr_v4mapped(saddr) &&
           (inet_addr_any(&inet->daddr) || ipv6_addr_equal(&inet->daddr, saddr)) &&
           (inet_addr_any(&inet->rcv_saddr) || ipv6_addr_equal(&inet->rcv_saddr, daddr)) &&
           (!inet->sk.bound_dev_if || inet->sk.bound_dev_if == iif);
}

static bool filtered(const struct inet_sock* inet, const struct sk_buff* skb, u8 proto) {
    if (!skb->len) return false;

    u8 type = skb->data[0];

    if (proto == IPPROTO_ICMP) return type < 32 && (inet->icmp_filter[0] & (1U << type));
    if (proto == IPPROTO_ICMPV6) return inet->icmp_filter[type >> 5] & (1U << (type & 31));

    return false;
}

bool raw_rcv(struct sk_buff* skb, u8 proto) {
    const struct inet_skb_parm* parm = IPCB(skb);
    struct inet_sock* inet;
    bool found = false;

    if (list_empty(&raw_socks)) return false;

    spin_lock_bh(&raw_lock);

    list_for_each_entry(inet, &raw_socks, bind_node) {
        if (!matches(skb->dev->net, inet, &parm->saddr, &parm->daddr, proto, parm->iif)) continue;

        found = true;

        if (filtered(inet, skb, proto)) continue;

        struct sk_buff* copy = skb_clone(skb);

        if (!copy) break;

        // For IPv4 they also see the header
        if (parm->family == 4)
            skb_push(copy, copy->data - (u8*)skb_network_header(copy));

        u32 keep = sk_run_filter(&inet->sk, copy);

        if (keep)
            skb_trim(copy, keep);
        if (!keep || sock_queue_rcv_skb(&inet->sk, copy))
            kfree_skb(copy);
    }

    spin_unlock_bh(&raw_lock);

    return found;
}

void raw_err(struct sk_buff* skb, const struct in6_addr* saddr, const struct in6_addr* daddr, u8 proto, u8 type,
             u8 code, u32 info) {
    struct inet_sock* inet;

    spin_lock_bh(&raw_lock);

    list_for_each_entry(inet, &raw_socks, bind_node) {
        if (matches(skb->dev->net, inet, daddr, saddr, proto, IPCB(skb)->iif))
            inet_datagram_err(&inet->sk, skb, 0, 0, type, code, info);
    }

    spin_unlock_bh(&raw_lock);
}

// A packet with its header. What the program leaves out is filled in.
static int send_whole(struct sock* sk, const struct socket_msg* msg, const struct flowi* fl, struct dst_entry* dst) {
    struct iphdr header;
    int error;

    if (msg->len < sizeof(header)) return -EINVAL;
    if (msg->len > dst_mtu(dst)) return -EMSGSIZE;

    memcpy(&header, msg->data, sizeof(header));

    if (header.ihl < 5 || header.ihl * 4U > msg->len) return -EINVAL;

    struct sk_buff* skb = sock_alloc_send_skb(sk, MAX_HEADER + msg->len, msg->flags & MSG_DONTWAIT, &error);

    if (!skb) return error;

    skb_reserve(skb, MAX_HEADER);
    skb_reset_network_header(skb);
    skb_put_data(skb, msg->data, msg->len);
    skb->protocol = htons(ETH_P_IP);
    skb->dst = dst_hold(dst);

    struct iphdr* ip = ip_hdr(skb);

    if (!ip->saddr)
        ip->saddr = in6_to_v4(&fl->saddr);
    if (!ip->id)
        ip->id = ip_next_id();

    return ip_local_out(skb);
}

static ssize_t raw_sendmsg(struct sock* sk, struct socket_msg* msg) {
    struct inet_sock* inet = inet_sk(sk);
    struct inet_cookie cookie;
    struct ip_options opt;
    struct dst_entry* dst;
    struct flowi fl;
    int error = inet_send_cmsg(sk, msg, &cookie);

    if (error) return error;
    if (msg->len > 65535) return -EMSGSIZE;

    error = inet_msg_route(sk, msg, &cookie, &fl, &dst);

    if (error) return error;

    if (inet->hdrincl) {
        error = send_whole(sk, msg, &fl, dst);
    } else {
        struct sk_buff* skb = sock_alloc_send_skb(sk, MAX_HEADER + msg->len, msg->flags & MSG_DONTWAIT, &error);

        if (skb) {
            skb_reserve(skb, MAX_HEADER);
            skb_put_data(skb, msg->data, msg->len);
            inet_msg_options(sk, &fl, &cookie, &opt);

            if (inet->raw_checksum >= 0 && skb->len >= (u32)inet->raw_checksum + 2) {
                be16_t* where = (be16_t*)(skb->data + inet->raw_checksum);

                *where = 0;
                *where = inet_csum_magic(&fl.saddr, &fl.daddr, skb->len, sk->protocol,
                                         csum_partial(skb->data, skb->len, 0));
            }

            error = inet_send_datagram(sk, skb, &fl, dst, &opt);
        }
    }

    dst_release(dst);

    return error ? error : (ssize_t)msg->len;
}

static ssize_t raw_recvmsg(struct sock* sk, struct socket_msg* msg) {
    int error;
    struct sk_buff* skb = skb_recv_datagram(sk, msg->flags, &error);

    if (!skb) return error;

    ssize_t result = inet_recv_datagram(sk, msg, skb, 0, 0);

    skb_free_datagram(sk, skb);

    return result;
}

static int raw_setsockopt(struct sock* sk, int level, int name, const void* value, socklen_t len) {
    struct inet_sock* inet = inet_sk(sk);
    socklen_t size = sk->protocol == IPPROTO_ICMP ? 4 : sizeof(inet->icmp_filter);

    if (level == SOL_SOCKET) return 0;
    if (level == SOL_RAW && name == 7) return inet_setsockopt(sk->socket, IPPROTO_IPV6, name, value, len);
    if (name != ICMP_FILTER || (level != SOL_RAW && level != IPPROTO_ICMPV6)) return -ENOPROTOOPT;
    if (sk->protocol != IPPROTO_ICMP && sk->protocol != IPPROTO_ICMPV6) return -EOPNOTSUPP;

    memcpy(inet->icmp_filter, value, len < size ? len : size);

    return 0;
}

static int raw_getsockopt(struct sock* sk, int level, int name, void* value, socklen_t* len) {
    struct inet_sock* inet = inet_sk(sk);

    if (name != ICMP_FILTER || (level != SOL_RAW && level != IPPROTO_ICMPV6)) return -ENOPROTOOPT;

    return sock_put_option(value, len, inet->icmp_filter, sk->protocol == IPPROTO_ICMP ? 4 : sizeof(inet->icmp_filter));
}

static const struct proto raw_prot = {
    .name = "RAW",
    .obj_size = sizeof(struct inet_sock),
    .init = raw_init_sock,
    .close = raw_close,
    .connect = inet_datagram_connect,
    .disconnect = inet_datagram_disconnect,
    .sendmsg = raw_sendmsg,
    .recvmsg = raw_recvmsg,
    .ioctl = datagram_ioctl,
    .setsockopt = raw_setsockopt,
    .getsockopt = raw_getsockopt,
};

static void show(struct seq_file* m, bool v6) {
    struct inet_sock* inet;
    u32 slot = 0;

    if (v6)
        seq_puts(m, "  sl  local_address                         remote_address                        st tx_queue rx_queue "
                    "tr tm->when retrnsmt   uid  timeout inode ref pointer drops\n");
    else
        seq_puts(m, "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode ref "
                    "pointer drops\n");

    spin_lock_bh(&raw_lock);

    list_for_each_entry(inet, &raw_socks, bind_node) {
        if (inet->sk.net != current_net() || sk_is_v6(&inet->sk) != v6) continue;

        inet_seq_sock(m, &inet->sk, slot++, inet->sk.wmem_alloc, inet->sk.rmem_alloc, 0, 0, 0, 0);
        seq_printf(m, " %d %p %d\n", inet->sk.refs + 1, NULL, inet->sk.drops);
    }

    spin_unlock_bh(&raw_lock);
}

void raw_seq_show(struct seq_file* m) {
    show(m, false);
}

void raw6_seq_show(struct seq_file* m) {
    show(m, true);
}

u32 raw_count(bool v6) {
    struct inet_sock* inet;
    u32 count = 0;

    spin_lock_bh(&raw_lock);

    list_for_each_entry(inet, &raw_socks, bind_node)
        count += inet->sk.net == current_net() && sk_is_v6(&inet->sk) == v6;

    spin_unlock_bh(&raw_lock);

    return count;
}

static struct inet_protosw raw_sw = {
    .type = SOCK_RAW, .protocol = IPPROTO_IP, .prot = &raw_prot, .privileged = true,
};

static int raw_init(void) {
    inet_register_protosw(&raw_sw);

    return 0;
}

fs_initcall(raw_init);

#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/mem/slab.h>
#include <nucleus/net/inet_sock.h>
#include <nucleus/proc/sched.h>

// AF_PACKET: whole frames, for programs that speak a protocol on their own (as DHCP clients
// do, before there is an address) or that watch what others send.

#define SOL_PACKET 263

#define PACKET_ADD_MEMBERSHIP  1
#define PACKET_DROP_MEMBERSHIP 2
#define PACKET_STATISTICS      6
#define PACKET_AUXDATA         8
#define PACKET_IGNORE_OUTGOING 23

#define PACKET_MR_MULTICAST 0
#define PACKET_MR_PROMISC   1
#define PACKET_MR_ALLMULTI  2

#define TP_STATUS_USER        0x01
#define TP_STATUS_CSUMNOTREADY 0x08
#define TP_STATUS_CSUM_VALID  0x80

struct sockaddr_ll {
    u16 sll_family;
    be16_t sll_protocol;
    i32 sll_ifindex;
    u16 sll_hatype;
    u8 sll_pkttype, sll_halen;
    u8 sll_addr[8];
};

#define SLL_MIN __builtin_offsetof(struct sockaddr_ll, sll_addr)

struct packet_mreq {
    i32 ifindex;
    u16 type, alen;
    u8 address[8];
};

struct tpacket_auxdata {
    u32 status, len, snaplen;
    u16 mac, net, vlan_tci, vlan_tpid;
};

struct packet_member {
    struct packet_member* next;
    struct packet_mreq mreq;
};

struct packet_sock {
    struct sock sk;                 // first
    struct packet_type hook;
    bool running;                   // the hook is in the list
    int ifindex;
    be16_t protocol;
    bool auxdata, ignore_outgoing;
    u32 packets;
    struct packet_member* members;  // with rtnl_lock()
    mutex_t lock;                   // for binding
    struct list_head node;
};

// In skb->cb
struct packet_skb_cb {
    struct sockaddr_ll from;
    u32 length;                     // before the filter has cut it
};

#define PACKET_SKB_CB(skb) ((struct packet_skb_cb*)(skb)->cb)

static LIST_HEAD(packet_socks);
static mutex_t packet_lock = MUTEX_INIT;

static struct packet_sock* pkt_sk(const struct sock* sk) {
    return (struct packet_sock*)sk;
}

static int packet_rcv(struct sk_buff* skb, struct net_device* dev, struct packet_type* pt) {
    struct sock* sk = pt->af_packet_priv;
    struct packet_sock* po = pkt_sk(sk);

    if (skb->pkt_type == PACKET_LOOPBACK || (skb->pkt_type == PACKET_OUTGOING && po->ignore_outgoing)) goto drop;

    // On the way out, the data starts with the header of the card. On the way in, that was
    // taken away already.
    if (sk->type == SOCK_RAW) {
        if (skb->pkt_type != PACKET_OUTGOING)
            skb_push(skb, skb->data - (u8*)skb_mac_header(skb));
    } else if (skb->pkt_type == PACKET_OUTGOING) {
        skb_pull(skb, dev->hard_header_len < skb->len ? dev->hard_header_len : skb->len);
    }

    u32 keep = sk_run_filter(sk, skb);

    if (!keep) goto drop;

    struct packet_skb_cb cb = {
        .from = { .sll_family = AF_PACKET, .sll_protocol = skb->protocol, .sll_ifindex = dev->ifindex,
                  .sll_hatype = dev->type, .sll_pkttype = skb->pkt_type },
        .length = skb->len,
    };

    if (dev->header_ops && dev->header_ops->parse)
        cb.from.sll_halen = dev->header_ops->parse(skb, cb.from.sll_addr);

    _Static_assert(sizeof(cb) <= sizeof(skb->cb), "too large for skb->cb");
    memcpy(skb->cb, &cb, sizeof(cb));
    skb_trim(skb, keep);

    if (!skb->tstamp)
        skb->tstamp = ktime_get_real_ns();

    __atomic_add_fetch(&po->packets, 1, __ATOMIC_RELAXED);

    if (!sock_queue_rcv_skb(sk, skb)) return 0;

drop:
    kfree_skb(skb);
    return 0;
}

// Binding. With po->lock.

static void unhook(struct packet_sock* po) {
    if (!po->running) return;

    dev_remove_pack(&po->hook);
    dev_put(po->hook.dev);
    po->hook.dev = NULL;
    po->running = false;
}

static int hook(struct packet_sock* po, int ifindex, be16_t protocol) {
    struct net_device* dev = ifindex ? dev_get_by_index(po->sk.net, ifindex) : NULL;

    if (ifindex && !dev) return -ENODEV;

    unhook(po);
    po->ifindex = ifindex;
    po->protocol = protocol;

    // Protocol 0 only sends
    if (!protocol) {
        dev_put(dev);
        return 0;
    }

    po->hook.net = po->sk.net;
    po->hook.type = protocol;
    po->hook.dev = dev;
    po->hook.func = packet_rcv;
    po->hook.af_packet_priv = &po->sk;
    po->running = true;
    dev_add_pack(&po->hook);

    if (dev && !(dev->flags & IFF_UP))
        sk_error_report(&po->sk, ENETDOWN);

    return 0;
}

static int packet_bind(struct socket* sock, const struct sockaddr* addr, socklen_t len) {
    const struct sockaddr_ll* sll = (const struct sockaddr_ll*)addr;
    struct packet_sock* po = pkt_sk(sock->sk);

    if (len < SLL_MIN || sll->sll_family != AF_PACKET) return -EINVAL;

    mutex_lock(&po->lock);

    int error = hook(po, sll->sll_ifindex, sll->sll_protocol ? sll->sll_protocol : po->protocol);

    mutex_unlock(&po->lock);

    return error;
}

// Interfaces that this socket has changed ---------------------------------------------------------

static void change_member(const struct net* net, const struct packet_mreq* mreq, bool add) {
    struct net_device* dev = __dev_get_by_index(net, mreq->ifindex);

    if (!dev) return;

    if (mreq->type == PACKET_MR_PROMISC)
        dev_set_promiscuity(dev, add ? 1 : -1);
    else if (mreq->type == PACKET_MR_ALLMULTI)
        dev_set_allmulti(dev, add ? 1 : -1);
    else if (add)
        dev_mc_add(dev, mreq->address);
    else
        dev_mc_del(dev, mreq->address);
}

static int membership(struct packet_sock* po, const struct packet_mreq* mreq, bool add) {
    struct packet_member** at = &po->members;

    if (mreq->type > PACKET_MR_ALLMULTI) return -EINVAL;

    rtnl_lock();

    if (!__dev_get_by_index(po->sk.net, mreq->ifindex) && add) {
        rtnl_unlock();
        return -ENODEV;
    }

    if (add) {
        struct packet_member* new = kmalloc(sizeof(*new));

        if (new) {
            *new = (struct packet_member) { .next = po->members, .mreq = *mreq };
            po->members = new;
            change_member(po->sk.net, mreq, true);
        }

        rtnl_unlock();
        return new ? 0 : -ENOBUFS;
    }

    while (*at && ((*at)->mreq.ifindex != mreq->ifindex || (*at)->mreq.type != mreq->type ||
                   (mreq->type == PACKET_MR_MULTICAST && memcmp((*at)->mreq.address, mreq->address, 8))))
        at = &(*at)->next;

    struct packet_member* found = *at;

    if (found) {
        *at = found->next;
        change_member(po->sk.net, &found->mreq, false);
    }

    rtnl_unlock();
    kfree(found);

    return found ? 0 : -EADDRNOTAVAIL;
}

static void packet_release(struct socket* sock) {
    struct sock* sk = sock->sk;

    if (!sk) return;

    struct packet_sock* po = pkt_sk(sk);

    mutex_lock(&packet_lock);
    list_del(&po->node);
    mutex_unlock(&packet_lock);

    mutex_lock(&po->lock);
    unhook(po);
    mutex_unlock(&po->lock);

    while (po->members) {
        struct packet_mreq mreq = po->members->mreq;

        membership(po, &mreq, false);
    }

    sock->sk = NULL;
    sock_common_release(sk);
}

// Data --------------------------------------------------------------------------------------------------

static ssize_t packet_sendmsg(struct socket* sock, struct socket_msg* msg) {
    struct sock* sk = sock->sk;
    struct packet_sock* po = pkt_sk(sk);
    const struct sockaddr_ll* to = msg->name_len ? (const struct sockaddr_ll*)msg->name : NULL;
    int ifindex = po->ifindex;
    be16_t protocol = po->protocol;
    int error = 0;

    if (to) {
        if (msg->name_len < SLL_MIN || to->sll_family != AF_PACKET) return -EINVAL;

        ifindex = to->sll_ifindex;
        protocol = to->sll_protocol;
    }

    struct net_device* dev = dev_get_by_index(sk->net, ifindex);

    if (!dev) return -ENXIO;

    bool raw = sk->type == SOCK_RAW;
    u32 header = raw ? dev->hard_header_len : 0;

    if (!(dev->flags & IFF_UP))
        error = -ENETDOWN;
    else if (raw && msg->len < header)
        error = -EINVAL;
    else if (msg->len > dev->mtu + header)
        error = -EMSGSIZE;
    else if (!raw && (!to || to->sll_halen < dev->addr_len || msg->name_len < SLL_MIN + dev->addr_len) &&
             dev->header_ops)
        error = -EINVAL;

    struct sk_buff* skb = error ? NULL : sock_alloc_send_skb(sk, MAX_HEADER + msg->len, msg->flags & MSG_DONTWAIT, &error);

    if (skb) {
        skb_reserve(skb, MAX_HEADER);
        skb_put_data(skb, msg->data, msg->len);
        skb_reset_network_header(skb);
        skb->dev = dev;
        skb->priority = sk->priority;

        if (raw) {
            skb->network_header += header;

            if (!protocol && dev->type == ARPHRD_ETHER)
                protocol = ((struct ethhdr*)skb->data)->h_proto;
        } else {
            dev_hard_header(skb, dev, ntohs(protocol), to->sll_addr, NULL);
        }

        skb->protocol = protocol;
        skb->transport_header = skb->network_header;
        error = dev_queue_xmit(skb);
    }

    dev_put(dev);

    return error ? error : (ssize_t)msg->len;
}

static ssize_t packet_recvmsg(struct socket* sock, struct socket_msg* msg) {
    struct sock* sk = sock->sk;
    struct packet_sock* po = pkt_sk(sk);
    int error;

    if (msg->flags & ~(MSG_PEEK | MSG_DONTWAIT | MSG_TRUNC | MSG_CMSG_CLOEXEC | MSG_NOSIGNAL | MSG_WAITALL)) return -EINVAL;

    struct sk_buff* skb = skb_recv_datagram(sk, msg->flags, &error);

    if (!skb) return error;

    struct packet_skb_cb* cb = PACKET_SKB_CB(skb);
    usize size = skb->len < msg->len ? skb->len : msg->len;

    memcpy(msg->data, skb->data, size);

    if (size < skb->len)
        msg->out_flags |= MSG_TRUNC;

    if (msg->name) {
        memcpy(msg->name, &cb->from, sizeof(cb->from));
        msg->name_len = sizeof(cb->from);
    }

    sock_recv_timestamp(sk, msg, skb);

    if (po->auxdata) {
        u32 mac = skb->data - (u8*)skb_mac_header(skb);
        struct tpacket_auxdata aux = {
            .status = TP_STATUS_USER | (skb->ip_summed == CHECKSUM_PARTIAL ? TP_STATUS_CSUMNOTREADY :
                                        skb->ip_summed == CHECKSUM_UNNECESSARY ? TP_STATUS_CSUM_VALID : 0),
            .len = cb->length, .snaplen = skb->len, .net = skb->network_header - skb->mac_header - mac,
        };

        put_cmsg(msg, SOL_PACKET, PACKET_AUXDATA, &aux, sizeof(aux));
    }

    ssize_t result = msg->flags & MSG_TRUNC ? skb->len : size;

    skb_free_datagram(sk, skb);

    return result;
}

static int packet_setsockopt(struct socket* sock, int level, int name, const void* value, socklen_t len) {
    struct packet_sock* po = pkt_sk(sock->sk);
    int number = 0;

    if (level == SOL_SOCKET) return sock_common_setsockopt(sock->sk, name, value, len);
    if (level != SOL_PACKET) return -ENOPROTOOPT;

    if (name == PACKET_ADD_MEMBERSHIP || name == PACKET_DROP_MEMBERSHIP) {
        struct packet_mreq mreq = { 0 };

        if (len < sizeof(mreq) - sizeof(mreq.address)) return -EINVAL;

        memcpy(&mreq, value, len < sizeof(mreq) ? len : sizeof(mreq));

        return membership(po, &mreq, name == PACKET_ADD_MEMBERSHIP);
    }

    if (name != PACKET_AUXDATA && name != PACKET_IGNORE_OUTGOING) return -ENOPROTOOPT;
    if (len < sizeof(number)) return -EINVAL;

    memcpy(&number, value, sizeof(number));

    if (name == PACKET_AUXDATA)
        po->auxdata = number;
    else
        po->ignore_outgoing = number;

    return 0;
}

static int packet_getsockopt(struct socket* sock, int level, int name, void* value, socklen_t* len) {
    struct packet_sock* po = pkt_sk(sock->sk);
    int number;

    if (level == SOL_SOCKET) return sock_common_getsockopt(sock->sk, name, value, len);
    if (level != SOL_PACKET) return -ENOPROTOOPT;

    if (name == PACKET_STATISTICS) {
        u32 drops = __atomic_exchange_n(&po->sk.drops, 0, __ATOMIC_RELAXED);
        u32 stats[2] = { __atomic_exchange_n(&po->packets, 0, __ATOMIC_RELAXED), drops };

        return sock_put_option(value, len, stats, sizeof(stats));
    }

    if (name == PACKET_AUXDATA)
        number = po->auxdata;
    else if (name == PACKET_IGNORE_OUTGOING)
        number = po->ignore_outgoing;
    else
        return -ENOPROTOOPT;

    return sock_put_option(value, len, &number, sizeof(number));
}

static int packet_getname(struct socket* sock, struct sockaddr* addr, socklen_t* len, bool peer) {
    struct packet_sock* po = pkt_sk(sock->sk);
    struct sockaddr_ll sll = { .sll_family = AF_PACKET, .sll_protocol = po->protocol, .sll_ifindex = po->ifindex };
    struct net_device* dev = dev_get_by_index(po->sk.net, po->ifindex);

    if (dev && !peer) {
        sll.sll_hatype = dev->type;
        sll.sll_halen = dev->addr_len;
        memcpy(sll.sll_addr, dev->dev_addr, dev->addr_len < 8 ? dev->addr_len : 8);
    }

    dev_put(dev);

    if (peer) return -EOPNOTSUPP;

    memcpy(addr, &sll, sizeof(sll));
    *len = SLL_MIN + sll.sll_halen;

    return 0;
}

static short packet_poll(struct socket* sock, struct file* file, poll_table_t* table) {
    struct sock* sk = sock->sk;

    poll_wait(file, &sk->wait, table);

    return datagram_poll(sk);
}

static int packet_ioctl(struct socket* sock, u64 cmd, void* arg) {
    return sock_net_ioctl(sock->sk, cmd, arg);
}

static void packet_options_changed(struct socket* sock, int name) {
    sock_sync_options(sock->sk, sock, name);
}

static const struct proto packet_prot = {
    .name = "PACKET", .obj_size = sizeof(struct packet_sock), .ioctl = datagram_ioctl,
};

static const struct proto_ops packet_ops = {
    .release = packet_release,
    .bind = packet_bind,
    .sendmsg = packet_sendmsg,
    .recvmsg = packet_recvmsg,
    .getsockopt = packet_getsockopt,
    .setsockopt = packet_setsockopt,
    .getname = packet_getname,
    .poll = packet_poll,
    .ioctl = packet_ioctl,
    .options_changed = packet_options_changed,
};

static int packet_create(struct socket* sock, int protocol) {
    if (!net_capable(sock->net, CAP_NET_RAW)) return -EPERM;
    if (sock->type != SOCK_RAW && sock->type != SOCK_DGRAM) return -ESOCKTNOSUPPORT;

    struct sock* sk = sk_alloc(sock->net, sock, &packet_prot, sizeof(struct packet_sock));

    if (!sk) return -ENOBUFS;

    struct packet_sock* po = pkt_sk(sk);

    sock->ops = &packet_ops;
    mutex_init(&po->lock);
    INIT_LIST_HEAD(&po->hook.list);
    mutex_lock(&packet_lock);
    list_add_tail(&po->node, &packet_socks);
    mutex_unlock(&packet_lock);

    mutex_lock(&po->lock);
    hook(po, 0, (be16_t)protocol);
    mutex_unlock(&po->lock);

    return 0;
}

// The sockets of an interface hear when it goes away
static void packet_event(struct net_device* dev, enum netdev_event event) {
    struct packet_sock* po;

    if (event != NETDEV_DOWN && event != NETDEV_UNREGISTER) return;

    mutex_lock(&packet_lock);

    list_for_each_entry(po, &packet_socks, node) {
        if (po->ifindex != dev->ifindex) continue;

        sk_error_report(&po->sk, ENETDOWN);

        if (event == NETDEV_UNREGISTER) {
            mutex_lock(&po->lock);
            unhook(po);
            po->ifindex = -1;
            mutex_unlock(&po->lock);
        }
    }

    mutex_unlock(&packet_lock);
}

void packet_seq_show(struct seq_file* m) {
    struct packet_sock* po;

    seq_puts(m, "sk               RefCnt Type Proto  Iface R Rmem   User   Inode\n");
    mutex_lock(&packet_lock);

    list_for_each_entry(po, &packet_socks, node) {
        if (po->sk.net != current_net()) continue;

        seq_printf(m, "%016llx %-6d %-4d %04x   %-5d %1d %-6u %-6u %-6llu\n", 0ULL, po->sk.refs, po->sk.type,
                   ntohs(po->protocol), po->ifindex, po->running, po->sk.rmem_alloc, po->sk.uid, po->sk.ino);
    }

    mutex_unlock(&packet_lock);
}

static struct notifier_block packet_notifier = { .call = packet_event };
static struct net_proto_family packet_family = { .family = AF_PACKET, .create = packet_create };

static int packet_init(void) {
    register_netdevice_notifier(&packet_notifier);

    return sock_register(&packet_family);
}

fs_initcall(packet_init);

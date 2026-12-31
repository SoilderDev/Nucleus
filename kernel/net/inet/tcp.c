#include <nucleus/init.h>
#include <nucleus/random.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/net/sock_diag.h>
#include <nucleus/proc/sched.h>
#include "tcp.h"

// TCP [RFC 9293]: what programs do with it, and the life of connections.
//
// The lock of a socket protects everything in it. A listening socket is locked before its
// children, and its accept_lock, which protects the two lists of children, after all others.
// These hold a reference to a socket: its file (or the list of the listening socket, before
// accept()), the table of connections, and each running timer.

#define TCP_NODELAY       1
#define TCP_MAXSEG        2
#define TCP_CORK          3
#define TCP_KEEPIDLE      4
#define TCP_KEEPINTVL     5
#define TCP_KEEPCNT       6
#define TCP_SYNCNT        7
#define TCP_LINGER2       8
#define TCP_DEFER_ACCEPT  9
#define TCP_WINDOW_CLAMP  10
#define TCP_INFO          11
#define TCP_QUICKACK      12
#define TCP_CONGESTION    13
#define TCP_USER_TIMEOUT  18
#define TCP_NOTSENT_LOWAT 25

struct inet_hashinfo tcp_table;

extern const struct net_protocol tcp_protocol;

// Life ------------------------------------------------------------------------------------------

void tcp_init_sock_state(struct sock* sk) {
    struct tcp_sock* tp = tcp_sk(sk);

    tp->iss = tp->snd_una = tp->snd_nxt = tp->write_seq = tp->snd_sml = (u32)get_random_u64();
    tp->rcv_nxt = tp->copied_seq = tp->rcv_wup = tp->rcv_wnd = 0;
    tp->snd_wnd = tp->max_window = 0;
    tp->packets_out = tp->sacked_out = tp->lost_out = tp->retrans_out = 0;
    tp->cwnd = TCP_INIT_CWND;
    tp->ssthresh = 0x7FFFFFFF;
    tp->max_out = tp->cwnd_cnt = tp->dupacks = 0;
    tp->ca_state = TCP_CA_OPEN;
    tp->cubic_epoch = tp->cubic_wmax = 0;
    tp->srtt_us = tp->rttvar_us = 0;
    tp->rto = TCP_RTO_INIT;
    tp->backoff = tp->retransmits = tp->probes_out = 0;
    tp->retrans_start = 0;
    tp->mss_clamp = 65535;
    tp->mss = tp->rcv_mss = TCP_MSS_DEFAULT;
    tp->tstamp_ok = net_sysctls.tcp_timestamps;
    tp->sack_ok = net_sysctls.tcp_sack;
    tp->wscale_ok = net_sysctls.tcp_window_scaling;
    tp->snd_wscale = tp->rcv_wscale = 0;
    tp->ts_recent = 0;
    tp->ack_now = tp->ack_pending = tp->fin_received = tp->dead = false;
    tp->last_sack = (struct tcp_sack_block) { 0 };

    // Enough for the largest buffer that this one can get
    u32 largest = sk->rcvbuf_locked ? sk->rcvbuf : TCP_RMEM_MAX;

    while (tp->wscale_ok && tp->rcv_wscale < TCP_WSCALE_MAX && largest / 2 > 65535U << tp->rcv_wscale)
        tp->rcv_wscale++;
}

static void init_fields(struct sock* sk) {
    struct tcp_sock* tp = tcp_sk(sk);

    skb_queue_head_init(&tp->write_queue);
    skb_queue_head_init(&tp->rtx_queue);
    skb_queue_head_init(&tp->ooo_queue);
    INIT_LIST_HEAD(&tp->accept_queue);
    INIT_LIST_HEAD(&tp->syn_queue);
    INIT_LIST_HEAD(&tp->accept_node);
    tcp_timers_init(sk);
}

static void tcp_destruct(struct sock* sk);

static int tcp_init_sock(struct sock* sk) {
    init_fields(sk);
    sk->destruct = tcp_destruct;
    sk->rcvbuf = sk->socket->rcvbuf = TCP_RMEM_DEF;
    sk->sndbuf = sk->socket->sndbuf = TCP_WMEM_DEF;
    tcp_init_sock_state(sk);

    return 0;
}

static void purge_send(struct sock* sk) {
    struct tcp_sock* tp = tcp_sk(sk);

    __skb_queue_purge(&tp->write_queue);
    __skb_queue_purge(&tp->rtx_queue);
    tp->wmem_queued = 0;
    tp->packets_out = tp->sacked_out = tp->lost_out = tp->retrans_out = 0;
}

static void unhash(struct sock* sk) {
    if (list_empty(&inet_sk(sk)->hash_node)) return;

    inet_unhash_conn(&tcp_table, sk);
    sock_put(sk);                   // not the last one: the caller has another
}

void tcp_done(struct sock* sk) {
    struct tcp_sock* tp = tcp_sk(sk);

    if (tp->dead) return;

    tp->dead = true;
    sk->state = TCP_CLOSE;
    sk->shutdown = SHUTDOWN_MASK;
    tcp_stop_timers(sk);
    purge_send(sk);
    __skb_queue_purge(&tp->ooo_queue);
    unhash(sk);

    if (!sk->socket || !inet_sk(sk)->port_locked)
        inet_put_port(&tcp_table, sk);

    wake_up_poll(&sk->wait, POLLIN | POLLOUT | POLLERR | POLLHUP | POLLRDHUP);

    // Nobody has heard of it yet. One that waits for accept() stays there, with its error.
    if (tp->queued == TCP_IN_SYN)
        tcp_drop_child(sk);
}

void tcp_reset(struct sock* sk, int error) {
    __atomic_store_n(&sk->err, error, __ATOMIC_RELEASE);
    tcp_done(sk);
}

void tcp_enter_time_wait(struct sock* sk) {
    struct tcp_sock* tp = tcp_sk(sk);

    sk->state = TCP_TIME_WAIT;
    tcp_stop_timers(sk);
    purge_send(sk);
    __skb_queue_purge(&tp->ooo_queue);
    tcp_set_timer(sk, &tp->ka_timer, TCP_TIMEWAIT);
    wake_up_poll(&sk->wait, POLLIN | POLLOUT | POLLHUP);
}

void tcp_write_space(struct sock* sk) {
    if (tcp_sk(sk)->wmem_queued < sk->sndbuf / 3 * 2)
        wake_up_poll(&sk->wait, POLLOUT | POLLWRNORM);
}

static void tcp_destruct(struct sock* sk) {
    struct tcp_sock* tp = tcp_sk(sk);

    purge_send(sk);
    __skb_queue_purge(&tp->ooo_queue);
    inet_sock_destruct(sk);
}

// Children of listening sockets ------------------------------------------------------------------

struct sock* tcp_create_child(struct sock* sk, const struct tcp_in* in) {
    struct tcp_sock* tp = tcp_sk(sk);
    struct tcp_sock* oldest = NULL;
    u32 limit = net_sysctls.tcp_max_syn_backlog;

    lock_acquire(&tp->accept_lock);

    bool full = tp->accept_len > tp->backlog;

    // Too many that never answer: the oldest one makes room
    if (tp->syn_len >= limit && !list_empty(&tp->syn_queue)) {
        oldest = list_entry(tp->syn_queue.next, struct tcp_sock, accept_node);
        sock_hold(&oldest->inet.sk);
    }

    lock_release(&tp->accept_lock);

    if (oldest) {
        lock_sock(&oldest->inet.sk);

        if (oldest->inet.sk.state == TCP_SYN_RECV)
            tcp_done(&oldest->inet.sk);

        release_sock(&oldest->inet.sk);
        sock_put(&oldest->inet.sk);
    }

    if (full) return NULL;

    struct sock* child = sk_alloc(sk->net, NULL, sk->prot, sizeof(struct tcp_sock));

    if (!child) return NULL;

    struct tcp_sock* ctp = tcp_sk(child);
    struct inet_sock* inet = inet_sk(child);

    child->family = sk->family;
    child->type = sk->type;
    child->protocol = sk->protocol;
    child->uid = sk->uid;
    child->rcvbuf = sk->rcvbuf;
    child->sndbuf = sk->sndbuf;
    child->rcvbuf_locked = sk->rcvbuf_locked;
    child->sndbuf_locked = sk->sndbuf_locked;
    child->options = sk->options;
    child->priority = sk->priority;
    child->mark = sk->mark;
    child->destruct = tcp_destruct;
    child->bound_dev_if = sk->bound_dev_if ? sk->bound_dev_if : ipv6_addr_is_linklocal(&in->saddr) ? in->iif : 0;
    INIT_LIST_HEAD(&inet->bind_node);
    INIT_LIST_HEAD(&inet->hash_node);
    inet->rcv_saddr = inet->saddr = in->daddr;
    inet->daddr = in->saddr;
    inet->dport = in->sport;
    inet->sport = in->dport;
    inet->addr_locked = true;
    inet->v6only = inet_sk(sk)->v6only;
    inet->tos = inet_sk(sk)->tos;
    inet->tclass = inet_sk(sk)->tclass;
    inet->uc_ttl = inet_sk(sk)->uc_ttl;
    inet->hop_limit = inet_sk(sk)->hop_limit;
    inet->mc_ttl = inet->mc_hops = 1;
    inet->mc_loop = inet->mc_all = true;
    inet->pmtudisc = inet_sk(sk)->pmtudisc;
    inet->raw_checksum = -1;
    init_fields(child);
    tcp_init_sock_state(child);
    ctp->user_mss = tp->user_mss;
    ctp->nodelay = tp->nodelay;
    ctp->keep_idle = tp->keep_idle;
    ctp->keep_intvl = tp->keep_intvl;
    ctp->keep_cnt = tp->keep_cnt;
    ctp->user_timeout = tp->user_timeout;
    ctp->linger2 = tp->linger2;
    child->state = TCP_SYN_RECV;
    lock_sock(child);
    sock_hold(child);               // for the caller

    if (inet_hash_conn(&tcp_table, child)) {
        ctp->dead = true;
        child->state = TCP_CLOSE;
        release_sock(child);
        sock_put(child);
        sock_put(child);
        return NULL;
    }

    sock_hold(child);               // for the table
    inet_inherit_port(&tcp_table, sk, child);
    ctp->parent = sock_hold(sk);
    ctp->queued = TCP_IN_SYN;
    lock_acquire(&tp->accept_lock);
    list_add_tail(&ctp->accept_node, &tp->syn_queue);
    tp->syn_len++;
    lock_release(&tp->accept_lock);
    SNMP_INC(TCP_PASSIVEOPENS);

    return child;
}

bool tcp_child_ready(struct sock* child) {
    struct tcp_sock* ctp = tcp_sk(child);
    struct tcp_sock* tp = tcp_sk(ctp->parent);

    lock_acquire(&tp->accept_lock);

    bool ok = tp->listening && tp->accept_len <= tp->backlog;

    if (ok) {
        list_del(&ctp->accept_node);
        tp->syn_len--;
        list_add_tail(&ctp->accept_node, &tp->accept_queue);
        tp->accept_len++;
        ctp->queued = TCP_IN_ACCEPT;
    }

    lock_release(&tp->accept_lock);

    if (ok)
        sk_data_ready(ctp->parent);

    return ok;
}

void tcp_drop_child(struct sock* child) {
    struct tcp_sock* ctp = tcp_sk(child);
    struct sock* parent = ctp->parent;

    if (!parent) return;

    lock_acquire(&tcp_sk(parent)->accept_lock);

    if (ctp->queued == TCP_IN_SYN)
        tcp_sk(parent)->syn_len--;
    else
        tcp_sk(parent)->accept_len--;

    list_del(&ctp->accept_node);
    ctp->queued = 0;
    lock_release(&tcp_sk(parent)->accept_lock);
    ctp->parent = NULL;
    sock_put(parent);
    sock_put(child);
}

// With the lock of the listening socket
static void stop_listening(struct sock* sk) {
    struct tcp_sock* tp = tcp_sk(sk);

    sk->state = TCP_CLOSE;

    for (;;) {
        struct sock* child = NULL;

        lock_acquire(&tp->accept_lock);
        tp->listening = false;

        struct list_head* queue = list_empty(&tp->accept_queue) ? &tp->syn_queue : &tp->accept_queue;

        if (!list_empty(queue))
            child = sock_hold(&list_entry(queue->next, struct tcp_sock, accept_node)->inet.sk);

        lock_release(&tp->accept_lock);

        if (!child) return;

        lock_sock(child);

        if (tcp_sk(child)->queued == TCP_IN_ACCEPT) {
            if (child->state != TCP_CLOSE)
                tcp_send_reset(child);

            tcp_drop_child(child);
        }

        tcp_done(child);
        release_sock(child);
        sock_put(child);
    }
}

// Calls --------------------------------------------------------------------------------------------

static int tcp_get_port(struct sock* sk, u16 port) {
    return inet_get_port(&tcp_table, sk, port);
}

static int tcp_listen(struct sock* sk, int backlog) {
    struct tcp_sock* tp = tcp_sk(sk);
    int error = 0;

    lock_sock(sk);

    if (sk->state == TCP_CLOSE && !tp->connecting) {
        error = inet_autobind(sk);

        if (!error) {
            tp->listening = true;
            tp->backlog = backlog;
            sk->shutdown = 0;
            sk->state = TCP_LISTEN;
            // Two sockets with SO_REUSEADDR may have the same port, but only one can listen
            struct inet_sock* inet = inet_sk(sk);
            u16 port = inet->num;
            bool locked = inet->port_locked;

            inet_put_port(&tcp_table, sk);
            error = inet_get_port(&tcp_table, sk, port);
            inet->port_locked = locked;

            if (error) {
                sk->state = TCP_CLOSE;
                tp->listening = false;
            }
        }
    } else if (sk->state == TCP_LISTEN) {
        tp->backlog = backlog;
    } else {
        error = -EINVAL;
    }

    release_sock(sk);

    return error;
}

static int tcp_accept(struct sock* sk, struct socket* sock, int flags) {
    struct tcp_sock* tp = tcp_sk(sk);
    u64 timeout = sk->socket->rcvtimeo;
    u64 deadline = sock_deadline(timeout);
    struct sock* child = NULL;

    while (!child) {
        lock_sock(sk);

        if (sk->state != TCP_LISTEN) {
            release_sock(sk);
            return -EINVAL;
        }

        lock_acquire(&tp->accept_lock);

        if (!list_empty(&tp->accept_queue)) {
            struct tcp_sock* ctp = list_entry(tp->accept_queue.next, struct tcp_sock, accept_node);

            // The reference of the list goes to the new file
            list_del(&ctp->accept_node);
            tp->accept_len--;
            child = &ctp->inet.sk;
        }

        lock_release(&tp->accept_lock);
        release_sock(sk);

        if (child) break;
        if (flags & O_NONBLOCK) return -EAGAIN;

        int result = wait_event_interruptible_deadline(sk->wait, __atomic_load_n(&tp->accept_len, __ATOMIC_ACQUIRE) ||
                                                       sk->state != TCP_LISTEN, deadline);

        if (result) return sock_wait_error(result, timeout);
    }

    lock_sock(child);
    tcp_sk(child)->parent = NULL;
    tcp_sk(child)->queued = 0;
    child->socket = sock;
    sock->sk = child;
    sock->flags = sk->socket->flags;
    sock->sndbuf = child->sndbuf;
    sock->rcvbuf = child->rcvbuf;
    sock->rcvlowat = sk->socket->rcvlowat;
    sock->priority = sk->socket->priority;
    memcpy(sock->linger, sk->socket->linger, sizeof(sock->linger));
    sock_sync_options(child, sock, 0);
    release_sock(child);
    sock_put(sk);

    return 0;
}

static bool is_connecting(const struct sock* sk) {
    return TCPF(__atomic_load_n(&sk->state, __ATOMIC_ACQUIRE)) & (TCPF(TCP_SYN_SENT) | TCPF(TCP_SYN_RECV));
}

// Waits for the answer. With the socket locked, which it is again afterwards.
static int wait_connected(struct sock* sk, bool nonblock) {
    u64 timeout = sk->socket->sndtimeo;
    u64 deadline = sock_deadline(timeout);

    while (is_connecting(sk)) {
        if (nonblock) return -EINPROGRESS;

        release_sock(sk);

        int result = wait_event_interruptible_deadline(sk->wait, !is_connecting(sk), deadline);

        lock_sock(sk);

        if (result == -ETIME) return -EINPROGRESS;
        if (result) return sock_wait_error(result, timeout);
    }

    return 0;
}

static int start_connection(struct sock* sk, const struct in6_addr* address, be16_t port, int oif) {
    struct inet_sock* inet = inet_sk(sk);
    struct tcp_sock* tp = tcp_sk(sk);
    struct dst_entry* dst;
    struct flowi fl;

    if (!inet_addr_any(&inet->saddr) && ipv6_addr_v4mapped(&inet->saddr) != ipv6_addr_v4mapped(address)) return -EINVAL;
    if (!ipv6_addr_v4mapped(address) && ipv6_addr_is_linklocal(address) && !oif && !sk->bound_dev_if) return -EINVAL;

    if (oif)
        sk->bound_dev_if = oif;

    inet->daddr = *address;
    inet->dport = port;
    inet_sk_flow(sk, &fl);

    int error = route_output(&fl, &dst);

    if (error) return error;

    if (dst->type == RTN_MULTICAST || dst->type == RTN_BROADCAST) {
        dst_release(dst);
        return -ENETUNREACH;
    }

    dst_release(inet->dst);
    inet->dst = dst;
    inet->daddr = fl.daddr;
    error = inet_autobind(sk);

    if (error) return error == -EADDRINUSE ? -EADDRNOTAVAIL : error;

    if (inet_addr_any(&inet->saddr))
        inet->saddr = fl.saddr;
    if (inet_addr_any(&inet->rcv_saddr))
        inet->rcv_saddr = fl.saddr;

    tcp_init_sock_state(sk);
    sk->shutdown = 0;
    sk->err = 0;
    sk->state = TCP_SYN_SENT;
    error = inet_hash_conn(&tcp_table, sk);

    if (error) {
        sk->state = TCP_CLOSE;
        return error;
    }

    sock_hold(sk);
    tcp_current_mss(sk);
    SNMP_INC(TCP_ACTIVEOPENS);
    tcp_queue_control(sk, TCPHDR_SYN);

    return 0;
}

static int tcp_connect(struct sock* sk, const struct in6_addr* address, be16_t port, int oif, int flags) {
    struct tcp_sock* tp = tcp_sk(sk);
    struct inet_sock* inet = inet_sk(sk);
    int error;

    lock_sock(sk);

    if (!tp->connecting) {
        if (sk->state != TCP_CLOSE) {
            release_sock(sk);
            return -EISCONN;
        }

        error = start_connection(sk, address, port, oif);

        if (error) {
            inet->daddr = sk_is_v6(sk) ? in6addr_any : v4_to_in6(0);
            inet->dport = 0;

            if (!inet->addr_locked)
                inet->saddr = inet->rcv_saddr = inet->daddr;

            release_sock(sk);
            return error;
        }

        tp->connecting = true;
    } else if ((flags & O_NONBLOCK) && is_connecting(sk)) {
        release_sock(sk);
        return -EALREADY;
    }

    error = wait_connected(sk, flags & O_NONBLOCK);

    if (!error) {
        tp->connecting = false;

        // It could be over again already
        if (sk->state == TCP_CLOSE) {
            error = sock_error(sk);
            error = error ? error : -ECONNABORTED;
        }
    }

    release_sock(sk);

    return error;
}

static int tcp_disconnect(struct sock* sk) {
    struct tcp_sock* tp = tcp_sk(sk);
    struct inet_sock* inet = inet_sk(sk);

    if (sk->state == TCP_LISTEN)
        stop_listening(sk);
    else if (TCPF(sk->state) & (TCPF(TCP_ESTABLISHED) | TCPF(TCP_CLOSE_WAIT) | TCPF(TCP_FIN_WAIT1) |
                                TCPF(TCP_FIN_WAIT2) | TCPF(TCP_SYN_RECV)))
        tcp_send_reset(sk);

    tcp_done(sk);
    __skb_queue_purge(&sk->receive_queue);
    tp->connecting = false;
    sk->err = 0;
    inet->daddr = sk_is_v6(sk) ? in6addr_any : v4_to_in6(0);
    inet->dport = 0;

    if (!inet->addr_locked)
        inet->rcv_saddr = inet->saddr = inet->daddr;
    if (!inet->port_locked)
        inet->sport = 0;

    dst_release(inet->dst);
    inet->dst = NULL;
    tcp_init_sock_state(sk);
    sk->shutdown = 0;

    return 0;
}

static int tcp_shutdown(struct sock* sk, int how) {
    int error = 0;

    lock_sock(sk);

    switch (sk->state) {
    case TCP_CLOSE:
        error = -ENOTCONN;
        sk->shutdown |= how;
        break;
    case TCP_LISTEN:
        if (how & RCV_SHUTDOWN)
            stop_listening(sk);
        break;
    case TCP_SYN_SENT:
        tcp_disconnect(sk);
        break;
    default:
        sk->shutdown |= how;

        if (!(how & SEND_SHUTDOWN)) break;

        if (sk->state == TCP_ESTABLISHED || sk->state == TCP_SYN_RECV) {
            sk->state = TCP_FIN_WAIT1;
            tcp_send_fin(sk);
        } else if (sk->state == TCP_CLOSE_WAIT) {
            sk->state = TCP_LAST_ACK;
            tcp_send_fin(sk);
        }
        break;
    }

    release_sock(sk);
    wake_up_poll(&sk->wait, POLLIN | POLLOUT | POLLHUP | POLLRDHUP);

    return error;
}

static bool all_sent(const struct sock* sk) {
    return !(TCPF(__atomic_load_n(&sk->state, __ATOMIC_ACQUIRE)) &
             (TCPF(TCP_FIN_WAIT1) | TCPF(TCP_CLOSING) | TCPF(TCP_LAST_ACK)));
}

static void tcp_close(struct sock* sk) {
    struct tcp_sock* tp = tcp_sk(sk);
    bool linger = sk->linger[0] && sk->linger[1] > 0;

    lock_sock(sk);
    sk->shutdown = SHUTDOWN_MASK;

    // The program has not read everything: the other side should know that
    bool unread = !skb_queue_empty(&sk->receive_queue);

    __skb_queue_purge(&sk->receive_queue);

    switch (sk->state) {
    case TCP_LISTEN:
        stop_listening(sk);
        break;
    case TCP_SYN_SENT:
    case TCP_CLOSE:
        break;
    case TCP_TIME_WAIT:
    case TCP_CLOSING:
    case TCP_LAST_ACK:
    case TCP_FIN_WAIT1:
        if (unread && sk->state == TCP_FIN_WAIT1) {
            tcp_send_reset(sk);
            sk->state = TCP_CLOSE;
        }
        break;
    case TCP_FIN_WAIT2:
        if (unread || tp->linger2 < 0) {
            tcp_send_reset(sk);
            sk->state = TCP_CLOSE;
        } else {
            tcp_set_timer(sk, &tp->ka_timer, (u64)(tp->linger2 ? tp->linger2 : net_sysctls.tcp_fin_timeout) * TIMER_HZ);
        }
        break;
    default:
        if (unread || (sk->linger[0] && !sk->linger[1])) {
            tcp_send_reset(sk);
            sk->state = TCP_CLOSE;
        } else {
            sk->state = sk->state == TCP_CLOSE_WAIT ? TCP_LAST_ACK : TCP_FIN_WAIT1;
            tcp_send_fin(sk);
        }
        break;
    }

    if (linger && !all_sent(sk)) {
        release_sock(sk);
        wait_event_interruptible_deadline(sk->wait, all_sent(sk), timer_ticks() + (u64)sk->linger[1] * TIMER_HZ);
        lock_sock(sk);
    }

    sk->socket = NULL;

    if (sk->state == TCP_CLOSE || sk->state == TCP_SYN_SENT) {
        tcp_done(sk);
        inet_put_port(&tcp_table, sk);
    } else if (sk->state == TCP_FIN_WAIT2 && !tp->ka_timer.deadline) {
        tcp_set_timer(sk, &tp->ka_timer, (u64)net_sysctls.tcp_fin_timeout * TIMER_HZ);
    }

    release_sock(sk);
    sock_put(sk);
}

// Sending ---------------------------------------------------------------------------------------------

static bool can_send(const struct sock* sk) {
    return !(sk->shutdown & SEND_SHUTDOWN) && (TCPF(sk->state) & (TCPF(TCP_ESTABLISHED) | TCPF(TCP_CLOSE_WAIT)));
}

static struct sk_buff* add_segment(struct sock* sk, usize left, u32 mss) {
    struct tcp_sock* tp = tcp_sk(sk);
    // A bit more for small writes, as others often follow
    u32 size = left >= mss ? mss : left < 1800 ? (mss < 1800 ? mss : 1800) : left;
    struct sk_buff* skb = alloc_skb(MAX_HEADER + size);

    if (!skb) return NULL;

    skb_reserve(skb, MAX_HEADER);
    *TCP_SKB_CB(skb) = (struct tcp_skb_cb) { .seq = tp->write_seq, .end_seq = tp->write_seq, .flags = TCPHDR_ACK };
    __skb_queue_tail(&tp->write_queue, skb);
    tp->wmem_queued += skb->truesize;

    return skb;
}

static ssize_t tcp_sendmsg(struct sock* sk, struct socket_msg* msg) {
    struct tcp_sock* tp = tcp_sk(sk);
    bool nonblock = msg->flags & MSG_DONTWAIT;
    u64 timeout = sk->socket->sndtimeo;
    u64 deadline = sock_deadline(timeout);
    const u8* data = msg->data;
    usize done = 0;
    int error = 0;

    if (msg->flags & MSG_OOB) return -EOPNOTSUPP;

    lock_sock(sk);

    if (is_connecting(sk)) {
        error = wait_connected(sk, nonblock);

        if (error == -EINPROGRESS)
            error = -EAGAIN;
    }

    tp->hold = msg->flags & MSG_MORE;

    while (!error && done < msg->len) {
        if (sk->err || !can_send(sk)) {
            error = sock_error(sk);
            error = error ? error : -EPIPE;
            break;
        }

        struct sk_buff* skb = NULL;

        if (tcp_memory_free(sk)) {
            u32 mss = tcp_current_mss(sk);

            skb = skb_peek_tail(&tp->write_queue);

            if (!skb || skb->len >= mss || !skb_tailroom(skb) || (TCP_SKB_CB(skb)->flags & TCPHDR_FIN))
                skb = add_segment(sk, msg->len - done, mss);

            if (skb) {
                usize count = msg->len - done;

                if (count > skb_tailroom(skb))
                    count = skb_tailroom(skb);
                if (count > mss - skb->len)
                    count = mss - skb->len;

                skb_put_data(skb, data + done, count);
                TCP_SKB_CB(skb)->end_seq += count;
                tp->write_seq += count;
                done += count;

                // What is complete can go while the rest is copied
                if (skb->len >= mss)
                    tcp_push(sk, false);
                continue;
            }
        }

        tcp_push(sk, false);

        if (tcp_memory_free(sk) && !skb && skb_queue_empty(&tp->rtx_queue)) {
            error = -ENOBUFS;
            break;
        }

        if (nonblock) {
            error = -EAGAIN;
            break;
        }

        release_sock(sk);

        int result = wait_event_interruptible_deadline(sk->wait, tp->wmem_queued < sk->sndbuf / 3 * 2 || sk->err ||
                                                       !can_send(sk), deadline);

        lock_sock(sk);

        if (result)
            error = sock_wait_error(result, timeout);
    }

    if (!msg->len && !can_send(sk) && !error)
        error = sk->err ? sock_error(sk) : -EPIPE;

    if (done)
        tcp_push(sk, false);

    release_sock(sk);

    return done ? (ssize_t)done : error;
}

// Receiving ----------------------------------------------------------------------------------------------

// Gives a program that reads quickly a larger buffer: twice of what it has read in one
// round trip
static void adjust_space(struct sock* sk) {
    struct tcp_sock* tp = tcp_sk(sk);
    u64 now = timer_ticks();
    u64 rtt = (tp->srtt_us >> 3) / 1000 + 1;

    if (now - tp->space_time < rtt) return;

    u32 copied = tp->copied_seq - tp->space_seq;

    if (copied > tp->space) {
        u64 wanted = 4ULL * copied + 32 * 2048;

        tp->space = copied;

        if (!sk->rcvbuf_locked && wanted > sk->rcvbuf) {
            sk->rcvbuf = wanted < TCP_RMEM_MAX ? wanted : TCP_RMEM_MAX;

            if (sk->socket)
                sk->socket->rcvbuf = sk->rcvbuf;
        }
    }

    tp->space_seq = tp->copied_seq;
    tp->space_time = now;
}

static bool something_to_read(struct sock* sk, usize wanted) {
    struct tcp_sock* tp = tcp_sk(sk);

    return __atomic_load_n(&tp->rcv_nxt, __ATOMIC_ACQUIRE) - tp->copied_seq >= wanted || sk->err ||
           (sk->shutdown & RCV_SHUTDOWN) || sk->state == TCP_CLOSE;
}

// Copies what is there, from `seq` on. With the socket locked.
static usize copy_data(struct sock* sk, u32 seq, u8* out, usize size, bool peek) {
    struct sk_buff* skb;
    struct sk_buff* tmp;
    usize done = 0;

    skb_queue_walk_safe(&sk->receive_queue, skb, tmp) {
        u32 offset = seq - TCP_SKB_CB(skb)->seq;

        if (done == size) break;
        if (offset >= skb->len) continue;

        usize count = skb->len - offset < size - done ? skb->len - offset : size - done;

        memcpy(out + done, skb->data + offset, count);
        done += count;
        seq += count;

        if (!peek && offset + count == skb->len) {
            __skb_unlink(&sk->receive_queue, skb);
            kfree_skb(skb);
        }
    }

    return done;
}

static ssize_t tcp_recvmsg(struct sock* sk, struct socket_msg* msg) {
    struct tcp_sock* tp = tcp_sk(sk);
    bool peek = msg->flags & MSG_PEEK;
    u64 timeout = sk->socket->rcvtimeo;
    u64 deadline = sock_deadline(timeout);
    usize target = msg->flags & MSG_WAITALL ? msg->len : sk->rcvlowat < msg->len ? sk->rcvlowat : msg->len;
    usize done = 0;
    int error = 0;

    // There is no urgent data: it arrives with the rest
    if (msg->flags & MSG_OOB) return -EINVAL;

    msg->name_len = 0;
    lock_sock(sk);

    if (sk->state == TCP_LISTEN) {
        release_sock(sk);
        return -ENOTCONN;
    }

    while (done < msg->len) {
        usize count = copy_data(sk, tp->copied_seq + (peek ? done : 0), (u8*)msg->data + done, msg->len - done, peek);

        done += count;

        if (!peek && count) {
            tp->copied_seq += count;
            adjust_space(sk);
            tcp_read_more(sk);
        }

        if (done >= target && done) break;
        if (tp->fin_received && tp->copied_seq + (peek ? done : 0) + 1 == tp->rcv_nxt) break;

        if (sk->err) {
            if (!done)
                error = sock_error(sk);
            break;
        }

        if (sk->shutdown & RCV_SHUTDOWN) {
            // Never connected
            if (sk->state == TCP_CLOSE && !tp->irs && !tp->rcv_nxt && !done)
                error = -ENOTCONN;
            break;
        }

        if (sk->state == TCP_CLOSE) {
            error = -ENOTCONN;
            break;
        }

        if (msg->flags & MSG_DONTWAIT) {
            error = -EAGAIN;
            break;
        }

        usize wanted = target - (peek ? 0 : done);

        // More than fits in the buffer never comes at once
        if (wanted > sk->rcvbuf / 4)
            wanted = sk->rcvbuf / 4;

        release_sock(sk);

        int result = wait_event_interruptible_deadline(sk->wait, something_to_read(sk, wanted), deadline);

        lock_sock(sk);

        if (result) {
            error = sock_wait_error(result, timeout);
            break;
        }
    }

    release_sock(sk);

    return done ? (ssize_t)done : error;
}

static short tcp_poll(struct sock* sk) {
    struct tcp_sock* tp = tcp_sk(sk);
    short mask = 0;

    if (sk->state == TCP_LISTEN)
        return __atomic_load_n(&tp->accept_len, __ATOMIC_ACQUIRE) ? POLLIN | POLLRDNORM : 0;

    if (sk->shutdown == SHUTDOWN_MASK || sk->state == TCP_CLOSE)
        mask |= POLLHUP;
    if (sk->shutdown & RCV_SHUTDOWN)
        mask |= POLLIN | POLLRDNORM | POLLRDHUP;

    if (!is_connecting(sk)) {
        u32 available = tp->rcv_nxt - tp->copied_seq;

        if (available >= sk->rcvlowat && available)
            mask |= POLLIN | POLLRDNORM;

        if (sk->shutdown & SEND_SHUTDOWN || tp->wmem_queued < sk->sndbuf / 3 * 2)
            mask |= POLLOUT | POLLWRNORM;
    }

    if (sk->err)
        mask |= POLLERR;

    return mask;
}

static int tcp_ioctl(struct sock* sk, u64 cmd, int* value) {
    struct tcp_sock* tp = tcp_sk(sk);
    int error = 0;

    lock_sock(sk);

    switch (cmd) {
    case FIONREAD:
        if (sk->state == TCP_LISTEN)
            error = -EINVAL;
        else
            *value = tp->rcv_nxt - tp->copied_seq - (tp->fin_received && tp->rcv_nxt != tp->copied_seq);
        break;
    case SIOCOUTQ:
        if (sk->state == TCP_LISTEN)
            error = -EINVAL;
        else
            *value = is_connecting(sk) ? 0 : tp->write_seq - tp->snd_una;
        break;
    default:
        error = -ENOIOCTLCMD;
        break;
    }

    release_sock(sk);

    return error;
}

// Options ------------------------------------------------------------------------------------------------------

struct tcp_info {
    u8 state, ca_state, retransmits, probes, backoff, options;
    u8 snd_wscale : 4, rcv_wscale : 4;
    u8 flags;
    u32 rto, ato, snd_mss, rcv_mss;
    u32 unacked, sacked, lost, retrans, fackets;
    u32 last_data_sent, last_ack_sent, last_data_recv, last_ack_recv;
    u32 pmtu, rcv_ssthresh, rtt, rttvar, snd_ssthresh, snd_cwnd, advmss, reordering;
    u32 rcv_rtt, rcv_space, total_retrans;
    u64 pacing_rate, max_pacing_rate, bytes_acked, bytes_received;
    u32 segs_out, segs_in, notsent_bytes, min_rtt;
};

// The route can only be looked at with the lock of the socket
static void get_info(struct sock* sk, struct tcp_info* info, bool locked) {
    struct tcp_sock* tp = tcp_sk(sk);
    u32 idle = (timer_ticks() - tp->last_recv) * 1000 / TIMER_HZ;

    *info = (struct tcp_info) {
        .state = sk->state, .ca_state = tp->ca_state == TCP_CA_OPEN ? 0 : tp->ca_state == TCP_CA_RECOVERY ? 3 : 4,
        .retransmits = tp->retransmits, .probes = tp->probes_out, .backoff = tp->backoff,
        .options = tp->tstamp_ok | tp->sack_ok << 1 | tp->wscale_ok << 2, .snd_wscale = tp->snd_wscale,
        .rcv_wscale = tp->rcv_wscale, .rto = tp->rto * (1000000 / TIMER_HZ), .ato = TCP_DELACK * (1000000 / TIMER_HZ),
        .snd_mss = tp->mss, .rcv_mss = tp->rcv_mss, .unacked = tp->packets_out, .sacked = tp->sacked_out,
        .lost = tp->lost_out, .retrans = tp->retrans_out, .last_data_recv = idle, .last_ack_recv = idle,
        .pmtu = locked && tp->inet.dst ? dst_mtu(tp->inet.dst) : 0, .rtt = tp->srtt_us >> 3, .rttvar = tp->rttvar_us,
        .snd_ssthresh = tp->ssthresh, .snd_cwnd = tp->cwnd, .advmss = tp->mss_clamp, .reordering = TCP_DUPTHRESH,
        .rcv_space = tp->space, .total_retrans = tp->total_retrans, .pacing_rate = ~0ULL, .max_pacing_rate = ~0ULL,
        .bytes_acked = tp->bytes_sent, .bytes_received = tp->bytes_received,
        .notsent_bytes = tp->write_seq - tp->snd_nxt, .min_rtt = tp->srtt_us >> 3,
    };

    if (sk->state == TCP_LISTEN) {
        info->unacked = tp->accept_len;
        info->sacked = tp->backlog;
    }
}

static int tcp_setsockopt(struct sock* sk, int level, int name, const void* value, socklen_t len) {
    struct tcp_sock* tp = tcp_sk(sk);
    int number;
    int error = 0;

    if (level == SOL_SOCKET) {
        lock_sock(sk);

        if (name == SO_KEEPALIVE)
            tcp_start_keepalive(sk);

        release_sock(sk);
        return 0;
    }

    if (level != IPPROTO_TCP) return -ENOPROTOOPT;

    // There is only one
    if (name == TCP_CONGESTION) return len >= 5 && !strncmp(value, "cubic", len < 6 ? len : 6) ? 0 : -ENOENT;
    if (len < sizeof(number)) return -EINVAL;

    memcpy(&number, value, sizeof(number));
    lock_sock(sk);

    switch (name) {
    case TCP_NODELAY:
        tp->nodelay = number;

        if (number)
            tcp_push(sk, false);
        break;
    case TCP_CORK:
        tp->cork = number;

        if (!number) {
            tp->hold = false;
            tcp_push(sk, false);
        }
        break;
    case TCP_MAXSEG:
        if (number && (number < TCP_MSS_MIN || number > 32767))
            error = -EINVAL;
        else
            tp->user_mss = number;
        break;
    case TCP_KEEPIDLE:
        if (number < 1 || number > 32767) {
            error = -EINVAL;
        } else {
            tp->keep_idle = number;
            tcp_start_keepalive(sk);
        }
        break;
    case TCP_KEEPINTVL:
        if (number < 1 || number > 32767)
            error = -EINVAL;
        else
            tp->keep_intvl = number;
        break;
    case TCP_KEEPCNT:
        if (number < 1 || number > 127)
            error = -EINVAL;
        else
            tp->keep_cnt = number;
        break;
    case TCP_LINGER2:
        tp->linger2 = number < 0 ? -1 : number > 120 ? 120 : number;
        break;
    case TCP_USER_TIMEOUT:
        if (number < 0)
            error = -EINVAL;
        else
            tp->user_timeout = number;
        break;
    case TCP_QUICKACK:
        tp->quickacks = number ? TCP_QUICKACKS : 0;

        if (number && tp->ack_pending)
            tcp_send_ack(sk);
        break;
    case TCP_SYNCNT:
    case TCP_DEFER_ACCEPT:
    case TCP_WINDOW_CLAMP:
    case TCP_NOTSENT_LOWAT:
        // Hints, that are not needed for the right result
        break;
    default:
        error = -ENOPROTOOPT;
        break;
    }

    release_sock(sk);

    return error;
}

static int tcp_getsockopt(struct sock* sk, int level, int name, void* value, socklen_t* len) {
    struct tcp_sock* tp = tcp_sk(sk);
    struct tcp_info info;
    int number;

    if (level != IPPROTO_TCP) return -ENOPROTOOPT;

    switch (name) {
    case TCP_NODELAY:      number = tp->nodelay; break;
    case TCP_CORK:         number = tp->cork; break;
    case TCP_MAXSEG:       number = sk->state == TCP_CLOSE || sk->state == TCP_LISTEN ? (tp->user_mss ? tp->user_mss :
                                    TCP_MSS_DEFAULT) : tp->mss; break;
    case TCP_KEEPIDLE:     number = tp->keep_idle ? tp->keep_idle : (u32)net_sysctls.tcp_keepalive_time; break;
    case TCP_KEEPINTVL:    number = tp->keep_intvl ? tp->keep_intvl : (u32)net_sysctls.tcp_keepalive_intvl; break;
    case TCP_KEEPCNT:      number = tp->keep_cnt ? tp->keep_cnt : (u32)net_sysctls.tcp_keepalive_probes; break;
    case TCP_SYNCNT:       number = net_sysctls.tcp_syn_retries; break;
    case TCP_LINGER2:      number = tp->linger2 ? tp->linger2 : net_sysctls.tcp_fin_timeout; break;
    case TCP_USER_TIMEOUT: number = tp->user_timeout; break;
    case TCP_QUICKACK:     number = tp->quickacks > 0; break;
    case TCP_DEFER_ACCEPT:
    case TCP_WINDOW_CLAMP:
    case TCP_NOTSENT_LOWAT: number = 0; break;
    case TCP_CONGESTION: {
        char text[16] = "cubic";

        return sock_put_option(value, len, text, sizeof(text));
    }
    case TCP_INFO:
        lock_sock(sk);
        get_info(sk, &info, true);
        release_sock(sk);
        return sock_put_option(value, len, &info, sizeof(info));
    default:
        return -ENOPROTOOPT;
    }

    return sock_put_option(value, len, &number, sizeof(number));
}

static const struct proto tcp_prot = {
    .name = "TCP",
    .obj_size = sizeof(struct tcp_sock),
    .init = tcp_init_sock,
    .close = tcp_close,
    .get_port = tcp_get_port,
    .connect_to = tcp_connect,
    .disconnect = tcp_disconnect,
    .sendmsg = tcp_sendmsg,
    .recvmsg = tcp_recvmsg,
    .listen = tcp_listen,
    .accept = tcp_accept,
    .shutdown = tcp_shutdown,
    .poll = tcp_poll,
    .ioctl = tcp_ioctl,
    .setsockopt = tcp_setsockopt,
    .getsockopt = tcp_getsockopt,
};

// /proc/net/tcp -----------------------------------------------------------------------------------------------------

// For /proc and NETLINK_SOCK_DIAG: which timer runs, and when it ends
static u32 timer_kind(const struct sock* sk, const struct tcp_sock* tp, u32 unit, u32* expires) {
    u64 when = tp->rtx_timer.deadline ? tp->rtx_timer.deadline : tp->ka_timer.deadline;
    u64 now = timer_ticks();

    *expires = when > now ? (when - now) * unit / TIMER_HZ : 0;

    if (tp->rtx_timer.deadline) return tp->packets_out ? 1 : 4;
    if (sk->state == TCP_TIME_WAIT) return 3;

    return tp->ka_timer.deadline ? 2 : 0;
}

static void diag_fill(struct sock* sk, struct inet_diag_msg* msg) {
    struct tcp_sock* tp = tcp_sk(sk);
    bool listening = sk->state == TCP_LISTEN;

    msg->timer = timer_kind(sk, tp, 1000, &msg->expires);
    msg->retrans = msg->timer == 1 ? tp->retransmits : tp->probes_out;
    msg->rqueue = listening ? tp->accept_len : sk->state == TCP_TIME_WAIT ? 0 : tp->rcv_nxt - tp->copied_seq;
    msg->wqueue = listening ? tp->backlog : tp->write_seq - tp->snd_una;
}

static void diag_info(struct sock* sk, struct nl_buffer* buf, u16 type) {
    struct tcp_info info;

    get_info(sk, &info, false);
    nl_put(buf, type, &info, sizeof(info));
}

static struct inet_diag_handler tcp_diag = {
    .protocol = IPPROTO_TCP, .table = &tcp_table, .fill = diag_fill, .put_info = diag_info,
};

static void show_sockets(struct seq_file* m, bool v6, bool listening, u32* slot) {
    for (u32 i = 0; i < INET_HASH_SIZE; i++) {
        struct inet_sock* inet;

        spin_lock_bh(&tcp_table.bind[i].lock);

        list_for_each_entry(inet, &tcp_table.bind[i].list, bind_node) {
            struct sock* sk = &inet->sk;
            struct tcp_sock* tp = tcp_sk(sk);

            // Those with only a port are not shown
            if (sk->net != current_net() || sk_is_v6(sk) != v6 || sk->state == TCP_CLOSE) continue;
            if ((sk->state == TCP_LISTEN) != listening) continue;

            u32 expires, kind = timer_kind(sk, tp, 100, &expires);

            inet_seq_sock(m, sk, (*slot)++, listening ? 0 : tp->write_seq - tp->snd_una,
                          listening ? tp->accept_len : sk->state == TCP_TIME_WAIT ? 0 : tp->rcv_nxt - tp->copied_seq, kind,
                          expires, tp->retransmits, tp->probes_out);
            seq_printf(m, " %d %p %u %u %u %u %d\n", sk->refs, NULL, tp->rto / 10, 4, tp->quickacks, tp->cwnd,
                       tp->ssthresh == 0x7FFFFFFF ? -1 : (int)tp->ssthresh);
        }

        spin_unlock_bh(&tcp_table.bind[i].lock);
    }
}

static void show(struct seq_file* m, bool v6) {
    u32 slot = 0;

    if (v6)
        seq_puts(m, "  sl  local_address                         remote_address                        st tx_queue rx_queue "
                    "tr tm->when retrnsmt   uid  timeout inode\n");
    else
        seq_puts(m, "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode      "
                    "                                               \n");

    // The listening ones first, as on Linux
    show_sockets(m, v6, true, &slot);
    show_sockets(m, v6, false, &slot);
}

void tcp_seq_show(struct seq_file* m) {
    show(m, false);
}

void tcp6_seq_show(struct seq_file* m) {
    show(m, true);
}

void tcp_count(bool v6, u32* used, u32* waiting) {
    *used = *waiting = 0;

    for (u32 i = 0; i < INET_HASH_SIZE; i++) {
        struct inet_sock* inet;

        spin_lock_bh(&tcp_table.bind[i].lock);

        list_for_each_entry(inet, &tcp_table.bind[i].list, bind_node) {
            if (inet->sk.net != current_net() || sk_is_v6(&inet->sk) != v6) continue;

            if (inet->sk.state == TCP_TIME_WAIT)
                ++*waiting;
            else
                ++*used;
        }

        spin_unlock_bh(&tcp_table.bind[i].lock);
    }
}

static struct inet_protosw tcp_sw = { .type = SOCK_STREAM, .protocol = IPPROTO_TCP, .prot = &tcp_prot };

static int tcp_init(void) {
    inet_hashinfo_init(&tcp_table);
    inet_add_protocol(&tcp_protocol, IPPROTO_TCP);
    inet6_add_protocol(&tcp_protocol, IPPROTO_TCP);
    inet_register_protosw(&tcp_sw);
    inet_diag_register(&tcp_diag);

    return 0;
}

fs_initcall(tcp_init);

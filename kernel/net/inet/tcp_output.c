#include "tcp.h"

// The sending side of TCP

#define TCPOPT_NOP       1
#define TCPOPT_MSS       2
#define TCPOPT_WINDOW    3
#define TCPOPT_SACK_PERM 4
#define TCPOPT_SACK      5
#define TCPOPT_TIMESTAMP 8

#define TSTAMP_SIZE 12

static u32 max_u32(u32 a, u32 b) {
    return a > b ? a : b;
}

static u32 min_u32(u32 a, u32 b) {
    return a < b ? a : b;
}

static u32 ip_header(const struct sock* sk) {
    return inet_is_v4(inet_sk(sk)) ? sizeof(struct iphdr) : sizeof(struct ipv6hdr);
}

// How much data fits in one segment on the way that we use now
u32 tcp_current_mss(struct sock* sk) {
    struct tcp_sock* tp = tcp_sk(sk);
    struct dst_entry* dst;

    if (!inet_sk_route(sk, &dst)) {
        u32 mss = dst_mtu(dst) - ip_header(sk) - sizeof(struct tcphdr);

        mss = min_u32(min_u32(mss, tp->mss_clamp), TCP_MSS_MAX);

        if (tp->user_mss)
            mss = min_u32(mss, tp->user_mss);

        tp->mss = max_u32(mss, TCP_MSS_MIN) - (tp->tstamp_ok ? TSTAMP_SIZE : 0);
    }

    return tp->mss;
}

// The largest segment that we can receive
static u32 advertised_mss(struct sock* sk) {
    struct tcp_sock* tp = tcp_sk(sk);
    struct dst_entry* dst;
    u32 mss = TCP_MSS_DEFAULT;

    if (!inet_sk_route(sk, &dst))
        mss = dst->advmss ? dst->advmss : min_u32(dst->dev->mtu, 65535) - ip_header(sk) - sizeof(struct tcphdr);

    return tp->user_mss ? min_u32(mss, tp->user_mss) : mss;
}

// The window to offer: half of the free memory, as packets need more than their data
u32 tcp_select_window(struct sock* sk) {
    struct tcp_sock* tp = tcp_sk(sk);
    u32 used = __atomic_load_n(&sk->rmem_alloc, __ATOMIC_ACQUIRE);
    u32 space = used < sk->rcvbuf ? (sk->rcvbuf - used) / 2 : 0;
    u32 window = tcp_receive_window(tp);
    u32 mss = min_u32(max_u32(tp->rcv_mss, TCP_MSS_DEFAULT), sk->rcvbuf / 4);
    u32 scale = tp->wscale_ok ? tp->rcv_wscale : 0;

    // Not in small steps, which would lead to small segments
    if (space < mss)
        space = 0;

    space = min_u32(space, 65535U << scale) >> scale << scale;

    // What was offered once cannot be taken back
    if (space < window + (window ? mss : 0))
        space = (window + (1U << scale) - 1) >> scale << scale;

    return min_u32(space, 65535U << scale);
}

static u8* put_sacks(struct tcp_sock* tp, u8* p, u32 room) {
    struct tcp_sack_block blocks[4];
    u32 max = room >= 12 ? min_u32((room - 4) / 8, 4) : 0;
    u32 count = 0;
    struct sk_buff* skb;

    if (!max) return p;

    // The newest first, so that it arrives in several segments
    if (after(tp->last_sack.end, tp->rcv_nxt))
        blocks[count++] = tp->last_sack;

    struct tcp_sack_block run = { 0 };
    bool open = false;

    skb_queue_walk(&tp->ooo_queue, skb) {
        struct tcp_skb_cb* cb = TCP_SKB_CB(skb);

        if (open && cb->seq == run.end) {
            run.end = cb->end_seq;
            continue;
        }

        if (open && count < max && !(count && run.start == blocks[0].start))
            blocks[count++] = run;

        run = (struct tcp_sack_block) { cb->seq, cb->end_seq };
        open = true;
    }

    if (open && count < max && !(count && run.start == blocks[0].start))
        blocks[count++] = run;

    *p++ = TCPOPT_NOP;
    *p++ = TCPOPT_NOP;
    *p++ = TCPOPT_SACK;
    *p++ = 2 + count * 8;

    for (u32 i = 0; i < count; i++) {
        put_be32(blocks[i].start, p);
        put_be32(blocks[i].end, p + 4);
        p += 8;
    }

    return p;
}

static u32 build_options(struct sock* sk, u8* start, u8 flags, u32 length) {
    struct tcp_sock* tp = tcp_sk(sk);
    u8* p = start;

    if (flags & TCPHDR_SYN) {
        *p++ = TCPOPT_MSS;
        *p++ = 4;
        put_be16(advertised_mss(sk), p);
        p += 2;
    }

    if (tp->tstamp_ok) {
        if ((flags & TCPHDR_SYN) && tp->sack_ok) {
            *p++ = TCPOPT_SACK_PERM;
            *p++ = 2;
        } else {
            *p++ = TCPOPT_NOP;
            *p++ = TCPOPT_NOP;
        }

        *p++ = TCPOPT_TIMESTAMP;
        *p++ = 10;
        put_be32(timer_ticks(), p);
        put_be32(flags & TCPHDR_ACK ? tp->ts_recent : 0, p + 4);
        p += 8;
    } else if ((flags & TCPHDR_SYN) && tp->sack_ok) {
        *p++ = TCPOPT_NOP;
        *p++ = TCPOPT_NOP;
        *p++ = TCPOPT_SACK_PERM;
        *p++ = 2;
    }

    if ((flags & TCPHDR_SYN) && tp->wscale_ok) {
        *p++ = TCPOPT_NOP;
        *p++ = TCPOPT_WINDOW;
        *p++ = 3;
        *p++ = tp->rcv_wscale;
    }

    if (!(flags & TCPHDR_SYN) && tp->sack_ok && !skb_queue_empty(&tp->ooo_queue)) {
        // Only if there is room beside the data
        u32 room = 40 - (p - start);

        if (length)
            room = tp->mss > length ? min_u32(room, tp->mss - length) : 0;

        p = put_sacks(tp, p, room);
    }

    return p - start;
}

// Puts the header in front of a segment, and sends it. Takes the packet.
static int transmit(struct sock* sk, struct sk_buff* skb, u32 seq, u8 flags) {
    struct tcp_sock* tp = tcp_sk(sk);
    struct dst_entry* dst;
    u8 options[40];
    int error = inet_sk_route(sk, &dst);

    if (error) {
        kfree_skb(skb);
        return error;
    }

    u32 size = build_options(sk, options, flags, skb->len);
    u32 window = 0;

    if (!(flags & TCPHDR_RST)) {
        window = tcp_select_window(sk);
        tp->rcv_wnd = window;
        tp->rcv_wup = tp->rcv_nxt;
        window = flags & TCPHDR_SYN ? min_u32(window, 65535) : window >> tp->rcv_wscale;
    }

    memcpy(skb_push(skb, size), options, size);

    struct tcphdr* th = skb_push(skb, sizeof(*th));

    skb_reset_transport_header(skb);
    *th = (struct tcphdr) {
        .source = tp->inet.sport, .dest = tp->inet.dport, .seq = htonl(seq),
        .ack_seq = flags & TCPHDR_ACK ? htonl(tp->rcv_nxt) : 0, .doff = (sizeof(*th) + size) / 4, .flags = flags,
        .window = htons(window),
    };

    struct flowi fl;
    struct ip_options opt;

    inet_sk_flow(sk, &fl);
    inet_msg_options(sk, &fl, NULL, &opt);
    th->check = ~inet_csum_magic(&fl.saddr, &fl.daddr, skb->len, IPPROTO_TCP, 0);
    skb->ip_summed = CHECKSUM_PARTIAL;
    skb->csum_start = skb->transport_header;
    skb->csum_offset = __builtin_offsetof(struct tcphdr, check);
    skb->priority = sk->priority;

    // This one confirms everything
    if (flags & TCPHDR_ACK) {
        tp->ack_pending = tp->ack_now = false;
        tcp_stop_timer(sk, &tp->delack_timer);
    }

    SNMP_INC(TCP_OUTSEGS);
    dst_hold(dst);
    error = ip_xmit(NULL, skb, &fl, dst, &opt);
    dst_release(dst);

    return error;
}

// One of the segments in the queues, which stays there
static int transmit_queued(struct sock* sk, struct sk_buff* skb) {
    struct tcp_skb_cb* cb = TCP_SKB_CB(skb);
    // While the data is still in use somewhere, no other header can be put in front of it
    struct sk_buff* copy = skb_cloned(skb) ? skb_copy(skb, MAX_HEADER, 0) : skb_clone(skb);

    cb->sent = ktime_get_ns();

    if (!copy) return -ENOBUFS;

    return transmit(sk, copy, cb->seq, cb->flags);
}

static void send_empty(struct sock* sk, u32 seq, u8 flags) {
    struct sk_buff* skb = alloc_skb(MAX_HEADER);

    if (!skb) {
        // Then a little later
        if (flags == TCPHDR_ACK) {
            tcp_sk(sk)->ack_pending = true;
            tcp_set_timer(sk, &tcp_sk(sk)->delack_timer, TCP_DELACK);
        }
        return;
    }

    skb_reserve(skb, MAX_HEADER);
    transmit(sk, skb, seq, flags);
}

void tcp_send_ack(struct sock* sk) {
    if (sk->state != TCP_CLOSE)
        send_empty(sk, tcp_sk(sk)->snd_nxt, TCPHDR_ACK);
}

void tcp_send_reset(struct sock* sk) {
    SNMP_INC(TCP_OUTRSTS);
    send_empty(sk, tcp_sk(sk)->snd_nxt, TCPHDR_RST | TCPHDR_ACK);
}

// An old number makes the other side answer with its window
bool tcp_send_probe(struct sock* sk) {
    send_empty(sk, tcp_sk(sk)->snd_una - 1, TCPHDR_ACK);

    return true;
}

void tcp_reply_reset(struct sk_buff* skb, const struct tcp_in* in) {
    if (in->flags & TCPHDR_RST) return;
    if (skb->dst && skb->dst->type != RTN_LOCAL) return;

    struct sk_buff* reply = alloc_skb(MAX_HEADER);

    if (!reply) return;

    skb_reserve(reply, MAX_HEADER);

    struct tcphdr* th = skb_push(reply, sizeof(*th));
    bool ack = in->flags & TCPHDR_ACK;

    *th = (struct tcphdr) {
        .source = in->dport, .dest = in->sport, .seq = ack ? htonl(in->ack) : 0, .ack_seq = ack ? 0 : htonl(in->end_seq),
        .doff = sizeof(*th) / 4, .flags = ack ? TCPHDR_RST : TCPHDR_RST | TCPHDR_ACK,
    };
    th->check = inet_csum_magic(&in->daddr, &in->saddr, sizeof(*th), IPPROTO_TCP, csum_partial(th, sizeof(*th), 0));

    struct flowi fl = {
        .net = skb->dev->net,
        .saddr = in->daddr, .daddr = in->saddr, .proto = IPPROTO_TCP,
        .oif = ipv6_addr_is_linklocal(&in->saddr) ? in->iif : 0,
    };
    struct ip_options opt = { .ttl = -1, .tos = in->tos, .dont_fragment = true };
    struct dst_entry* dst;

    if (route_output(&fl, &dst)) {
        kfree_skb(reply);
        return;
    }

    SNMP_INC(TCP_OUTRSTS);
    SNMP_INC(TCP_OUTSEGS);
    ip_xmit(NULL, reply, &fl, dst, &opt);
    dst_release(dst);
}

// Queues ---------------------------------------------------------------------------------------

void tcp_unlink(struct sock* sk, struct sk_buff_head* queue, struct sk_buff* skb) {
    __skb_unlink(queue, skb);
    tcp_sk(sk)->wmem_queued -= skb->truesize;
}

// Cuts a segment in two, the first with `size` bytes of data
static int split(struct sock* sk, struct sk_buff_head* queue, struct sk_buff* skb, u32 size) {
    struct tcp_sock* tp = tcp_sk(sk);
    struct tcp_skb_cb* cb = TCP_SKB_CB(skb);
    u32 rest = skb->len - size;
    struct sk_buff* second = alloc_skb(MAX_HEADER + rest);

    if (!second) return -ENOMEM;

    skb_reserve(second, MAX_HEADER);
    skb_put_data(second, skb->data + size, rest);

    struct tcp_skb_cb* cb2 = TCP_SKB_CB(second);

    *cb2 = *cb;
    cb2->seq = cb->end_seq = cb->seq + size;
    cb->flags &= ~(TCPHDR_FIN | TCPHDR_PSH);

    // The memory behind the end stays, but is not touched: others may use the data
    skb->len = size;
    skb->tail = skb->data + size;
    __skb_queue_after(queue, skb, second);
    tp->wmem_queued += second->truesize;

    if (queue == &tp->rtx_queue) {
        tp->packets_out++;
        tp->sacked_out += !!(cb->sacked & TCPCB_SACKED);
        tp->lost_out += !!(cb->sacked & TCPCB_LOST);
        tp->retrans_out += !!(cb->sacked & TCPCB_RETRANS);
    }

    return 0;
}

// If the last segments of a row get lost, nothing behind them tells about it. So long before the
// timeout, the last one is sent again: its answer shows what is missing [RFC 8985].
void tcp_arm_rtx(struct sock* sk, bool restart) {
    struct tcp_sock* tp = tcp_sk(sk);
    u64 now = timer_ticks();

    if (restart || tp->rto_at <= now)
        tp->rto_at = now + tp->rto;

    u64 delay = tp->rto_at - now;
    bool connected = !(TCPF(sk->state) & (TCPF(TCP_SYN_SENT) | TCPF(TCP_SYN_RECV)));

    tp->timer_mode = TCP_TIMER_RTO;

    if (connected && tp->sack_ok && tp->ca_state == TCP_CA_OPEN && !tp->probing && !tp->sacked_out && tp->srtt_us) {
        // The answer to a single one may be held back for a while
        u64 probe = (tp->srtt_us >> 2) / 1000 + 2 + (tp->packets_out == 1 ? TCP_RTO_MIN : 0);

        if (probe < delay) {
            delay = probe;
            tp->timer_mode = TCP_TIMER_PROBE;
        }
    }

    tcp_set_timer(sk, &tp->rtx_timer, delay);
}

void tcp_send_tail(struct sock* sk) {
    struct tcp_sock* tp = tcp_sk(sk);
    u32 old = tp->snd_nxt;

    // Something new does the same
    tcp_push(sk, true);
    tp->probing = true;
    tp->probe_seq = tp->snd_nxt;
    tp->probe_stamp = 0;

    if (tp->snd_nxt == old) {
        tcp_retransmit(sk, skb_peek_tail(&tp->rtx_queue));
        tp->probe_stamp = timer_ticks();
    }

    tcp_arm_rtx(sk, true);
}

// From the first queue to the second
static void sent(struct sock* sk, struct sk_buff* skb) {
    struct tcp_sock* tp = tcp_sk(sk);

    __skb_unlink(&tp->write_queue, skb);
    __skb_queue_tail(&tp->rtx_queue, skb);
    tp->snd_nxt = TCP_SKB_CB(skb)->end_seq;

    // The timer was for the window until now
    if (!tp->packets_out++)
        tcp_stop_timer(sk, &tp->rtx_timer);

    if (tcp_in_flight(tp) > tp->max_out)
        tp->max_out = tcp_in_flight(tp);

    tp->bytes_sent += skb->len;

    if (!tp->rtx_timer.deadline)
        tcp_arm_rtx(sk, true);
}

// Whether to wait for more data, so that not every byte becomes a packet
static bool should_wait(struct tcp_sock* tp, const struct sk_buff* skb, u32 mss) {
    if (skb->len >= mss || (TCP_SKB_CB(skb)->flags & TCPHDR_FIN)) return false;
    if (tp->cork || tp->hold) return true;
    if (tp->nodelay || !tp->packets_out) return false;

    // Nagle's algorithm: only one small segment at a time
    return after(tp->snd_sml, tp->snd_una) && !after(tp->snd_sml, tp->snd_nxt);
}

void tcp_push(struct sock* sk, bool force) {
    struct tcp_sock* tp = tcp_sk(sk);
    struct sk_buff* skb;

    if (TCPF(sk->state) & (TCPF(TCP_SYN_SENT) | TCPF(TCP_SYN_RECV) | TCPF(TCP_CLOSE) | TCPF(TCP_LISTEN) |
                           TCPF(TCP_TIME_WAIT))) return;

    u32 mss = tcp_current_mss(sk);
    u32 old = tp->snd_nxt;

    while ((skb = skb_peek(&tp->write_queue))) {
        struct tcp_skb_cb* cb = TCP_SKB_CB(skb);
        u32 window = after(tcp_wnd_end(tp), cb->seq) ? tcp_wnd_end(tp) - cb->seq : 0;
        bool last = tp->write_queue.qlen == 1;

        if (tcp_in_flight(tp) >= tp->cwnd && !force) break;
        if (!window && (skb->len || tp->packets_out)) break;

        // A small part is not worth it, unless the window will never be larger
        if (skb->len > window && window < mss && window < tp->max_window / 2 && tp->packets_out && !force) break;
        if (skb->len <= window && last && !force && should_wait(tp, skb, mss)) break;

        u32 limit = min_u32(mss, window ? window : mss);

        if (skb->len > limit && split(sk, &tp->write_queue, skb, limit)) break;

        if (tp->write_queue.qlen == 1)
            cb->flags |= TCPHDR_PSH;
        if (skb->len < mss)
            tp->snd_sml = cb->end_seq;

        transmit_queued(sk, skb);
        sent(sk, skb);
        force = false;
    }

    if (tp->snd_nxt != old && tp->timer_mode != TCP_TIMER_REORDER)
        tcp_arm_rtx(sk, false);

    if (!tp->packets_out && !skb_queue_empty(&tp->write_queue) && !tp->rtx_timer.deadline)
        tcp_set_timer(sk, &tp->rtx_timer, tp->rto);
}

int tcp_queue_control(struct sock* sk, u8 flags) {
    struct tcp_sock* tp = tcp_sk(sk);
    struct sk_buff* skb = alloc_skb(MAX_HEADER);

    if (!skb) return -ENOBUFS;

    skb_reserve(skb, MAX_HEADER);
    *TCP_SKB_CB(skb) = (struct tcp_skb_cb) { .seq = tp->write_seq, .end_seq = tp->write_seq + 1, .flags = flags };
    tp->write_seq++;
    tp->wmem_queued += skb->truesize;
    __skb_queue_tail(&tp->write_queue, skb);

    int error = transmit_queued(sk, skb);

    // If it was lost already, the timer sends it again
    sent(sk, skb);

    return error;
}

void tcp_send_fin(struct sock* sk) {
    struct tcp_sock* tp = tcp_sk(sk);
    struct sk_buff* skb = skb_peek_tail(&tp->write_queue);

    // Together with the last data, or alone
    if (!skb) {
        while (!(skb = alloc_skb(MAX_HEADER))) {
            // Without memory, the other side at least learns that it is over
            tcp_send_reset(sk);
            return;
        }

        skb_reserve(skb, MAX_HEADER);
        *TCP_SKB_CB(skb) = (struct tcp_skb_cb) { .seq = tp->write_seq, .end_seq = tp->write_seq };
        tp->wmem_queued += skb->truesize;
        __skb_queue_tail(&tp->write_queue, skb);
    }

    TCP_SKB_CB(skb)->flags |= TCPHDR_FIN | TCPHDR_ACK;
    TCP_SKB_CB(skb)->end_seq++;
    tp->write_seq++;
    tp->cork = tp->hold = false;
    tcp_push(sk, false);
}

// Sending again -----------------------------------------------------------------------------------

int tcp_retransmit(struct sock* sk, struct sk_buff* skb) {
    struct tcp_sock* tp = tcp_sk(sk);
    struct tcp_skb_cb* cb = TCP_SKB_CB(skb);
    u32 mss = cb->flags & TCPHDR_SYN ? TCP_MSS_MAX : tcp_current_mss(sk);

    // The path could take larger ones when it was sent first
    if (skb->len > mss && split(sk, &tp->rtx_queue, skb, mss)) return -ENOMEM;

    int error = transmit_queued(sk, skb);

    if (!(cb->sacked & TCPCB_RETRANS))
        tp->retrans_out++;

    cb->sacked |= TCPCB_RETRANS;
    cb->retrans++;
    tp->total_retrans++;
    SNMP_INC(TCP_RETRANSSEGS);

    return error;
}

void tcp_retransmit_lost(struct sock* sk) {
    struct tcp_sock* tp = tcp_sk(sk);
    struct sk_buff* skb;
    u32 left = tp->lost_out;

    skb_queue_walk(&tp->rtx_queue, skb) {
        struct tcp_skb_cb* cb = TCP_SKB_CB(skb);

        if (!left || tcp_in_flight(tp) >= tp->cwnd) break;
        if (!(cb->sacked & TCPCB_LOST)) continue;

        left--;

        if (cb->sacked & TCPCB_RETRANS) continue;
        if (tcp_retransmit(sk, skb)) break;

        if (skb == skb_peek(&tp->rtx_queue))
            tcp_arm_rtx(sk, true);
    }
}

void tcp_read_more(struct sock* sk) {
    struct tcp_sock* tp = tcp_sk(sk);
    u32 window = tcp_receive_window(tp);

    if (!(TCPF(sk->state) & (TCPF(TCP_ESTABLISHED) | TCPF(TCP_FIN_WAIT1) | TCPF(TCP_FIN_WAIT2)))) return;

    // Only if it is worth a packet
    u32 new = tcp_select_window(sk);

    if (new && new >= 2 * window && new - window >= min_u32(2 * max_u32(tp->rcv_mss, TCP_MSS_DEFAULT), sk->rcvbuf / 4))
        tcp_send_ack(sk);
}

#include "tcp.h"

// The receiving side of TCP

#define TCPOPT_EOL       0
#define TCPOPT_NOP       1
#define TCPOPT_MSS       2
#define TCPOPT_WINDOW    3
#define TCPOPT_SACK_PERM 4
#define TCPOPT_SACK      5
#define TCPOPT_TIMESTAMP 8

static bool parse(struct sk_buff* skb, struct tcp_in* in) {
    const struct tcphdr* th = (const struct tcphdr*)skb->data;
    const struct inet_skb_parm* parm = IPCB(skb);

    if (skb->len < sizeof(*th) || th->doff < 5 || skb->len < th->doff * 4U || inet_checksum_bad(skb, IPPROTO_TCP))
        return false;

    *in = (struct tcp_in) {
        .saddr = parm->saddr, .daddr = parm->daddr, .sport = th->source, .dport = th->dest, .iif = parm->iif,
        .seq = ntohl(th->seq), .ack = ntohl(th->ack_seq), .window = ntohs(th->window), .flags = th->flags,
        .len = skb->len - th->doff * 4, .tos = parm->tos, .wscale = -1,
    };
    in->end_seq = in->seq + in->len + !!(in->flags & TCPHDR_SYN) + !!(in->flags & TCPHDR_FIN);

    const u8* p = (const u8*)(th + 1);
    const u8* end = (const u8*)th + th->doff * 4;

    while (p < end && *p != TCPOPT_EOL) {
        if (*p == TCPOPT_NOP) {
            p++;
            continue;
        }

        if (end - p < 2 || p[1] < 2 || p[1] > end - p) break;

        u8 length = p[1];

        if (*p == TCPOPT_MSS && length == 4 && (in->flags & TCPHDR_SYN)) {
            in->mss = get_be16(p + 2);
        } else if (*p == TCPOPT_WINDOW && length == 3 && (in->flags & TCPHDR_SYN)) {
            in->wscale = p[2] > TCP_WSCALE_MAX ? TCP_WSCALE_MAX : p[2];
        } else if (*p == TCPOPT_SACK_PERM && length == 2 && (in->flags & TCPHDR_SYN)) {
            in->sack_ok = true;
        } else if (*p == TCPOPT_TIMESTAMP && length == 10) {
            in->has_ts = true;
            in->tsval = get_be32(p + 2);
            in->tsecr = get_be32(p + 6);
        } else if (*p == TCPOPT_SACK && length >= 10 && !((length - 2) % 8)) {
            for (const u8* block = p + 2; block < p + length && in->nr_sacks < 4; block += 8)
                in->sacks[in->nr_sacks++] = (struct tcp_sack_block) { get_be32(block), get_be32(block + 4) };
        }

        p += length;
    }

    skb_pull(skb, th->doff * 4);

    return true;
}

// Loss ------------------------------------------------------------------------------------------

static void mark_lost(struct tcp_sock* tp, struct sk_buff* skb) {
    struct tcp_skb_cb* cb = TCP_SKB_CB(skb);

    if (cb->sacked & TCPCB_SACKED) return;

    if (cb->sacked & TCPCB_RETRANS) {
        cb->sacked &= ~TCPCB_RETRANS;
        tp->retrans_out--;
    }

    if (!(cb->sacked & TCPCB_LOST)) {
        cb->sacked |= TCPCB_LOST;
        tp->lost_out++;
    }
}

// Nothing was heard for a long time: everything on the way is taken for lost
void tcp_enter_loss(struct sock* sk) {
    struct tcp_sock* tp = tcp_sk(sk);
    struct sk_buff* skb = skb_peek(&tp->rtx_queue);

    // The other side may throw away what it has only reported with SACK
    bool renege = TCP_SKB_CB(skb)->sacked & TCPCB_SACKED;

    if (sk->state == TCP_SYN_SENT || sk->state == TCP_SYN_RECV) return;

    if (tp->ca_state != TCP_CA_LOSS || !tp->retransmits)
        tcp_cubic_loss(tp);

    skb_queue_walk(&tp->rtx_queue, skb) {
        struct tcp_skb_cb* cb = TCP_SKB_CB(skb);

        if ((renege || !tp->sack_ok) && (cb->sacked & TCPCB_SACKED)) {
            cb->sacked &= ~TCPCB_SACKED;
            tp->sacked_out--;
        }

        mark_lost(tp, skb);
    }

    if (!tp->sack_ok)
        tp->sacked_out = 0;

    tp->probing = false;
    tp->cwnd = 1;
    tp->cwnd_cnt = 0;
    tp->dupacks = 0;
    tp->high_seq = tp->snd_nxt;
    tp->ca_state = TCP_CA_LOSS;
}

static void enter_recovery(struct tcp_sock* tp) {
    if (tp->ca_state != TCP_CA_OPEN) return;

    tcp_cubic_loss(tp);
    tp->cwnd = tp->ssthresh;
    tp->cwnd_cnt = 0;
    tp->high_seq = tp->snd_nxt;
    tp->ca_state = TCP_CA_RECOVERY;
}

// A segment has arrived. If it was sent twice, and the answer is too fast for the second time, it
// was the first one.
static void delivered(struct tcp_sock* tp, const struct tcp_skb_cb* cb, u64 now) {
    u64 rtt = now - cb->sent;

    if (cb->sent <= tp->newest_sent || (cb->retrans && rtt < (u64)(tp->srtt_us >> 4) * 1000)) return;

    tp->newest_sent = cb->sent;
    tp->newest_rtt = rtt;
}

// Marks what the other side has. Returns how many segments that are.
static u32 process_sacks(struct sock* sk, const struct tcp_in* in) {
    struct tcp_sock* tp = tcp_sk(sk);
    struct sk_buff* skb;
    u64 now = ktime_get_ns();
    u32 highest = tp->snd_una;      // of what was there before
    u32 count = 0;

    if (!in->nr_sacks) return 0;

    skb_queue_walk(&tp->rtx_queue, skb) {
        if (TCP_SKB_CB(skb)->sacked & TCPCB_SACKED)
            highest = TCP_SKB_CB(skb)->seq;
    }

    skb_queue_walk(&tp->rtx_queue, skb) {
        struct tcp_skb_cb* cb = TCP_SKB_CB(skb);

        if (cb->sacked & TCPCB_SACKED) continue;

        for (int i = 0; i < in->nr_sacks; i++) {
            const struct tcp_sack_block* block = &in->sacks[i];

            if (after(block->end, tp->snd_nxt) || !after(block->end, tp->snd_una) || before(cb->seq, block->start) ||
                after(cb->end_seq, block->end)) continue;

            if (cb->sacked & TCPCB_LOST)
                tp->lost_out--;
            if (cb->sacked & TCPCB_RETRANS)
                tp->retrans_out--;

            // An older one than what was there already, and it was only sent once
            if (!cb->retrans && before(cb->seq, highest))
                tp->reordered = true;

            cb->sacked = TCPCB_SACKED;
            tp->sacked_out++;
            count++;
            delivered(tp, cb, now);
            break;
        }
    }

    return count;
}

// Finds segments that must have been lost: something that was sent later has arrived, and the
// time in which they could still come is over. Returns the ns until the next look, or 0.
static u64 find_lost(struct sock* sk) {
    struct tcp_sock* tp = tcp_sk(sk);
    struct sk_buff* skb;
    u32 above = tp->sacked_out;
    u64 now = ktime_get_ns();
    u64 reorder = tp->newest_rtt / (tp->reordered ? 2 : 4);
    u64 next = 0;

    if (reorder < 1000000)
        reorder = 1000000;

    skb_queue_walk(&tp->rtx_queue, skb) {
        struct tcp_skb_cb* cb = TCP_SKB_CB(skb);

        if (cb->sacked & TCPCB_SACKED) {
            above--;
            continue;
        }

        // Those that were not sent again are in the order of their times
        if (cb->sent >= tp->newest_sent) {
            if (!above) break;
            continue;
        }

        if ((cb->sacked & TCPCB_LOST) && !(cb->sacked & TCPCB_RETRANS)) continue;

        u64 due = cb->sent + tp->newest_rtt + reorder;

        // Several later ones are proof enough, as long as they all come in order
        if (now >= due || (above >= TCP_DUPTHRESH && !cb->retrans && !tp->reordered))
            mark_lost(tp, skb);
        else if (due - now > next)
            next = due - now;
    }

    return next;
}

// Looks for lost segments, and comes back when others are due
static void detect_loss(struct sock* sk) {
    struct tcp_sock* tp = tcp_sk(sk);
    u64 next = find_lost(sk);

    if (!next) return;

    u64 now = timer_ticks(), delay = next * TIMER_HZ / 1000000000 + 1;

    if (now + delay >= tp->rto_at) return;

    tp->timer_mode = TCP_TIMER_REORDER;
    tcp_set_timer(sk, &tp->rtx_timer, delay);
}

// The time for segments that were overtaken is over
void tcp_check_overtaken(struct sock* sk) {
    struct tcp_sock* tp = tcp_sk(sk);

    tcp_arm_rtx(sk, false);
    detect_loss(sk);

    if (tp->lost_out) {
        enter_recovery(tp);
        tcp_retransmit_lost(sk);
    }
}

static void set_rtt(struct tcp_sock* tp, u64 us) {
    u32 rtt = us > 60000000 ? 60000000 : us ? us : 1;

    // [RFC 6298], with srtt times 8
    if (!tp->srtt_us) {
        tp->srtt_us = rtt << 3;
        tp->rttvar_us = rtt / 2;
    } else {
        u32 diff = rtt > tp->srtt_us >> 3 ? rtt - (tp->srtt_us >> 3) : (tp->srtt_us >> 3) - rtt;

        tp->rttvar_us += ((i32)diff - (i32)tp->rttvar_us) / 4;
        tp->srtt_us += rtt - (tp->srtt_us >> 3);
    }

    u32 var = 4 * tp->rttvar_us / 1000;

    tp->rto = (tp->srtt_us >> 3) / 1000 + (var > TCP_RTO_MIN ? var : TCP_RTO_MIN);
    tp->backoff = 0;
}

// Takes away what is confirmed. Returns how many segments that are.
static u32 clean_queue(struct sock* sk, u32 ack, const struct tcp_in* in) {
    struct tcp_sock* tp = tcp_sk(sk);
    struct sk_buff* skb;
    u64 sent = 0;
    u64 now = ktime_get_ns();
    bool retransmitted = false;
    u32 count = 0;

    while ((skb = skb_peek(&tp->rtx_queue))) {
        struct tcp_skb_cb* cb = TCP_SKB_CB(skb);

        if (after(cb->end_seq, ack)) {
            // Only the first part
            if (after(ack, cb->seq) && !(cb->flags & TCPHDR_SYN) && ack - cb->seq <= skb->len) {
                skb_pull(skb, ack - cb->seq);
                cb->seq = ack;
            }
            break;
        }

        if (cb->retrans)
            retransmitted = true;
        else if (!(cb->sacked & TCPCB_SACKED))
            sent = cb->sent;

        // It fills a gap that was only there because it came late
        if (!cb->retrans && !(cb->sacked & TCPCB_SACKED) && tp->sacked_out)
            tp->reordered = true;

        delivered(tp, cb, now);
        tp->sacked_out -= !!(cb->sacked & TCPCB_SACKED);
        tp->lost_out -= !!(cb->sacked & TCPCB_LOST);
        tp->retrans_out -= !!(cb->sacked & TCPCB_RETRANS);
        tp->packets_out--;
        count++;
        tcp_unlink(sk, &tp->rtx_queue, skb);
        kfree_skb(skb);
    }

    // After sending it again nobody knows which one was meant, unless there are timestamps
    if (sent && !retransmitted)
        set_rtt(tp, (now - sent) / 1000);
    else if (count && tp->tstamp_ok && in->has_ts && in->tsecr && (u32)timer_ticks() - in->tsecr < 60000)
        set_rtt(tp, ((u32)timer_ticks() - in->tsecr) * 1000ULL);

    return count;
}

static void grow_sndbuf(struct sock* sk) {
    struct tcp_sock* tp = tcp_sk(sk);
    u64 wanted = 2ULL * tp->cwnd * (tp->mss + 512);

    if (sk->sndbuf_locked || wanted <= sk->sndbuf) return;

    sk->sndbuf = wanted < TCP_WMEM_MAX ? wanted : TCP_WMEM_MAX;

    if (sk->socket)
        sk->socket->sndbuf = sk->sndbuf;
}

// The probe has its answer. If that was not for the first attempt, the probe has repaired a loss,
// which nobody else has noticed.
static void finish_probe(struct tcp_sock* tp, const struct tcp_in* in) {
    if (!tp->probing || before(in->ack, tp->probe_seq)) return;

    tp->probing = false;

    if (tp->probe_stamp && tp->ca_state == TCP_CA_OPEN && (!in->has_ts || !before(in->tsecr, tp->probe_stamp))) {
        tcp_cubic_loss(tp);
        tp->cwnd = tp->ssthresh;
        tp->cwnd_cnt = 0;
    }
}

// Returns false if the segment makes no sense
static bool process_ack(struct sock* sk, const struct tcp_in* in) {
    struct tcp_sock* tp = tcp_sk(sk);
    u32 old_una = tp->snd_una;
    bool progress = after(in->ack, old_una);

    if (after(in->ack, tp->snd_nxt)) {
        tcp_send_ack(sk);
        return false;
    }

    // Too old, but it may still tell about segments
    if (before(in->ack, old_una)) {
        if (before(in->ack, old_una - tp->max_window)) return false;

        process_sacks(sk, in);
        return true;
    }

    u32 window = in->flags & TCPHDR_SYN ? in->window : in->window << tp->snd_wscale;
    bool window_changed = false;

    if (progress || after(in->seq, tp->snd_wl1) || (in->seq == tp->snd_wl1 && window > tp->snd_wnd)) {
        window_changed = window != tp->snd_wnd;
        tp->snd_wl1 = in->seq;
        tp->snd_wnd = window;

        if (window > tp->max_window)
            tp->max_window = window;
    }

    tp->probes_out = 0;

    bool was_limited = tp->ca_state == TCP_CA_OPEN;
    u32 acked = 0;

    if (progress) {
        tp->snd_una = in->ack;
        acked = clean_queue(sk, in->ack, in);
        tp->retransmits = 0;
        tp->retrans_start = 0;
        tp->backoff = 0;
        tp->dupacks = 0;
        finish_probe(tp, in);

        // It answers, so its hardware address is still right
        if (tp->inet.dst && timer_ticks() - tp->last_confirm > TIMER_HZ) {
            tp->last_confirm = timer_ticks();
            neigh_confirm(inet_addr_any(&tp->inet.dst->gateway) ? &tp->inet.daddr : &tp->inet.dst->gateway,
                          tp->inet.dst->dev);
        }
    }

    u32 sacked = tp->sack_ok ? process_sacks(sk, in) : 0;

    if (!tp->sack_ok) {
        // The same confirmation again means that something came too early. Without SACK that
        // can only be counted.
        if (!progress && !in->len && !window_changed && tp->packets_out && !(in->flags & (TCPHDR_SYN | TCPHDR_FIN))) {
            tp->dupacks++;

            if (tp->sacked_out + tp->lost_out < tp->packets_out - 1)
                tp->sacked_out++;
        } else if (progress) {
            tp->sacked_out = 0;
        }

        struct sk_buff* head = skb_peek(&tp->rtx_queue);
        bool partial = progress && tp->ca_state == TCP_CA_RECOVERY && before(in->ack, tp->high_seq);

        if (head && (partial || tp->dupacks == TCP_DUPTHRESH)) {
            if (partial || !(TCP_SKB_CB(head)->sacked & TCPCB_RETRANS))
                mark_lost(tp, head);
        }
    }

    if (tp->ca_state != TCP_CA_OPEN && !before(tp->snd_una, tp->high_seq)) {
        if (tp->ca_state == TCP_CA_RECOVERY)
            tp->cwnd = tp->ssthresh;

        tp->ca_state = TCP_CA_OPEN;
    }

    if (tp->lost_out && tp->ca_state == TCP_CA_OPEN)
        enter_recovery(tp);

    if (acked && (was_limited || tp->ca_state == TCP_CA_LOSS) && tp->ca_state != TCP_CA_RECOVERY) {
        // After a timeout, the lost segments themselves are the measure
        if (tp->ca_state == TCP_CA_LOSS)
            tp->max_out = tp->cwnd;

        tcp_cubic_avoid(tp, acked);
        tp->max_out = tcp_in_flight(tp);
        grow_sndbuf(sk);
    }

    if (!tp->packets_out)
        tcp_stop_timer(sk, &tp->rtx_timer);
    else if (progress || sacked)
        tcp_arm_rtx(sk, progress);

    if (tp->sack_ok && (sacked || tp->sacked_out || tp->retrans_out)) {
        detect_loss(sk);

        if (tp->lost_out)
            enter_recovery(tp);
    }

    if (tp->lost_out)
        tcp_retransmit_lost(sk);
    if (progress)
        tcp_write_space(sk);

    return true;
}

// Data ----------------------------------------------------------------------------------------------

static void received_fin(struct sock* sk) {
    struct tcp_sock* tp = tcp_sk(sk);

    tp->fin_received = true;
    sk->shutdown |= RCV_SHUTDOWN;
    tp->ack_now = true;

    switch (sk->state) {
    case TCP_SYN_RECV:
    case TCP_ESTABLISHED:
        sk->state = TCP_CLOSE_WAIT;
        break;
    case TCP_FIN_WAIT1:
        sk->state = TCP_CLOSING;
        break;
    case TCP_FIN_WAIT2:
        tcp_send_ack(sk);
        tcp_enter_time_wait(sk);
        break;
    default:
        break;
    }

    wake_up_poll(&sk->wait, POLLIN | POLLRDNORM | POLLRDHUP);
}

// Appends to the last packet if there is room, as small ones need far more memory than data
static bool coalesce(struct sock* sk, struct sk_buff* skb) {
    struct sk_buff* tail = skb_peek_tail(&sk->receive_queue);

    if (!tail || skb_tailroom(tail) < skb->len || skb_cloned(tail) || __atomic_load_n(&tail->users, __ATOMIC_RELAXED) > 1)
        return false;

    skb_put_data(tail, skb->data, skb->len);
    TCP_SKB_CB(tail)->end_seq = TCP_SKB_CB(tail)->seq + tail->len;
    kfree_skb(skb);

    return true;
}

// The next data in order. The numbers in the packet fit already.
static void queue_in_order(struct sock* sk, struct sk_buff* skb) {
    struct tcp_sock* tp = tcp_sk(sk);
    bool fin = TCP_SKB_CB(skb)->flags & TCPHDR_FIN;

    tp->rcv_nxt = TCP_SKB_CB(skb)->end_seq;
    tp->bytes_received += skb->len;

    // Nobody would read it
    if (!skb->len || (!sk->socket && !tp->parent)) {
        kfree_skb(skb);
    } else if (!coalesce(sk, skb)) {
        skb_dst_drop(skb);
        skb_set_owner_r(skb, sk);
        __skb_queue_tail(&sk->receive_queue, skb);
    }

    if (fin)
        received_fin(sk);
}

static void drain_ooo(struct sock* sk) {
    struct tcp_sock* tp = tcp_sk(sk);
    struct sk_buff* skb;

    while ((skb = skb_peek(&tp->ooo_queue))) {
        struct tcp_skb_cb* cb = TCP_SKB_CB(skb);

        if (after(cb->seq, tp->rcv_nxt)) break;

        __skb_unlink(&tp->ooo_queue, skb);

        if (!after(cb->end_seq, tp->rcv_nxt)) {
            kfree_skb(skb);
            continue;
        }

        skb_pull(skb, tp->rcv_nxt - cb->seq);
        cb->seq = tp->rcv_nxt;
        skb_orphan(skb);
        queue_in_order(sk, skb);
    }
}

static void queue_early(struct sock* sk, struct sk_buff* skb) {
    struct tcp_sock* tp = tcp_sk(sk);
    struct tcp_skb_cb* cb = TCP_SKB_CB(skb);
    struct sk_buff* before_it = NULL;
    struct sk_buff* other;

    // From the end, where it usually belongs
    for (other = skb_peek_tail(&tp->ooo_queue); other;
         other = other->node.prev == &tp->ooo_queue.list ? NULL : list_entry(other->node.prev, struct sk_buff, node)) {
        if (!after(TCP_SKB_CB(other)->seq, cb->seq)) {
            before_it = other;
            break;
        }
    }

    if (before_it) {
        u32 end = TCP_SKB_CB(before_it)->end_seq;

        if (!after(cb->end_seq, end)) {
            tp->last_sack = (struct tcp_sack_block) { cb->seq, cb->end_seq };
            goto merge_only;
        }

        if (after(end, cb->seq)) {
            skb_pull(skb, end - cb->seq);
            cb->seq = end;
        }
    }

    // Those behind it that it contains are not needed any more
    for (;;) {
        other = before_it ? skb_queue_next(&tp->ooo_queue, before_it) : skb_peek(&tp->ooo_queue);

        if (!other || !after(cb->end_seq, TCP_SKB_CB(other)->seq)) break;

        if (before(cb->end_seq, TCP_SKB_CB(other)->end_seq)) {
            skb_trim(skb, TCP_SKB_CB(other)->seq - cb->seq);
            cb->end_seq = TCP_SKB_CB(other)->seq;
            cb->flags &= ~TCPHDR_FIN;
            break;
        }

        __skb_unlink(&tp->ooo_queue, other);
        kfree_skb(other);
    }

    skb_dst_drop(skb);
    skb_set_owner_r(skb, sk);

    if (before_it)
        __skb_queue_after(&tp->ooo_queue, before_it, skb);
    else
        __skb_queue_head(&tp->ooo_queue, skb);

    tp->last_sack = (struct tcp_sack_block) { cb->seq, cb->end_seq };
    skb = NULL;

merge_only:
    // The block around it
    skb_queue_walk(&tp->ooo_queue, other) {
        struct tcp_skb_cb* o = TCP_SKB_CB(other);

        if (o->end_seq == tp->last_sack.start) {
            // Go back to where this row starts
            struct sk_buff* first = other;

            while (first->node.prev != &tp->ooo_queue.list) {
                struct sk_buff* prev = list_entry(first->node.prev, struct sk_buff, node);

                if (TCP_SKB_CB(prev)->end_seq != TCP_SKB_CB(first)->seq) break;

                first = prev;
            }

            tp->last_sack.start = TCP_SKB_CB(first)->seq;
        } else if (!after(o->seq, tp->last_sack.end) && after(o->end_seq, tp->last_sack.end)) {
            tp->last_sack.end = o->end_seq;
        }
    }

    kfree_skb(skb);
}

// Takes the packet
static void data_queue(struct sock* sk, struct sk_buff* skb, const struct tcp_in* in) {
    struct tcp_sock* tp = tcp_sk(sk);
    u32 old = tp->rcv_nxt;

    *TCP_SKB_CB(skb) = (struct tcp_skb_cb) { .seq = in->seq, .end_seq = in->end_seq, .flags = in->flags };

    if (in->end_seq == in->seq) {
        kfree_skb(skb);
        return;
    }

    if (in->len > tp->rcv_mss)
        tp->rcv_mss = in->len;

    // All of it is known, or does not fit
    if (!after(in->end_seq, tp->rcv_nxt) || !before(in->seq, tp->rcv_nxt + tcp_receive_window(tp) + !in->len)) {
        tp->ack_now = true;
        kfree_skb(skb);
        return;
    }

    // Much more than was offered, because the packets are so small
    if (__atomic_load_n(&sk->rmem_alloc, __ATOMIC_ACQUIRE) > sk->rcvbuf &&
        (after(in->seq, tp->rcv_nxt) || !skb_queue_empty(&sk->receive_queue))) {
        if (!skb_queue_empty(&tp->ooo_queue))
            __skb_queue_purge(&tp->ooo_queue);

        if (after(in->seq, tp->rcv_nxt) || sk->rmem_alloc > sk->rcvbuf + sk->rcvbuf / 2) {
            tp->ack_now = true;
            sk->drops++;
            kfree_skb(skb);
            return;
        }
    }

    if (after(in->seq, tp->rcv_nxt)) {
        tp->ack_now = true;
        queue_early(sk, skb);
        return;
    }

    if (before(in->seq, tp->rcv_nxt)) {
        skb_pull(skb, tp->rcv_nxt - in->seq);
        TCP_SKB_CB(skb)->seq = tp->rcv_nxt;
    }

    // A gap is closed, which the other side should know soon
    if (!skb_queue_empty(&tp->ooo_queue))
        tp->ack_now = true;

    queue_in_order(sk, skb);
    drain_ooo(sk);

    if (tp->rcv_nxt != old) {
        tp->ack_pending = true;

        if (tp->rcv_nxt - tp->copied_seq >= sk->rcvlowat || tp->fin_received)
            sk_data_ready(sk);
    }
}

// Answers what was received: at once, or with the next data
static void check_ack(struct sock* sk) {
    struct tcp_sock* tp = tcp_sk(sk);

    if (sk->state == TCP_CLOSE || (!tp->ack_now && !tp->ack_pending)) return;

    if (tp->ack_now || tp->quickacks || tp->rcv_nxt - tp->rcv_wup > tp->rcv_mss) {
        if (tp->quickacks)
            tp->quickacks--;

        tcp_send_ack(sk);
    } else if (!tp->delack_timer.deadline) {
        tcp_set_timer(sk, &tp->delack_timer, TCP_DELACK);
    }
}

// The options of a SYN from the other side
static void take_options(struct sock* sk, const struct tcp_in* in) {
    struct tcp_sock* tp = tcp_sk(sk);

    tp->mss_clamp = in->mss ? (in->mss < TCP_MSS_MIN ? TCP_MSS_MIN : in->mss) : TCP_MSS_DEFAULT;
    tp->tstamp_ok = tp->tstamp_ok && in->has_ts;
    tp->sack_ok = tp->sack_ok && in->sack_ok;
    tp->wscale_ok = tp->wscale_ok && in->wscale >= 0;
    tp->snd_wscale = tp->wscale_ok ? in->wscale : 0;

    if (!tp->wscale_ok)
        tp->rcv_wscale = 0;
    if (tp->tstamp_ok)
        tp->ts_recent = in->tsval;

    tp->irs = in->seq;
    tp->rcv_nxt = tp->copied_seq = tp->rcv_wup = tp->space_seq = in->seq + 1;
    tp->snd_wl1 = in->seq;
    tp->snd_wnd = tp->max_window = in->window;
}

static void established(struct sock* sk) {
    struct tcp_sock* tp = tcp_sk(sk);

    sk->state = TCP_ESTABLISHED;
    tp->quickacks = TCP_QUICKACKS;
    tp->space_time = timer_ticks();
    tp->last_recv = timer_ticks();
    tcp_current_mss(sk);
    tcp_start_keepalive(sk);
}

static void state_syn_sent(struct sock* sk, struct sk_buff* skb, const struct tcp_in* in) {
    struct tcp_sock* tp = tcp_sk(sk);
    bool ack = in->flags & TCPHDR_ACK;

    if (ack && (!after(in->ack, tp->snd_una) || after(in->ack, tp->snd_nxt))) {
        tcp_reply_reset(skb, in);
        return;
    }

    if (in->flags & TCPHDR_RST) {
        if (ack) {
            SNMP_INC(TCP_ATTEMPTFAILS);
            tcp_reset(sk, ECONNREFUSED);
        }
        return;
    }

    if (!(in->flags & TCPHDR_SYN)) return;

    take_options(sk, in);

    if (!ack) {
        // Both have called at the same time: answer with a SYN of the same number
        struct sk_buff* syn = skb_peek(&tp->rtx_queue);

        sk->state = TCP_SYN_RECV;

        if (syn) {
            TCP_SKB_CB(syn)->flags |= TCPHDR_ACK;
            tcp_retransmit(sk, syn);
        }
        return;
    }

    process_ack(sk, in);
    established(sk);

    // Data that came with it is sent again
    tcp_send_ack(sk);
    wake_up_poll(&sk->wait, POLLOUT | POLLWRNORM);
}

static bool in_window(const struct tcp_sock* tp, const struct tcp_in* in) {
    return !before(in->end_seq, tp->rcv_wup) && !after(in->seq, tp->rcv_nxt + tcp_receive_window(tp));
}

// Everything but LISTEN and CLOSE. Takes the packet.
static void state_process(struct sock* sk, struct sk_buff* skb, const struct tcp_in* in) {
    struct tcp_sock* tp = tcp_sk(sk);

    if (sk->state == TCP_SYN_SENT) {
        state_syn_sent(sk, skb, in);
        goto drop;
    }

    // An old packet that comes late, although its number fits again
    if (tp->tstamp_ok && in->has_ts && (i32)(in->tsval - tp->ts_recent) < 0 && !(in->flags & TCPHDR_RST) &&
        timer_ticks() - tp->last_recv < 24ULL * 24 * 3600 * TIMER_HZ) {
        tcp_send_ack(sk);
        goto drop;
    }

    if (!in_window(tp, in)) {
        // The SYN again: our answer was lost
        if (sk->state == TCP_SYN_RECV && (in->flags & TCPHDR_SYN) && in->seq == tp->irs) {
            struct sk_buff* syn = skb_peek(&tp->rtx_queue);

            if (syn)
                tcp_retransmit(sk, syn);
        } else if (!(in->flags & TCPHDR_RST)) {
            tcp_send_ack(sk);
        }
        goto drop;
    }

    if (in->flags & TCPHDR_RST) {
        // Only an exact number is believed, others get a question [RFC 5961]
        if (in->seq != tp->rcv_nxt) {
            tcp_send_ack(sk);
            goto drop;
        }

        if (sk->state == TCP_SYN_RECV)
            SNMP_INC(TCP_ATTEMPTFAILS);
        else if (sk->state == TCP_ESTABLISHED || sk->state == TCP_CLOSE_WAIT)
            SNMP_INC(TCP_ESTABRESETS);

        if (sk->state == TCP_TIME_WAIT)
            tcp_done(sk);
        else
            tcp_reset(sk, sk->state == TCP_SYN_RECV ? ECONNREFUSED : sk->state == TCP_CLOSE_WAIT ? EPIPE : ECONNRESET);
        goto drop;
    }

    if (in->flags & TCPHDR_SYN) {
        if (sk->state == TCP_SYN_RECV && in->seq == tp->irs) {
            // The answer to a call from both sides
            if (!(in->flags & TCPHDR_ACK)) goto drop;
        } else {
            tcp_send_ack(sk);
            goto drop;
        }
    }

    if (!(in->flags & TCPHDR_ACK)) goto drop;

    if (tp->tstamp_ok && in->has_ts && !after(in->seq, tp->rcv_wup))
        tp->ts_recent = in->tsval;

    tp->last_recv = timer_ticks();

    if (sk->state == TCP_SYN_RECV) {
        if (!after(in->ack, tp->snd_una) || after(in->ack, tp->snd_nxt)) {
            tcp_reply_reset(skb, in);
            goto drop;
        }

        // No room at the listening socket: the other side will try again
        if (tp->parent && !tcp_child_ready(sk)) goto drop;

        tp->snd_wnd = in->window << tp->snd_wscale;
        established(sk);
        wake_up_poll(&sk->wait, POLLOUT | POLLWRNORM);
    }

    if (!process_ack(sk, in)) goto drop;

    // Our FIN is confirmed
    if (tp->snd_una == tp->write_seq && skb_queue_empty(&tp->write_queue)) {
        switch (sk->state) {
        case TCP_FIN_WAIT1:
            sk->state = TCP_FIN_WAIT2;

            if (!sk->socket) {
                // Nobody waits for more, but the other side can still send its FIN
                int seconds = tp->linger2 > 0 ? tp->linger2 : net_sysctls.tcp_fin_timeout;

                if (tp->linger2 < 0) {
                    tcp_done(sk);
                    goto drop;
                }

                tcp_set_timer(sk, &tp->ka_timer, (u64)seconds * TIMER_HZ);
            }

            wake_up_poll(&sk->wait, POLLOUT);
            break;
        case TCP_CLOSING:
            tcp_enter_time_wait(sk);
            goto drop;
        case TCP_LAST_ACK:
            tcp_done(sk);
            goto drop;
        default:
            break;
        }
    }

    switch (sk->state) {
    case TCP_ESTABLISHED:
    case TCP_FIN_WAIT1:
    case TCP_FIN_WAIT2:
        // Data for a program that is gone
        if (!sk->socket && !tp->parent && in->len && after(in->end_seq, tp->rcv_nxt)) {
            tcp_send_reset(sk);
            tcp_done(sk);
            goto drop;
        }

        data_queue(sk, skb, in);

        // Its FIN has its answer already. A second one would reach a connection that is gone, and
        // the reset that comes back would end this one too early.
        if (sk->state == TCP_TIME_WAIT) return;
        break;
    case TCP_TIME_WAIT:
        if (in->end_seq != in->seq) {
            tcp_send_ack(sk);
            tcp_set_timer(sk, &tp->ka_timer, TCP_TIMEWAIT);
        }
        goto drop;
    default:
        if (in->end_seq != in->seq)
            tp->ack_now = true;

        kfree_skb(skb);
        break;
    }

    // The answer can carry data, if there is some that may go now
    tcp_push(sk, false);
    check_ack(sk);
    return;

drop:
    kfree_skb(skb);
}

// A SYN for a listening socket. The packet stays with the caller.
static void state_listen(struct sock* sk, struct sk_buff* skb, const struct tcp_in* in) {
    if (in->flags & TCPHDR_RST) return;

    if (in->flags & TCPHDR_ACK) {
        tcp_reply_reset(skb, in);
        return;
    }

    if (!(in->flags & TCPHDR_SYN) || (in->flags & TCPHDR_FIN) || (skb->dst && skb->dst->type != RTN_LOCAL)) return;

    struct sock* child = tcp_create_child(sk, in);      // locked

    if (!child) return;

    take_options(child, in);
    tcp_current_mss(child);
    tcp_queue_control(child, TCPHDR_SYN | TCPHDR_ACK);
    release_sock(child);
    sock_put(child);
}

static struct sock* find_socket(const struct net* net, const struct tcp_in* in) {
    struct sock* sk = inet_lookup_conn(&tcp_table, net, &in->saddr, in->sport, &in->daddr, in->dport, in->iif);

    return sk ? sk : inet_lookup(&tcp_table, net, &in->saddr, in->sport, &in->daddr, in->dport, in->iif, TCP_LISTEN);
}

static int tcp_rcv(struct sk_buff* skb) {
    struct tcp_in in;

    SNMP_INC(TCP_INSEGS);

    if (!parse(skb, &in)) {
        SNMP_INC(TCP_INERRS);
        kfree_skb(skb);
        return 0;
    }

    for (int attempt = 0; attempt < 2; attempt++) {
        struct sock* sk = find_socket(skb->dev->net, &in);

        if (!sk) break;

        if (!sk_run_filter(sk, skb)) {
            sock_put(sk);
            kfree_skb(skb);
            return 0;
        }

        lock_sock(sk);

        struct tcp_sock* tp = tcp_sk(sk);

        // A new connection with the same ports, while the old one is only remembered
        if (sk->state == TCP_TIME_WAIT && (in.flags & (TCPHDR_SYN | TCPHDR_ACK | TCPHDR_RST)) == TCPHDR_SYN &&
            (after(in.seq, tp->rcv_nxt) || (tp->tstamp_ok && in.has_ts && (i32)(in.tsval - tp->ts_recent) > 0))) {
            tcp_done(sk);
            release_sock(sk);
            sock_put(sk);
            continue;
        }

        bool gone = sk->state == TCP_CLOSE;

        if (sk->state == TCP_LISTEN) {
            state_listen(sk, skb, &in);
            kfree_skb(skb);
        } else if (!gone) {
            state_process(sk, skb, &in);
        }

        release_sock(sk);
        sock_put(sk);

        if (!gone) return 0;
    }

    tcp_reply_reset(skb, &in);
    kfree_skb(skb);

    return 0;
}

// ICMP messages about our segments
static void tcp_err(struct sk_buff* skb, const struct in6_addr* saddr, const struct in6_addr* daddr, u8 type, u8 code,
                    u32 info) {
    const struct tcphdr* th = (const struct tcphdr*)skb->data;
    int family = IPCB(skb)->family == 4 ? AF_INET : AF_INET6;
    struct sock* sk = inet_lookup_conn(&tcp_table, skb->dev->net, daddr, th->dest, saddr, th->source, 0);
    int error;

    (void)info;

    if (!sk) return;

    struct tcp_sock* tp = tcp_sk(sk);
    u32 seq = ntohl(th->seq);

    lock_sock(sk);

    // Only if it can really be about one of ours
    if (sk->state == TCP_CLOSE || sk->state == TCP_TIME_WAIT || before(seq, tp->snd_una) || after(seq, tp->snd_nxt)) goto out;

    icmp_convert(family, type, code, &error);

    if (error == EMSGSIZE) {
        // The new size is known to the routes already
        struct sk_buff* sent;
        u32 mss = tcp_current_mss(sk);

        skb_queue_walk(&tp->rtx_queue, sent) {
            if (sent->len > mss)
                mark_lost(tp, sent);
        }

        tcp_retransmit_lost(sk);
    } else if (sk->state == TCP_SYN_SENT || sk->state == TCP_SYN_RECV) {
        SNMP_INC(TCP_ATTEMPTFAILS);
        tcp_reset(sk, error);
    } else {
        // It may still get better
        sk->err_soft = error;
    }

out:
    release_sock(sk);
    sock_put(sk);
}

const struct net_protocol tcp_protocol = { .handler = tcp_rcv, .err_handler = tcp_err };

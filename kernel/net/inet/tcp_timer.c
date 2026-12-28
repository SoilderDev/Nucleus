#include "tcp.h"

// The timers of TCP. A timer that is set again keeps running for the old time in between, so
// each function looks at the deadline first.

void tcp_set_timer(struct sock* sk, struct tcp_timer* timer, u64 delay) {
    timer->deadline = timer_ticks() + (delay ? delay : 1);

    if (mod_soft_timer(&timer->timer, timer->deadline))
        sock_hold(sk);
}

void tcp_stop_timer(struct sock* sk, struct tcp_timer* timer) {
    if (!timer->deadline) return;

    timer->deadline = 0;

    if (del_soft_timer(&timer->timer))
        sock_put(sk);               // never the last one: the caller has another
}

void tcp_stop_timers(struct sock* sk) {
    struct tcp_sock* tp = tcp_sk(sk);

    tcp_stop_timer(sk, &tp->rtx_timer);
    tcp_stop_timer(sk, &tp->delack_timer);
    tcp_stop_timer(sk, &tp->ka_timer);
}

static bool expired(struct tcp_timer* timer) {
    if (!timer->deadline || timer_ticks() < timer->deadline) return false;

    timer->deadline = 0;

    return true;
}

// Whether to give up
static bool too_long(struct sock* sk) {
    struct tcp_sock* tp = tcp_sk(sk);
    u32 limit = net_sysctls.tcp_retries2;

    if (sk->state == TCP_SYN_SENT)
        limit = net_sysctls.tcp_syn_retries;
    else if (sk->state == TCP_SYN_RECV)
        limit = net_sysctls.tcp_synack_retries;
    else if (!sk->socket && limit > 8)
        limit = 8;

    if (tp->user_timeout && tp->retrans_start &&
        timer_ticks() - tp->retrans_start >= (u64)tp->user_timeout * TIMER_HZ / 1000) return true;

    return tp->retransmits >= limit;
}

static void give_up(struct sock* sk) {
    int soft = __atomic_exchange_n(&sk->err_soft, 0, __ATOMIC_ACQ_REL);

    tcp_reset(sk, soft ? soft : ETIMEDOUT);
}

static void rtx_expired(struct soft_timer* timer) {
    struct tcp_sock* tp = container_of(timer, struct tcp_sock, rtx_timer.timer);
    struct sock* sk = &tp->inet.sk;

    lock_sock(sk);

    if (!expired(&tp->rtx_timer) || sk->state == TCP_CLOSE) goto out;

    if (skb_queue_empty(&tp->rtx_queue)) {
        if (skb_queue_empty(&tp->write_queue)) goto out;

        // Something waits, but nothing is on the way whose answer could start it again: the
        // window is closed, or the program has held back a small segment
        if (after(tcp_wnd_end(tp), tp->snd_nxt)) {
            tcp_push(sk, true);
        } else if (tp->probes_out >= (u32)net_sysctls.tcp_retries2 && timer_ticks() - tp->last_recv > TCP_RTO_MAX) {
            give_up(sk);
            goto out;
        } else {
            tp->probes_out++;
            tcp_send_probe(sk);

            if (tp->backoff < 10)
                tp->backoff++;
        }

        if (!tp->rtx_timer.deadline && !skb_queue_empty(&tp->write_queue)) {
            u64 delay = (u64)tp->rto << tp->backoff;

            tcp_set_timer(sk, &tp->rtx_timer, delay < TCP_RTO_MAX ? delay : TCP_RTO_MAX);
        }
        goto out;
    }

    if (tp->timer_mode == TCP_TIMER_REORDER) {
        tcp_check_overtaken(sk);
        goto out;
    }

    if (tp->timer_mode == TCP_TIMER_PROBE) {
        tcp_send_tail(sk);
        goto out;
    }

    if (!tp->retransmits)
        tp->retrans_start = timer_ticks();

    if (too_long(sk)) {
        give_up(sk);
        goto out;
    }

    tcp_enter_loss(sk);
    tp->retransmits++;
    tcp_retransmit(sk, skb_peek(&tp->rtx_queue));

    // Perhaps the way has changed
    if (tp->retransmits == 3 && tp->inet.dst) {
        dst_release(tp->inet.dst);
        tp->inet.dst = NULL;
    }

    if (tp->backoff < 15)
        tp->backoff++;

    tp->rto = tp->rto * 2 < TCP_RTO_MAX ? tp->rto * 2 : TCP_RTO_MAX;
    tcp_arm_rtx(sk, true);

out:
    release_sock(sk);
    sock_put(sk);
}

static void delack_expired(struct soft_timer* timer) {
    struct tcp_sock* tp = container_of(timer, struct tcp_sock, delack_timer.timer);
    struct sock* sk = &tp->inet.sk;

    lock_sock(sk);

    if (expired(&tp->delack_timer) && sk->state != TCP_CLOSE && tp->ack_pending)
        tcp_send_ack(sk);

    release_sock(sk);
    sock_put(sk);
}

void tcp_start_keepalive(struct sock* sk) {
    struct tcp_sock* tp = tcp_sk(sk);

    if (!(TCPF(sk->state) & (TCPF(TCP_ESTABLISHED) | TCPF(TCP_CLOSE_WAIT) | TCPF(TCP_FIN_WAIT1) | TCPF(TCP_FIN_WAIT2) |
                             TCPF(TCP_CLOSING) | TCPF(TCP_LAST_ACK)))) return;

    // An orphan in FIN_WAIT2 uses the timer for its end
    if (sk->state == TCP_FIN_WAIT2 && !sk->socket) return;

    if (sock_flag(sk, SO_KEEPALIVE))
        tcp_set_timer(sk, &tp->ka_timer, (u64)(tp->keep_idle ? tp->keep_idle : (u32)net_sysctls.tcp_keepalive_time) *
                      TIMER_HZ);
    else
        tcp_stop_timer(sk, &tp->ka_timer);
}

static void keepalive(struct sock* sk) {
    struct tcp_sock* tp = tcp_sk(sk);
    u64 idle = (u64)(tp->keep_idle ? tp->keep_idle : (u32)net_sysctls.tcp_keepalive_time) * TIMER_HZ;
    u64 interval = (u64)(tp->keep_intvl ? tp->keep_intvl : (u32)net_sysctls.tcp_keepalive_intvl) * TIMER_HZ;
    u32 count = tp->keep_cnt ? tp->keep_cnt : (u32)net_sysctls.tcp_keepalive_probes;
    u64 passed = timer_ticks() - tp->last_recv;

    if (!sock_flag(sk, SO_KEEPALIVE)) return;

    // Data that is on its way finds out by itself
    if (tp->packets_out || !skb_queue_empty(&tp->write_queue)) {
        tcp_set_timer(sk, &tp->ka_timer, idle);
        return;
    }

    if (passed < idle) {
        tp->probes_out = 0;
        tcp_set_timer(sk, &tp->ka_timer, idle - passed);
        return;
    }

    if (tp->probes_out >= count) {
        tcp_send_reset(sk);
        give_up(sk);
        return;
    }

    tp->probes_out++;
    tcp_send_probe(sk);
    tcp_set_timer(sk, &tp->ka_timer, interval);
}

static void ka_expired(struct soft_timer* timer) {
    struct tcp_sock* tp = container_of(timer, struct tcp_sock, ka_timer.timer);
    struct sock* sk = &tp->inet.sk;

    lock_sock(sk);

    if (expired(&tp->ka_timer)) {
        if (sk->state == TCP_TIME_WAIT || (sk->state == TCP_FIN_WAIT2 && !sk->socket))
            tcp_done(sk);
        else if (sk->state != TCP_CLOSE && sk->state != TCP_LISTEN)
            keepalive(sk);
    }

    release_sock(sk);
    sock_put(sk);
}

void tcp_timers_init(struct sock* sk) {
    struct tcp_sock* tp = tcp_sk(sk);

    soft_timer_setup(&tp->rtx_timer.timer, rtx_expired);
    soft_timer_setup(&tp->delack_timer.timer, delack_expired);
    soft_timer_setup(&tp->ka_timer.timer, ka_expired);
}

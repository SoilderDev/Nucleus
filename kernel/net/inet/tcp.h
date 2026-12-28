#ifndef _TCP_H
#define _TCP_H

#include <nucleus/net/inet_sock.h>
#include <nucleus/time/timer.h>

struct tcphdr {
    be16_t source, dest;
    be32_t seq, ack_seq;
    u8 res : 4, doff : 4;
    u8 flags;
    be16_t window, check, urg_ptr;
};

#define TCPHDR_FIN 0x01
#define TCPHDR_SYN 0x02
#define TCPHDR_RST 0x04
#define TCPHDR_PSH 0x08
#define TCPHDR_ACK 0x10

#define TCP_MSS_DEFAULT 536
#define TCP_MSS_MIN     88
#define TCP_MSS_MAX     32000       // larger pieces are hard to get memory for
#define TCP_INIT_CWND   10
#define TCP_WSCALE_MAX  14
#define TCP_RMEM_DEF    131072
#define TCP_RMEM_MAX    (6U << 20)
#define TCP_WMEM_DEF    87040
#define TCP_WMEM_MAX    (4U << 20)

#define TCP_RTO_MIN     (TIMER_HZ / 5)
#define TCP_RTO_MAX     (120 * TIMER_HZ)
#define TCP_RTO_INIT    TIMER_HZ
#define TCP_DELACK      (TIMER_HZ / 25)
#define TCP_TIMEWAIT    (60 * TIMER_HZ)
#define TCP_QUICKACKS   16
#define TCP_DUPTHRESH   3

#define TCP_TIMER_RTO     0         // nothing was heard: start again
#define TCP_TIMER_PROBE   1         // the answer for the last segments is late
#define TCP_TIMER_REORDER 2         // segments that were overtaken are not only late, but lost

#define TCP_IN_SYN    1
#define TCP_IN_ACCEPT 2

// In skb->cb while a segment is in one of our queues
struct tcp_skb_cb {
    u32 seq, end_seq;               // SYN and FIN count, too
    u8 flags;                       // TCPHDR_*
    u8 sacked;                      // TCPCB_*
    u16 retrans;                    // how often it was sent again
    u64 sent;                       // ns
};

#define TCPCB_SACKED  1             // the other side has it, but not all before it
#define TCPCB_LOST    2             // it must be sent again
#define TCPCB_RETRANS 4             // it was, and is on its way

#define TCP_SKB_CB(skb) ((struct tcp_skb_cb*)(skb)->cb)

enum tcp_ca_state { TCP_CA_OPEN, TCP_CA_RECOVERY, TCP_CA_LOSS };

struct tcp_sack_block {
    u32 start, end;
};

// A segment that has arrived
struct tcp_in {
    struct in6_addr saddr, daddr;
    be16_t sport, dport;
    int iif;
    u32 seq, end_seq, ack;
    u32 window;                     // not scaled yet
    u32 len;                        // of the data
    u8 flags;
    u8 tos;
    bool has_ts, sack_ok;
    u32 tsval, tsecr;
    u16 mss;                        // or 0
    int wscale;                     // or -1
    u8 nr_sacks;
    struct tcp_sack_block sacks[4];
};

struct tcp_timer {
    struct soft_timer timer;
    u64 deadline;                   // tick, or 0 if it does not run
};

struct tcp_sock {
    struct inet_sock inet;          // first

    // Sending. Sequence numbers wrap around, see before().
    u32 iss;
    u32 snd_una;                    // the first byte that is not confirmed
    u32 snd_nxt;                    // the first that was not sent
    u32 write_seq;                  // the end of what the program has written
    u32 snd_wnd, snd_wl1, max_window;
    u8 snd_wscale, rcv_wscale;
    bool wscale_ok, sack_ok, tstamp_ok;
    u32 mss_clamp;                  // what the other side can take
    u32 mss;                        // of data in one segment, now
    u32 user_mss;
    struct sk_buff_head write_queue;        // not sent
    struct sk_buff_head rtx_queue;          // sent, but not confirmed
    u32 wmem_queued;                // memory of both
    u32 snd_sml;                    // end of the last small segment (Nagle)

    // Loss and speed. All in segments.
    u32 packets_out, sacked_out, lost_out, retrans_out;
    u32 cwnd, cwnd_cnt, ssthresh;
    u32 max_out;                    // the most on the way since the last look
    u32 dupacks;
    u32 high_seq;                   // recovery ends here
    u8 ca_state;
    u64 newest_sent;                // ns: when the newest segment that has arrived was sent
    u64 newest_rtt;                 // and how long its answer took
    bool reordered;                 // the way does not keep the order
    u8 timer_mode;                  // what rtx_timer is for, TCP_TIMER_*
    u64 rto_at;                     // tick: when to take everything for lost
    bool probing;                   // the last segment was sent again to get an answer
    u32 probe_seq, probe_stamp;
    u32 srtt_us, rttvar_us;         // srtt times 8
    u32 rto;
    u8 backoff;
    u32 retransmits, probes_out;
    u64 retrans_start;              // tick of the first one without an answer
    u32 total_retrans;
    u32 cubic_wmax, cubic_origin, cubic_k, cubic_cnt;
    u64 cubic_epoch;

    // Receiving
    u32 irs;
    u32 rcv_nxt;
    u32 copied_seq;                 // the first byte that the program has not read
    u32 rcv_wup;                    // rcv_nxt in the last segment that we sent
    u32 rcv_wnd;                    // and the window
    u32 rcv_mss;
    struct sk_buff_head ooo_queue;  // what came too early
    struct tcp_sack_block last_sack;        // the newest part of that
    u32 ts_recent;
    u8 quickacks;
    bool ack_now, ack_pending;
    bool fin_received;
    u32 space_seq;                  // to find out how fast the program reads
    u64 space_time;
    u32 space;

    struct tcp_timer rtx_timer;     // sends again, or asks for the window
    struct tcp_timer delack_timer;
    struct tcp_timer ka_timer;      // keepalive, and the end of FIN_WAIT2 and TIME_WAIT
    u64 last_recv;                  // tick
    u64 last_confirm;
    u32 keep_idle, keep_intvl, keep_cnt;    // seconds, or 0 for the defaults
    u32 user_timeout;               // ms
    int linger2;                    // seconds in FIN_WAIT2, 0: the default

    bool nodelay, cork, hold;       // hold: with MSG_MORE
    bool connecting;                // connect() has not returned the result yet
    bool dead;                      // tcp_done() was here

    // Of a listening socket
    spinlock_t accept_lock;         // the last lock to take
    struct list_head accept_queue, syn_queue;
    u32 accept_len, syn_len, backlog;
    bool listening;
    // Of its children
    struct list_head accept_node;
    struct sock* parent;            // with a reference, until accept() has it
    u8 queued;                      // where: 0, TCP_IN_SYN or TCP_IN_ACCEPT

    u64 bytes_sent, bytes_received;
};

static inline struct tcp_sock* tcp_sk(const struct sock* sk) {
    return (struct tcp_sock*)sk;
}

static inline bool before(u32 a, u32 b) {
    return (i32)(a - b) < 0;
}

static inline bool after(u32 a, u32 b) {
    return (i32)(a - b) > 0;
}

static inline u32 tcp_in_flight(const struct tcp_sock* tp) {
    return tp->packets_out - tp->sacked_out - tp->lost_out + tp->retrans_out;
}

// Of what we have offered, still open
static inline u32 tcp_receive_window(const struct tcp_sock* tp) {
    i32 window = tp->rcv_wup + tp->rcv_wnd - tp->rcv_nxt;

    return window < 0 ? 0 : window;
}

static inline u32 tcp_wnd_end(const struct tcp_sock* tp) {
    return tp->snd_una + tp->snd_wnd;
}

static inline bool tcp_memory_free(const struct sock* sk) {
    return tcp_sk(sk)->wmem_queued < sk->sndbuf;
}

extern struct inet_hashinfo tcp_table;

// All of these with the socket locked
void tcp_init_sock_state(struct sock* sk);
void tcp_done(struct sock* sk);                     // the connection is gone
void tcp_reset(struct sock* sk, int error);         // and the program should know why
void tcp_enter_time_wait(struct sock* sk);
void tcp_write_space(struct sock* sk);
struct sock* tcp_create_child(struct sock* sk, const struct tcp_in* in);
bool tcp_child_ready(struct sock* child);           // connected: accept() can have it
void tcp_drop_child(struct sock* child);            // takes it away from its parent

// tcp_output.c
u32 tcp_current_mss(struct sock* sk);
int tcp_queue_control(struct sock* sk, u8 flags);   // SYN, or SYN and ACK; sends it
void tcp_push(struct sock* sk, bool force);         // what the windows allow
void tcp_send_ack(struct sock* sk);
void tcp_send_fin(struct sock* sk);
void tcp_send_reset(struct sock* sk);
void tcp_reply_reset(struct sk_buff* skb, const struct tcp_in* in);     // without a socket
bool tcp_send_probe(struct sock* sk);
int tcp_retransmit(struct sock* sk, struct sk_buff* skb);
void tcp_retransmit_lost(struct sock* sk);
void tcp_arm_rtx(struct sock* sk, bool restart);    // for segments that are on their way
void tcp_send_tail(struct sock* sk);
void tcp_unlink(struct sock* sk, struct sk_buff_head* queue, struct sk_buff* skb);
void tcp_read_more(struct sock* sk);                // the program has read: open the window
u32 tcp_select_window(struct sock* sk);

// tcp_input.c
void tcp_check_overtaken(struct sock* sk);
void tcp_enter_loss(struct sock* sk);

// tcp_cong.c
void tcp_cubic_loss(struct tcp_sock* tp);
void tcp_cubic_avoid(struct tcp_sock* tp, u32 acked);

// tcp_timer.c
void tcp_timers_init(struct sock* sk);
void tcp_set_timer(struct sock* sk, struct tcp_timer* timer, u64 delay);
void tcp_stop_timer(struct sock* sk, struct tcp_timer* timer);
void tcp_stop_timers(struct sock* sk);
void tcp_start_keepalive(struct sock* sk);

#endif // _TCP_H

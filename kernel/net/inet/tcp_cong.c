#include "tcp.h"

// How fast to send: CUBIC [RFC 9438]. After a loss, the window grows as a cubic function of
// the time, with its flat part where the loss was: it comes near to that quickly, stays there
// for a while, and then looks for more. Times are in ms here, and windows in segments.

#define BETA 717                    // of 1024: what is left after a loss

static u32 cube_root(u64 value) {
    u32 low = 0, high = 2642245;

    while (low < high) {
        u64 middle = (low + high + 1) / 2;

        if (middle * middle * middle <= value)
            low = middle;
        else
            high = middle - 1;
    }

    return low;
}

void tcp_cubic_loss(struct tcp_sock* tp) {
    // A second loss before the old window was reached: somebody else needs room
    tp->cubic_wmax = tp->cwnd < tp->cubic_wmax ? tp->cwnd * (1024 + BETA) / 2048 : tp->cwnd;
    tp->cubic_epoch = 0;
    tp->ssthresh = tp->cwnd * BETA / 1024;

    if (tp->ssthresh < 2)
        tp->ssthresh = 2;
}

// The number of confirmed segments after which the window grows by one
static u32 cubic_count(struct tcp_sock* tp, u32 acked) {
    u64 now = timer_ticks();

    if (!tp->cubic_epoch) {
        tp->cubic_epoch = now;
        tp->cubic_cnt = 0;

        if (tp->cwnd < tp->cubic_wmax) {
            // K = cbrt((wmax - cwnd) / 0.4) seconds
            tp->cubic_k = cube_root((u64)(tp->cubic_wmax - tp->cwnd) * 2500000000ULL);
            tp->cubic_origin = tp->cubic_wmax;
        } else {
            tp->cubic_k = 0;
            tp->cubic_origin = tp->cwnd;
        }
    }

    tp->cubic_cnt += acked;

    i64 t = now - tp->cubic_epoch + (tp->srtt_us >> 3) / 1000 - tp->cubic_k;

    // Larger numbers would overflow, and mean the same
    if (t > 1000000)
        t = 1000000;

    // 0.4 * t^3, with t in ms
    i64 target = tp->cubic_origin + t * t / 1000 * t * 2 / 5 / 1000000;
    u32 count = target > (i64)tp->cwnd ? tp->cwnd / (u32)(target - tp->cwnd) : 100 * tp->cwnd;

    // Never slower than the old way (Reno), which would get this far:
    // W = wmax * beta + 0.53 * t / rtt
    u32 rtt = (tp->srtt_us >> 3) / 1000 ? (tp->srtt_us >> 3) / 1000 : 1;
    u64 reno = (u64)tp->cubic_origin * BETA / 1024 + (now - tp->cubic_epoch) * 53 / 100 / rtt;

    if (reno > tp->cwnd && tp->cwnd / (reno - tp->cwnd) < count)
        count = tp->cwnd / (reno - tp->cwnd);

    return count < 2 ? 2 : count;
}

void tcp_cubic_avoid(struct tcp_sock* tp, u32 acked) {
    // If the program has not used the window, nobody knows whether more would work
    bool slow_start = tp->cwnd < tp->ssthresh;

    if (slow_start ? tp->cwnd >= 2 * tp->max_out : tp->max_out < tp->cwnd) return;

    if (slow_start) {
        u32 more = tp->ssthresh - tp->cwnd < acked ? tp->ssthresh - tp->cwnd : acked;

        tp->cwnd += more;
        acked -= more;

        if (!acked) return;
    }

    u32 count = cubic_count(tp, acked);

    tp->cwnd_cnt += acked;

    if (tp->cwnd_cnt >= count) {
        tp->cwnd += tp->cwnd_cnt / count;
        tp->cwnd_cnt %= count;
    }
}

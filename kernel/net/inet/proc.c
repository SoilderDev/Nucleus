#include <nucleus/fs/seq_file.h>
#include <nucleus/net/inet_sock.h>

#define COUNT(array) (sizeof(array) / sizeof((array)[0]))

// Files in /proc/net that belong to no single protocol

static void put_end(struct seq_file* m, const struct in6_addr* address, be16_t port, bool v6) {
    if (v6)
        seq_printf(m, "%08X%08X%08X%08X:%04X ", address->s6_addr32[0], address->s6_addr32[1], address->s6_addr32[2],
                   address->s6_addr32[3], ntohs(port));
    else
        seq_printf(m, "%08X:%04X ", in6_to_v4(address), ntohs(port));
}

// The columns that all kinds of sockets have
void inet_seq_sock(struct seq_file* m, const struct sock* sk, u32 slot, u32 tx, u32 rx, u32 timer, u32 expires,
                   u32 retransmits, u32 probes) {
    const struct inet_sock* inet = inet_sk(sk);

    seq_printf(m, "%4u: ", slot);
    put_end(m, &inet->rcv_saddr, inet->sport, sk_is_v6(sk));
    put_end(m, &inet->daddr, inet->dport, sk_is_v6(sk));
    seq_printf(m, "%02X %08X:%08X %02X:%08X %08X %5u %8u %llu", sk->state, tx, rx, timer, expires, retransmits, sk->uid,
               probes, sk->ino);
}

static void put_line(struct seq_file* m, cstr title, const cstr* names, const u64* values, u32 count) {
    seq_printf(m, "%s:", title);

    for (u32 i = 0; i < count; i++)
        seq_printf(m, " %s", names[i]);

    seq_printf(m, "\n%s:", title);

    for (u32 i = 0; i < count; i++)
        seq_printf(m, " %llu", values[i]);

    seq_puts(m, "\n");
}

#define COUNTER(id) __atomic_load_n(&snmp_counters[id], __ATOMIC_RELAXED)

// The counters are for both families together
static const cstr ip_names[] = {
    "InReceives", "InHdrErrors", "InAddrErrors", "ForwDatagrams", "InUnknownProtos", "InDiscards", "InDelivers",
    "OutRequests", "OutDiscards", "OutNoRoutes", "ReasmTimeout", "ReasmReqds", "ReasmOKs", "ReasmFails", "FragOKs",
    "FragFails", "FragCreates",
};

void snmp_seq_show(struct seq_file* m) {
    static const cstr icmp_names[] = { "InMsgs", "InErrors", "OutMsgs" };
    static const cstr udp_names[] = {
        "InDatagrams", "NoPorts", "InErrors", "OutDatagrams", "RcvbufErrors", "InCsumErrors",
    };
    u32 used, waiting;
    u32 used6, waiting6;

    seq_puts(m, "Ip: Forwarding DefaultTTL");

    for (u32 i = 0; i < COUNT(ip_names); i++)
        seq_printf(m, " %s", ip_names[i]);

    seq_printf(m, "\nIp: %d %d", net_sysctls.ip_forward ? 1 : 2, net_sysctls.ip_default_ttl);

    for (u32 i = 0; i < COUNT(ip_names); i++)
        seq_printf(m, " %llu", COUNTER(IP_INRECEIVES + i));

    seq_puts(m, "\n");
    put_line(m, "Icmp", icmp_names, &snmp_counters[ICMP_INMSGS], COUNT(icmp_names));

    tcp_count(false, &used, &waiting);
    tcp_count(true, &used6, &waiting6);
    seq_puts(m, "Tcp: RtoAlgorithm RtoMin RtoMax MaxConn ActiveOpens PassiveOpens AttemptFails EstabResets CurrEstab "
                "InSegs OutSegs RetransSegs InErrs OutRsts\n");
    seq_printf(m, "Tcp: 1 200 120000 -1 %llu %llu %llu %llu %u %llu %llu %llu %llu %llu\n", COUNTER(TCP_ACTIVEOPENS),
               COUNTER(TCP_PASSIVEOPENS), COUNTER(TCP_ATTEMPTFAILS), COUNTER(TCP_ESTABRESETS), used + used6,
               COUNTER(TCP_INSEGS), COUNTER(TCP_OUTSEGS), COUNTER(TCP_RETRANSSEGS), COUNTER(TCP_INERRS),
               COUNTER(TCP_OUTRSTS));
    put_line(m, "Udp", udp_names, &snmp_counters[UDP_INDATAGRAMS], COUNT(udp_names));
}

void snmp6_seq_show(struct seq_file* m) {
    for (u32 i = 0; i < COUNT(ip_names); i++)
        seq_printf(m, "Ip6%-29s\t%llu\n", ip_names[i], COUNTER(IP_INRECEIVES + i));
}

void inet_sockstat_show(struct seq_file* m) {
    u32 used, waiting;

    tcp_count(false, &used, &waiting);
    seq_printf(m, "TCP: inuse %u orphan 0 tw %u alloc %u mem 0\n", used, waiting, used + waiting);
    seq_printf(m, "UDP: inuse %u mem 0\nUDPLITE: inuse 0\nRAW: inuse %u\nFRAG: inuse 0 memory 0\n", udp_count(false),
               raw_count(false));
}

void inet6_sockstat_show(struct seq_file* m) {
    u32 used, waiting;

    tcp_count(true, &used, &waiting);
    seq_printf(m, "TCP6: inuse %u\nUDP6: inuse %u\nUDPLITE6: inuse 0\nRAW6: inuse %u\nFRAG6: inuse 0 memory 0\n", used,
               udp_count(true), raw_count(true));
}

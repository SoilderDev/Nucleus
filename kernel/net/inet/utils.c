#include <nucleus/stdio.h>
#include <nucleus/net/ip.h>
#include <nucleus/net/socket.h>

// Addresses, checksums, and the variables that belong to no single protocol

const struct in6_addr in6addr_any;
const struct in6_addr in6addr_loopback = { .s6_addr = { [15] = 1 } };
const struct in6_addr in6addr_allnodes = { .s6_addr = { 0xFF, 0x02, [15] = 1 } };
const struct in6_addr in6addr_allrouters = { .s6_addr = { 0xFF, 0x02, [15] = 2 } };

const struct net_protocol* inet_protos[IPPROTO_MAX];
const struct net_protocol* inet6_protos[IPPROTO_MAX];
u64 snmp_counters[SNMP_MIB_MAX];

struct net_sysctls net_sysctls = {
    .ip_default_ttl = IP_DEFAULT_TTL,
    .icmp_echo_ignore_broadcasts = 1,
    .local_port_range = { 32768, 60999 },
    .ping_group_range = { 0, 0x7FFFFFFF },
    .tcp_syn_retries = 6,
    .tcp_synack_retries = 5,
    .tcp_retries2 = 15,
    .tcp_fin_timeout = 60,
    .tcp_keepalive_time = 7200,
    .tcp_keepalive_intvl = 75,
    .tcp_keepalive_probes = 9,
    .tcp_sack = 1,
    .tcp_timestamps = 1,
    .tcp_window_scaling = 1,
    .tcp_max_syn_backlog = 1024,
    .unprivileged_port_start = 1024,
    .conf6 = { .accept_ra = 1, .accept_dad = 1, .autoconf = 1, .hop_limit = 64, .accept_ra_defrtr = 1,
               .accept_ra_pinfo = 1 },
    .all6 = { .accept_ra = 1, .accept_dad = 1, .autoconf = 1, .hop_limit = 64, .accept_ra_defrtr = 1,
              .accept_ra_pinfo = 1 },
};

void inet_add_protocol(const struct net_protocol* prot, u8 protocol) {
    __atomic_store_n(&inet_protos[protocol], prot, __ATOMIC_RELEASE);
}

void inet6_add_protocol(const struct net_protocol* prot, u8 protocol) {
    __atomic_store_n(&inet6_protos[protocol], prot, __ATOMIC_RELEASE);
}

bool ipv6_prefix_equal(const struct in6_addr* a, const struct in6_addr* b, u32 length) {
    u32 words = length / 32, bits = length % 32;

    for (u32 i = 0; i < words; i++) {
        if (a->s6_addr32[i] != b->s6_addr32[i]) return false;
    }

    return !bits || !((a->s6_addr32[words] ^ b->s6_addr32[words]) & htonl(~0U << (32 - bits)));
}

struct in6_addr ipv6_addr_prefix(const struct in6_addr* address, u32 length) {
    struct in6_addr out = *address;

    for (u32 i = 0; i < 4; i++) {
        if (length < 32)
            out.s6_addr32[i] &= length ? htonl(~0U << (32 - length)) : 0;

        length = length < 32 ? 0 : length - 32;
    }

    return out;
}

char* inet_ntop(const struct in6_addr* address, char* text) {
    const u8* b = address->s6_addr;

    if (ipv6_addr_v4mapped(address)) {
        sprintf(text, "%u.%u.%u.%u", b[12], b[13], b[14], b[15]);
        return text;
    }

    // The longest row of at least two zeros becomes "::"
    int best = -1, best_length = 1;

    for (int i = 0; i < 8; i++) {
        int length = 0;

        while (i + length < 8 && !address->s6_addr16[i + length])
            length++;

        if (length > best_length) {
            best = i;
            best_length = length;
        }
    }

    char* out = text;

    for (int i = 0; i < 8; i++) {
        if (i == best) {
            out += sprintf(out, "::");
            i += best_length - 1;
        } else {
            out += sprintf(out, i && i != best + (best < 0 ? 0 : best_length) ? ":%x" : "%x",
                           ntohs(address->s6_addr16[i]));
        }
    }

    *out = '\0';

    return text;
}

be16_t inet_csum_magic(const struct in6_addr* saddr, const struct in6_addr* daddr, u32 length, u8 proto, u32 sum) {
    // The parts of ::ffff:1.2.3.4 before the IPv4 address do not count
    if (ipv6_addr_v4mapped(daddr)) {
        sum = csum_add(csum_add(sum, in6_to_v4(saddr)), in6_to_v4(daddr));
    } else {
        for (int i = 0; i < 4; i++)
            sum = csum_add(csum_add(sum, saddr->s6_addr32[i]), daddr->s6_addr32[i]);
    }

    return csum_fold(csum_add(csum_add(sum, htonl(length)), htonl(proto)));
}

bool inet_checksum_bad(struct sk_buff* skb, u8 proto) {
    if (skb->ip_summed != CHECKSUM_NONE) return false;

    const struct inet_skb_parm* parm = IPCB(skb);

    if (inet_csum_magic(&parm->saddr, &parm->daddr, skb->len, proto, csum_partial(skb->data, skb->len, 0)))
        return true;

    skb->ip_summed = CHECKSUM_UNNECESSARY;

    return false;
}

void ip_mc_map(const struct in6_addr* group, u8* ha) {
    if (ipv6_addr_v4mapped(group)) {
        ha[0] = 0x01;
        ha[1] = 0x00;
        ha[2] = 0x5E;
        ha[3] = group->s6_addr[13] & 0x7F;
        ha[4] = group->s6_addr[14];
        ha[5] = group->s6_addr[15];
    } else {
        ha[0] = ha[1] = 0x33;
        memcpy(ha + 2, group->s6_addr + 12, 4);
    }
}

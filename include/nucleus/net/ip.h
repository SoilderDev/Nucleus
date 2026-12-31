#ifndef _IP_H
#define _IP_H

#include <nucleus/errno.h>
#include <nucleus/net/net_namespace.h>
#include <nucleus/net/netdevice.h>
#include <nucleus/net/sock.h>
#include <nucleus/util/byteorder.h>
#include <nucleus/util/rcu.h>

// IPv4 and IPv6. What does not depend on the format of the headers is the same code for
// both: addresses of interfaces, routes, fragments, and the lookup of sockets. There, an
// IPv4 address is an IPv6 address of the form ::ffff:1.2.3.4, as in IPv6 sockets.

#define IPPROTO_IP      0
#define IPPROTO_ICMP    1
#define IPPROTO_IGMP    2
#define IPPROTO_TCP     6
#define IPPROTO_UDP     17
#define IPPROTO_IPV6    41
#define IPPROTO_ICMPV6  58
#define IPPROTO_RAW     255
#define IPPROTO_MAX     256

#define NEXTHDR_HOP      0
#define NEXTHDR_ROUTING  43
#define NEXTHDR_FRAGMENT 44
#define NEXTHDR_AUTH     51
#define NEXTHDR_NONE     59
#define NEXTHDR_DEST     60

struct in_addr {
    be32_t s_addr;
};

struct in6_addr {
    union {
        u8 s6_addr[16];
        be16_t s6_addr16[8];
        be32_t s6_addr32[4];
    };
};

struct sockaddr_in {
    sa_family_t sin_family;
    be16_t sin_port;
    struct in_addr sin_addr;
    u8 sin_zero[8];
};

struct sockaddr_in6 {
    sa_family_t sin6_family;
    be16_t sin6_port;
    be32_t sin6_flowinfo;
    struct in6_addr sin6_addr;
    u32 sin6_scope_id;
};

#define SIN6_LEN_RFC2133 24         // without the scope

struct iphdr {
    u8 ihl : 4, version : 4;
    u8 tos;
    be16_t tot_len;
    be16_t id;
    be16_t frag_off;
    u8 ttl;
    u8 protocol;
    be16_t check;
    be32_t saddr, daddr;
};

#define IP_DF     0x4000
#define IP_MF     0x2000
#define IP_OFFSET 0x1FFF

struct ipv6hdr {
    u8 priority : 4, version : 4;
    u8 flow_lbl[3];
    be16_t payload_len;
    u8 nexthdr;
    u8 hop_limit;
    struct in6_addr saddr, daddr;
};

struct frag_hdr {
    u8 nexthdr;
    u8 reserved;
    be16_t frag_off;                // in units of 8, with IP6_MF in the lowest bit
    be32_t identification;
};

#define IP6_MF         0x0001
#define IPV6_MIN_MTU   1280
#define IPV4_MIN_MTU   68
#define IP_DEFAULT_TTL 64

#define INADDR_ANY       0U
#define INADDR_BROADCAST 0xFFFFFFFFU

static inline struct iphdr* ip_hdr(const struct sk_buff* skb) {
    return skb_network_header(skb);
}

static inline struct ipv6hdr* ipv6_hdr(const struct sk_buff* skb) {
    return skb_network_header(skb);
}

// Addresses --------------------------------------------------------------------------

static inline bool ipv4_is_multicast(be32_t address) {
    return (address & htonl(0xF0000000)) == htonl(0xE0000000);
}

static inline bool ipv4_is_loopback(be32_t address) {
    return (address & htonl(0xFF000000)) == htonl(0x7F000000);
}

static inline bool ipv4_is_linklocal(be32_t address) {
    return (address & htonl(0xFFFF0000)) == htonl(0xA9FE0000);
}

static inline be32_t inet_make_mask(u32 length) {
    return length ? htonl(~0U << (32 - length)) : 0;
}

extern const struct in6_addr in6addr_any, in6addr_loopback, in6addr_allnodes, in6addr_allrouters;

static inline bool ipv6_addr_equal(const struct in6_addr* a, const struct in6_addr* b) {
    return !((a->s6_addr32[0] ^ b->s6_addr32[0]) | (a->s6_addr32[1] ^ b->s6_addr32[1]) |
             (a->s6_addr32[2] ^ b->s6_addr32[2]) | (a->s6_addr32[3] ^ b->s6_addr32[3]));
}

static inline bool ipv6_addr_v4mapped(const struct in6_addr* a) {
    return !(a->s6_addr32[0] | a->s6_addr32[1] | (a->s6_addr32[2] ^ htonl(0xFFFF)));
}

// Neither :: nor 0.0.0.0
static inline bool inet_addr_any(const struct in6_addr* a) {
    return !(a->s6_addr32[0] | a->s6_addr32[1] | a->s6_addr32[3]) &&
           (!a->s6_addr32[2] || a->s6_addr32[2] == htonl(0xFFFF));
}

static inline bool ipv6_addr_is_multicast(const struct in6_addr* a) {
    return a->s6_addr[0] == 0xFF;
}

static inline bool ipv6_addr_is_linklocal(const struct in6_addr* a) {
    return a->s6_addr[0] == 0xFE && (a->s6_addr[1] & 0xC0) == 0x80;
}

static inline bool ipv6_addr_is_loopback(const struct in6_addr* a) {
    return ipv6_addr_equal(a, &in6addr_loopback);
}

// Needs an interface to be complete
static inline bool ipv6_addr_needs_scope(const struct in6_addr* a) {
    return ipv6_addr_is_linklocal(a) ||
           (ipv6_addr_is_multicast(a) && ((a->s6_addr[1] & 0xF) == 1 || (a->s6_addr[1] & 0xF) == 2));
}

static inline struct in6_addr v4_to_in6(be32_t address) {
    return (struct in6_addr) { .s6_addr32 = { 0, 0, htonl(0xFFFF), address } };
}

static inline be32_t in6_to_v4(const struct in6_addr* a) {
    return a->s6_addr32[3];
}

static inline bool inet_addr_is_multicast(const struct in6_addr* a) {
    return ipv6_addr_v4mapped(a) ? ipv4_is_multicast(in6_to_v4(a)) : ipv6_addr_is_multicast(a);
}

// Whether the first `length` bits are the same
bool ipv6_prefix_equal(const struct in6_addr* a, const struct in6_addr* b, u32 length);
struct in6_addr ipv6_addr_prefix(const struct in6_addr* address, u32 length);
// As text, in a buffer of at least INET_ADDR_TEXT bytes
#define INET_ADDR_TEXT 48
char* inet_ntop(const struct in6_addr* address, char* text);

// What an interface has ----------------------------------------------------------------

#define RT_SCOPE_UNIVERSE 0
#define RT_SCOPE_LINK     253
#define RT_SCOPE_HOST     254
#define RT_SCOPE_NOWHERE  255

#define IFA_F_SECONDARY      0x01
#define IFA_F_NODAD          0x02
#define IFA_F_OPTIMISTIC     0x04
#define IFA_F_DADFAILED      0x08
#define IFA_F_HOMEADDRESS    0x10
#define IFA_F_DEPRECATED     0x20
#define IFA_F_TENTATIVE      0x40
#define IFA_F_PERMANENT      0x80
#define IFA_F_MANAGETEMPADDR 0x100
#define IFA_F_NOPREFIXROUTE  0x200
#define INFINITY_LIFE_TIME   0xFFFFFFFFU

struct inet_ifaddr {
    struct list_head node;          // changes with rtnl_lock(), read with RCU
    struct net_device* dev;
    int family;
    struct in6_addr local;          // the address itself
    struct in6_addr address;        // the other end of a point-to-point link, or the same
    be32_t broadcast;
    u32 prefix_len;                 // 32 or 128 at most, by family
    u32 flags;                      // IFA_F_*
    u8 scope;
    u8 proto;
    char label[IFNAMSIZ];
    u32 valid_lft, preferred_lft;   // seconds from tstamp on
    u64 cstamp, tstamp;             // ticks
    u8 dad_probes;                  // still to send
    u64 dad_next;                   // tick of the next step, or 0
    struct rcu_head rcu;
};

// A multicast group that somebody on this interface has joined
struct ip_mc_list {
    struct list_head node;
    struct in6_addr addr;
    struct in_device* in_dev;
    u32 users;
    bool gone;
    u32 unsolicited;                // reports to send on our own
    bool reporter;                  // we were the last to answer for this group
    struct soft_timer timer;
    u32 refs;
};

struct ipv6_devconf {
    int disable_ipv6, forwarding, accept_ra, accept_dad, autoconf, hop_limit, use_tempaddr, addr_gen_mode;
    int accept_ra_defrtr, accept_ra_pinfo;
    u32 mtu6;                       // from routers, or 0
};

struct in_device {
    struct net_device* dev;
    struct list_head addrs;         // of inet_ifaddr, both families
    struct list_head mc_list;       // of ip_mc_list
    spinlock_t mc_lock;
    struct ipv6_devconf cnf6;
    u32 rs_probes;                  // router solicitations still to send
    u64 rs_next;
    bool ra_received;
    u32 reachable_time, retrans_time;       // ms, from routers or the default
    struct rcu_head rcu;
};

static inline struct in_device* in_dev_get_rcu(const struct net_device* dev) {
    return rcu_dereference(((struct net_device*)dev)->ip_ptr);
}

int inet_insert_ifaddr(struct inet_ifaddr* ifa);    // these with rtnl_lock(); owns it
void inet_del_ifaddr(struct inet_ifaddr* ifa);
struct inet_ifaddr* inet_find_ifaddr(struct net_device* dev, const struct in6_addr* local, int prefix_len);
void inet_ifaddr_changed(struct inet_ifaddr* ifa);  // new flags or lifetimes: tells programs
struct inet_ifaddr* inet_alloc_ifaddr(struct net_device* dev, int family);
// Whose address this is, or NULL. With `dev`, only there. Tentative ones do not count.
struct net_device* inet_addr_dev(const struct net* net, const struct in6_addr* address, struct net_device* dev);
be32_t inet_select_addr(struct net_device* dev, be32_t dst, u8 scope);
int ipv6_dev_get_saddr(struct net_device* dev, const struct in6_addr* daddr, struct in6_addr* saddr);
int ipv6_get_lladdr(struct net_device* dev, struct in6_addr* address);
int devinet_ioctl(struct net* net, u64 cmd, void* arg);
int inet6_ioctl(struct net* net, u64 cmd, void* arg);        // the same numbers with other structures
void inet_verify_work(u64 when);            // something has to be done at this tick

// Multicast, with sleeping allowed
int ip_mc_join(struct net_device* dev, const struct in6_addr* group);
void ip_mc_leave(struct net_device* dev, const struct in6_addr* group);
bool ip_check_mc(struct net_device* dev, const struct in6_addr* group);
void ip_mc_heard_query(struct in_device* in_dev, int family, const struct in6_addr* group, u32 max_ms);
void ip_mc_heard_report(struct in_device* in_dev, const struct in6_addr* group);
void igmp_send(struct ip_mc_list* mc, bool leave);

// Routes -------------------------------------------------------------------------------

#define RTN_UNSPEC      0
#define RTN_UNICAST     1
#define RTN_LOCAL       2
#define RTN_BROADCAST   3
#define RTN_ANYCAST     4
#define RTN_MULTICAST   5
#define RTN_BLACKHOLE   6
#define RTN_UNREACHABLE 7
#define RTN_PROHIBIT    8
#define RTN_MAX         11

#define RTPROT_REDIRECT 1
#define RTPROT_KERNEL   2
#define RTPROT_BOOT     3
#define RTPROT_STATIC   4
#define RTPROT_RA       9

#define RT_TABLE_UNSPEC  0
#define RT_TABLE_DEFAULT 253
#define RT_TABLE_MAIN    254
#define RT_TABLE_LOCAL   255

#define RTNH_F_DEAD     1
#define RTNH_F_ONLINK   4
#define RTNH_F_LINKDOWN 16

struct fib_info {
    struct net* net;                // that of dev if it is not set
    struct list_head node;          // changes with rtnl_lock(), read with RCU
    int family;
    u32 table;
    struct in6_addr dst;
    u32 dst_len;                    // counted for its family
    struct in6_addr gateway;        // :: for none
    struct net_device* dev;         // NULL for unreachable and the like
    struct in6_addr prefsrc;
    u8 type, scope, protocol, tos;
    u32 flags;                      // RTNH_F_ONLINK
    u32 metric;
    u32 mtu, advmss, hoplimit;      // or 0
    u64 expires;                    // tick, or 0
    struct rcu_head rcu;
};

// What to look for, and what is known about the packet
struct flowi {
    struct net* net;
    struct in6_addr saddr, daddr;
    int oif;
    u8 proto, tos;
    be16_t sport, dport;
    u32 mark;
};

static inline int flow_family(const struct flowi* fl) {
    return ipv6_addr_v4mapped(&fl->daddr) ? AF_INET : AF_INET6;
}

// The result of a lookup
struct dst_entry {
    u32 refs;
    struct net_device* dev;         // where the packet goes, with a reference
    int loop_iif;                   // see struct sk_buff
    struct in6_addr gateway;        // the next machine, or :: if it is the destination
    u8 type;                        // RTN_*
    u32 genid;                      // of the routes when it was found
    u32 mtu;                        // of the path, if it is known to be smaller, or 0
    u64 mtu_expires;
    u32 advmss, hoplimit;           // of the route, or 0
};

int fib_add(const struct fib_info* config, u16 nlflags);    // with rtnl_lock(); NLM_F_*
int fib_del(const struct fib_info* config);
void fib_flush_net(const struct net* net);
void fib_flush_dev(struct net_device* dev, bool all);
void fib_flush_addr(struct net_device* dev, const struct in6_addr* prefsrc);
// The best route, or a negative error. Until the caller sleeps.
int fib_lookup(const struct flowi* fl, struct fib_info** out);
int fib_table_lookup(u32 table, const struct flowi* fl, struct fib_info** out);
extern struct list_head fib_list;   // of all namespaces;  // sorted by table, prefix and metric
int ip_rt_ioctl(struct net* net, u64 cmd, void* arg);
int inet6_rt_ioctl(struct net* net, u64 cmd, void* arg);

// Finds the way for a packet of this machine, and fills in fl->saddr if it is not set
int route_output(struct flowi* fl, struct dst_entry** out);
// For a packet that arrived. The result says whether it is for us, or where it goes.
int route_input(struct sk_buff* skb, const struct in6_addr* saddr, const struct in6_addr* daddr, u8 tos,
                struct dst_entry** out);
void dst_release(struct dst_entry* dst);
struct dst_entry* dst_alloc(struct net_device* dev, u8 type);
void fib_expire(u64 now, u64* next);
u8 inet_addr_type(struct net* net, const struct in6_addr* address, struct net_device* dev);  // RTN_*
bool dst_check(const struct dst_entry* dst);        // still valid
u32 dst_mtu(const struct dst_entry* dst);
// Routers have told us that packets to this address must not be larger
void ip_update_pmtu(const struct net* net, const struct in6_addr* daddr, u32 mtu);
void rt_cache_flush(void);

static inline struct dst_entry* dst_hold(struct dst_entry* dst) {
    __atomic_add_fetch(&dst->refs, 1, __ATOMIC_RELAXED);
    return dst;
}

// Neighbours: which hardware address belongs to an IP address ------------------------

#define NUD_INCOMPLETE 0x01
#define NUD_REACHABLE  0x02
#define NUD_STALE      0x04
#define NUD_DELAY      0x08
#define NUD_PROBE      0x10
#define NUD_FAILED     0x20
#define NUD_NOARP      0x40
#define NUD_PERMANENT  0x80
#define NUD_NONE       0x00
#define NUD_CONNECTED  (NUD_PERMANENT | NUD_NOARP | NUD_REACHABLE)
#define NUD_VALID      (NUD_CONNECTED | NUD_STALE | NUD_DELAY | NUD_PROBE)

#define NTF_ROUTER 0x80

struct neighbour {
    struct list_head node;          // neigh_lock
    struct in6_addr key;
    struct net_device* dev;
    u32 refs;
    bool dead;
    spinlock_t lock;                // for the rest
    u8 state;                       // NUD_*
    u8 flags;                       // NTF_*
    u8 ha[MAX_ADDR_LEN];
    u32 probes;
    u64 confirmed, updated, used;   // ticks
    struct sk_buff_head queue;      // packets that wait for the address
    struct soft_timer timer;
};

struct neighbour* neigh_lookup(const struct in6_addr* key, struct net_device* dev, bool create);
void neigh_release(struct neighbour* n);
// Sends a packet to it, when its address is known. Takes the packet.
int neigh_output(struct neighbour* n, struct sk_buff* skb);

#define NEIGH_UPDATE_F_OVERRIDE  0x1        // replaces another address
#define NEIGH_UPDATE_F_ISROUTER  0x2
#define NEIGH_UPDATE_F_ROUTER    0x4        // and that is known
#define NEIGH_UPDATE_F_ADMIN     0x8

// News about an address. `ha` can be NULL.
void neigh_update(struct neighbour* n, const u8* ha, u8 state, u32 flags);
void neigh_confirm(const struct in6_addr* key, struct net_device* dev);     // it answers
void neigh_flush_dev(struct net_device* dev);
void neigh_for_each(void (*func)(struct neighbour* n, void* arg), void* arg);
int neigh_delete(const struct in6_addr* key, struct net_device* dev);
int arp_ioctl(struct net* net, u64 cmd, void* arg);

// Ask for an address. `ha` is where it was before, or NULL.
void arp_solicit(struct neighbour* n, const u8* ha);
void ndisc_send_ns(struct net_device* dev, const struct in6_addr* target, const struct in6_addr* daddr,
                   const struct in6_addr* saddr, const u8* ha);
void ndisc_send_na(struct net_device* dev, const struct in6_addr* daddr, const struct in6_addr* target,
                   bool solicited, bool override);
void ndisc_send_rs(struct net_device* dev);
int ndisc_rcv(struct sk_buff* skb);
void arp_send_gratuitous(struct net_device* dev, be32_t address);
void ip_mc_map(const struct in6_addr* group, u8* ha);


// Transport protocols ------------------------------------------------------------------

struct net_protocol {
    int (*handler)(struct sk_buff* skb);        // owns the packet
    // An ICMP message about a packet we sent. `skb` starts with what was behind its IP
    // header, and `info` is the MTU, or the place of the error.
    void (*err_handler)(struct sk_buff* skb, const struct in6_addr* saddr, const struct in6_addr* daddr, u8 type,
                        u8 code, u32 info);
};

extern const struct net_protocol* inet_protos[IPPROTO_MAX];
extern const struct net_protocol* inet6_protos[IPPROTO_MAX];
void inet_add_protocol(const struct net_protocol* prot, u8 protocol);
void inet6_add_protocol(const struct net_protocol* prot, u8 protocol);

// What the transport protocols need to know about a packet that arrived. In skb->cb.
struct inet_skb_parm {
    struct in6_addr saddr, daddr;
    int iif;
    u8 family;                      // 4 or 6
    u8 ttl, tos;
    u32 nhoff;                      // IPv6: where the number of the protocol was
    u32 frag_max;                   // the largest fragment, or 0
};

#define IPCB(skb) ((struct inet_skb_parm*)(skb)->cb)

// Sum over the addresses, for UDP, TCP and ICMPv6
be16_t inet_csum_magic(const struct in6_addr* saddr, const struct in6_addr* daddr, u32 length, u8 proto, u32 sum);
// Whether the checksum of a packet that arrived is wrong
bool inet_checksum_bad(struct sk_buff* skb, u8 proto);

// How to send
struct ip_options {
    int ttl;                        // -1: the default
    u8 tos;
    bool dont_fragment;
    bool mc_loop;                   // members of a group on this machine get it, too
};

// Puts the IP header in front and sends it over the route. Takes the packet.
int ip_xmit(struct sock* sk, struct sk_buff* skb, const struct flowi* fl, struct dst_entry* dst,
            const struct ip_options* opt);
int ip_local_out(struct sk_buff* skb);              // with a complete IPv4 header
void ip_loop_copy(struct sk_buff* skb);             // a copy for the members of a group on this machine
bool ip_nexthop(const struct sk_buff* skb, struct in6_addr* next);
be16_t ip_next_id(void);
int ip_output(struct sk_buff* skb);
int ip6_output(struct sk_buff* skb);
int ip_finish_output(struct sk_buff* skb);          // to the neighbour
// Gives the inside of a packet for this machine to the sockets and protocols
void ip_deliver(struct sk_buff* skb, u8 proto);
int ip_rcv(struct sk_buff* skb, struct net_device* dev, struct packet_type* pt);
int ipv6_rcv(struct sk_buff* skb, struct net_device* dev, struct packet_type* pt);

struct frag_key {
    struct in6_addr saddr, daddr;
    u32 id;
    u32 proto;
    int iif;
};

// Takes a fragment whose data starts at skb->data, and returns the whole packet once it is
// there. Its header is that of the first fragment.
struct sk_buff* ip_frag_queue(struct sk_buff* skb, const struct frag_key* key, u32 offset, bool more);
void ip_frag_flush(struct net_device* dev);

// ICMP
struct icmphdr {
    u8 type, code;
    be16_t checksum;
    union {
        struct { be16_t id, sequence; } echo;
        be32_t gateway;
        struct { be16_t unused, mtu; } frag;
        be32_t info;
        u8 bytes[4];
    } un;
};

#define ICMP_ECHOREPLY      0
#define ICMP_DEST_UNREACH   3
#define ICMP_REDIRECT       5
#define ICMP_ECHO           8
#define ICMP_TIME_EXCEEDED  11
#define ICMP_PARAMETERPROB  12
#define ICMP_TIMESTAMP      13
#define NR_ICMP_TYPES       18

#define ICMP_NET_UNREACH    0
#define ICMP_HOST_UNREACH   1
#define ICMP_PROT_UNREACH   2
#define ICMP_PORT_UNREACH   3
#define ICMP_FRAG_NEEDED    4
#define ICMP_PKT_FILTERED   13
#define NR_ICMP_UNREACH     15
#define ICMP_EXC_TTL        0
#define ICMP_EXC_FRAGTIME   1

#define ICMPV6_DEST_UNREACH 1
#define ICMPV6_PKT_TOOBIG   2
#define ICMPV6_TIME_EXCEED  3
#define ICMPV6_PARAMPROB    4
#define ICMPV6_ECHO_REQUEST 128
#define ICMPV6_ECHO_REPLY   129
#define ICMPV6_MGM_QUERY    130
#define ICMPV6_MGM_REPORT   131
#define ICMPV6_MGM_DONE     132
#define NDISC_ROUTER_SOLICITATION     133
#define NDISC_ROUTER_ADVERTISEMENT    134
#define NDISC_NEIGHBOUR_SOLICITATION  135
#define NDISC_NEIGHBOUR_ADVERTISEMENT 136
#define NDISC_REDIRECT                137

#define ICMPV6_NOROUTE       0
#define ICMPV6_ADM_PROHIBITED 1
#define ICMPV6_ADDR_UNREACH  3
#define ICMPV6_PORT_UNREACH  4
#define ICMPV6_EXC_HOPLIMIT  0
#define ICMPV6_EXC_FRAGTIME  1
#define ICMPV6_HDR_FIELD     0
#define ICMPV6_UNK_NEXTHDR   1
#define ICMPV6_UNK_OPTION    2

// Tells the sender of a packet what is wrong with it. The packet stays with the caller.
void icmp_send(struct sk_buff* skb, u8 type, u8 code, u32 info);
bool icmp_may_send(void);
// The same error for both
enum icmp_error { ICMP_ERR_PORT, ICMP_ERR_HOST, ICMP_ERR_TTL, ICMP_ERR_TOOBIG, ICMP_ERR_NOROUTE, ICMP_ERR_REASSEMBLY };
void icmp_send_error(struct sk_buff* skb, enum icmp_error error, u32 mtu);
// The error number for programs. Returns whether it ends a connection.
bool icmp_convert(int family, u8 type, u8 code, int* error);
void icmp6_send_packet(struct net_device* dev, struct sk_buff* skb, const struct in6_addr* saddr,
                       const struct in6_addr* daddr, int hop_limit);

// Counters of /proc/net/snmp
enum snmp_mib {
    IP_INRECEIVES, IP_INHDRERRORS, IP_INADDRERRORS, IP_FORWDATAGRAMS, IP_INUNKNOWNPROTOS, IP_INDISCARDS,
    IP_INDELIVERS, IP_OUTREQUESTS, IP_OUTDISCARDS, IP_OUTNOROUTES, IP_REASMTIMEOUT, IP_REASMREQDS, IP_REASMOKS,
    IP_REASMFAILS, IP_FRAGOKS, IP_FRAGFAILS, IP_FRAGCREATES,
    ICMP_INMSGS, ICMP_INERRORS, ICMP_OUTMSGS,
    TCP_ACTIVEOPENS, TCP_PASSIVEOPENS, TCP_ATTEMPTFAILS, TCP_ESTABRESETS, TCP_INSEGS, TCP_OUTSEGS,
    TCP_RETRANSSEGS, TCP_INERRS, TCP_OUTRSTS,
    UDP_INDATAGRAMS, UDP_NOPORTS, UDP_INERRORS, UDP_OUTDATAGRAMS, UDP_RCVBUFERRORS, UDP_INCSUMERRORS,
    SNMP_MIB_MAX,
};

extern u64 snmp_counters[SNMP_MIB_MAX];
#define SNMP_INC(name) __atomic_add_fetch(&snmp_counters[name], 1, __ATOMIC_RELAXED)

// Settings in /proc/sys/net
extern struct net_sysctls {
    int ip_forward, ip_default_ttl, icmp_echo_ignore_all, icmp_echo_ignore_broadcasts;
    int local_port_range[2];
    int ping_group_range[2];
    int tcp_syn_retries, tcp_synack_retries, tcp_retries2, tcp_fin_timeout;
    int tcp_keepalive_time, tcp_keepalive_intvl, tcp_keepalive_probes;
    int tcp_sack, tcp_timestamps, tcp_window_scaling, tcp_max_syn_backlog;
    int unprivileged_port_start;
    int bindv6only;
    struct ipv6_devconf conf6;      // for new interfaces
    struct ipv6_devconf all6;       // what was set for all
} net_sysctls;

// Without IPv6 nothing of it is ever found, so these are not called
#ifndef CONFIG_IPV6
static inline void addrconf_dev_event(struct in_device* d, enum netdev_event e) { (void)d; (void)e; }
static inline void addrconf_work(struct in_device* d, u64 now, u64* next) { (void)d; (void)now; (void)next; }
static inline void addrconf_dad_start(struct inet_ifaddr* ifa) { (void)ifa; }
static inline void addrconf_join_solicited(struct net_device* d, const struct in6_addr* a) { (void)d; (void)a; }
static inline void addrconf_leave_solicited(struct net_device* d, const struct in6_addr* a) { (void)d; (void)a; }
static inline void ndisc_solicit(struct neighbour* n, const u8* ha) { (void)n; (void)ha; }
static inline void mld_send(struct ip_mc_list* mc, bool leave) { (void)mc; (void)leave; }
static inline void icmpv6_send(struct sk_buff* s, u8 t, u8 c, u32 i) { (void)s; (void)t; (void)c; (void)i; }
static inline int ip6_local_out(struct sk_buff* skb) { kfree_skb(skb); return -EAFNOSUPPORT; }
#else
void addrconf_dev_event(struct in_device* in_dev, enum netdev_event event);
void addrconf_router_adv(struct sk_buff* skb);      // owns the packet
void addrconf_dad_failed(struct net_device* dev, const struct in6_addr* address);
void addrconf_dad_start(struct inet_ifaddr* ifa);
void addrconf_disable(struct in_device* in_dev, bool disable);
void addrconf_all_changed(void);
void addrconf_join_solicited(struct net_device* dev, const struct in6_addr* address);
void addrconf_leave_solicited(struct net_device* dev, const struct in6_addr* address);
void addrconf_work(struct in_device* in_dev, u64 now, u64* next);   // what is due, with rtnl_lock()
void ndisc_solicit(struct neighbour* n, const u8* ha);
void mld_send(struct ip_mc_list* mc, bool leave);
void icmpv6_send(struct sk_buff* skb, u8 type, u8 code, u32 info);
int ip6_local_out(struct sk_buff* skb);
#endif

struct seq_file;
void route_seq_show(struct seq_file* m);
void arp_seq_show(struct seq_file* m);
void snmp_seq_show(struct seq_file* m);
void snmp6_seq_show(struct seq_file* m);
void if_inet6_seq_show(struct seq_file* m);
void ipv6_route_seq_show(struct seq_file* m);
void igmp_seq_show(struct seq_file* m);
void igmp6_seq_show(struct seq_file* m);
void dev_mcast_seq_show(struct seq_file* m);

#endif // _IP_H

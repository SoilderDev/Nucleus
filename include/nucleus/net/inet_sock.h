#ifndef _INET_SOCK_H
#define _INET_SOCK_H

#include <nucleus/net/ip.h>
#include <nucleus/net/sock.h>

// Sockets of AF_INET and AF_INET6

// sock.state
#define TCP_ESTABLISHED 1           // for others: connected
#define TCP_SYN_SENT    2
#define TCP_SYN_RECV    3
#define TCP_FIN_WAIT1   4
#define TCP_FIN_WAIT2   5
#define TCP_TIME_WAIT   6
#define TCP_CLOSE       7
#define TCP_CLOSE_WAIT  8
#define TCP_LAST_ACK    9
#define TCP_LISTEN      10
#define TCP_CLOSING     11
#define TCPF(state)     (1U << (state))

// Bits of inet_sock.cmsg: what the program wants to know about each packet
#define INET_CMSG_PKTINFO   0x01
#define INET_CMSG_TTL       0x02
#define INET_CMSG_TOS       0x04
#define INET_CMSG_ORIGDST   0x08
#define INET_CMSG_OLD_PKTINFO 0x10        // the same with the numbers of RFC 2292, for IPv6
#define INET_CMSG_OLD_TTL     0x20

#define IP_PMTUDISC_DONT  0
#define IP_PMTUDISC_WANT  1
#define IP_PMTUDISC_DO    2
#define IP_PMTUDISC_PROBE 3

struct inet_mc_socklist {
    struct inet_mc_socklist* next;
    struct in6_addr group;
    int ifindex;
};

struct inet_sock {
    struct sock sk;                 // first
    // As described in ip.h. rcv_saddr is what it is bound to, saddr what it sends from.
    struct in6_addr rcv_saddr, saddr, daddr;
    be16_t sport, dport;
    u16 num;                        // sport for the machine, or the protocol of raw sockets
    bool port_locked;               // chosen by the program
    bool addr_locked;
    bool v6only;
    bool hdrincl;
    bool recverr;
    bool freebind;
    bool mc_loop;
    bool mc_all;
    u8 tos, tclass;
    u8 cmsg;                        // INET_CMSG_*
    u8 pmtudisc;
    i16 uc_ttl, hop_limit;          // -1: the default
    u8 mc_ttl, mc_hops;
    int mc_index;
    be32_t mc_addr;
    struct inet_mc_socklist* mc_list;
    struct dst_entry* dst;          // the route to daddr
    struct list_head bind_node;     // of the hash by port
    struct list_head hash_node;     // of connections
    struct sk_buff* cork;           // UDP data that waits for more
    struct flowi cork_flow;
    struct dst_entry* cork_dst;
    struct ip_options cork_opt;
    bool corked;                    // with the option UDP_CORK
    int raw_checksum;               // IPV6_CHECKSUM: where raw sockets need one, or -1
    u32 icmp_filter[8];             // ICMP_FILTER and ICMPV6_FILTER: 1 means no
};

static inline struct inet_sock* inet_sk(const struct sock* sk) {
    return (struct inet_sock*)sk;
}

static inline bool sk_is_v6(const struct sock* sk) {
    return sk->family == AF_INET6;
}

// Whether the packets of a connection are IPv4, also of an IPv6 socket
static inline bool inet_is_v4(const struct inet_sock* inet) {
    return ipv6_addr_v4mapped(&inet->daddr);
}

// A table of sockets by local port
#define INET_HASH_SIZE 256
#define INET_CONN_SIZE 1024

struct inet_bucket {
    spinlock_t lock;
    struct list_head list;
};

struct inet_hashinfo {
    struct inet_bucket bind[INET_HASH_SIZE];    // all that have a port
    struct inet_bucket conn[INET_CONN_SIZE];    // connections, by both ends
};

void inet_hashinfo_init(struct inet_hashinfo* info);
// Takes a port for the address in rcv_saddr. Returns 0 or -EADDRINUSE.
int inet_get_port(struct inet_hashinfo* info, struct sock* sk, u16 port);
void inet_inherit_port(struct inet_hashinfo* info, struct sock* sk, struct sock* child);
void inet_put_port(struct inet_hashinfo* info, struct sock* sk);
// How well a socket fits a packet, or -1
int inet_score(const struct inet_sock* inet, const struct in6_addr* saddr, be16_t sport,
               const struct in6_addr* daddr, be16_t dport, int iif);
// Adds or removes a connection. -EADDRNOTAVAIL if there is the same one already.
int inet_hash_conn(struct inet_hashinfo* info, struct sock* sk);
void inet_unhash_conn(struct inet_hashinfo* info, struct sock* sk);
struct sock* inet_lookup_conn(struct inet_hashinfo* info, const struct net* net, const struct in6_addr* saddr, be16_t sport,
                              const struct in6_addr* daddr, be16_t dport, int iif);
// The best socket for a packet, with a reference
struct sock* inet_lookup(struct inet_hashinfo* info, const struct net* net, const struct in6_addr* saddr, be16_t sport,
                         const struct in6_addr* daddr, be16_t dport, int iif, u8 state);    // 0: any

// The families
extern const struct proto_ops inet_ops;

struct inet_protosw {
    int type;
    int protocol;                   // IPPROTO_IP: any, for raw sockets
    const struct proto* prot;
    bool v4_only, v6_only;
    bool privileged;
    struct inet_protosw* next;
};

void inet_register_protosw(struct inet_protosw* p);

// Reads an address of a program for a socket. Returns 0 or an error.
int inet_read_addr(struct sock* sk, const struct sockaddr* addr, socklen_t len, struct in6_addr* out, be16_t* port,
                   int* oif);
// Writes one, in the way the socket sees it
void inet_write_addr(const struct sock* sk, struct sockaddr* out, socklen_t* len, const struct in6_addr* address,
                     be16_t port, int iif);

int inet_autobind(struct sock* sk);
int inet_datagram_connect(struct sock* sk, int flags);
int inet_datagram_disconnect(struct sock* sk);
void inet_sock_destruct(struct sock* sk);
void inet_sk_flow(const struct sock* sk, struct flowi* fl);     // to daddr
// The route to daddr, from the last time or a new one. With the socket locked.
int inet_sk_route(struct sock* sk, struct dst_entry** out);
bool inet_mc_wanted(struct sock* sk, const struct in6_addr* group, int iif);
void inet_mc_drop(struct sock* sk);
void inet_recv_cmsg(struct sock* sk, struct socket_msg* msg, const struct sk_buff* skb);
// Things that a message to send says about itself
struct inet_cookie {
    int oif;
    struct in6_addr saddr;
    int ttl, tos;                   // -1: that of the socket
};
int inet_send_cmsg(struct sock* sk, const struct socket_msg* msg, struct inet_cookie* cookie);
// Where a datagram goes: fills in the flow, finds the route and checks the rights
int inet_msg_route(struct sock* sk, const struct socket_msg* msg, struct inet_cookie* cookie, struct flowi* fl,
                   struct dst_entry** dst);
// Sends one with the options of the socket. Takes the packet.
int inet_send_datagram(struct sock* sk, struct sk_buff* skb, const struct flowi* fl, struct dst_entry* dst,
                       const struct ip_options* opt);
void inet_msg_options(struct sock* sk, const struct flowi* fl, const struct inet_cookie* cookie,
                      struct ip_options* opt);
// The common part of recvmsg(): copies the data behind the first `skip` bytes, and the address
ssize_t inet_recv_datagram(struct sock* sk, struct socket_msg* msg, struct sk_buff* skb, u32 skip, be16_t port);

int inet_setsockopt(struct socket* sock, int level, int name, const void* value, socklen_t len);
int inet_getsockopt(struct socket* sock, int level, int name, void* value, socklen_t* len);

// An error that a router or the other side has reported
void inet_datagram_err(struct sock* sk, struct sk_buff* skb, u32 header, be16_t port, u8 type, u8 code, u32 info);
int inet_recv_error(struct sock* sk, struct socket_msg* msg);

struct seq_file;
void inet_seq_sock(struct seq_file* m, const struct sock* sk, u32 slot, u32 tx, u32 rx, u32 timer, u32 expires,
                   u32 retransmits, u32 probes);
void tcp_seq_show(struct seq_file* m);
void tcp6_seq_show(struct seq_file* m);
void udp_seq_show(struct seq_file* m);
void udp6_seq_show(struct seq_file* m);
void raw_seq_show(struct seq_file* m);
void raw6_seq_show(struct seq_file* m);
void icmp_seq_show(struct seq_file* m);
void icmp6_seq_show(struct seq_file* m);
void tcp_count(bool v6, u32* used, u32* waiting);
u32 udp_count(bool v6);
u32 raw_count(bool v6);
void inet_sockstat_show(struct seq_file* m);
void inet6_sockstat_show(struct seq_file* m);
void packet_seq_show(struct seq_file* m);
bool raw_rcv(struct sk_buff* skb, u8 proto);        // copies for raw sockets, whether there were any
void raw_err(struct sk_buff* skb, const struct in6_addr* saddr, const struct in6_addr* daddr, u8 proto, u8 type,
             u8 code, u32 info);
bool ping_rcv(struct sk_buff* skb);                 // an answer for a ping socket; the packet stays
void ping_err(struct sk_buff* skb, const struct in6_addr* saddr, const struct in6_addr* daddr, u8 type, u8 code,
              u32 info);

#endif // _INET_SOCK_H

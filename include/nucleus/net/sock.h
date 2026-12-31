#ifndef _SOCK_H
#define _SOCK_H

#include <nucleus/net/net_namespace.h>
#include <nucleus/net/netdevice.h>
#include <nucleus/net/skbuff.h>
#include <nucleus/net/socket.h>
#include <nucleus/fs/poll.h>
#include <nucleus/proc/softirq.h>
#include <nucleus/util/wait.h>

// The part of a socket that belongs to the network. It has its own life: TCP still needs it
// after the program has closed the file.

#define RCV_SHUTDOWN  1
#define SEND_SHUTDOWN 2
#define SHUTDOWN_MASK 3

struct in6_addr;
struct sk_filter;
struct sock;

struct proto {
    cstr name;
    usize obj_size;
    int (*init)(struct sock* sk);
    void (*close)(struct sock* sk);         // the file is closed; drops the last use of sk->socket
    int (*bind)(struct sock* sk, const struct sockaddr* addr, socklen_t len);   // instead of the usual
    int (*get_port)(struct sock* sk, u16 port);     // takes a local port, or any for 0
    int (*connect)(struct sock* sk, int flags);     // the addresses are set already
    int (*connect_to)(struct sock* sk, const struct in6_addr* address, be16_t port, int oif, int flags);   // or this
    int (*disconnect)(struct sock* sk);
    ssize_t (*sendmsg)(struct sock* sk, struct socket_msg* msg);
    ssize_t (*recvmsg)(struct sock* sk, struct socket_msg* msg);
    int (*listen)(struct sock* sk, int backlog);
    int (*accept)(struct sock* sk, struct socket* child, int flags);
    int (*shutdown)(struct sock* sk, int how);
    short (*poll)(struct sock* sk);
    int (*ioctl)(struct sock* sk, u64 cmd, int* value);
    int (*setsockopt)(struct sock* sk, int level, int name, const void* value, socklen_t len);
    int (*getsockopt)(struct sock* sk, int level, int name, void* value, socklen_t* len);
    void (*hash)(struct sock* sk);
    void (*unhash)(struct sock* sk);
};

struct sock {
    struct net* net;                // with a reference
    struct socket* socket;          // NULL once it is closed
    const struct proto* prot;
    u32 refs;
    u16 family;
    u16 type;
    u16 protocol;
    u8 state;                       // TCP_*, also for others
    u8 shutdown;                    // RCV_SHUTDOWN, SEND_SHUTDOWN

    spinlock_t lock;                // lock_sock(), for everything but the queues and counters
    wait_queue_head_t wait;

    struct sk_buff_head receive_queue;      // with its own lock
    struct sk_buff_head error_queue;
    u32 rmem_alloc, wmem_alloc;     // memory of packets, atomic
    u32 rcvbuf, sndbuf, rcvlowat;
    bool rcvbuf_locked, sndbuf_locked;      // set by the program
    int err;                        // positive, for the next call
    int err_soft;                   // what went wrong, but may still work
    u32 drops;
    u32 options;                    // bit per SO_* number, as in struct socket
    u32 priority, mark;
    int linger[2];
    int bound_dev_if;
    struct sk_filter* filter;       // with RCU
    bool timestamp_ns, filter_locked, no_check;
    i64 stamp;                      // when the last packet that was read had arrived
    uid_t uid;
    u64 ino;                        // of the file, or 0
    u64 cookie;                     // different for each one
    void (*destruct)(struct sock* sk);
};

struct sock* sk_alloc(struct net* net, struct socket* sock, const struct proto* prot, usize size);
void sock_put(struct sock* sk);
// Takes over an option of the struct socket, which the generic code changes. 0: all of them
void sock_sync_options(struct sock* sk, struct socket* sock, int name);
// The options of SOL_SOCKET that are not in struct socket
int sock_common_setsockopt(struct sock* sk, int name, const void* value, socklen_t len);
int sock_common_getsockopt(struct sock* sk, int name, void* value, socklen_t* len);
// Copies the value of an option, as much as there is room for
int sock_put_option(void* value, socklen_t* len, const void* data, socklen_t size);
void sock_common_release(struct sock* sk);      // the last part of closing it

static inline struct sock* sock_hold(struct sock* sk) {
    __atomic_add_fetch(&sk->refs, 1, __ATOMIC_RELAXED);
    return sk;
}

// If nobody else is just freeing it: for those that find it in a list
static inline bool sock_hold_not_zero(struct sock* sk) {
    u32 refs = __atomic_load_n(&sk->refs, __ATOMIC_RELAXED);

    while (refs) {
        if (__atomic_compare_exchange_n(&sk->refs, &refs, refs + 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            return true;
    }

    return false;
}

// Does not sleep, so the holder must not either
static inline void lock_sock(struct sock* sk) {
    spin_lock_bh(&sk->lock);
}

static inline void release_sock(struct sock* sk) {
    spin_unlock_bh(&sk->lock);
}

static inline bool sock_flag(const struct sock* sk, int option) {
    return sk->options & (1U << option);
}

// The pending error, once, as a negative number
static inline int sock_error(struct sock* sk) {
    return __atomic_load_n(&sk->err, __ATOMIC_ACQUIRE) ? -__atomic_exchange_n(&sk->err, 0, __ATOMIC_ACQ_REL) : 0;
}

void sk_error_report(struct sock* sk, int error);   // sets it, and wakes who waits
void sk_data_ready(struct sock* sk);
void sk_write_space(struct sock* sk);

// Memory
void skb_set_owner_w(struct sk_buff* skb, struct sock* sk);
void skb_set_owner_r(struct sk_buff* skb, struct sock* sk);
// Waits for room in the send buffer
struct sk_buff* sock_alloc_send_skb(struct sock* sk, usize size, bool nonblock, int* error);

static inline bool sock_writeable(const struct sock* sk) {
    return __atomic_load_n(&sk->wmem_alloc, __ATOMIC_ACQUIRE) < sk->sndbuf / 2 + sk->sndbuf / 4;
}

// Datagrams
int sock_queue_rcv_skb(struct sock* sk, struct sk_buff* skb);   // owns the packet if it returns 0
// Gets one, with a reference. skb_free_datagram() gives it back.
struct sk_buff* skb_recv_datagram(struct sock* sk, int flags, int* error);
void skb_free_datagram(struct sock* sk, struct sk_buff* skb);
short datagram_poll(struct sock* sk);
int datagram_ioctl(struct sock* sk, u64 cmd, int* value);
// SO_TIMESTAMP and SIOCGSTAMP
void sock_recv_timestamp(struct sock* sk, struct socket_msg* msg, const struct sk_buff* skb);

// Classic BPF programs that choose packets
int sk_attach_filter(struct sock* sk, const void* fprog, socklen_t len);
int sk_detach_filter(struct sock* sk);
// Returns how many bytes to keep. 0: drop it.
u32 sk_run_filter(struct sock* sk, const struct sk_buff* skb);

// The same for sockets without a struct sock. The value is that of SO_ATTACH_FILTER.
int filter_create(const void* fprog, socklen_t len, struct sk_filter** out);
void filter_replace(struct sk_filter** slot, struct sk_filter* filter);
u32 filter_run(const struct sk_filter* filter, const struct sk_buff* skb);

// ioctl() that all these sockets know
int sock_net_ioctl(struct sock* sk, u64 cmd, void* arg);

#define FIONREAD      0x541B
#define SIOCOUTQ      0x5411
#define SIOCGSTAMP    0x8906
#define SIOCGSTAMPNS  0x8907

#endif // _SOCK_H

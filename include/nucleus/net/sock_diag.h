#ifndef _SOCK_DIAG_H
#define _SOCK_DIAG_H

#include <nucleus/net/netlink.h>

// NETLINK_SOCK_DIAG, see kernel/net/diag.c

#define SOCK_DIAG_BY_FAMILY 20

struct sock_diag_req {
    u8 family;
    u8 protocol;
};

int unix_diag_dump(struct nl_request* request);
int inet_diag_dump(struct nl_request* request);

struct sock;
struct inet_hashinfo;

struct inet_diag_msg {
    u8 family, state, timer, retrans;
    u16 sport, dport;               // big endian, as the addresses
    u32 src[4], dst[4];
    u32 interface;
    u32 cookie[2];
    u32 expires;                    // in ms
    u32 rqueue, wqueue, uid, inode;
};

// What a protocol has for the list
struct inet_diag_handler {
    u8 protocol;
    struct inet_hashinfo* table;
    // Fills in the queues and timers, and adds attributes after the message has begun.
    // Called with the lock of the bucket.
    void (*fill)(struct sock* sk, struct inet_diag_msg* msg);
    void (*put_info)(struct sock* sk, struct nl_buffer* buf, u16 type);
    struct inet_diag_handler* next;
};

void inet_diag_register(struct inet_diag_handler* handler);

#endif // _SOCK_DIAG_H

#ifndef _NETLINK_H
#define _NETLINK_H

#include <nucleus/net/socket.h>

#define NETLINK_ROUTE          0
#define NETLINK_USERSOCK       2
#define NETLINK_SOCK_DIAG      4
#define NETLINK_KOBJECT_UEVENT 15
#define NETLINK_GENERIC        16
#define MAX_LINKS              32

struct sockaddr_nl {
    sa_family_t nl_family;
    u16 nl_pad;
    u32 nl_pid;
    u32 nl_groups;
};

struct nlmsghdr {
    u32 nlmsg_len;
    u16 nlmsg_type;
    u16 nlmsg_flags;
    u32 nlmsg_seq;
    u32 nlmsg_pid;
};

#define NLM_F_REQUEST  0x01
#define NLM_F_MULTI    0x02
#define NLM_F_ACK      0x04
#define NLM_F_ECHO     0x08
#define NLM_F_ROOT     0x100
#define NLM_F_MATCH    0x200
#define NLM_F_DUMP     (NLM_F_ROOT | NLM_F_MATCH)
// For requests that make something new
#define NLM_F_REPLACE  0x100
#define NLM_F_EXCL     0x200
#define NLM_F_CREATE   0x400
#define NLM_F_APPEND   0x800
// For answers
#define NLM_F_CAPPED   0x100
#define NLM_F_ACK_TLVS 0x200

#define NLMSG_NOOP     1
#define NLMSG_ERROR    2
#define NLMSG_DONE     3
#define NLMSG_MIN_TYPE 0x10

#define NLMSG_ALIGN(length) (((length) + 3) & ~3U)
#define NLMSG_DATA(header)  ((void*)((header) + 1))

struct nlattr {
    u16 nla_len;
    u16 nla_type;
};

#define NLA_TYPE_MASK 0x3FFF

// A message under construction. Several can follow each other in one buffer.
struct nl_buffer {
    u8* data;
    usize size;
    usize length;
    struct nlmsghdr* header;
    bool overflow;
};

struct nl_request {
    struct net* net;
    const struct nlmsghdr* header;
    const void* data;
    usize length;
    struct nl_buffer* reply;
    bool dump;                  // set by the protocol: the reply is a list, which needs an end
};

// The kernel side of a protocol
struct netlink_protocol {
    int protocol;
    u32 groups;                 // number of multicast groups
    bool user_send;             // programs may send to each other
    bool user_multicast;        // and any of them may listen
    // Handles a request and adds messages to the reply. Returns 0 or an error.
    // For a dump, the end is added by the caller.
    int (*request)(struct nl_request* request);
    struct netlink_protocol* next;
};

int netlink_register(struct netlink_protocol* protocol);

struct net;

// Sends a message from the kernel to everybody in a group
void netlink_broadcast(const struct net* net, int protocol, u32 group, const void* data, usize length);

void* nl_start(struct nl_buffer* buf, const struct nlmsghdr* request, u16 type, u16 flags, usize payload);
void nl_end(struct nl_buffer* buf);
void nl_put(struct nl_buffer* buf, u16 type, const void* data, usize size);
void nl_put_u8(struct nl_buffer* buf, u16 type, u8 value);
void nl_put_u16(struct nl_buffer* buf, u16 type, u16 value);
void nl_put_u32(struct nl_buffer* buf, u16 type, u32 value);
void nl_put_string(struct nl_buffer* buf, u16 type, cstr value);

// Finds an attribute with at least `size` bytes behind a fixed header
const void* nl_find(const struct nl_request* request, usize header, u16 type, usize size);

struct device;
void kobject_uevent(struct device* dev, cstr action);
// With more lines like "KEY=VALUE", each with a zero byte at the end
void kobject_uevent_env(struct device* dev, cstr action, const char* lines, usize size);

// The same as asked for by a program: "ACTION [UUID [KEY=VALUE ...]]"
int kobject_synth_uevent(struct device* dev, cstr text);

#endif // _NETLINK_H

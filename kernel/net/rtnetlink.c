#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/string.h>
#include <nucleus/net/netlink.h>
#include <nucleus/proc/sched.h>

// The protocol that network tools use to look at interfaces, addresses and
// routes. There is no network yet, only a loopback interface that is down.

#define RTM_NEWLINK  16
#define RTM_GETLINK  18
#define RTM_GETSTATS 94
#define RTM_MAX      123
#define RTNLGRP_MAX  36

#define LOOPBACK_INDEX 1
#define LOOPBACK_MTU   65536
#define ARPHRD_LOOPBACK 772
#define IFF_LOOPBACK 0x8
#define IF_OPER_DOWN 2

#define IFLA_ADDRESS   1
#define IFLA_BROADCAST 2
#define IFLA_IFNAME    3
#define IFLA_MTU       4
#define IFLA_QDISC     6
#define IFLA_STATS     7
#define IFLA_TXQLEN    13
#define IFLA_OPERSTATE 16
#define IFLA_LINKMODE  17
#define IFLA_GROUP     27
#define IFLA_CARRIER   33

struct ifinfomsg {
    u8 ifi_family;
    u8 pad;
    u16 ifi_type;
    i32 ifi_index;
    u32 ifi_flags;
    u32 ifi_change;
};

static void put_loopback(struct nl_request* request, u16 flags) {
    static const u8 address[6] = { 0 };
    static const u32 stats[24] = { 0 };
    struct nl_buffer* buf = request->reply;
    struct ifinfomsg* info = nl_start(buf, request->header, RTM_NEWLINK, flags, sizeof(*info));

    info->ifi_type = ARPHRD_LOOPBACK;
    info->ifi_index = LOOPBACK_INDEX;
    info->ifi_flags = IFF_LOOPBACK;

    nl_put_string(buf, IFLA_IFNAME, "lo");
    nl_put_u32(buf, IFLA_TXQLEN, 1000);
    nl_put_u8(buf, IFLA_OPERSTATE, IF_OPER_DOWN);
    nl_put_u8(buf, IFLA_LINKMODE, 0);
    nl_put_u32(buf, IFLA_MTU, LOOPBACK_MTU);
    nl_put_u32(buf, IFLA_GROUP, 0);
    nl_put_u8(buf, IFLA_CARRIER, 1);
    nl_put_string(buf, IFLA_QDISC, "noop");
    nl_put(buf, IFLA_ADDRESS, address, sizeof(address));
    nl_put(buf, IFLA_BROADCAST, address, sizeof(address));
    nl_put(buf, IFLA_STATS, stats, sizeof(stats));
    nl_end(buf);
}

static int get_link(struct nl_request* request) {
    const struct ifinfomsg* info = request->data;

    if (request->length < sizeof(*info)) return -EINVAL;

    if (info->ifi_index > 0) {
        if (info->ifi_index != LOOPBACK_INDEX) return -ENODEV;
    } else {
        const char* name = nl_find(request, sizeof(*info), IFLA_IFNAME, 1);

        if (!name) return -EINVAL;
        if (strncmp(name, "lo", 3)) return -ENODEV;
    }

    put_loopback(request, 0);

    return 0;
}

static int rtnetlink_request(struct nl_request* request) {
    u16 type = request->header->nlmsg_type;

    if (type > RTM_MAX) return -EOPNOTSUPP;

    // The two lowest bits tell NEW, DEL, GET and SET apart
    if ((type & 3) != 2) return capable() ? -EOPNOTSUPP : -EPERM;

    if ((request->header->nlmsg_flags & NLM_F_DUMP) == NLM_F_DUMP) {
        if (type == RTM_GETLINK)
            put_loopback(request, NLM_F_MULTI);

        // Everything else is an empty list
        return 0;
    }

    return type == RTM_GETLINK ? get_link(request) : -EOPNOTSUPP;
}

static struct netlink_protocol route = {
    .protocol = NETLINK_ROUTE,
    .groups = RTNLGRP_MAX,
    .user_multicast = true,
    .request = rtnetlink_request,
};

static int rtnetlink_init(void) {
    return netlink_register(&route);
}

fs_initcall(rtnetlink_init);

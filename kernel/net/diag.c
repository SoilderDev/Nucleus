#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/net/netlink.h>
#include <nucleus/net/sock_diag.h>

// NETLINK_SOCK_DIAG: which sockets there are, for ss. Only lists, not questions about one of
// them. For the protocols that are missing here, programs read /proc/net.

static int sock_diag_request(struct nl_request* request) {
    const struct sock_diag_req* header = request->data;

    if (request->header->nlmsg_type != SOCK_DIAG_BY_FAMILY || request->length < sizeof(*header)) return -EINVAL;
    if ((request->header->nlmsg_flags & NLM_F_DUMP) != NLM_F_DUMP) return -EOPNOTSUPP;

    request->dump = true;

    switch (header->family) {
#ifdef CONFIG_UNIX
    case AF_UNIX:
        return unix_diag_dump(request);
#endif
#ifdef CONFIG_INET
    case AF_INET:
    case AF_INET6:
        return inet_diag_dump(request);
#endif
    default:
        return -ENOENT;
    }
}

static struct netlink_protocol sock_diag = { .protocol = NETLINK_SOCK_DIAG, .request = sock_diag_request };

static int sock_diag_init(void) {
    return netlink_register(&sock_diag);
}

fs_initcall(sock_diag_init);

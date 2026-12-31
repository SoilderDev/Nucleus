#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/string.h>
#include <nucleus/net/netlink.h>

// Generic netlink: protocols that are found by name. The only one so far is the
// controller, which is what answers these questions.

#define GENL_ID_CTRL 16
#define CTRL_VERSION 2

#define CTRL_CMD_NEWFAMILY 1
#define CTRL_CMD_GETFAMILY 3

#define CTRL_ATTR_FAMILY_ID   1
#define CTRL_ATTR_FAMILY_NAME 2
#define CTRL_ATTR_VERSION     3
#define CTRL_ATTR_HDRSIZE     4
#define CTRL_ATTR_MAXATTR     5

struct genlmsghdr {
    u8 cmd;
    u8 version;
    u16 reserved;
};

static int genetlink_request(struct nl_request* request) {
    const struct genlmsghdr* header = request->data;
    struct nl_buffer* buf = request->reply;
    bool dump = request->dump = (request->header->nlmsg_flags & NLM_F_DUMP) == NLM_F_DUMP;

    if (request->header->nlmsg_type != GENL_ID_CTRL) return -ENOENT;
    if (request->length < sizeof(*header)) return -EINVAL;
    if (header->cmd != CTRL_CMD_GETFAMILY) return -EOPNOTSUPP;

    if (!dump) {
        const u16* id = nl_find(request, sizeof(*header), CTRL_ATTR_FAMILY_ID, sizeof(*id));
        const char* name = nl_find(request, sizeof(*header), CTRL_ATTR_FAMILY_NAME, 1);

        if (!id && !name) return -EINVAL;
        if ((id && *id != GENL_ID_CTRL) || (name && strncmp(name, "nlctrl", 7))) return -ENOENT;
    }

    struct genlmsghdr* reply = nl_start(buf, request->header, GENL_ID_CTRL, dump ? NLM_F_MULTI : 0, sizeof(*reply));

    reply->cmd = CTRL_CMD_NEWFAMILY;
    reply->version = CTRL_VERSION;
    nl_put_string(buf, CTRL_ATTR_FAMILY_NAME, "nlctrl");
    nl_put_u16(buf, CTRL_ATTR_FAMILY_ID, GENL_ID_CTRL);
    nl_put_u32(buf, CTRL_ATTR_VERSION, CTRL_VERSION);
    nl_put_u32(buf, CTRL_ATTR_HDRSIZE, 0);
    nl_put_u32(buf, CTRL_ATTR_MAXATTR, 10);
    nl_end(buf);

    return 0;
}

static struct netlink_protocol generic = {
    .protocol = NETLINK_GENERIC,
    .groups = 32,
    .user_multicast = true,
    .request = genetlink_request,
};

static int genetlink_init(void) {
    return netlink_register(&generic);
}

fs_initcall(genetlink_init);

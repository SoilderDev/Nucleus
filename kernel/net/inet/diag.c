#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/string.h>
#include <nucleus/net/inet_sock.h>
#include <nucleus/net/sock_diag.h>

// The lists of TCP and UDP sockets for NETLINK_SOCK_DIAG

struct inet_diag_req {
    u8 family, protocol;
    u8 extensions;                  // attributes that are asked for, bit 0 is number 1
    u8 pad;
    u32 states;                     // a bit for each
    u16 sport, dport;               // for questions about a single one
    u32 src[4], dst[4];
    u32 interface;
    u32 cookie[2];
};

#define INET_DIAG_MEMINFO  1
#define INET_DIAG_INFO     2
#define INET_DIAG_CONG     4
#define INET_DIAG_SHUTDOWN 8

_Static_assert(sizeof(struct inet_diag_req) == 56, "bad inet_diag_req layout");
_Static_assert(sizeof(struct inet_diag_msg) == 72, "bad inet_diag_msg layout");

static struct inet_diag_handler* handlers;

void inet_diag_register(struct inet_diag_handler* handler) {
    handler->next = handlers;
    handlers = handler;
}

static bool asks_for(const struct inet_diag_req* req, u16 type) {
    return req->extensions & (1 << (type - 1));
}

static void put_address(u32 out[4], const struct in6_addr* address, bool v6) {
    if (v6)
        memcpy(out, address, sizeof(*address));
    else
        memcpy(out, (const u8*)address + 12, 4);
}

static void put_sock(struct nl_request* request, const struct inet_diag_handler* handler, struct sock* sk) {
    const struct inet_diag_req* req = request->data;
    const struct inet_sock* inet = inet_sk(sk);
    struct nl_buffer* buf = request->reply;
    struct inet_diag_msg* msg = nl_start(buf, request->header, SOCK_DIAG_BY_FAMILY, NLM_F_MULTI, sizeof(*msg));

    msg->family = sk->family;
    msg->state = sk->state;
    msg->sport = inet->sport;
    msg->dport = inet->dport;
    put_address(msg->src, &inet->rcv_saddr, sk_is_v6(sk));
    put_address(msg->dst, &inet->daddr, sk_is_v6(sk));
    msg->interface = sk->bound_dev_if;
    msg->cookie[0] = sk->cookie;
    msg->cookie[1] = sk->cookie >> 32;
    msg->uid = from_kuid_munged(current->cred.user_ns, sk->uid);
    msg->inode = sk->ino;
    handler->fill(sk, msg);

    nl_put_u8(buf, INET_DIAG_SHUTDOWN, sk->shutdown);

    if (asks_for(req, INET_DIAG_MEMINFO)) {
        u32 memory[4] = { sk->rmem_alloc, 0, 0, sk->wmem_alloc };

        nl_put(buf, INET_DIAG_MEMINFO, memory, sizeof(memory));
    }

    if (asks_for(req, INET_DIAG_INFO) && handler->put_info)
        handler->put_info(sk, buf, INET_DIAG_INFO);
    if (asks_for(req, INET_DIAG_CONG) && handler->protocol == IPPROTO_TCP)
        nl_put_string(buf, INET_DIAG_CONG, "cubic");

    nl_end(buf);
}

int inet_diag_dump(struct nl_request* request) {
    const struct inet_diag_req* req = request->data;
    struct inet_diag_handler* handler = handlers;

    if (request->length < sizeof(*req)) return -EINVAL;

    while (handler && handler->protocol != req->protocol)
        handler = handler->next;

    if (!handler) return -ENOENT;

    for (u32 i = 0; i < INET_HASH_SIZE; i++) {
        struct inet_bucket* bucket = &handler->table->bind[i];
        struct inet_sock* inet;

        spin_lock_bh(&bucket->lock);

        list_for_each_entry(inet, &bucket->list, bind_node) {
            struct sock* sk = &inet->sk;

            if (sk->net != request->net || sk->family != req->family || !(req->states & TCPF(sk->state))) continue;
            // Those with only a port are not shown
            if (sk->state == TCP_CLOSE && req->protocol == IPPROTO_TCP) continue;

            put_sock(request, handler, sk);
        }

        spin_unlock_bh(&bucket->lock);
    }

    return 0;
}

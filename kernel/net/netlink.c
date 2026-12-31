#include <nucleus/kernel.h>
#include <nucleus/init.h>
#include <nucleus/random.h>
#include <nucleus/string.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/net/net_namespace.h>
#include <nucleus/net/netlink.h>
#include <nucleus/net/sock.h>
#include <nucleus/proc/sched.h>
#include <nucleus/uaccess.h>

#define NETLINK_ADD_MEMBERSHIP  1
#define NETLINK_DROP_MEMBERSHIP 2
#define NETLINK_PKTINFO         3
#define NETLINK_BROADCAST_ERROR 4
#define NETLINK_NO_ENOBUFS      5
#define NETLINK_LISTEN_ALL_NSID 8
#define NETLINK_LIST_MEMBERSHIPS 9
#define NETLINK_CAP_ACK         10
#define NETLINK_EXT_ACK         11
#define NETLINK_GET_STRICT_CHK  12

#define MAX_GROUPS   64
#define MSG_OVERHEAD 512
#define REPLY_START  4096
#define REPLY_MAX    (1U << 20)
#define DUMP_PART    4096           // some programs have no room for more

struct nl_msg {
    struct list_head node;
    u32 portid;
    u32 group;                  // number, 0 for unicast
    struct ucred creds;
    usize length;
    u8 data[];
};

struct netlink_sock {
    struct socket* sock;
    struct netlink_protocol* protocol;
    u32 portid;
    bool bound;
    u32 dst_portid;
    u32 dst_group;
    u64 groups;                 // bit n - 1 for group n
    struct list_head queue;
    usize queued;               // bytes, with overhead
    int error;
    u32 drops;
    bool congested;
    u32 options;                // bit per NETLINK_* option
    wait_queue_head_t wait;
    struct sk_filter* filter;   // chooses messages
    bool filter_locked;
    struct list_head node;
};

static mutex_t netlink_mutex = MUTEX_INIT;
static LIST_HEAD(netlink_socks);
static struct netlink_protocol* protocols = NULL;

static struct netlink_protocol* find_protocol(int number) {
    struct netlink_protocol* p = protocols;

    while (p && p->protocol != number)
        p = p->next;

    return p;
}

int netlink_register(struct netlink_protocol* protocol) {
    mutex_lock(&netlink_mutex);

    bool exists = find_protocol(protocol->protocol);

    if (!exists) {
        protocol->next = protocols;
        protocols = protocol;
    }

    mutex_unlock(&netlink_mutex);

    return exists ? -EEXIST : 0;
}

// Building messages

void* nl_start(struct nl_buffer* buf, const struct nlmsghdr* request, u16 type, u16 flags, usize payload) {
    usize start = NLMSG_ALIGN(buf->length);
    usize total = sizeof(struct nlmsghdr) + NLMSG_ALIGN(payload);

    if (start + total > buf->size) {
        static u8 dummy[256]; // written and never read

        buf->overflow = true;
        buf->header = NULL;
        return dummy;
    }

    memset(buf->data + start, 0, total);
    buf->header = (struct nlmsghdr*)(buf->data + start);
    buf->header->nlmsg_type = type;
    buf->header->nlmsg_flags = flags;
    buf->header->nlmsg_seq = request ? request->nlmsg_seq : 0;
    buf->header->nlmsg_pid = request ? request->nlmsg_pid : 0;
    buf->length = start + total;

    return NLMSG_DATA(buf->header);
}

void nl_end(struct nl_buffer* buf) {
    if (buf->header)
        buf->header->nlmsg_len = buf->data + buf->length - (u8*)buf->header;
}

void nl_put(struct nl_buffer* buf, u16 type, const void* data, usize size) {
    usize total = NLMSG_ALIGN(sizeof(struct nlattr) + size);

    if (!buf->header || total > buf->size - buf->length) {
        buf->overflow = true;
        return;
    }

    struct nlattr* attr = (struct nlattr*)(buf->data + buf->length);

    memset(attr, 0, total);
    attr->nla_len = sizeof(*attr) + size;
    attr->nla_type = type;

    if (size)
        memcpy(attr + 1, data, size);

    buf->length += total;
}

void nl_put_u8(struct nl_buffer* buf, u16 type, u8 value) {
    nl_put(buf, type, &value, sizeof(value));
}

void nl_put_u16(struct nl_buffer* buf, u16 type, u16 value) {
    nl_put(buf, type, &value, sizeof(value));
}

void nl_put_u32(struct nl_buffer* buf, u16 type, u32 value) {
    nl_put(buf, type, &value, sizeof(value));
}

void nl_put_string(struct nl_buffer* buf, u16 type, cstr value) {
    nl_put(buf, type, value, strlen(value) + 1);
}

const void* nl_find(const struct nl_request* request, usize header, u16 type, usize size) {
    usize pos = NLMSG_ALIGN(header);

    while (pos + sizeof(struct nlattr) <= request->length) {
        const struct nlattr* attr = (const struct nlattr*)((const u8*)request->data + pos);

        if (attr->nla_len < sizeof(*attr) || attr->nla_len > request->length - pos) return NULL;

        if ((attr->nla_type & NLA_TYPE_MASK) == type)
            return attr->nla_len - sizeof(*attr) >= size ? attr + 1 : NULL;

        pos += NLMSG_ALIGN(attr->nla_len);
    }

    return NULL;
}

// Delivery

static struct nl_msg* new_msg(const void* data, usize length) {
    struct nl_msg* m = kvmalloc(sizeof(*m) + length);
    if (!m) return NULL;

    memset(m, 0, sizeof(*m));
    INIT_LIST_HEAD(&m->node);
    m->length = length;
    memcpy(m->data, data, length);

    return m;
}

static bool has_room(struct netlink_sock* nl) {
    return __atomic_load_n(&nl->queued, __ATOMIC_ACQUIRE) <= nl->sock->rcvbuf && !nl->congested;
}

// The receiver learns from an error that it has missed something
static void overrun(struct netlink_sock* nl) {
    nl->drops++;

    if (!(nl->options & (1U << NETLINK_NO_ENOBUFS)) && !nl->congested) {
        nl->congested = true;
        nl->error = ENOBUFS;
        wake_up_poll(&nl->wait, POLLERR | POLLIN);
    }
}

static void enqueue(struct netlink_sock* nl, struct nl_msg* m) {
    list_add_tail(&m->node, &nl->queue);
    __atomic_add_fetch(&nl->queued, m->length + MSG_OVERHEAD, __ATOMIC_ACQ_REL);
    wake_up_poll(&nl->wait, POLLIN | POLLRDNORM);
}

// How much of a message the program of the socket wants to have, or 0
static usize wanted_length(const struct netlink_sock* nl, const void* data, usize length) {
    struct sk_buff skb = { .len = length, .head = (u8*)data, .data = (u8*)data, .tail = (u8*)data + length };
    usize keep = nl->filter ? filter_run(nl->filter, &skb) : length;

    return keep < length ? keep : length;
}

// The caller holds netlink_mutex. Returns whether anybody listens.
static bool broadcast_locked(const struct net* net, struct netlink_protocol* protocol, u32 group, const void* data, usize length,
                             const struct ucred* creds, u32 portid) {
    struct netlink_sock* nl;
    bool found = false;

    list_for_each_entry(nl, &netlink_socks, node) {
        if (nl->sock->net != net || nl->protocol != protocol || !(nl->groups & (1ULL << (group - 1))) || (portid && nl->portid == portid))
            continue;

        usize keep = wanted_length(nl, data, length);

        if (!keep) continue;

        struct nl_msg* m = has_room(nl) ? new_msg(data, keep) : NULL;

        if (!m) {
            overrun(nl);
            continue;
        }

        m->group = group;
        m->portid = portid;
        m->creds = *creds;
        enqueue(nl, m);
        found = true;
    }

    return found;
}

void netlink_broadcast(const struct net* net, int number, u32 group, const void* data, usize length) {
    struct ucred creds = { 0, 0, 0 };

    mutex_lock(&netlink_mutex);

    struct netlink_protocol* protocol = find_protocol(number);

    if (protocol)
        broadcast_locked(net, protocol, group, data, length, &creds, 0);

    mutex_unlock(&netlink_mutex);
}

static struct netlink_sock* find_port(const struct net* net, struct netlink_protocol* protocol, u32 portid) {
    struct netlink_sock* nl;

    list_for_each_entry(nl, &netlink_socks, node) {
        if (nl->sock->net == net && nl->protocol == protocol && nl->bound && nl->portid == portid)
            return nl;
    }

    return NULL;
}

static void put_error(struct nl_buffer* buf, const struct nlmsghdr* request, int error, bool cap) {
    usize body = error && !cap ? request->nlmsg_len : sizeof(*request);
    u8* payload = nl_start(buf, request, NLMSG_ERROR, cap || !error ? NLM_F_CAPPED : 0, sizeof(int) + body);

    if (!buf->header) return;

    *(int*)payload = error;
    memcpy(payload + sizeof(int), request, body);
    nl_end(buf);
}

// Runs one request and returns what to send back
static struct nl_msg* handle_request(struct netlink_sock* nl, const struct nlmsghdr* header) {
    struct netlink_protocol* protocol = nl->protocol;
    struct nl_msg* m = NULL;
    bool dump = (header->nlmsg_flags & NLM_F_DUMP) == NLM_F_DUMP;

    for (usize size = REPLY_START; size <= REPLY_MAX && !m; size *= 4) {
        struct nl_msg* reply = kvmalloc(sizeof(*reply) + size);
        if (!reply) return NULL;

        memset(reply, 0, sizeof(*reply));
        INIT_LIST_HEAD(&reply->node);

        struct nl_buffer buf = { .data = reply->data, .size = size };
        struct nl_request request = { nl->sock->net, header, NLMSG_DATA(header), header->nlmsg_len - sizeof(*header), &buf };
        int error = protocol->request ? protocol->request(&request) : -ECONNREFUSED;

        if (!error && dump) {
            int* status = nl_start(&buf, header, NLMSG_DONE, NLM_F_MULTI, sizeof(int));

            *status = 0;
            nl_end(&buf);
        } else if (error || (header->nlmsg_flags & NLM_F_ACK)) {
            if (error)
                buf.length = 0;

            put_error(&buf, header, error, nl->options & (1U << NETLINK_CAP_ACK));
        }

        reply->length = buf.length;

        if (buf.overflow)
            kvfree(reply);
        else
            m = reply;
    }

    return m;
}

// How much of a long list goes into one datagram: only whole messages
static usize next_part(const struct nl_msg* m, usize start) {
    usize end = start;

    while (end < m->length) {
        usize next = end + NLMSG_ALIGN(((const struct nlmsghdr*)(m->data + end))->nlmsg_len);

        if (next >= m->length)
            next = m->length;
        if (next - start > DUMP_PART && end > start) break;

        end = next;
    }

    return end - start;
}

// Gives an answer to the socket. The caller holds netlink_mutex. Owns the message.
static void queue_reply(struct netlink_sock* nl, struct nl_msg* reply) {
    usize part;

    if (!has_room(nl)) {
        overrun(nl);
        kvfree(reply);
        return;
    }

    if (reply->length <= DUMP_PART) {
        enqueue(nl, reply);
        return;
    }

    for (usize start = 0; start < reply->length; start += part) {
        part = next_part(reply, start);

        struct nl_msg* m = new_msg(reply->data + start, part);

        if (!m) {
            overrun(nl);
            break;
        }

        enqueue(nl, m);
    }

    kvfree(reply);
}

// One datagram can have several requests
static int send_to_kernel(struct netlink_sock* nl, const u8* data, usize length) {
    if (!nl->protocol->request) return -ECONNREFUSED;

    while (length >= sizeof(struct nlmsghdr)) {
        struct nlmsghdr* header = (struct nlmsghdr*)data;

        if (header->nlmsg_len < sizeof(*header) || header->nlmsg_len > length) return 0;

        struct nl_msg* reply = NULL;

        // Replies carry the address of the socket, whatever the request says
        header->nlmsg_pid = nl->portid;

        if ((header->nlmsg_flags & NLM_F_REQUEST) && header->nlmsg_type >= NLMSG_MIN_TYPE)
            reply = handle_request(nl, header);
        else if (header->nlmsg_flags & NLM_F_ACK) {
            reply = kvmalloc(sizeof(*reply) + 256);

            if (reply) {
                struct nl_buffer buf = { .data = reply->data, .size = 256 };

                memset(reply, 0, sizeof(*reply));
                INIT_LIST_HEAD(&reply->node);
                put_error(&buf, header, 0, true);
                reply->length = buf.length;
            }
        }

        if (reply && reply->length) {
            mutex_lock(&netlink_mutex);
            queue_reply(nl, reply);
            mutex_unlock(&netlink_mutex);
            reply = NULL;
        }

        kvfree(reply);

        usize used = NLMSG_ALIGN(header->nlmsg_len);

        if (used >= length) break;

        data += used;
        length -= used;
    }

    return 0;
}

// Socket operations

static int bind_port(struct netlink_sock* nl, u32 portid) {
    int result = 0;

    mutex_lock(&netlink_mutex);

    if (nl->bound) {
        result = portid && portid != nl->portid ? -EINVAL : 0;
    } else {
        if (!portid) {
            portid = pid_vnr(current->tgid);

            // Further sockets of a process get numbers that no process has
            while (find_port(nl->sock->net, nl->protocol, portid))
                portid = (u32)get_random_u64() | 0x80000000U;
        } else if (find_port(nl->sock->net, nl->protocol, portid)) {
            result = -EADDRINUSE;
        }

        if (!result) {
            nl->portid = portid;
            nl->bound = true;
        }
    }

    mutex_unlock(&netlink_mutex);

    return result;
}

static bool may_multicast(struct netlink_sock* nl) {
    return nl->protocol->user_multicast || net_capable(nl->sock->net, CAP_NET_ADMIN);
}

static int netlink_bind(struct socket* sock, const struct sockaddr* name, socklen_t len) {
    struct netlink_sock* nl = sock->sk;
    const struct sockaddr_nl* addr = (const struct sockaddr_nl*)name;

    if (len < sizeof(*addr) || addr->nl_family != AF_NETLINK) return -EINVAL;
    if (addr->nl_groups && !may_multicast(nl)) return -EPERM;

    int result = bind_port(nl, addr->nl_pid);

    if (!result) {
        u64 valid = nl->protocol->groups >= 32 ? 0xFFFFFFFFULL : (1ULL << nl->protocol->groups) - 1;

        nl->groups = (nl->groups & ~0xFFFFFFFFULL) | (addr->nl_groups & valid);
    }

    return result;
}

static int netlink_connect(struct socket* sock, const struct sockaddr* name, socklen_t len, int flags) {
    (void)flags;

    struct netlink_sock* nl = sock->sk;
    const struct sockaddr_nl* addr = (const struct sockaddr_nl*)name;

    if (len < sizeof(sa_family_t)) return -EINVAL;

    if (addr->nl_family == AF_UNSPEC) {
        nl->dst_portid = nl->dst_group = 0;
        return 0;
    }

    if (len < sizeof(*addr) || addr->nl_family != AF_NETLINK) return -EINVAL;
    if ((addr->nl_groups || addr->nl_pid) && !nl->protocol->user_send && !net_capable(sock->net, CAP_NET_ADMIN)) return -EPERM;

    int result = nl->bound ? 0 : bind_port(nl, 0);

    if (!result) {
        nl->dst_portid = addr->nl_pid;
        nl->dst_group = addr->nl_groups ? __builtin_ctz(addr->nl_groups) + 1 : 0;
    }

    return result;
}

static int netlink_getname(struct socket* sock, struct sockaddr* name, socklen_t* len, bool peer) {
    struct netlink_sock* nl = sock->sk;
    struct sockaddr_nl addr = { .nl_family = AF_NETLINK };

    addr.nl_pid = peer ? nl->dst_portid : nl->portid;
    addr.nl_groups = peer ? (nl->dst_group ? 1U << (nl->dst_group - 1) : 0) : (u32)nl->groups;
    memcpy(name, &addr, sizeof(addr));
    *len = sizeof(addr);

    return 0;
}

static ssize_t netlink_sendmsg(struct socket* sock, struct socket_msg* msg) {
    struct netlink_sock* nl = sock->sk;
    u32 portid = nl->dst_portid;
    u32 group = nl->dst_group;
    u64 deadline = sock_deadline(sock->sndtimeo);

    if (msg->flags & MSG_OOB) return -EOPNOTSUPP;

    if (msg->name) {
        const struct sockaddr_nl* addr = (const struct sockaddr_nl*)msg->name;

        if (msg->name_len < sizeof(*addr) || addr->nl_family != AF_NETLINK) return -EINVAL;

        portid = addr->nl_pid;
        group = addr->nl_groups ? __builtin_ctz(addr->nl_groups) + 1 : 0;

        if ((group || portid) && !nl->protocol->user_send && !net_capable(sock->net, CAP_NET_ADMIN)) return -EPERM;
    }

    if (!nl->bound) {
        int error = bind_port(nl, 0);
        if (error) return error;
    }

    if (msg->len > sock->sndbuf - 32) return -EMSGSIZE;

    if (!portid && !group) {
        int error = msg->len ? send_to_kernel(nl, msg->data, msg->len) : 0;
        return error ? error : (ssize_t)msg->len;
    }

    int error = 0;

    if (group) {
        mutex_lock(&netlink_mutex);
        bool found = group <= nl->protocol->groups &&
                     broadcast_locked(sock->net, nl->protocol, group, msg->data, msg->len, &msg->scm.creds, nl->portid);
        mutex_unlock(&netlink_mutex);

        // As in Linux, only an explicit unicast address makes this an error
        (void)found;

        if (!portid) return msg->len;
    }

    struct nl_msg* m = new_msg(msg->data, msg->len);
    if (!m) return -ENOBUFS;

    m->portid = nl->portid;
    m->creds = msg->scm.creds;

    for (;;) {
        mutex_lock(&netlink_mutex);

        struct netlink_sock* to = find_port(nl->sock->net, nl->protocol, portid);
        bool room = to && has_room(to);

        if (room) {
            m->length = wanted_length(to, m->data, msg->len);

            if (m->length)
                enqueue(to, m);
            else
                kvfree(m);
        }

        mutex_unlock(&netlink_mutex);

        if (room) return msg->len;

        error = !to ? -ECONNREFUSED : msg->flags & MSG_DONTWAIT ? -EAGAIN : 0;

        if (!error && deadline && timer_ticks() >= deadline)
            error = -EAGAIN;

        if (error) break;

        // The receiver can close its socket at any time, so there is no queue
        // to wait on
        set_current_state(TASK_INTERRUPTIBLE);
        schedule_timeout(10);

        if (signal_pending(current)) {
            error = -ERESTARTSYS;
            break;
        }
    }

    kvfree(m);

    return error;
}

static ssize_t netlink_recvmsg(struct socket* sock, struct socket_msg* msg) {
    struct netlink_sock* nl = sock->sk;
    u64 deadline = sock_deadline(sock->rcvtimeo);

    if (msg->flags & MSG_OOB) return -EOPNOTSUPP;

    for (;;) {
        int error = -__atomic_exchange_n(&nl->error, 0, __ATOMIC_ACQ_REL);

        if (error) return error;

        mutex_lock(&netlink_mutex);

        if (!list_empty(&nl->queue)) {
            struct nl_msg* m = list_entry(nl->queue.next, struct nl_msg, node);
            usize size = m->length < msg->len ? m->length : msg->len;
            bool peek = msg->flags & MSG_PEEK;

            if (!peek) {
                list_del(&m->node);
                __atomic_sub_fetch(&nl->queued, m->length + MSG_OVERHEAD, __ATOMIC_ACQ_REL);

                if (list_empty(&nl->queue))
                    nl->congested = false;
            }

            memcpy(msg->data, m->data, size);

            if (m->length > size)
                msg->out_flags |= MSG_TRUNC;

            if (msg->name) {
                struct sockaddr_nl addr = { .nl_family = AF_NETLINK, .nl_pid = m->portid };

                addr.nl_groups = m->group && m->group <= 32 ? 1U << (m->group - 1) : 0;
                memcpy(msg->name, &addr, sizeof(addr));
                msg->name_len = sizeof(addr);
            }

            if (nl->options & (1U << NETLINK_PKTINFO))
                msg->scm.group = m->group;

            msg->scm.creds = m->creds;
            msg->scm.has_creds = true;

            ssize_t result = msg->flags & MSG_TRUNC ? m->length : size;

            mutex_unlock(&netlink_mutex);

            if (!peek)
                kvfree(m);

            return result;
        }

        mutex_unlock(&netlink_mutex);

        if (msg->flags & MSG_DONTWAIT) return -EAGAIN;

        error = sock_wait_error(wait_event_interruptible_deadline(nl->wait, !list_empty(&nl->queue) || nl->error,
                                                                  deadline), sock->rcvtimeo);
        if (error) return error;
    }
}

static short netlink_poll(struct socket* sock, struct file* file, poll_table_t* table) {
    struct netlink_sock* nl = sock->sk;
    short mask = POLLOUT | POLLWRNORM;

    poll_wait(file, &nl->wait, table);

    if (nl->error)
        mask |= POLLERR;

    if (!list_empty(&nl->queue))
        mask |= POLLIN | POLLRDNORM;

    return mask;
}

static int set_filter(struct netlink_sock* nl, int name, const void* value, socklen_t len) {
    struct sk_filter* filter = NULL;

    if (name == SO_LOCK_FILTER) {
        nl->filter_locked |= *(const int*)value;
        return 0;
    }

    if (name != SO_ATTACH_FILTER && name != SO_DETACH_FILTER) return -ENOPROTOOPT;
    if (nl->filter_locked) return -EPERM;
    if (name == SO_DETACH_FILTER && !nl->filter) return -ENOENT;

    int error = name == SO_ATTACH_FILTER ? filter_create(value, len, &filter) : 0;

    if (error) return error;

    mutex_lock(&netlink_mutex);
    filter_replace(&nl->filter, filter);
    mutex_unlock(&netlink_mutex);

    return 0;
}

static int netlink_setsockopt(struct socket* sock, int level, int name, const void* value, socklen_t len) {
    struct netlink_sock* nl = sock->sk;
    u32 number;

    if (level == SOL_SOCKET) return set_filter(nl, name, value, len);
    if (level != SOL_NETLINK) return -ENOPROTOOPT;
    if (len < sizeof(number)) return -EINVAL;

    memcpy(&number, value, sizeof(number));

    switch (name) {
    case NETLINK_ADD_MEMBERSHIP:
    case NETLINK_DROP_MEMBERSHIP:
        if (!may_multicast(nl)) return -EPERM;
        if (!number || number > nl->protocol->groups) return -EINVAL;

        mutex_lock(&netlink_mutex);

        if (name == NETLINK_ADD_MEMBERSHIP)
            nl->groups |= 1ULL << (number - 1);
        else
            nl->groups &= ~(1ULL << (number - 1));

        mutex_unlock(&netlink_mutex);
        return 0;
    case NETLINK_LISTEN_ALL_NSID:
    case NETLINK_PKTINFO:
    case NETLINK_BROADCAST_ERROR:
    case NETLINK_NO_ENOBUFS:
    case NETLINK_CAP_ACK:
    case NETLINK_EXT_ACK:
    case NETLINK_GET_STRICT_CHK:
        nl->options = number ? nl->options | (1U << name) : nl->options & ~(1U << name);

        if (name == NETLINK_NO_ENOBUFS && number)
            nl->congested = false;
        return 0;
    default:
        return -ENOPROTOOPT;
    }
}

static int netlink_getsockopt(struct socket* sock, int level, int name, void* value, socklen_t* len) {
    struct netlink_sock* nl = sock->sk;
    int number;

    if (level == SOL_SOCKET) {
        if (name != SO_ERROR && name != SO_ACCEPTCONN) return -ENOPROTOOPT;

        number = name == SO_ERROR ? __atomic_exchange_n(&nl->error, 0, __ATOMIC_ACQ_REL) : 0;
    } else if (level != SOL_NETLINK) {
        return -ENOPROTOOPT;
    } else if (name == NETLINK_LIST_MEMBERSHIPS) {
        socklen_t size = (nl->protocol->groups + 31) / 32 * sizeof(u32);

        memcpy(value, &nl->groups, *len < size ? *len : size);
        *len = size;
        return 0;
    } else if (name >= NETLINK_PKTINFO && name <= NETLINK_GET_STRICT_CHK && name != 6 && name != 7) {
        number = !!(nl->options & (1U << name));
    } else {
        return -ENOPROTOOPT;
    }

    if (*len < sizeof(number)) return -EINVAL;

    *len = sizeof(number);
    memcpy(value, &number, sizeof(number));

    return 0;
}

static void netlink_release(struct socket* sock) {
    struct netlink_sock* nl = sock->sk;

    mutex_lock(&netlink_mutex);
    list_del(&nl->node);
    mutex_unlock(&netlink_mutex);

    while (!list_empty(&nl->queue)) {
        struct nl_msg* m = list_entry(nl->queue.next, struct nl_msg, node);

        list_del(&m->node);
        kvfree(m);
    }

    filter_replace(&nl->filter, NULL);
    kfree(nl);
}

static const struct proto_ops netlink_ops = {
    .release = netlink_release,
    .bind = netlink_bind,
    .connect = netlink_connect,
    .sendmsg = netlink_sendmsg,
    .recvmsg = netlink_recvmsg,
    .getsockopt = netlink_getsockopt,
    .setsockopt = netlink_setsockopt,
    .getname = netlink_getname,
    .poll = netlink_poll,
};

static int netlink_create(struct socket* sock, int number) {
    if (sock->type != SOCK_RAW && sock->type != SOCK_DGRAM) return -ESOCKTNOSUPPORT;
    if (number < 0 || number >= MAX_LINKS) return -EPROTONOSUPPORT;

    mutex_lock(&netlink_mutex);
    struct netlink_protocol* protocol = find_protocol(number);
    mutex_unlock(&netlink_mutex);

    if (!protocol) return -EPROTONOSUPPORT;

    struct netlink_sock* nl = kzalloc(sizeof(*nl));
    if (!nl) return -ENOMEM;

    nl->sock = sock;
    nl->protocol = protocol;
    INIT_LIST_HEAD(&nl->queue);
    INIT_LIST_HEAD(&nl->node);
    init_waitqueue_head(&nl->wait);
    sock->sk = nl;
    sock->ops = &netlink_ops;

    mutex_lock(&netlink_mutex);
    list_add_tail(&nl->node, &netlink_socks);
    mutex_unlock(&netlink_mutex);

    return 0;
}

// /proc/net/netlink
void netlink_seq_show(struct seq_file* m) {
    struct netlink_sock* nl;

    seq_puts(m, "sk               Eth Pid        Groups   Rmem     Wmem     Dump  Locks    Drops    Inode\n");
    mutex_lock(&netlink_mutex);

    list_for_each_entry(nl, &netlink_socks, node) {
        struct file* file = nl->sock->file;

        if (nl->sock->net != current_net()) continue;

        seq_printf(m, "%016llx %-3d %-10u %08x %-8llu %-8d %-5d %-8d %-8u %-8llu\n", (u64)nl, nl->protocol->protocol,
                   nl->portid, (u32)nl->groups, (u64)nl->queued, 0, 0, 2, nl->drops, file ? file->inode->ino : 0);
    }

    mutex_unlock(&netlink_mutex);
}

static struct netlink_protocol usersock = {
    .protocol = NETLINK_USERSOCK,
    .groups = 32,
    .user_send = true,
    .user_multicast = true,
};

static struct net_proto_family netlink_family = { .family = AF_NETLINK, .create = netlink_create };

static int netlink_init(void) {
    netlink_register(&usersock);

    return sock_register(&netlink_family);
}

subsys_initcall(netlink_init);

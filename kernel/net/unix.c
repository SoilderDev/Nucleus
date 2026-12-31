#include <nucleus/kernel.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/net/net_namespace.h>
#include <nucleus/net/sock_diag.h>
#include <nucleus/net/un.h>
#include <nucleus/proc/sched.h>
#include <nucleus/uaccess.h>

#define RCV_SHUTDOWN 1
#define SEND_SHUTDOWN 2
#define BOTH_SHUTDOWN 3

#define MSG_OVERHEAD  768       // what Linux charges for a small message
#define STREAM_CHUNK  32768


#define FIONREAD  0x541B
#define SIOCOUTQ  0x5411

#define POLL_IN  (POLLIN | POLLRDNORM)
#define POLL_OUT (POLLOUT | POLLWRNORM | POLLWRBAND)
#define POLLWRBAND 0x0200
#define POLLMSG    0x0400

enum unix_state { UNIX_CLOSED, UNIX_CONNECTED, UNIX_LISTENING };

// Names do not change, and accepted sockets share the one of the listener
struct unix_addr {
    u32 count;
    socklen_t len;
    struct sockaddr_un name;
    struct path path;           // for names in the file system
};

struct unix_sock;

struct unix_msg {
    struct list_head node;
    struct unix_sock* owner;    // the sender, whose buffer this uses
    usize charge;
    struct unix_addr* addr;
    struct ucred creds;
    int nr_files;
    struct file** files;
    usize len;
    usize consumed;
    u8 data[];
};

struct unix_sock {
    u32 count;
    int type;
    enum unix_state state;
    bool dead;
    struct socket* sock;        // NULL if closed or not accepted yet
    struct unix_addr* addr;
    struct unix_sock* peer;
    struct ucred peer_creds;
    struct list_head queue;     // unix_msg
    u32 queue_length;
    usize queue_bytes;
    usize wmem;                 // charge of all messages that were not received
    u32 shutdown;
    int error;
    struct list_head embryos;   // connections to accept, linked by embryo_node
    struct list_head embryo_node;
    u32 embryo_count;
    u32 backlog;
    wait_queue_head_t wait;
    wait_queue_head_t peer_wait; // senders and connecting sockets
    struct list_head node;
    u32 inflight;               // references from messages
    i32 external;               // see collect_garbage()
    bool candidate;
    bool reachable;
};

// Protects everything here. Connected sockets change each other all the time,
// so locks per socket would mostly be taken in pairs.
static mutex_t unix_mutex = MUTEX_INIT;
static LIST_HEAD(unix_socks);
static u32 total_inflight = 0;
static u32 next_autobind = 1;
static const struct proto_ops unix_ops;

static void addr_put(struct unix_addr* addr) {
    if (!addr || __atomic_sub_fetch(&addr->count, 1, __ATOMIC_ACQ_REL)) return;

    path_put(&addr->path);
    kfree(addr);
}

static struct unix_addr* addr_get(struct unix_addr* addr) {
    if (addr)
        __atomic_add_fetch(&addr->count, 1, __ATOMIC_RELAXED);

    return addr;
}

static struct unix_sock* sock_get_ref(struct unix_sock* u) {
    __atomic_add_fetch(&u->count, 1, __ATOMIC_RELAXED);
    return u;
}

static void sock_put_ref(struct unix_sock* u) {
    if (!u || __atomic_sub_fetch(&u->count, 1, __ATOMIC_ACQ_REL)) return;

    addr_put(u->addr);
    kfree(u);
}

static struct unix_sock* new_sock(int type) {
    struct unix_sock* u = kzalloc(sizeof(*u));
    if (!u) return NULL;

    u->count = 1;
    u->type = type;
    u->backlog = UNIX_MAX_DGRAM_QLEN;
    INIT_LIST_HEAD(&u->queue);
    INIT_LIST_HEAD(&u->embryos);
    INIT_LIST_HEAD(&u->embryo_node);
    INIT_LIST_HEAD(&u->node);
    init_waitqueue_head(&u->wait);
    init_waitqueue_head(&u->peer_wait);

    return u;
}

static u32 send_buffer(struct unix_sock* u) {
    return u->sock ? u->sock->sndbuf : SOCK_BUF_SIZE;
}

static bool writable(struct unix_sock* u) {
    return u->state != UNIX_LISTENING && __atomic_load_n(&u->wmem, __ATOMIC_ACQUIRE) * 4 <= send_buffer(u);
}

// Messages

static struct unix_sock* unix_file(struct file* file) {
    if (file->f_op != &socket_fops) return NULL;

    struct socket* sock = file->private_data;

    return sock->ops == &unix_ops ? sock->sk : NULL;
}

// Counts the sockets that a message carries. The caller holds unix_mutex.
static void account_files(struct file** files, int count, int change) {
    for (int i = 0; i < count; i++) {
        struct unix_sock* u = unix_file(files[i]);

        if (u) {
            u->inflight += change;
            total_inflight += change;
        }
    }
}

static struct unix_msg* new_msg(struct unix_sock* owner, usize size) {
    struct unix_msg* m = kvmalloc(sizeof(*m) + size);
    if (!m) return NULL;

    memset(m, 0, sizeof(*m));
    INIT_LIST_HEAD(&m->node);
    m->owner = sock_get_ref(owner);
    m->charge = size + MSG_OVERHEAD;
    m->len = size;
    __atomic_add_fetch(&owner->wmem, m->charge, __ATOMIC_ACQ_REL);

    return m;
}

// Call it without unix_mutex: closing a file can release a socket
static void free_msg(struct unix_msg* m) {
    struct unix_sock* owner = m->owner;

    for (int i = 0; i < m->nr_files; i++)
        fput(m->files[i]);

    kfree(m->files);
    __atomic_sub_fetch(&owner->wmem, m->charge, __ATOMIC_ACQ_REL);

    if (writable(owner))
        wake_up_poll(&owner->wait, POLL_OUT);
    else
        wake_up_poll(&owner->wait, POLLMSG); // only for blocked senders

    sock_put_ref(owner);
    addr_put(m->addr);
    kvfree(m);
}

static void free_msgs(struct list_head* list) {
    while (!list_empty(list)) {
        struct unix_msg* m = list_entry(list->next, struct unix_msg, node);

        list_del(&m->node);
        free_msg(m);
    }
}

static void queue_msg(struct unix_sock* to, struct unix_msg* m) {
    account_files(m->files, m->nr_files, 1);
    list_add_tail(&m->node, &to->queue);
    to->queue_length++;
    to->queue_bytes += m->len;
}

static void unqueue_msg(struct unix_sock* from, struct unix_msg* m) {
    account_files(m->files, m->nr_files, -1);
    list_del(&m->node);
    from->queue_length--;
    from->queue_bytes -= m->len - m->consumed;
}

static void take_queue(struct unix_sock* u, struct list_head* list) {
    while (!list_empty(&u->queue)) {
        struct unix_msg* m = list_entry(u->queue.next, struct unix_msg, node);

        unqueue_msg(u, m);
        list_add_tail(&m->node, list);
    }
}

// Sockets can be sent over themselves or each other. When the last descriptor
// is closed, they would keep each other alive for ever. This finds sockets that
// are only referenced from messages which nobody can receive any more.

static void for_each_carried(struct unix_sock* u, void (*fn)(struct unix_sock*)) {
    struct unix_msg* m;
    struct unix_sock* embryo;

    list_for_each_entry(m, &u->queue, node) {
        for (int i = 0; i < m->nr_files; i++) {
            struct unix_sock* carried = unix_file(m->files[i]);

            if (carried && carried->candidate)
                fn(carried);
        }
    }

    list_for_each_entry(embryo, &u->embryos, embryo_node)
        for_each_carried(embryo, fn);
}

static void drop_external(struct unix_sock* u) {
    u->external--;
}

static bool reach_changed;

static void mark_reachable(struct unix_sock* u) {
    if (!u->reachable)
        u->reachable = reach_changed = true;
}

static void take_garbage(struct unix_sock* u, struct list_head* list) {
    struct unix_sock* embryo;

    take_queue(u, list);

    list_for_each_entry(embryo, &u->embryos, embryo_node)
        take_garbage(embryo, list);
}

static void collect_garbage(void) {
    struct unix_sock* u;
    LIST_HEAD(garbage);

    mutex_lock(&unix_mutex);

    if (!total_inflight) {
        mutex_unlock(&unix_mutex);
        return;
    }

    list_for_each_entry(u, &unix_socks, node) {
        struct file* file = u->sock ? __atomic_load_n(&u->sock->file, __ATOMIC_ACQUIRE) : NULL;

        u->candidate = u->inflight && file && __atomic_load_n(&file->count, __ATOMIC_ACQUIRE) == u->inflight;
        u->external = u->inflight;
        u->reachable = false;
    }

    // What remains of the count are references from outside of the candidates
    list_for_each_entry(u, &unix_socks, node) {
        if (u->candidate)
            for_each_carried(u, drop_external);
    }

    do {
        reach_changed = false;

        list_for_each_entry(u, &unix_socks, node) {
            if (u->candidate && u->external > 0)
                mark_reachable(u);
        }

        list_for_each_entry(u, &unix_socks, node) {
            if (u->candidate && u->reachable)
                for_each_carried(u, mark_reachable);
        }
    } while (reach_changed);

    list_for_each_entry(u, &unix_socks, node) {
        if (u->candidate && !u->reachable)
            take_garbage(u, &garbage);
    }

    mutex_unlock(&unix_mutex);
    free_msgs(&garbage);
}

// Names

static bool valid_name(const struct sockaddr* addr, socklen_t len) {
    return len >= sizeof(sa_family_t) && len <= sizeof(struct sockaddr_un) && addr->sa_family == AF_UNIX;
}

// Copies a name and gives one in the file system its exact length
static struct unix_addr* make_addr(const struct sockaddr* name, socklen_t len) {
    struct unix_addr* addr = kzalloc(sizeof(*addr) + 1);
    if (!addr) return NULL;

    addr->count = 1;
    memcpy(&addr->name, name, len);

    if (addr->name.sun_path[0])
        len = sizeof(sa_family_t) + strnlen(addr->name.sun_path, len - sizeof(sa_family_t)) + 1;

    addr->len = len;

    return addr;
}

static bool is_abstract(const struct unix_addr* addr) {
    return !addr->name.sun_path[0];
}

static struct unix_sock* find_abstract(const struct net* net, const struct unix_addr* addr) {
    struct unix_sock* u;

    list_for_each_entry(u, &unix_socks, node) {
        if (u->addr && !u->addr->path.dentry && u->addr->len == addr->len && u->sock &&
            u->sock->net == net && !memcmp(&u->addr->name, &addr->name, addr->len))
            return u;
    }

    return NULL;
}

static struct unix_sock* find_inode(struct inode* inode) {
    struct unix_sock* u;

    list_for_each_entry(u, &unix_socks, node) {
        if (u->sock && u->addr && u->addr->path.dentry && u->addr->path.dentry->inode == inode)
            return u;
    }

    return NULL;
}

// Finds the socket with a name and returns a reference
static struct unix_sock* find_sock(const struct net* net, const struct sockaddr* name, socklen_t len, int type, int* error) {
    struct unix_addr* addr = make_addr(name, len);
    struct unix_sock* found = NULL;
    struct path path = { NULL, NULL };

    if (!addr) {
        *error = -ENOMEM;
        return NULL;
    }

    *error = is_abstract(addr) ? 0 : vfs_lookup_socket(addr->name.sun_path, &path);

    if (!*error) {
        mutex_lock(&unix_mutex);

        found = path.dentry ? find_inode(path.dentry->inode) : find_abstract(net, addr);

        if (!found)
            *error = -ECONNREFUSED;
        else if (found->type != type) {
            *error = -EPROTOTYPE;
            found = NULL;
        } else
            sock_get_ref(found);

        mutex_unlock(&unix_mutex);
        path_put(&path);
    }

    addr_put(addr);

    return found;
}

// Picks an unused abstract name of five hexadecimal digits
static int autobind(struct unix_sock* u) {
    struct sockaddr_un name = { .sun_family = AF_UNIX };
    struct unix_addr* addr = NULL;
    int result = 0;

    mutex_lock(&unix_mutex);

    while (!u->addr && !result) {
        snprintf(name.sun_path + 1, 6, "%05x", next_autobind++ & 0xFFFFF);
        addr = make_addr((struct sockaddr*)&name, sizeof(sa_family_t) + 6);

        if (!addr)
            result = -ENOMEM;
        else if (find_abstract(u->sock->net, addr))
            addr_put(addr);
        else
            u->addr = addr;
    }

    mutex_unlock(&unix_mutex);

    return result;
}

static int unix_bind(struct socket* sock, const struct sockaddr* name, socklen_t len) {
    struct unix_sock* u = sock->sk;

    if (len == sizeof(sa_family_t) && name->sa_family == AF_UNIX) return u->addr ? -EINVAL : autobind(u);
    if (!valid_name(name, len)) return -EINVAL;
    if (u->addr) return -EINVAL;

    struct unix_addr* addr = make_addr(name, len);
    if (!addr) return -ENOMEM;

    int result = is_abstract(addr) ? 0 : vfs_create_socket(addr->name.sun_path, &addr->path);

    if (!result) {
        mutex_lock(&unix_mutex);

        if (u->addr)
            result = -EINVAL;
        else if (is_abstract(addr) && find_abstract(sock->net, addr))
            result = -EADDRINUSE;
        else
            u->addr = addr;

        mutex_unlock(&unix_mutex);
    }

    if (result < 0)
        addr_put(addr);

    return result;
}

static void copy_name(const struct unix_addr* addr, struct sockaddr* name, socklen_t* len) {
    if (addr) {
        memcpy(name, &addr->name, addr->len);
        *len = addr->len;
    } else {
        name->sa_family = AF_UNIX;
        *len = sizeof(sa_family_t);
    }
}

// The sender of a message. Without a name, there is not even a family.
static void copy_sender(const struct unix_msg* m, struct socket_msg* msg) {
    if (!msg->name) return;

    if (m->addr)
        copy_name(m->addr, msg->name, &msg->name_len);
    else
        msg->name_len = 0;
}

static int unix_getname(struct socket* sock, struct sockaddr* name, socklen_t* len, bool peer) {
    struct unix_sock* u = sock->sk;
    int result = 0;

    mutex_lock(&unix_mutex);

    if (peer)
        u = u->peer;

    if (u)
        copy_name(u->addr, name, len);
    else
        result = -ENOTCONN;

    mutex_unlock(&unix_mutex);

    return result;
}

// Connections

static bool connection_based(struct unix_sock* u) {
    return u->type != SOCK_DGRAM;
}

// Takes a socket apart. The caller holds unix_mutex, and frees the messages and
// drops the reference to the peer later.
static struct unix_sock* close_sock(struct unix_sock* u, bool embryo, struct list_head* msgs) {
    struct unix_sock* peer = u->peer;
    struct unix_sock* other;

    u->dead = true;
    u->sock = NULL;
    u->state = UNIX_CLOSED;
    u->shutdown = BOTH_SHUTDOWN;
    u->peer = NULL;
    list_del(&u->node);

    if (peer && connection_based(u)) {
        peer->shutdown = BOTH_SHUTDOWN;

        // Data that nobody read is an error for the sender
        if (!list_empty(&u->queue) || embryo)
            peer->error = ECONNRESET;

        wake_up_poll(&peer->wait, 0);
    }

    if (!connection_based(u)) {
        // They can send again, if only to learn that this one is gone
        list_for_each_entry(other, &unix_socks, node) {
            if (other->peer == u)
                wake_up_poll(&other->wait, 0);
        }
    }

    take_queue(u, msgs);
    wake_up_poll(&u->peer_wait, 0);

    return peer;
}

static void unix_release(struct socket* sock) {
    struct unix_sock* u = sock->sk;
    struct unix_sock* embryo;
    LIST_HEAD(msgs);
    LIST_HEAD(embryos);

    mutex_lock(&unix_mutex);

    bool inflight = total_inflight;
    struct unix_sock* peer = close_sock(u, false, &msgs);

    while (!list_empty(&u->embryos)) {
        embryo = list_entry(u->embryos.next, struct unix_sock, embryo_node);
        list_del(&embryo->embryo_node);
        list_add_tail(&embryo->embryo_node, &embryos);
        sock_put_ref(close_sock(embryo, true, &msgs));
    }

    mutex_unlock(&unix_mutex);
    free_msgs(&msgs);

    while (!list_empty(&embryos)) {
        embryo = list_entry(embryos.next, struct unix_sock, embryo_node);
        list_del(&embryo->embryo_node);
        sock_put_ref(embryo);
    }

    sock_put_ref(peer);
    sock_put_ref(u);

    if (inflight)
        collect_garbage();
}

static int unix_listen(struct socket* sock, int backlog) {
    struct unix_sock* u = sock->sk;
    int result = 0;

    if (!connection_based(u)) return -EOPNOTSUPP;

    mutex_lock(&unix_mutex);

    if (!u->addr || u->state == UNIX_CONNECTED) {
        result = -EINVAL;
    } else {
        if ((u32)backlog > u->backlog)
            wake_up_poll(&u->peer_wait, 0);

        u->state = UNIX_LISTENING;
        u->backlog = backlog;
        u->peer_creds = current_ucred();
    }

    mutex_unlock(&unix_mutex);

    return result;
}

static bool backlog_full(struct unix_sock* listener) {
    return __atomic_load_n(&listener->embryo_count, __ATOMIC_ACQUIRE) > listener->backlog;
}

static int connect_stream(struct socket* sock, const struct sockaddr* name, socklen_t len, int flags) {
    struct unix_sock* u = sock->sk;
    u64 deadline = sock_deadline(sock->sndtimeo);
    int result = 0;

    if (!valid_name(name, len) || len == sizeof(sa_family_t)) return -EINVAL;

    if (sock->passcred && !u->addr) {
        result = autobind(u);
        if (result < 0) return result;
    }

    struct unix_sock* embryo = new_sock(u->type);
    if (!embryo) return -ENOMEM;

    for (;;) {
        struct unix_sock* listener = find_sock(sock->net, name, len, u->type, &result);
        if (!listener) break;

        mutex_lock(&unix_mutex);

        if (listener->dead || listener->state != UNIX_LISTENING || (listener->shutdown & RCV_SHUTDOWN))
            result = -ECONNREFUSED;
        else if (u->state == UNIX_CONNECTED)
            result = -EISCONN;
        else if (u->state != UNIX_CLOSED)
            result = -EINVAL;
        else if (backlog_full(listener))
            result = -EAGAIN;

        if (!result) {
            embryo->state = u->state = UNIX_CONNECTED;
            embryo->peer = sock_get_ref(u);
            embryo->peer_creds = current_ucred();
            embryo->addr = addr_get(listener->addr);
            u->peer = sock_get_ref(embryo);
            u->peer_creds = listener->peer_creds;
            u->shutdown = 0;
            list_add_tail(&embryo->node, &unix_socks);
            list_add_tail(&embryo->embryo_node, &listener->embryos);
            listener->embryo_count++;
            wake_up_poll(&listener->wait, POLL_IN);
            mutex_unlock(&unix_mutex);
            sock_put_ref(listener);
            return 0;
        }

        mutex_unlock(&unix_mutex);

        if (result != -EAGAIN || (flags & O_NONBLOCK)) {
            sock_put_ref(listener);
            break;
        }

        result = wait_event_interruptible_deadline(listener->peer_wait, listener->dead || !backlog_full(listener) ||
                                                   listener->state != UNIX_LISTENING, deadline);
        sock_put_ref(listener);

        if (result) {
            result = sock_wait_error(result, sock->sndtimeo);
            break;
        }
    }

    sock_put_ref(embryo);

    return result;
}

static int connect_dgram(struct socket* sock, const struct sockaddr* name, socklen_t len) {
    struct unix_sock* u = sock->sk;
    struct unix_sock* other = NULL;
    LIST_HEAD(msgs);
    int result = 0;

    if (len < sizeof(sa_family_t)) return -EINVAL;

    if (name->sa_family != AF_UNSPEC) {
        if (!valid_name(name, len) || len == sizeof(sa_family_t)) return -EINVAL;

        if (sock->passcred && !u->addr) {
            result = autobind(u);
            if (result < 0) return result;
        }

        other = find_sock(sock->net, name, len, u->type, &result);
        if (!other) return result;
    }

    mutex_lock(&unix_mutex);

    // A connected socket only takes messages from its peer
    if (other && other->peer && other->peer != u) {
        mutex_unlock(&unix_mutex);
        sock_put_ref(other);
        return -EPERM;
    }

    struct unix_sock* old = u->peer;

    u->peer = other;
    u->state = other ? UNIX_CONNECTED : UNIX_CLOSED;

    if (old && old != other) {
        take_queue(u, &msgs);

        if (!list_empty(&msgs) && old->peer == u)
            old->error = ECONNRESET;
    }

    wake_up_poll(&u->wait, 0);
    mutex_unlock(&unix_mutex);
    free_msgs(&msgs);
    sock_put_ref(old);

    return 0;
}

static int unix_connect(struct socket* sock, const struct sockaddr* name, socklen_t len, int flags) {
    struct unix_sock* u = sock->sk;

    return connection_based(u) ? connect_stream(sock, name, len, flags) : connect_dgram(sock, name, len);
}

static int unix_accept(struct socket* sock, struct socket* child, int flags) {
    struct unix_sock* u = sock->sk;
    u64 deadline = sock_deadline(sock->rcvtimeo);

    if (!connection_based(u)) return -EOPNOTSUPP;

    for (;;) {
        mutex_lock(&unix_mutex);

        if (u->state != UNIX_LISTENING) {
            mutex_unlock(&unix_mutex);
            return -EINVAL;
        }

        if (!list_empty(&u->embryos)) {
            struct unix_sock* embryo = list_entry(u->embryos.next, struct unix_sock, embryo_node);

            list_del(&embryo->embryo_node);
            u->embryo_count--;
            embryo->sock = child;
            child->sk = embryo;
            wake_up_poll(&u->peer_wait, 0);
            mutex_unlock(&unix_mutex);

            return 0;
        }

        bool ended = u->shutdown & RCV_SHUTDOWN;

        mutex_unlock(&unix_mutex);

        if (ended) return -EINVAL;
        if (flags & O_NONBLOCK) return -EAGAIN;

        int result = wait_event_interruptible_deadline(u->wait, !list_empty(&u->embryos) ||
                                                       (u->shutdown & RCV_SHUTDOWN), deadline);
        if (result) return sock_wait_error(result, sock->rcvtimeo);
    }
}

static int unix_socketpair(struct socket* a, struct socket* b) {
    struct unix_sock* ua = a->sk;
    struct unix_sock* ub = b->sk;

    ua->peer = sock_get_ref(ub);
    ub->peer = sock_get_ref(ua);
    ua->state = ub->state = UNIX_CONNECTED;
    ua->peer_creds = ub->peer_creds = current_ucred();

    return 0;
}

static int unix_shutdown(struct socket* sock, int how) {
    struct unix_sock* u = sock->sk;

    if (how < SHUT_RD || how > SHUT_RDWR) return -EINVAL;

    u32 mode = how + 1;

    mutex_lock(&unix_mutex);
    u->shutdown |= mode;

    if (u->peer && connection_based(u)) {
        u->peer->shutdown |= (mode & RCV_SHUTDOWN ? SEND_SHUTDOWN : 0) | (mode & SEND_SHUTDOWN ? RCV_SHUTDOWN : 0);
        wake_up_poll(&u->peer->wait, 0);
    }

    wake_up_poll(&u->wait, 0);
    wake_up_poll(&u->peer_wait, 0);
    mutex_unlock(&unix_mutex);

    return 0;
}

// Sending

static int take_error(struct unix_sock* u) {
    return -__atomic_exchange_n(&u->error, 0, __ATOMIC_ACQ_REL);
}

// Waits for room in the buffer of the sender
static int wait_writable(struct socket* sock, struct unix_sock* u, int flags, u64 deadline) {
    int error = take_error(u);

    if (error) return error;
    if (u->shutdown & SEND_SHUTDOWN) return -EPIPE;
    if (__atomic_load_n(&u->wmem, __ATOMIC_ACQUIRE) < sock->sndbuf) return 0;
    if (flags & MSG_DONTWAIT) return -EAGAIN;

    int result = wait_event_interruptible_deadline(u->wait,
        __atomic_load_n(&u->wmem, __ATOMIC_ACQUIRE) < sock->sndbuf || u->error || (u->shutdown & SEND_SHUTDOWN),
        deadline);

    if (result) return sock_wait_error(result, sock->sndtimeo);

    error = take_error(u);

    return error ? error : u->shutdown & SEND_SHUTDOWN ? -EPIPE : 0;
}

// Moves the files from the cookie to the message
static void attach_scm(struct unix_msg* m, struct scm_cookie* scm, struct unix_sock* u) {
    m->creds = scm->creds;
    m->files = scm->files;
    m->nr_files = scm->nr_files;
    m->addr = addr_get(u->addr);
    scm->files = NULL;
    scm->nr_files = 0;
}

static ssize_t send_stream(struct socket* sock, struct socket_msg* msg) {
    struct unix_sock* u = sock->sk;
    u64 deadline = sock_deadline(sock->sndtimeo);
    usize sent = 0;
    int error = 0;

    if (msg->flags & MSG_OOB) return -EOPNOTSUPP;
    if (msg->name) return u->state == UNIX_CONNECTED ? -EISCONN : -EOPNOTSUPP;
    if (!u->peer && !(u->shutdown & SEND_SHUTDOWN)) return -ENOTCONN;

    while (sent < msg->len && !error) {
        usize size = msg->len - sent;

        error = wait_writable(sock, u, msg->flags, deadline);
        if (error) break;

        if (size > STREAM_CHUNK)
            size = STREAM_CHUNK;
        if (size > sock->sndbuf / 2)
            size = sock->sndbuf / 2;

        struct unix_msg* m = new_msg(u, size);

        if (!m) {
            error = -ENOMEM;
            break;
        }

        memcpy(m->data, (u8*)msg->data + sent, size);
        mutex_lock(&unix_mutex);

        struct unix_sock* peer = u->peer;

        if (!peer || peer->dead || (peer->shutdown & RCV_SHUTDOWN) || (u->shutdown & SEND_SHUTDOWN)) {
            error = -EPIPE;
        } else {
            attach_scm(m, &msg->scm, u);
            queue_msg(peer, m);
            wake_up_poll(&peer->wait, POLL_IN);
            sent += size;
            m = NULL;
        }

        mutex_unlock(&unix_mutex);

        if (m)
            free_msg(m);
    }

    if (sent) return sent;

    if (error == -EPIPE && !(msg->flags & MSG_NOSIGNAL))
        send_sig(SIGPIPE, current, false);

    return error;
}

static bool peer_full(struct unix_sock* u, struct unix_sock* other) {
    return other->peer != u && __atomic_load_n(&other->queue_length, __ATOMIC_ACQUIRE) > other->backlog;
}

static ssize_t send_dgram(struct socket* sock, struct socket_msg* msg) {
    struct unix_sock* u = sock->sk;
    struct unix_sock* other = NULL;
    u64 deadline = sock_deadline(sock->sndtimeo);
    int error = 0;

    if (msg->flags & MSG_OOB) return -EOPNOTSUPP;

    if (u->type == SOCK_SEQPACKET) {
        error = take_error(u);
        if (error) return error;
        if (u->state != UNIX_CONNECTED) return -ENOTCONN;

        msg->name = NULL;
    }

    if (sock->passcred && !u->addr) {
        error = autobind(u);
        if (error) return error;
    }

    if (msg->len > sock->sndbuf - 32) return -EMSGSIZE;

    if (msg->name) {
        if (!valid_name(msg->name, msg->name_len) || msg->name_len == sizeof(sa_family_t)) return -EINVAL;
    } else if (!u->peer) {
        return u->shutdown & SEND_SHUTDOWN ? -EPIPE : -ENOTCONN;
    }

    error = wait_writable(sock, u, msg->flags, deadline);
    if (error) return error;

    struct unix_msg* m = new_msg(u, msg->len);
    if (!m) return -ENOMEM;

    memcpy(m->data, msg->data, msg->len);

    if (msg->name)
        other = find_sock(sock->net, msg->name, msg->name_len, u->type, &error);

    while (!error) {
        LIST_HEAD(lost);
        struct unix_sock* gone = NULL;

        mutex_lock(&unix_mutex);

        if (!msg->name) {
            if (other != u->peer) {
                sock_put_ref(other);
                other = u->peer ? sock_get_ref(u->peer) : NULL;
            }
        }

        if (!other) {
            error = -ECONNRESET;
        } else if (other->peer && other->peer != u) {
            error = -EPERM;
        } else if (other->dead) {
            error = -ECONNREFUSED;

            if (u->type == SOCK_SEQPACKET) {
                error = -EPIPE;
            } else if (u->peer == other) {
                gone = u->peer;
                u->peer = NULL;
                u->state = UNIX_CLOSED;
                take_queue(u, &lost);
            }
        } else if (other->shutdown & RCV_SHUTDOWN) {
            error = -EPIPE;
        } else if (!peer_full(u, other)) {
            attach_scm(m, &msg->scm, u);
            queue_msg(other, m);
            wake_up_poll(&other->wait, POLL_IN);
            mutex_unlock(&unix_mutex);
            sock_put_ref(other);
            return msg->len;
        }

        mutex_unlock(&unix_mutex);
        free_msgs(&lost);
        sock_put_ref(gone);

        if (error) break;

        if (msg->flags & MSG_DONTWAIT) {
            error = -EAGAIN;
            break;
        }

        error = sock_wait_error(wait_event_interruptible_deadline(other->peer_wait,
            other->dead || !peer_full(u, other) || (other->shutdown & RCV_SHUTDOWN), deadline), sock->sndtimeo);
    }

    sock_put_ref(other);
    free_msg(m);

    return error;
}

static ssize_t unix_sendmsg(struct socket* sock, struct socket_msg* msg) {
    if (msg->scm.nr_files && !capable(CAP_SYS_RESOURCE) &&
        __atomic_load_n(&total_inflight, __ATOMIC_RELAXED) > rlimit(RLIMIT_NOFILE)) return -ETOOMANYREFS;

    return sock_is_stream(sock) ? send_stream(sock, msg) : send_dgram(sock, msg);
}

// Receiving

// Gives the files of a message to the receiver, or more references to them if
// the message stays in the queue
static int detach_files(struct unix_msg* m, struct scm_cookie* scm, bool peek) {
    if (!m->nr_files) return 0;

    if (peek) {
        struct file** copy = kmalloc(m->nr_files * sizeof(*copy));
        if (!copy) return -ENOMEM;

        for (int i = 0; i < m->nr_files; i++)
            copy[i] = get_file(m->files[i]);

        scm->files = copy;
    } else {
        account_files(m->files, m->nr_files, -1);
        scm->files = m->files;
    }

    scm->nr_files = m->nr_files;

    if (!peek) {
        m->files = NULL;
        m->nr_files = 0;
    }

    return 0;
}

static bool same_creds(const struct ucred* a, const struct ucred* b) {
    return a->pid == b->pid && a->uid == b->uid && a->gid == b->gid;
}

// Copies what is there, up to msg->len bytes. The caller holds unix_mutex.
static int take_stream(struct socket* sock, struct socket_msg* msg, usize* done, struct list_head* used) {
    struct unix_sock* u = sock->sk;
    bool peek = msg->flags & MSG_PEEK;
    struct unix_msg* m;
    struct unix_msg* next;

    list_for_each_entry_safe(m, next, &u->queue, node) {
        if (*done == msg->len) break;

        // Bytes of different senders are not mixed if that matters
        if (msg->scm.has_creds) {
            if (sock->passcred && !same_creds(&msg->scm.creds, &m->creds)) return 1;
        } else {
            msg->scm.creds = m->creds;
            msg->scm.has_creds = true;

            copy_sender(m, msg);
        }

        usize size = m->len - m->consumed;

        if (size > msg->len - *done)
            size = msg->len - *done;

        memcpy((u8*)msg->data + *done, m->data + m->consumed, size);
        *done += size;

        bool files = m->nr_files;
        int error = detach_files(m, &msg->scm, peek);
        if (error) return error;

        if (!peek) {
            m->consumed += size;
            u->queue_bytes -= size;

            if (m->consumed == m->len) {
                unqueue_msg(u, m);
                list_add_tail(&m->node, used);
            }
        }

        if (files) return 1;
    }

    return 0;
}

static bool stream_ready(struct unix_sock* u) {
    return !list_empty(&u->queue) || u->error || (u->shutdown & RCV_SHUTDOWN);
}

static ssize_t recv_stream(struct socket* sock, struct socket_msg* msg) {
    struct unix_sock* u = sock->sk;
    u64 deadline = sock_deadline(sock->rcvtimeo);
    usize done = 0;
    usize target = msg->flags & MSG_WAITALL ? msg->len : sock->rcvlowat < msg->len ? sock->rcvlowat : msg->len;
    int error = 0;

    if (u->state != UNIX_CONNECTED) return -EINVAL;
    if (msg->flags & MSG_OOB) return -EOPNOTSUPP;

    if (msg->name)
        msg->name_len = 0;

    for (;;) {
        LIST_HEAD(used);

        if (msg->flags & MSG_PEEK)
            done = 0;

        mutex_lock(&unix_mutex);
        int result = take_stream(sock, msg, &done, &used);
        bool ended = u->shutdown & RCV_SHUTDOWN;
        mutex_unlock(&unix_mutex);
        free_msgs(&used);

        if (result < 0)
            error = result;

        if (result || done >= target || done == msg->len) break;

        error = take_error(u);

        if (error || ended) break;

        if (msg->flags & MSG_DONTWAIT) {
            error = -EAGAIN;
            break;
        }

        if ((msg->flags & MSG_PEEK) && done) break;

        error = sock_wait_error(wait_event_interruptible_deadline(u->wait, stream_ready(u), deadline), sock->rcvtimeo);
        if (error) break;
    }

    return done ? (ssize_t)done : error;
}

static ssize_t recv_dgram(struct socket* sock, struct socket_msg* msg) {
    struct unix_sock* u = sock->sk;
    u64 deadline = sock_deadline(sock->rcvtimeo);

    if (msg->flags & MSG_OOB) return -EOPNOTSUPP;
    if (u->type == SOCK_SEQPACKET && u->state != UNIX_CONNECTED) return -ENOTCONN;

    for (;;) {
        mutex_lock(&unix_mutex);

        if (!list_empty(&u->queue)) {
            struct unix_msg* m = list_entry(u->queue.next, struct unix_msg, node);
            bool peek = msg->flags & MSG_PEEK;
            usize size = m->len < msg->len ? m->len : msg->len;
            ssize_t result = msg->flags & MSG_TRUNC ? m->len : size;

            memcpy(msg->data, m->data, size);

            if (m->len > size)
                msg->out_flags |= MSG_TRUNC;

            copy_sender(m, msg);

            msg->scm.creds = m->creds;
            msg->scm.has_creds = true;

            int error = detach_files(m, &msg->scm, peek);

            if (!peek) {
                struct unix_sock* other;

                unqueue_msg(u, m);
                wake_up_poll(&u->peer_wait, POLL_OUT);

                // Connected senders wait on their own queue in poll()
                list_for_each_entry(other, &unix_socks, node) {
                    if (other->peer == u && u->peer != other)
                        wake_up_poll(&other->wait, POLL_OUT);
                }
            }

            mutex_unlock(&unix_mutex);

            if (!peek)
                free_msg(m);

            return error ? error : result;
        }

        mutex_unlock(&unix_mutex);

        int error = take_error(u);

        if (error) return error;
        if (u->shutdown & RCV_SHUTDOWN) {
            if (msg->name)
                msg->name_len = 0;
            return 0;
        }
        if (msg->flags & MSG_DONTWAIT) return -EAGAIN;

        error = sock_wait_error(wait_event_interruptible_deadline(u->wait, stream_ready(u), deadline), sock->rcvtimeo);
        if (error) return error;
    }
}

static ssize_t unix_recvmsg(struct socket* sock, struct socket_msg* msg) {
    return sock_is_stream(sock) ? recv_stream(sock, msg) : recv_dgram(sock, msg);
}

static short unix_poll(struct socket* sock, struct file* file, poll_table_t* table) {
    struct unix_sock* u = sock->sk;
    short mask = 0;

    poll_wait(file, &u->wait, table);
    mutex_lock(&unix_mutex);

    if (u->error)
        mask |= POLLERR;

    if (u->shutdown == BOTH_SHUTDOWN)
        mask |= POLLHUP;

    if (u->shutdown & RCV_SHUTDOWN)
        mask |= POLLRDHUP | POLL_IN;

    if (!list_empty(&u->queue) || !list_empty(&u->embryos))
        mask |= POLL_IN;

    if (connection_based(u) && u->state == UNIX_CLOSED)
        mask |= POLLHUP;

    if (writable(u) && !(u->type == SOCK_DGRAM && u->peer && peer_full(u, u->peer)))
        mask |= POLL_OUT;

    mutex_unlock(&unix_mutex);

    return mask;
}

static int unix_getsockopt(struct socket* sock, int level, int name, void* value, socklen_t* len) {
    struct unix_sock* u = sock->sk;
    int number;

    if (level != SOL_SOCKET) return -EOPNOTSUPP;

    switch (name) {
    case SO_ERROR:
        number = -take_error(u);
        break;
    case SO_ACCEPTCONN:
        number = u->state == UNIX_LISTENING;
        break;
    case SO_PEERCRED: {
        struct ucred creds = u->peer_creds.pid ? u->peer_creds : (struct ucred) { 0, -1, -1 };

        if (creds.pid) {
            creds.pid = pid_vnr(creds.pid);
            creds.uid = from_kuid_munged(current->cred.user_ns, creds.uid);
            creds.gid = from_kgid_munged(current->cred.user_ns, creds.gid);
        }

        if (*len > sizeof(creds))
            *len = sizeof(creds);

        memcpy(value, &creds, *len);
        return 0;
    }
    default:
        return -ENOPROTOOPT;
    }

    if (*len > sizeof(number))
        *len = sizeof(number);

    memcpy(value, &number, *len);

    return 0;
}

static int unix_ioctl(struct socket* sock, u64 cmd, void* arg) {
    struct unix_sock* u = sock->sk;
    int value;

    switch (cmd) {
    case FIONREAD:
        if (u->state == UNIX_LISTENING) return -EINVAL;

        mutex_lock(&unix_mutex);
        value = u->queue_bytes;

        // Of messages that are kept apart, only the first one counts
        if (u->type == SOCK_DGRAM && !list_empty(&u->queue))
            value = list_entry(u->queue.next, struct unix_msg, node)->len;
        mutex_unlock(&unix_mutex);

        return put_user(value, (int*)arg);
    case SIOCOUTQ:
        return put_user((int)__atomic_load_n(&u->wmem, __ATOMIC_ACQUIRE), (int*)arg);
    default:
        return -ENOTTY;
    }
}

static const struct proto_ops unix_ops = {
    .release = unix_release,
    .bind = unix_bind,
    .listen = unix_listen,
    .accept = unix_accept,
    .connect = unix_connect,
    .sendmsg = unix_sendmsg,
    .recvmsg = unix_recvmsg,
    .shutdown = unix_shutdown,
    .getsockopt = unix_getsockopt,
    .getname = unix_getname,
    .poll = unix_poll,
    .socketpair = unix_socketpair,
    .ioctl = unix_ioctl,
};

static int unix_create(struct socket* sock, int protocol) {
    if (protocol && protocol != AF_UNIX) return -EPROTONOSUPPORT;

    // Raw sockets have always been datagram sockets here
    if (sock->type == SOCK_RAW)
        sock->type = SOCK_DGRAM;

    if (sock->type != SOCK_STREAM && sock->type != SOCK_DGRAM && sock->type != SOCK_SEQPACKET)
        return -ESOCKTNOSUPPORT;

    struct unix_sock* u = new_sock(sock->type);
    if (!u) return -ENOMEM;

    u->sock = sock;
    sock->sk = u;
    sock->ops = &unix_ops;

    mutex_lock(&unix_mutex);
    list_add_tail(&u->node, &unix_socks);
    mutex_unlock(&unix_mutex);

    return 0;
}

// /proc/net/unix
void unix_seq_show(struct seq_file* m) {
    struct unix_sock* u;

    seq_puts(m, "Num       RefCount Protocol Flags    Type St Inode Path\n");
    mutex_lock(&unix_mutex);

    list_for_each_entry(u, &unix_socks, node) {
        struct file* file = u->sock ? u->sock->file : NULL;

        if (u->sock && u->sock->net != current_net()) continue;

        seq_printf(m, "%016llx: %08X %08X %08X %04X %02X %5llu", (u64)u, u->count, 0,
                   u->state == UNIX_LISTENING ? 0x10000 : 0, u->type,
                   u->state == UNIX_CONNECTED ? (u->sock ? 3 : 2) : 1, file ? file->inode->ino : 0);

        if (u->addr) {
            usize length = u->addr->len - sizeof(sa_family_t);

            seq_putc(m, ' ');

            if (is_abstract(u->addr)) {
                for (usize i = 0; i < length; i++)
                    seq_putc(m, u->addr->name.sun_path[i] ? u->addr->name.sun_path[i] : '@');
            } else {
                seq_puts(m, u->addr->name.sun_path);
            }
        }

        seq_putc(m, '\n');
    }

    mutex_unlock(&unix_mutex);
}

#ifdef CONFIG_NETLINK
// The list for NETLINK_SOCK_DIAG
struct unix_diag_req {
    u8 family, protocol;
    u16 pad;
    u32 states, inode;
    u32 show;                       // UDIAG_SHOW_*
    u32 cookie[2];
};

struct unix_diag_msg {
    u8 family, type, state, pad;
    u32 inode;
    u32 cookie[2];
};

#define UDIAG_SHOW_NAME  0x01
#define UDIAG_SHOW_PEER  0x04
#define UDIAG_SHOW_RQLEN 0x10

#define UNIX_DIAG_NAME     0
#define UNIX_DIAG_PEER     2
#define UNIX_DIAG_RQLEN    4
#define UNIX_DIAG_SHUTDOWN 6

static u64 sock_number(const struct unix_sock* u) {
    return u->sock && u->sock->file ? u->sock->file->inode->ino : 0;
}

int unix_diag_dump(struct nl_request* request) {
    const struct unix_diag_req* req = request->data;
    struct nl_buffer* buf = request->reply;
    struct unix_sock* u;

    if (request->length < sizeof(*req)) return -EINVAL;

    mutex_lock(&unix_mutex);

    list_for_each_entry(u, &unix_socks, node) {
        // The numbers that TCP has for them
        u8 state = u->state == UNIX_LISTENING ? 10 : u->state == UNIX_CONNECTED ? 1 : 7;

        if (!u->sock || u->sock->net != request->net || !(req->states & 1U << state)) continue;

        struct unix_diag_msg* msg = nl_start(buf, request->header, SOCK_DIAG_BY_FAMILY, NLM_F_MULTI, sizeof(*msg));

        msg->family = AF_UNIX;
        msg->type = u->type;
        msg->state = state;
        msg->inode = sock_number(u);
        msg->cookie[0] = (u64)u;
        msg->cookie[1] = (u64)u >> 32;

        if ((req->show & UDIAG_SHOW_NAME) && u->addr) {
            usize length = u->addr->len - sizeof(sa_family_t);

            // Without the zero at the end
            if (!is_abstract(u->addr))
                length = strnlen(u->addr->name.sun_path, length);

            nl_put(buf, UNIX_DIAG_NAME, u->addr->name.sun_path, length);
        }

        if ((req->show & UDIAG_SHOW_PEER) && u->peer && sock_number(u->peer))
            nl_put_u32(buf, UNIX_DIAG_PEER, sock_number(u->peer));

        if (req->show & UDIAG_SHOW_RQLEN) {
            u32 queues[2] = { state == 10 ? u->embryo_count : u->queue_bytes, state == 10 ? u->backlog : u->wmem };

            nl_put(buf, UNIX_DIAG_RQLEN, queues, sizeof(queues));
        }

        nl_put_u8(buf, UNIX_DIAG_SHUTDOWN, u->shutdown);
        nl_end(buf);
    }

    mutex_unlock(&unix_mutex);

    return 0;
}
#endif

static struct net_proto_family unix_family = { .family = AF_UNIX, .create = unix_create };

static int unix_init(void) {
    return sock_register(&unix_family);
}

fs_initcall(unix_init);

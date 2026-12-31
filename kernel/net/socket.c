#include <nucleus/kernel.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/mem/slab.h>
#include <nucleus/net/inet_sock.h>
#include <nucleus/net/net_namespace.h>
#include <nucleus/net/socket.h>
#include <nucleus/proc/sched.h>
#include <nucleus/string.h>
#include <nucleus/uaccess.h>

#define SOCKFS_MAGIC 0x534F434B

#define SOCK_MIN_SNDBUF 4608
#define SOCK_MIN_RCVBUF 2304

static mutex_t family_lock = MUTEX_INIT;
static LIST_HEAD(families);
static struct super_block sockfs = { .next_ino = 1, .magic = SOCKFS_MAGIC, .dev = MKDEV(0, 0xFFFF2) };
static u32 sockets_used = 0;

static struct net_proto_family* find_family(int domain) {
    struct net_proto_family* family;

    list_for_each_entry(family, &families, node) {
        if (family->family == domain)
            return family;
    }

    return NULL;
}

int sock_register(struct net_proto_family* family) {
    if (!family || !family->create) return -EINVAL;

    int result = 0;
    mutex_lock(&family_lock);

    if (find_family(family->family))
        result = -EEXIST;
    else
        list_add_tail(&family->node, &families);

    mutex_unlock(&family_lock);

    return result;
}

void sock_unregister(struct net_proto_family* family) {
    mutex_lock(&family_lock);
    list_del(&family->node);
    mutex_unlock(&family_lock);
}

static void sock_destroy(struct socket* sock) {
    if (!sock) return;

    if (sock->ops && sock->ops->release)
        sock->ops->release(sock);

    __atomic_sub_fetch(&sockets_used, 1, __ATOMIC_RELAXED);
    put_net(sock->net);
    kfree(sock);
}

static struct socket* sock_new(struct net* net, int family, int type, int protocol) {
    struct socket* sock = kzalloc(sizeof(*sock));
    if (!sock) return NULL;

    sock->net = get_net(net);
    sock->family = family;
    sock->type = type;
    sock->protocol = protocol;
    sock->sndbuf = sock->rcvbuf = SOCK_BUF_SIZE;
    sock->rcvlowat = 1;
    __atomic_add_fetch(&sockets_used, 1, __ATOMIC_RELAXED);

    return sock;
}

static int sock_alloc(int domain, int type, int protocol, struct socket** out) {
    if (type < 0 || type > SOCK_SEQPACKET + 5) return -EINVAL;

    mutex_lock(&family_lock);
    struct net_proto_family* family = find_family(domain);
    mutex_unlock(&family_lock);

    if (!family) return -EAFNOSUPPORT;

    struct socket* sock = sock_new(current_net(), domain, type, protocol);
    if (!sock) return -ENOMEM;

    int result = family->create(sock, protocol);

    if (result < 0) {
        sock->ops = NULL;
        sock_destroy(sock);
        return result;
    }

    *out = sock;
    return 0;
}

static void sock_file_release(struct inode* inode, struct file* file) {
    (void)inode;
    sock_destroy(file->private_data);
}

static int msg_flags(struct file* file, int flags) {
    return file->flags & O_NONBLOCK ? flags | MSG_DONTWAIT : flags;
}

static ssize_t do_recvmsg(struct socket* sock, struct socket_msg* msg) {
    if (!sock->ops->recvmsg) return -EOPNOTSUPP;

    msg->out_flags = 0;
    msg->cmsg_len = 0;
    memset(&msg->scm, 0, sizeof(msg->scm));
    msg->scm.group = -1;

    return sock->ops->recvmsg(sock, msg);
}

static ssize_t sock_read(struct file* file, void* buf, usize count, off_t* pos) {
    (void)pos;

    struct socket_msg msg = { .data = buf, .len = count, .flags = msg_flags(file, 0) };

    if (!count) return 0;

    ssize_t result = do_recvmsg(file->private_data, &msg);

    scm_destroy(&msg.scm);

    return result > (ssize_t)count ? (ssize_t)count : result;
}

static ssize_t sock_write(struct file* file, const void* buf, usize count, off_t* pos) {
    (void)pos;

    struct socket* sock = file->private_data;
    struct socket_msg msg = { .data = (void*)buf, .len = count, .flags = msg_flags(file, 0) };

    msg.scm.creds = current_ucred();

    return sock->ops->sendmsg ? sock->ops->sendmsg(sock, &msg) : -EOPNOTSUPP;
}

static short sock_poll(struct file* file, poll_table_t* table) {
    struct socket* sock = file->private_data;

    return sock->ops->poll ? sock->ops->poll(sock, file, table) : 0;
}

static int sock_ioctl(struct file* file, u64 cmd, void* arg) {
    struct socket* sock = file->private_data;

    int result = sock->ops->ioctl ? sock->ops->ioctl(sock, cmd, arg) : -ENOTTY;

#ifdef CONFIG_INET
    // Questions about network interfaces can go to any socket
    if (result == -ENOTTY) {
        result = dev_ioctl(sock->net, cmd, arg);

        if (result == -ENOIOCTLCMD)
            result = -ENOTTY;
    }
#endif

    return result;
}

const struct file_operations socket_fops = {
    .release = sock_file_release,
    .read = sock_read,
    .write = sock_write,
    .poll = sock_poll,
    .ioctl = sock_ioctl,
};

static int sock_map(struct socket* sock, int flags) {
    struct inode* inode = new_inode(&sockfs, S_IFSOCK | 0777);

    if (!inode) {
        sock_destroy(sock);
        return -ENOMEM;
    }

    inode->uid = current->cred.fsuid;
    inode->gid = current->cred.fsgid;

    struct file* file = alloc_file_pseudo(inode, &socket_fops, O_RDWR | (flags & O_NONBLOCK), "socket");

    iput(inode);

    if (!file) {
        sock_destroy(sock);
        return -ENOMEM;
    }

    file->private_data = sock;
    sock->ino = inode->ino;
    __atomic_store_n(&sock->file, file, __ATOMIC_RELEASE);

    if (sock->sk && sock->ops->options_changed)
        sock->ops->options_changed(sock, 0);

    int fd = fd_install(file, 0, flags & SOCK_CLOEXEC);

    if (fd < 0)
        fput(file);

    return fd;
}

#define TYPE_FLAGS (SOCK_NONBLOCK | SOCK_CLOEXEC)
#define TYPE_MASK  0xF

int vfs_socket(int family, int type, int protocol) {
    struct socket* sock;
    int flags = type & ~TYPE_MASK;

    if (flags & ~TYPE_FLAGS) return -EINVAL;

    int result = sock_alloc(family, type & TYPE_MASK, protocol, &sock);

    return result < 0 ? result : sock_map(sock, flags);
}

int vfs_socketpair(int family, int type, int protocol, int fds[2]) {
    struct socket* a;
    struct socket* b;
    int flags = type & ~TYPE_MASK;

    if (flags & ~TYPE_FLAGS) return -EINVAL;

    type &= TYPE_MASK;

    int result = sock_alloc(family, type, protocol, &a);

    if (result < 0) return result;

    result = sock_alloc(family, type, protocol, &b);

    if (result < 0) {
        sock_destroy(a);
        return result;
    }

    result = a->ops->socketpair ? a->ops->socketpair(a, b) : -EOPNOTSUPP;

    if (result < 0) {
        sock_destroy(a);
        sock_destroy(b);
        return result;
    }

    fds[0] = sock_map(a, flags);

    if (fds[0] < 0) {
        sock_destroy(b);
        return fds[0];
    }

    fds[1] = sock_map(b, flags);

    if (fds[1] < 0) {
        vfs_close(fds[0]);
        return fds[1];
    }

    return 0;
}

static struct socket* sock_get(int fd, struct file** file, int* error) {
    *file = fget(fd);

    if (!*file) {
        *error = -EBADF;
        return NULL;
    }

    if ((*file)->f_op != &socket_fops) {
        *error = (*file)->flags & O_PATH ? -EBADF : -ENOTSOCK;
        fput(*file);
        return NULL;
    }

    return (*file)->private_data;
}

#define SOCK_CALL(fd, op, ...)                                      \
    do {                                                            \
        struct file* file;                                          \
        int error;                                                  \
        struct socket* sock = sock_get(fd, &file, &error);          \
        if (!sock) return error;                                    \
        ssize_t result = sock->ops->op ? sock->ops->op(__VA_ARGS__) : -EOPNOTSUPP; \
        fput(file);                                                 \
        return result;                                              \
    } while (0)

int vfs_bind(int fd, const struct sockaddr* addr, socklen_t len) {
    SOCK_CALL(fd, bind, sock, addr, len);
}

int vfs_listen(int fd, int backlog) {
    if ((u32)backlog > SOMAXCONN)
        backlog = SOMAXCONN;

    SOCK_CALL(fd, listen, sock, backlog);
}

int vfs_connect(int fd, const struct sockaddr* addr, socklen_t len) {
    SOCK_CALL(fd, connect, sock, addr, len, file->flags);
}

ssize_t vfs_sendmsg(int fd, struct socket_msg* msg) {
    struct file* file;
    int error;
    struct socket* sock = sock_get(fd, &file, &error);

    if (!sock) return error;

    msg->flags = msg_flags(file, msg->flags);

    ssize_t result = sock->ops->sendmsg ? sock->ops->sendmsg(sock, msg) : -EOPNOTSUPP;

    fput(file);

    return result;
}

ssize_t vfs_recvmsg(int fd, struct socket_msg* msg) {
    struct file* file;
    int error;
    struct socket* sock = sock_get(fd, &file, &error);

    if (!sock) return error;

    msg->flags = msg_flags(file, msg->flags);

    ssize_t result = do_recvmsg(sock, msg);

    fput(file);

    return result;
}

int vfs_shutdown(int fd, int how) {
    SOCK_CALL(fd, shutdown, sock, how);
}

u64 sock_deadline(u64 timeout_ns) {
    return timeout_ns ? timer_ticks() + ns_to_ticks(timeout_ns) : 0;
}

const struct cmsghdr* cmsg_next(const void* control, usize size, const struct cmsghdr* last) {
    usize pos = last ? (usize)((const u8*)last - (const u8*)control) + CMSG_ALIGN(last->cmsg_len) : 0;

    if (!control || pos > size || size - pos < sizeof(*last)) return NULL;

    const struct cmsghdr* next = (const struct cmsghdr*)((const u8*)control + pos);

    return next->cmsg_len < sizeof(*next) || next->cmsg_len > size - pos ? NULL : next;
}

void put_cmsg(struct socket_msg* msg, int level, int type, const void* data, usize size) {
    struct cmsghdr* header = (struct cmsghdr*)(msg->cmsg + msg->cmsg_len);
    usize length = sizeof(*header) + size;

    if (CMSG_ALIGN(length) > sizeof(msg->cmsg) - msg->cmsg_len) return;

    *header = (struct cmsghdr) { length, level, type };
    memcpy(header + 1, data, size);
    msg->cmsg_len += CMSG_ALIGN(length);
}

int sock_wait_error(int result, u64 timeout_ns) {
    if (result == -ETIME) return -EAGAIN;

    // The time that is left would be lost if the call was restarted
    return result == -ERESTARTSYS && timeout_ns ? -EINTR : result;
}

struct ucred current_ucred(void) {
    return (struct ucred) { current->tgid, current->cred.euid, current->cred.egid };
}

void scm_destroy(struct scm_cookie* scm) {
    for (int i = 0; i < scm->nr_files; i++)
        fput(scm->files[i]);

    kfree(scm->files);
    scm->files = NULL;
    scm->nr_files = 0;
}

// Options without an effect that can still be read back
#define PLAIN_OPTIONS ((1U << SO_DEBUG) | (1U << SO_REUSEADDR) | (1U << SO_DONTROUTE) | (1U << SO_BROADCAST) | \
                       (1U << SO_KEEPALIVE) | (1U << SO_OOBINLINE) | (1U << SO_REUSEPORT))

static int put_option(void* value, socklen_t* len, const void* data, socklen_t size) {
    if (*len > size)
        *len = size;

    memcpy(value, data, *len);

    return 0;
}

static int sock_getsockopt(struct socket* sock, int name, void* value, socklen_t* len) {
    i64 time[2];
    u64 ns;
    int result;

    switch (name) {
    case SO_TYPE:
        result = sock->type;
        break;
    case SO_DOMAIN:
        result = sock->family;
        break;
    case SO_PROTOCOL:
        result = sock->protocol;
        break;
    case SO_SNDBUF:
        result = sock->sndbuf;
        break;
    case SO_RCVBUF:
        result = sock->rcvbuf;
        break;
    case SO_PASSCRED:
        result = sock->passcred;
        break;
    case SO_TIMESTAMP:
        result = sock->timestamp;
        break;
    case SO_PRIORITY:
        result = sock->priority;
        break;
    case SO_RCVLOWAT:
        result = sock->rcvlowat;
        break;
    case SO_SNDLOWAT:
        result = 1;
        break;
    case SO_LINGER:
        return put_option(value, len, sock->linger, sizeof(sock->linger));
    case SO_RCVTIMEO:
    case SO_SNDTIMEO:
        ns = name == SO_RCVTIMEO ? sock->rcvtimeo : sock->sndtimeo;
        time[0] = ns / NSEC_PER_SEC;
        time[1] = ns % NSEC_PER_SEC / NSEC_PER_USEC;
        return put_option(value, len, time, sizeof(time));
    default:
        if (name < 32 && name > 0 && (PLAIN_OPTIONS & (1U << name))) {
            result = !!(sock->flags & (1U << name));
            break;
        }

        // The family knows the rest, or nobody
        return sock->ops->getsockopt ? sock->ops->getsockopt(sock, SOL_SOCKET, name, value, len) : -ENOPROTOOPT;
    }

    return put_option(value, len, &result, sizeof(result));
}

static u32 clamp_buffer(int value, u32 min, bool force) {
    // Linux doubles the value to make room for its own data
    u32 size = value < 0 ? 0 : value;

    if (size > SOCK_BUF_SIZE && !force)
        size = SOCK_BUF_SIZE;
    if (size > 0x3FFFFFFF)
        size = 0x3FFFFFFF;

    return size * 2 < min ? min : size * 2;
}

static int sock_setsockopt(struct socket* sock, int name, const void* value, socklen_t len) {
    int number = 0;
    i64 time[2];

    // A name, which can be shorter than a number
    if (name == SO_BINDTODEVICE && sock->ops->setsockopt)
        return sock->ops->setsockopt(sock, SOL_SOCKET, name, value, len);

    if (len < sizeof(number)) return -EINVAL;

    memcpy(&number, value, sizeof(number));

    switch (name) {
    case SO_TYPE:
    case SO_DOMAIN:
    case SO_PROTOCOL:
    case SO_ERROR:
    case SO_SNDLOWAT:
        return -ENOPROTOOPT;
    case SO_SNDBUFFORCE:
    case SO_RCVBUFFORCE:
        if (!capable(CAP_NET_ADMIN)) return -EPERM;

        if (name == SO_SNDBUFFORCE)
            sock->sndbuf = clamp_buffer(number, SOCK_MIN_SNDBUF, true);
        else
            sock->rcvbuf = clamp_buffer(number, SOCK_MIN_RCVBUF, true);
        return 0;
    case SO_SNDBUF:
        sock->sndbuf = clamp_buffer(number, SOCK_MIN_SNDBUF, false);
        return 0;
    case SO_RCVBUF:
        sock->rcvbuf = clamp_buffer(number, SOCK_MIN_RCVBUF, false);
        return 0;
    case SO_PASSCRED:
        sock->passcred = number;
        return 0;
    case SO_TIMESTAMP:
        sock->timestamp = number;
        return 0;
    case SO_PRIORITY:
        if ((number < 0 || number > 6) && !capable(CAP_NET_ADMIN)) return -EPERM;
        sock->priority = number;
        return 0;
    case SO_RCVLOWAT:
        sock->rcvlowat = number < 0 ? 0x7FFFFFFF : number ? number : 1;
        return 0;
    case SO_LINGER:
        if (len < sizeof(sock->linger)) return -EINVAL;
        memcpy(sock->linger, value, sizeof(sock->linger));
        sock->linger[0] = !!sock->linger[0];
        return 0;
    case SO_RCVTIMEO:
    case SO_SNDTIMEO:
        if (len < sizeof(time)) return -EINVAL;

        memcpy(time, value, sizeof(time));

        if (time[1] < 0 || time[1] >= 1000000) return -EDOM;

        u64 ns = time[0] < 0 ? 1 : time[0] >= INT64_MAX / NSEC_PER_SEC ? 0
                 : time[0] * NSEC_PER_SEC + time[1] * NSEC_PER_USEC;

        if (name == SO_RCVTIMEO)
            sock->rcvtimeo = ns;
        else
            sock->sndtimeo = ns;
        return 0;
    default:
        if (name < 32 && name > 0 && (PLAIN_OPTIONS & (1U << name))) {
            sock->flags = number ? sock->flags | (1U << name) : sock->flags & ~(1U << name);
            return 0;
        }

        return sock->ops->setsockopt ? sock->ops->setsockopt(sock, SOL_SOCKET, name, value, len) : -ENOPROTOOPT;
    }
}

int vfs_getsockopt(int fd, int level, int name, void* value, socklen_t* len) {
    struct file* file;
    int result;
    struct socket* sock = sock_get(fd, &file, &result);

    if (!sock) return result;

    result = level == SOL_SOCKET ? sock_getsockopt(sock, name, value, len) :
             sock->ops->getsockopt ? sock->ops->getsockopt(sock, level, name, value, len) : -EOPNOTSUPP;
    fput(file);

    return result;
}

int vfs_setsockopt(int fd, int level, int name, const void* value, socklen_t len) {
    struct file* file;
    int result;
    struct socket* sock = sock_get(fd, &file, &result);

    if (!sock) return result;

    result = level == SOL_SOCKET ? sock_setsockopt(sock, name, value, len) :
             sock->ops->setsockopt ? sock->ops->setsockopt(sock, level, name, value, len) : -EOPNOTSUPP;

    if (!result && level == SOL_SOCKET && sock->ops->options_changed)
        sock->ops->options_changed(sock, name);

    fput(file);

    return result;
}

int vfs_getsockname(int fd, struct sockaddr* addr, socklen_t* len) {
    SOCK_CALL(fd, getname, sock, addr, len, false);
}

int vfs_getpeername(int fd, struct sockaddr* addr, socklen_t* len) {
    SOCK_CALL(fd, getname, sock, addr, len, true);
}

int vfs_accept(int fd, struct sockaddr* addr, socklen_t* len) {
    return vfs_accept4(fd, addr, len, 0);
}

int vfs_accept4(int fd, struct sockaddr* addr, socklen_t* len, int flags) {
    if (flags & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)) return -EINVAL;

    struct file* file;
    int error;
    struct socket* sock = sock_get(fd, &file, &error);

    if (!sock) return error;

    int result = -EOPNOTSUPP;
    struct socket* child = NULL;

    if (sock->ops->accept) {
        child = sock_new(sock->net, sock->family, sock->type, sock->protocol);
        result = child ? 0 : -ENOMEM;
    }

    if (child) {
        child->passcred = sock->passcred;
        child->sndbuf = sock->sndbuf;
        child->rcvbuf = sock->rcvbuf;

        result = sock->ops->accept(sock, child, file->flags);

        if (result < 0) {
            sock_destroy(child);
        } else {
            child->ops = sock->ops;

            if (addr && len && child->ops->getname && child->ops->getname(child, addr, len, true) < 0)
                *len = 0;

            result = sock_map(child, flags);
        }
    }

    fput(file);

    return result;
}

void sockstat_show(struct seq_file* m) {
    seq_printf(m, "sockets: used %u\n", __atomic_load_n(&sockets_used, __ATOMIC_RELAXED));
#ifdef CONFIG_INET
    inet_sockstat_show(m);
#endif
}

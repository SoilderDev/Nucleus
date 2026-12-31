#include <nucleus/errno.h>
#include <nucleus/mem/slab.h>
#include <nucleus/net/ip.h>
#include <nucleus/net/sock.h>
#include <nucleus/proc/sched.h>
#include <nucleus/time/timer.h>
#include <nucleus/uaccess.h>
#include "core.h"

// What the sockets of all network protocols have in common

struct sock* sk_alloc(struct net* net, struct socket* sock, const struct proto* prot, usize size) {
    static u64 last_cookie = 0;
    struct sock* sk = kzalloc(size);

    if (!sk) return NULL;

    sk->socket = sock;
    sk->prot = prot;
    sk->refs = 1;
    sk->state = 7;                  // TCP_CLOSE
    sk->cookie = __atomic_add_fetch(&last_cookie, 1, __ATOMIC_RELAXED);
    sk->net = get_net(net);
    init_waitqueue_head(&sk->wait);
    skb_queue_head_init(&sk->receive_queue);
    skb_queue_head_init(&sk->error_queue);
    sk->rcvbuf = sk->sndbuf = SOCK_BUF_SIZE;
    sk->rcvlowat = 1;

    if (sock) {
        sk->family = sock->family;
        sk->type = sock->type;
        sk->protocol = sock->protocol;
        sk->uid = current->cred.euid;
        sock_sync_options(sk, sock, 0);
        sock->sk = sk;
    }

    return sk;
}

void sock_put(struct sock* sk) {
    if (__atomic_sub_fetch(&sk->refs, 1, __ATOMIC_ACQ_REL)) return;

    spin_lock_bh(&sk->receive_queue.lock);
    __skb_queue_purge(&sk->receive_queue);
    spin_unlock_bh(&sk->receive_queue.lock);

    if (sk->destruct)
        sk->destruct(sk);

    put_net(sk->net);
    kfree(sk->filter);
    kfree(sk);
}

void sock_sync_options(struct sock* sk, struct socket* sock, int name) {
    u32 options = sock->flags;

    if (sock->timestamp)
        options |= 1U << SO_TIMESTAMP;

    sk->options = options;
    sk->ino = sock->ino;
    sk->priority = sock->priority;
    sk->rcvlowat = sock->rcvlowat;
    memcpy(sk->linger, sock->linger, sizeof(sk->linger));

    if (name == SO_TIMESTAMP)
        sk->timestamp_ns = false;

    if (name == SO_SNDBUF || name == SO_SNDBUFFORCE) {
        sk->sndbuf = sock->sndbuf;
        sk->sndbuf_locked = true;
        sk_write_space(sk);
    }

    if (name == SO_RCVBUF || name == SO_RCVBUFFORCE) {
        sk->rcvbuf = sock->rcvbuf;
        sk->rcvbuf_locked = true;
    }
}

int sock_put_option(void* value, socklen_t* len, const void* data, socklen_t size) {
    if (*len > size)
        *len = size;

    memcpy(value, data, *len);

    return 0;
}

static int bind_to_device(struct sock* sk, int ifindex) {
    // Only a privileged program can change what is set already
    if (sk->bound_dev_if && !net_capable(sk->net, CAP_NET_RAW)) return -EPERM;
    if (ifindex < 0) return -EINVAL;
    if (ifindex && !__dev_get_by_index(sk->net, ifindex)) return -ENODEV;

    sk->bound_dev_if = ifindex;
    rt_cache_flush();

    return 0;
}

int sock_common_setsockopt(struct sock* sk, int name, const void* value, socklen_t len) {
    int number = 0;

    if (name == SO_BINDTODEVICE) {
        char text[IFNAMSIZ] = "";

        memcpy(text, value, len < IFNAMSIZ - 1 ? len : IFNAMSIZ - 1);

        struct net_device* dev = text[0] ? __dev_get_by_name(sk->net, text) : NULL;

        return text[0] && !dev ? -ENODEV : bind_to_device(sk, dev ? dev->ifindex : 0);
    }

    if (len < sizeof(number)) return -EINVAL;

    memcpy(&number, value, sizeof(number));

    switch (name) {
    case SO_BINDTOIFINDEX:
        return bind_to_device(sk, number);
    case SO_ATTACH_FILTER:
        return sk_attach_filter(sk, value, len);
    case SO_DETACH_FILTER:
        return sk_detach_filter(sk);
    case SO_LOCK_FILTER:
        if (sk->filter_locked && !number) return -EPERM;
        sk->filter_locked = number;
        return 0;
    case SO_TIMESTAMPNS:
        sk->timestamp_ns = number;
        return 0;
    case SO_MARK:
        if (!net_capable(sk->net, CAP_NET_ADMIN)) return -EPERM;
        sk->mark = number;
        return 0;
    case SO_NO_CHECK:
        sk->no_check = number;
        return 0;
    default:
        return -ENOPROTOOPT;
    }
}

int sock_common_getsockopt(struct sock* sk, int name, void* value, socklen_t* len) {
    int number;

    switch (name) {
    case SO_ERROR:
        number = -sock_error(sk);

        if (!number)
            number = __atomic_exchange_n(&sk->err_soft, 0, __ATOMIC_ACQ_REL);
        break;
    case SO_BINDTODEVICE: {
        struct net_device* dev = sk->bound_dev_if ? __dev_get_by_index(sk->net, sk->bound_dev_if) : NULL;

        if (!sk->bound_dev_if) {
            *len = 0;
            return 0;
        }

        return !dev ? -ENODEV : *len < IFNAMSIZ ? -EINVAL : sock_put_option(value, len, dev->name, strlen(dev->name) + 1);
    }
    case SO_BINDTOIFINDEX:
        number = sk->bound_dev_if;
        break;
    case SO_LOCK_FILTER:
        number = sk->filter_locked;
        break;
    case SO_TIMESTAMPNS:
        number = sk->timestamp_ns;
        break;
    case SO_MARK:
        number = sk->mark;
        break;
    case SO_NO_CHECK:
        number = sk->no_check;
        break;
    case SO_INCOMING_CPU:
        number = -1;
        break;
    case SO_COOKIE:
        return *len < sizeof(sk->cookie) ? -EINVAL : sock_put_option(value, len, &sk->cookie, sizeof(sk->cookie));
    default:
        return -ENOPROTOOPT;
    }

    return sock_put_option(value, len, &number, sizeof(number));
}

void sock_common_release(struct sock* sk) {
    lock_sock(sk);
    sk->shutdown = SHUTDOWN_MASK;
    sk->socket = NULL;
    release_sock(sk);
    sock_put(sk);
}

// Waking -------------------------------------------------------------------------------

void sk_error_report(struct sock* sk, int error) {
    if (error)
        __atomic_store_n(&sk->err, error, __ATOMIC_RELEASE);

    wake_up_poll(&sk->wait, POLLERR | POLLIN | POLLOUT | POLLHUP);
}

void sk_data_ready(struct sock* sk) {
    wake_up_poll(&sk->wait, POLLIN | POLLRDNORM);
}

void sk_write_space(struct sock* sk) {
    if (sock_writeable(sk))
        wake_up_poll(&sk->wait, POLLOUT | POLLWRNORM);
}

// Memory -------------------------------------------------------------------------------

static void sock_wfree(struct sk_buff* skb) {
    struct sock* sk = skb->sk;

    __atomic_sub_fetch(&sk->wmem_alloc, skb->truesize, __ATOMIC_ACQ_REL);
    sk_write_space(sk);
    sock_put(sk);
}

static void sock_rfree(struct sk_buff* skb) {
    __atomic_sub_fetch(&skb->sk->rmem_alloc, skb->truesize, __ATOMIC_ACQ_REL);
}

void skb_set_owner_w(struct sk_buff* skb, struct sock* sk) {
    skb_orphan(skb);
    skb->sk = sock_hold(sk);
    skb->destructor = sock_wfree;
    __atomic_add_fetch(&sk->wmem_alloc, skb->truesize, __ATOMIC_ACQ_REL);
}

void skb_set_owner_r(struct sk_buff* skb, struct sock* sk) {
    skb_orphan(skb);
    skb->sk = sk;
    skb->destructor = sock_rfree;
    __atomic_add_fetch(&sk->rmem_alloc, skb->truesize, __ATOMIC_ACQ_REL);
}

struct sk_buff* sock_alloc_send_skb(struct sock* sk, usize size, bool nonblock, int* error) {
    u64 timeout = sk->socket ? sk->socket->sndtimeo : 0;
    u64 deadline = sock_deadline(timeout);

    for (;;) {
        *error = sock_error(sk);

        if (*error) return NULL;

        if (sk->shutdown & SEND_SHUTDOWN) {
            *error = -EPIPE;
            return NULL;
        }

        if (__atomic_load_n(&sk->wmem_alloc, __ATOMIC_ACQUIRE) < sk->sndbuf) break;

        if (nonblock) {
            *error = -EAGAIN;
            return NULL;
        }

        int result = wait_event_interruptible_deadline(sk->wait, sock_writeable(sk) || sk->err ||
                                                       (sk->shutdown & SEND_SHUTDOWN), deadline);

        if (result) {
            *error = sock_wait_error(result, timeout);
            return NULL;
        }
    }

    struct sk_buff* skb = alloc_skb(size);

    if (skb)
        skb_set_owner_w(skb, sk);
    else
        *error = -ENOBUFS;

    return skb;
}

// Datagrams ----------------------------------------------------------------------------

int sock_queue_rcv_skb(struct sock* sk, struct sk_buff* skb) {
    // One packet always fits, even a large one
    if (__atomic_load_n(&sk->rmem_alloc, __ATOMIC_ACQUIRE) >= sk->rcvbuf) {
        __atomic_add_fetch(&sk->drops, 1, __ATOMIC_RELAXED);
        return -ENOMEM;
    }

    skb_dst_drop(skb);
    skb_set_owner_r(skb, sk);
    spin_lock_bh(&sk->receive_queue.lock);
    __skb_queue_tail(&sk->receive_queue, skb);
    spin_unlock_bh(&sk->receive_queue.lock);
    sk_data_ready(sk);

    return 0;
}

struct sk_buff* skb_recv_datagram(struct sock* sk, int flags, int* error) {
    u64 timeout = sk->socket ? sk->socket->rcvtimeo : 0;
    u64 deadline = sock_deadline(timeout);

    for (;;) {
        *error = sock_error(sk);

        if (*error) return NULL;

        spin_lock_bh(&sk->receive_queue.lock);

        struct sk_buff* skb = skb_peek(&sk->receive_queue);

        if (skb && (flags & MSG_PEEK))
            skb_get(skb);
        else if (skb)
            __skb_unlink(&sk->receive_queue, skb);

        spin_unlock_bh(&sk->receive_queue.lock);

        if (skb || (sk->shutdown & RCV_SHUTDOWN)) return skb;

        if (flags & MSG_DONTWAIT) {
            *error = -EAGAIN;
            return NULL;
        }

        int result = wait_event_interruptible_deadline(sk->wait, !skb_queue_empty(&sk->receive_queue) || sk->err ||
                                                       (sk->shutdown & RCV_SHUTDOWN), deadline);

        if (result) {
            *error = sock_wait_error(result, timeout);
            return NULL;
        }
    }
}

void skb_free_datagram(struct sock* sk, struct sk_buff* skb) {
    (void)sk;
    kfree_skb(skb);
}

short datagram_poll(struct sock* sk) {
    short mask = 0;

    if (sk->err || !skb_queue_empty(&sk->error_queue))
        mask |= POLLERR;
    if (sk->shutdown & RCV_SHUTDOWN)
        mask |= POLLRDHUP | POLLIN | POLLRDNORM;
    if (sk->shutdown == SHUTDOWN_MASK)
        mask |= POLLHUP;
    if (!skb_queue_empty(&sk->receive_queue))
        mask |= POLLIN | POLLRDNORM;
    if (sock_writeable(sk))
        mask |= POLLOUT | POLLWRNORM;

    return mask;
}

int datagram_ioctl(struct sock* sk, u64 cmd, int* value) {
    struct sk_buff* skb;

    switch (cmd) {
    case FIONREAD:
        spin_lock_bh(&sk->receive_queue.lock);
        skb = skb_peek(&sk->receive_queue);
        *value = skb ? skb->len : 0;
        spin_unlock_bh(&sk->receive_queue.lock);
        return 0;
    case SIOCOUTQ:
        *value = __atomic_load_n(&sk->wmem_alloc, __ATOMIC_ACQUIRE);
        return 0;
    default:
        return -ENOIOCTLCMD;
    }
}

void sock_recv_timestamp(struct sock* sk, struct socket_msg* msg, const struct sk_buff* skb) {
    i64 time[2] = { skb->tstamp / NSEC_PER_SEC, skb->tstamp % NSEC_PER_SEC };

    sk->stamp = skb->tstamp;

    if (sk->timestamp_ns) {
        put_cmsg(msg, SOL_SOCKET, SO_TIMESTAMPNS, time, sizeof(time));
    } else if (sock_flag(sk, SO_TIMESTAMP)) {
        time[1] /= NSEC_PER_USEC;
        put_cmsg(msg, SOL_SOCKET, SO_TIMESTAMP, time, sizeof(time));
    }
}

int sock_net_ioctl(struct sock* sk, u64 cmd, void* arg) {
    if (cmd == SIOCGSTAMP || cmd == SIOCGSTAMPNS) {
        i64 time[2] = { sk->stamp / NSEC_PER_SEC, sk->stamp % NSEC_PER_SEC };

        if (!sk->stamp) return -ENOENT;
        if (cmd == SIOCGSTAMP)
            time[1] /= NSEC_PER_USEC;

        return copy_to_user(arg, time, sizeof(time)) ? -EFAULT : 0;
    }

    if (sk->prot->ioctl) {
        int value = 0;
        int result = sk->prot->ioctl(sk, cmd, &value);

        if (result != -ENOIOCTLCMD) return result ? result : put_user(value, (int*)arg);
    }

    int result = dev_ioctl(sk->net, cmd, arg);

    return result == -ENOIOCTLCMD ? -ENOTTY : result;
}

#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/mem/slab.h>
#include <nucleus/net/rtnetlink.h>
#include <nucleus/proc/sched.h>
#include <nucleus/uaccess.h>

// Which hardware address belongs to an IP address on an interface. ARP finds that out for
// IPv4, and neighbour discovery for IPv6; what becomes of it is the same [RFC 4861, 7.3]:
//
//   INCOMPLETE - asked, no answer yet: packets wait
//   REACHABLE  - known, and it has answered recently
//   STALE      - known, but it could have changed
//   DELAY      - used while stale: perhaps the protocol above confirms it
//   PROBE      - nobody has, so ask that address itself
//   FAILED     - no answer

#define NEIGH_BUCKETS 256
#define NEIGH_MAX     1024
#define QUEUE_MAX     64            // packets that wait for one address
#define PROBES        3
#define DELAY_TIME    (5 * TIMER_HZ)
#define GC_INTERVAL   (30 * TIMER_HZ)
#define GC_STALE      (60 * TIMER_HZ)

static struct list_head buckets[NEIGH_BUCKETS];
static u32 nr_neighs = 0;
static spinlock_t neigh_lock = SPINLOCK_INIT;       // before the lock of a neighbour
static struct soft_timer gc_timer;

static struct list_head* neigh_bucket(const struct in6_addr* key, const struct net_device* dev) {
    u32 hash = key->s6_addr32[0] ^ key->s6_addr32[1] ^ key->s6_addr32[2] ^ key->s6_addr32[3] ^ dev->ifindex;

    return &buckets[(hash * 0x9E3779B1U) >> 24];
}

static struct neighbour* neigh_hold(struct neighbour* n) {
    __atomic_add_fetch(&n->refs, 1, __ATOMIC_RELAXED);
    return n;
}

void neigh_release(struct neighbour* n) {
    if (!n || __atomic_sub_fetch(&n->refs, 1, __ATOMIC_ACQ_REL)) return;

    __skb_queue_purge(&n->queue);
    dev_put(n->dev);
    kfree(n);
}

static void neigh_mod_timer(struct neighbour* n, u64 delay) {
    if (mod_soft_timer(&n->timer, timer_ticks() + (delay ? delay : 1)))
        neigh_hold(n);
}

static u64 retrans_time(const struct neighbour* n) {
    struct in_device* in_dev = in_dev_get_rcu(n->dev);

    return ipv6_addr_v4mapped(&n->key) || !in_dev ? TIMER_HZ : in_dev->retrans_time * TIMER_HZ / 1000;
}

static u64 reachable_time(const struct neighbour* n) {
    struct in_device* in_dev = in_dev_get_rcu(n->dev);

    return ipv6_addr_v4mapped(&n->key) || !in_dev ? 30 * TIMER_HZ : in_dev->reachable_time * TIMER_HZ / 1000;
}

// Out of the table. With neigh_lock held.
static void unlink(struct neighbour* n) {
    lock_acquire(&n->lock);
    n->dead = true;
    n->state = NUD_FAILED;
    lock_release(&n->lock);
    list_del(&n->node);
    nr_neighs--;

    if (del_soft_timer(&n->timer))
        neigh_release(n);

    neigh_release(n);
}

static void collect(u64 age) {
    u64 now = timer_ticks();

    for (u32 i = 0; i < NEIGH_BUCKETS; i++) {
        struct neighbour* n;
        struct neighbour* tmp;

        list_for_each_entry_safe(n, tmp, &buckets[i], node) {
            if (n->refs == 1 && (n->state & (NUD_STALE | NUD_FAILED | NUD_NONE | NUD_REACHABLE)) && now - n->used >= age)
                unlink(n);
            else if (n->refs == 1 && n->state == NUD_FAILED)
                unlink(n);
        }
    }
}

static void gc(struct soft_timer* timer) {
    spin_lock_bh(&neigh_lock);
    collect(GC_STALE);
    spin_unlock_bh(&neigh_lock);
    mod_soft_timer(timer, timer_ticks() + GC_INTERVAL);
}

static void solicit(struct neighbour* n, const u8* ha) {
    if (ipv6_addr_v4mapped(&n->key))
        arp_solicit(n, ha);
    else
        ndisc_solicit(n, ha);
}

static void neigh_timer(struct soft_timer* timer) {
    struct neighbour* n = container_of(timer, struct neighbour, timer);
    struct sk_buff_head failed;
    u8 ha[MAX_ADDR_LEN];
    bool ask = false, known = false, changed = false;

    skb_queue_head_init(&failed);
    spin_lock_bh(&n->lock);

    if (n->state == NUD_DELAY) {
        if (timer_ticks() - n->confirmed < DELAY_TIME) {
            n->state = NUD_REACHABLE;
        } else {
            n->state = NUD_PROBE;
            n->probes = 0;
        }
    }

    if (n->state & (NUD_PROBE | NUD_INCOMPLETE)) {
        if (n->probes < PROBES) {
            n->probes++;
            ask = true;
            known = n->state == NUD_PROBE;
            memcpy(ha, n->ha, sizeof(ha));
            neigh_mod_timer(n, retrans_time(n));
        } else {
            struct sk_buff* skb;

            n->state = NUD_FAILED;
            changed = true;

            while ((skb = __skb_dequeue(&n->queue)))
                __skb_queue_tail(&failed, skb);
        }
    }

    spin_unlock_bh(&n->lock);

    if (ask)
        solicit(n, known ? ha : NULL);

    struct sk_buff* skb;

    while ((skb = __skb_dequeue(&failed))) {
        icmp_send_error(skb, ICMP_ERR_HOST, 0);
        kfree_skb(skb);
    }

    if (changed)
        rtmsg_neigh(RTM_NEWNEIGH, n);

    neigh_release(n);
}

struct neighbour* neigh_lookup(const struct in6_addr* key, struct net_device* dev, bool create) {
    struct list_head* bucket = neigh_bucket(key, dev);
    struct neighbour* n;

    spin_lock_bh(&neigh_lock);

    list_for_each_entry(n, bucket, node) {
        if (n->dev == dev && ipv6_addr_equal(&n->key, key)) {
            neigh_hold(n);
            spin_unlock_bh(&neigh_lock);
            return n;
        }
    }

    n = NULL;

    if (create && nr_neighs >= NEIGH_MAX)
        collect(5 * TIMER_HZ);

    if (create && nr_neighs < NEIGH_MAX && (n = kzalloc(sizeof(*n)))) {
        n->key = *key;
        n->dev = dev_hold(dev);
        n->refs = 2;
        n->state = NUD_NONE;
        n->used = n->updated = n->confirmed = timer_ticks();
        skb_queue_head_init(&n->queue);
        soft_timer_setup(&n->timer, neigh_timer);
        list_add(&n->node, bucket);
        nr_neighs++;
    }

    spin_unlock_bh(&neigh_lock);

    return n;
}

static int send_to(struct sk_buff* skb, struct net_device* dev, const u8* ha) {
    if (skb_cow(skb, dev->hard_header_len)) {
        kfree_skb(skb);
        return -ENOMEM;
    }

    skb->dev = dev;
    dev_hard_header(skb, dev, ntohs(skb->protocol), ha, NULL);

    return dev_queue_xmit(skb);
}

int neigh_output(struct neighbour* n, struct sk_buff* skb) {
    u64 now = timer_ticks();
    struct sk_buff* dropped = NULL;
    u8 ha[MAX_ADDR_LEN];
    bool ask = false;

    spin_lock_bh(&n->lock);
    n->used = now;

    if (n->state == NUD_REACHABLE && now - n->confirmed > reachable_time(n))
        n->state = NUD_STALE;

    if (n->state == NUD_STALE) {
        n->state = NUD_DELAY;
        neigh_mod_timer(n, DELAY_TIME);
    }

    if (n->state & NUD_VALID) {
        memcpy(ha, n->ha, sizeof(ha));
        spin_unlock_bh(&n->lock);
        return send_to(skb, n->dev, ha);
    }

    if (n->dead) {
        spin_unlock_bh(&n->lock);
        kfree_skb(skb);
        return -EHOSTUNREACH;
    }

    if (n->queue.qlen >= QUEUE_MAX)
        dropped = __skb_dequeue(&n->queue);

    __skb_queue_tail(&n->queue, skb);

    if (n->state != NUD_INCOMPLETE) {
        n->state = NUD_INCOMPLETE;
        n->probes = 1;
        ask = true;
        neigh_mod_timer(n, retrans_time(n));
    }

    spin_unlock_bh(&n->lock);
    kfree_skb(dropped);

    if (ask)
        solicit(n, NULL);

    return 0;
}

void neigh_update(struct neighbour* n, const u8* ha, u8 state, u32 flags) {
    struct sk_buff_head ready;
    u8 address[MAX_ADDR_LEN];
    bool changed = false;

    skb_queue_head_init(&ready);
    spin_lock_bh(&n->lock);

    bool valid = n->state & NUD_VALID;
    bool differs = ha && valid && memcmp(n->ha, ha, n->dev->addr_len);

    // What the user has set stays
    if (n->dead || ((n->state & (NUD_PERMANENT | NUD_NOARP)) && !(flags & NEIGH_UPDATE_F_ADMIN))) goto out;

    if (differs && !(flags & NEIGH_UPDATE_F_OVERRIDE)) {
        // Someone else says it has the address: find out who is right
        if (n->state == NUD_REACHABLE)
            n->state = NUD_STALE;
        goto out;
    }

    if (!ha && !valid && (state & NUD_VALID)) goto out;

    if (ha)
        memcpy(n->ha, ha, n->dev->addr_len);

    // The same address again is not news, unless it is a confirmation
    if (state == NUD_STALE && valid && !differs)
        state = n->state;

    changed = n->state != state || differs;
    n->state = state;
    n->updated = timer_ticks();

    if (state & NUD_CONNECTED)
        n->confirmed = n->updated;

    if (flags & NEIGH_UPDATE_F_ISROUTER)
        n->flags = flags & NEIGH_UPDATE_F_ROUTER ? n->flags | NTF_ROUTER : n->flags & ~NTF_ROUTER;

    if (state & NUD_VALID) {
        struct sk_buff* skb;

        if (!(state & (NUD_DELAY | NUD_PROBE)) && del_soft_timer(&n->timer))
            __atomic_sub_fetch(&n->refs, 1, __ATOMIC_ACQ_REL);      // the caller has another one

        while ((skb = __skb_dequeue(&n->queue)))
            __skb_queue_tail(&ready, skb);
    }

    memcpy(address, n->ha, sizeof(address));

out:
    spin_unlock_bh(&n->lock);

    struct sk_buff* skb;

    while ((skb = __skb_dequeue(&ready)))
        send_to(skb, n->dev, address);

    if (changed)
        rtmsg_neigh(RTM_NEWNEIGH, n);
}

void neigh_confirm(const struct in6_addr* key, struct net_device* dev) {
    struct neighbour* n = dev->flags & (IFF_LOOPBACK | IFF_NOARP) ? NULL : neigh_lookup(key, dev, false);

    if (!n) return;

    spin_lock_bh(&n->lock);

    if (n->state & NUD_VALID)
        n->confirmed = timer_ticks();
    if (n->state & (NUD_STALE | NUD_DELAY | NUD_PROBE))
        n->state = NUD_REACHABLE;

    spin_unlock_bh(&n->lock);
    neigh_release(n);
}

void neigh_flush_dev(struct net_device* dev) {
    spin_lock_bh(&neigh_lock);

    for (u32 i = 0; i < NEIGH_BUCKETS; i++) {
        struct neighbour* n;
        struct neighbour* tmp;

        list_for_each_entry_safe(n, tmp, &buckets[i], node) {
            if (n->dev == dev)
                unlink(n);
        }
    }

    spin_unlock_bh(&neigh_lock);
}

int neigh_delete(const struct in6_addr* key, struct net_device* dev) {
    struct neighbour* n = neigh_lookup(key, dev, false);

    if (!n) return -ENOENT;

    spin_lock_bh(&neigh_lock);

    if (!n->dead)
        unlink(n);

    spin_unlock_bh(&neigh_lock);
    rtmsg_neigh(RTM_DELNEIGH, n);
    neigh_release(n);

    return 0;
}

void neigh_for_each(void (*func)(struct neighbour* n, void* arg), void* arg) {
    spin_lock_bh(&neigh_lock);

    for (u32 i = 0; i < NEIGH_BUCKETS; i++) {
        struct neighbour* n;

        list_for_each_entry(n, &buckets[i], node) {
            // Nobody has looked at the time since the last packet
            if (n->state == NUD_REACHABLE && timer_ticks() - n->confirmed > reachable_time(n))
                n->state = NUD_STALE;

            func(n, arg);
        }
    }

    spin_unlock_bh(&neigh_lock);
}

// arp(8) -----------------------------------------------------------------------------------

#define SIOCDARP 0x8953
#define SIOCGARP 0x8954
#define SIOCSARP 0x8955

#define ATF_COM  0x02
#define ATF_PERM 0x04

struct arpreq {
    struct sockaddr pa, ha;
    int flags;
    struct sockaddr netmask;
    char dev[IFNAMSIZ];
};

int arp_ioctl(struct net* net, u64 cmd, void* arg) {
    struct arpreq r;

    if (cmd < SIOCDARP || cmd > SIOCSARP) return -ENOIOCTLCMD;
    if (cmd != SIOCGARP && !net_capable(net, CAP_NET_ADMIN)) return -EPERM;
    if (copy_from_user(&r, arg, sizeof(r))) return -EFAULT;
    if (r.pa.sa_family != AF_INET) return -EPFNOSUPPORT;

    struct in6_addr key = v4_to_in6(((struct sockaddr_in*)&r.pa)->sin_addr.s_addr);
    struct net_device* dev;

    r.dev[IFNAMSIZ - 1] = '\0';

    if (r.dev[0]) {
        dev = __dev_get_by_name(net, r.dev);

        if (!dev) return -ENODEV;
    } else {
        struct flowi fl = { .net = net, .daddr = key };
        struct fib_info* f;
        int error = fib_lookup(&fl, &f);

        if (error) return error;

        dev = f->dev;
    }

    if (cmd == SIOCDARP) {
        int error = neigh_delete(&key, dev);

        return error == -ENOENT ? -ENXIO : error;
    }

    struct neighbour* n = neigh_lookup(&key, dev, cmd == SIOCSARP);

    if (!n) return cmd == SIOCSARP ? -ENOBUFS : -ENXIO;

    if (cmd == SIOCSARP) {
        neigh_update(n, (const u8*)r.ha.sa_data, r.flags & ATF_PERM ? NUD_PERMANENT : NUD_STALE,
                     NEIGH_UPDATE_F_OVERRIDE | NEIGH_UPDATE_F_ADMIN);
        neigh_release(n);
        return 0;
    }

    bool valid = n->state & NUD_VALID;

    r.ha.sa_family = dev->type;
    memcpy(r.ha.sa_data, n->ha, dev->addr_len < 14 ? dev->addr_len : 14);
    r.flags = (valid ? ATF_COM : 0) | (n->state & NUD_PERMANENT ? ATF_PERM : 0);
    strncpy(r.dev, dev->name, IFNAMSIZ);
    neigh_release(n);

    return !valid ? -ENXIO : copy_to_user(arg, &r, sizeof(r)) ? -EFAULT : 0;
}

static void show_arp(struct neighbour* n, void* arg) {
    struct seq_file* m = arg;
    char ip[INET_ADDR_TEXT];
    char ha[MAX_ADDR_LEN * 3 + 1] = "";

    if (!ipv6_addr_v4mapped(&n->key) || n->state == NUD_NOARP || n->dev->net != current_net()) return;

    for (int i = 0; i < n->dev->addr_len; i++)
        sprintf(ha + (i ? i * 3 - 1 : 0), i ? ":%02x" : "%02x", n->ha[i]);

    seq_printf(m, "%-16s 0x%-10x0x%-10x%s     *        %s\n", inet_ntop(&n->key, ip), n->dev->type,
               (n->state & NUD_VALID ? ATF_COM : 0) | (n->state & NUD_PERMANENT ? ATF_PERM : 0), ha, n->dev->name);
}

void arp_seq_show(struct seq_file* m) {
    seq_puts(m, "IP address       HW type     Flags       HW address            Mask     Device\n");
    neigh_for_each(show_arp, m);
}

static int neigh_init(void) {
    for (u32 i = 0; i < NEIGH_BUCKETS; i++)
        INIT_LIST_HEAD(&buckets[i]);

    soft_timer_setup(&gc_timer, gc);
    mod_soft_timer(&gc_timer, timer_ticks() + GC_INTERVAL);

    return 0;
}

subsys_initcall(neigh_init);

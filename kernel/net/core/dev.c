#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/mem/slab.h>
#include <nucleus/net/ip.h>
#include <nucleus/net/net_namespace.h>
#include <nucleus/net/netdevice.h>
#include <nucleus/proc/sched.h>
#include <nucleus/smp/smp.h>
#include "core.h"

// The way of packets between the cards and the protocols, and the life of interfaces.
// Settings change with rtnl_lock(). Packets go without it: they find interfaces with RCU.

#define MAX_BACKLOG 4096            // packets from netif_rx() that wait on one CPU
#define RX_BUDGET   300             // packets for each softirq
#define WATCHDOG    (5 * TIMER_HZ)

LIST_HEAD(dev_base_head);

static mutex_t rtnl_mutex = MUTEX_INIT;
static LIST_HEAD(notifiers);
static LIST_HEAD(ptype_all);
static LIST_HEAD(ptype_base);
static mutex_t ptype_lock = MUTEX_INIT;

struct softnet_data {
    spinlock_t lock;                // with interrupts off
    struct sk_buff_head input;
    struct list_head poll_list;
    struct list_head output;        // interfaces that can send again
};

static struct softnet_data softnet[SMP_MAX_CPUS];

void rtnl_lock(void) {
    mutex_lock(&rtnl_mutex);
}

void rtnl_unlock(void) {
    mutex_unlock(&rtnl_mutex);
}

static void set_state(struct net_device* dev, u32 bits) {
    __atomic_or_fetch(&dev->state, bits, __ATOMIC_ACQ_REL);
}

static void clear_state(struct net_device* dev, u32 bits) {
    __atomic_and_fetch(&dev->state, ~bits, __ATOMIC_ACQ_REL);
}

// Finding interfaces ------------------------------------------------------------------

struct net_device* __dev_get_by_index(const struct net* net, int ifindex) {
    struct net_device* dev;

    for_each_netdev_rcu(net, dev) {
        if (dev->ifindex == ifindex)
            return dev;
    }

    return NULL;
}

struct net_device* __dev_get_by_name(const struct net* net, cstr name) {
    struct net_device* dev;

    for_each_netdev_rcu(net, dev) {
        if (!strncmp(dev->name, name, IFNAMSIZ))
            return dev;
    }

    return NULL;
}

struct net_device* dev_get_by_index(const struct net* net, int ifindex) {
    struct net_device* dev = __dev_get_by_index(net, ifindex);

    return dev ? dev_hold(dev) : NULL;
}

static void notify(struct net_device* dev, enum netdev_event event) {
    struct notifier_block* nb;

    list_for_each_entry(nb, &notifiers, node)
        nb->call(dev, event);
}

void register_netdevice_notifier(struct notifier_block* nb) {
    struct net_device* dev;

    rtnl_lock();
    list_add_tail(&nb->node, &notifiers);

    for_each_netdev(NULL, dev) {
        nb->call(dev, NETDEV_REGISTER);

        if (dev->flags & IFF_UP)
            nb->call(dev, NETDEV_UP);
    }

    rtnl_unlock();
}

// Receiving ---------------------------------------------------------------------------

void dev_add_pack(struct packet_type* pt) {
    mutex_lock(&ptype_lock);
    list_add_rcu(&pt->list, pt->type == htons(ETH_P_ALL) ? &ptype_all : &ptype_base);
    mutex_unlock(&ptype_lock);
}

void dev_remove_pack(struct packet_type* pt) {
    mutex_lock(&ptype_lock);
    list_del_rcu(&pt->list);
    mutex_unlock(&ptype_lock);
    synchronize_rcu();
}

// Copies for those that listen to everything
static void deliver_all(struct sk_buff* skb, struct net_device* dev, bool outgoing) {
    struct packet_type* pt;

    list_for_each_entry_rcu(pt, &ptype_all, list) {
        if ((pt->dev && pt->dev != dev) || (pt->net && pt->net != dev->net)) continue;

        // A socket does not get what it has sent itself
        if (outgoing && skb->sk && pt->af_packet_priv == skb->sk) continue;

        struct sk_buff* copy = skb_clone(skb);
        if (!copy) return;

        if (outgoing) {
            copy->pkt_type = PACKET_OUTGOING;
            skb_reset_mac_header(copy);
        }

        pt->func(copy, dev, pt);
    }
}

void netif_receive_skb(struct sk_buff* skb) {
    struct net_device* dev = skb->dev;
    struct packet_type* pt;
    struct packet_type* found = NULL;

    if (!netif_running(dev)) {
        kfree_skb(skb);
        return;
    }

    if (!skb->tstamp)
        skb->tstamp = ktime_get_real_ns();

    skb->skb_iif = dev->ifindex;
    skb_reset_network_header(skb);
    skb_reset_transport_header(skb);
    dev_stat_inc(dev, rx_packets);
    dev_stat_add(dev, rx_bytes, skb->len + (skb->network_header - skb->mac_header));

    if (skb->pkt_type == PACKET_MULTICAST)
        dev_stat_inc(dev, multicast);

    if (!list_empty(&ptype_all))
        deliver_all(skb, dev, false);

    list_for_each_entry_rcu(pt, &ptype_base, list) {
        if (pt->type != skb->protocol || (pt->dev && pt->dev != dev) || (pt->net && pt->net != dev->net)) continue;

        // The last one gets the packet itself
        if (found) {
            struct sk_buff* copy = skb_clone(skb);

            if (copy)
                found->func(copy, dev, found);
        }

        found = pt;
    }

    if (found) {
        found->func(skb, dev, found);
    } else {
        dev_stat_inc(dev, rx_nohandler);
        kfree_skb(skb);
    }
}

int netif_rx(struct sk_buff* skb) {
    // The packet stays on this CPU, so those of a connection keep their order
    local_bh_disable();

    struct softnet_data* sd = &softnet[smp_cpu_id()];
    u64 flags = lock_acquire_irqsave(&sd->lock);
    bool room = sd->input.qlen < MAX_BACKLOG;

    if (room)
        __skb_queue_tail(&sd->input, skb);

    lock_release_irqrestore(&sd->lock, flags);

    if (room) {
        raise_softirq(NET_RX_SOFTIRQ);
    } else {
        dev_stat_inc(skb->dev, rx_dropped);
        kfree_skb(skb);
    }

    local_bh_enable();

    return room ? 0 : -ENOBUFS;
}

#define NAPI_SCHED   1
#define NAPI_DISABLE 2
#define NAPI_MISSED  4              // more has come up while it was scheduled

void netif_napi_add(struct net_device* dev, struct napi_struct* napi, int (*poll)(struct napi_struct*, int)) {
    INIT_LIST_HEAD(&napi->poll_list);
    napi->dev = dev;
    napi->poll = poll;
    napi->weight = NAPI_POLL_WEIGHT;
    napi->state = NAPI_SCHED;       // nobody else can schedule it before napi_enable()
}

void napi_enable(struct napi_struct* napi) {
    __atomic_store_n(&napi->state, 0, __ATOMIC_RELEASE);
}

void napi_disable(struct napi_struct* napi) {
    __atomic_or_fetch(&napi->state, NAPI_DISABLE, __ATOMIC_ACQ_REL);

    while (__atomic_fetch_or(&napi->state, NAPI_SCHED, __ATOMIC_ACQ_REL) & NAPI_SCHED)
        timer_sleep_ms(1);
}

bool napi_schedule_prep(struct napi_struct* napi) {
    u32 state = __atomic_load_n(&napi->state, __ATOMIC_ACQUIRE), new;

    do {
        if (state & NAPI_DISABLE) return false;

        new = state | NAPI_SCHED | (state & NAPI_SCHED ? NAPI_MISSED : 0);
    } while (!__atomic_compare_exchange_n(&napi->state, &state, new, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));

    return !(state & NAPI_SCHED);
}

void __napi_schedule(struct napi_struct* napi) {
    struct softnet_data* sd = &softnet[smp_cpu_id()];
    u64 flags = lock_acquire_irqsave(&sd->lock);

    list_add_tail(&napi->poll_list, &sd->poll_list);
    lock_release_irqrestore(&sd->lock, flags);
    raise_softirq(NET_RX_SOFTIRQ);
}

bool napi_complete_done(struct napi_struct* napi, int work) {
    u32 state = __atomic_load_n(&napi->state, __ATOMIC_ACQUIRE), new;

    (void)work;

    do {
        new = state & NAPI_MISSED ? state & ~NAPI_MISSED : state & ~NAPI_SCHED;
    } while (!__atomic_compare_exchange_n(&napi->state, &state, new, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));

    if (state & NAPI_MISSED) {
        __napi_schedule(napi);
        return false;
    }

    return true;
}

static void net_rx_action(void) {
    struct softnet_data* sd = &softnet[smp_cpu_id()];
    int budget = RX_BUDGET;

    while (budget > 0) {
        struct napi_struct* napi = NULL;
        struct sk_buff* skb = NULL;
        u64 flags = lock_acquire_irqsave(&sd->lock);

        if (!list_empty(&sd->poll_list)) {
            napi = list_entry(sd->poll_list.next, struct napi_struct, poll_list);
            list_del(&napi->poll_list);
        }

        skb = __skb_dequeue(&sd->input);
        lock_release_irqrestore(&sd->lock, flags);

        if (!napi && !skb) return;

        if (napi) {
            int work = napi->poll(napi, napi->weight);

            budget -= work;

            // It has more to do, and goes behind the others
            if (work >= napi->weight) {
                flags = lock_acquire_irqsave(&sd->lock);
                list_add_tail(&napi->poll_list, &sd->poll_list);
                lock_release_irqrestore(&sd->lock, flags);
            }
        }

        if (skb) {
            netif_receive_skb(skb);
            budget--;
        }
    }

    raise_softirq(NET_RX_SOFTIRQ);
}

// Sending -----------------------------------------------------------------------------

static int xmit_one(struct sk_buff* skb, struct net_device* dev) {
    if (!list_empty(&ptype_all))
        deliver_all(skb, dev, true);

    if (skb->ip_summed == CHECKSUM_PARTIAL && !(dev->features & NETIF_F_HW_CSUM) && skb_checksum_help(skb)) {
        dev_stat_inc(dev, tx_dropped);
        kfree_skb(skb);
        return NETDEV_TX_OK;
    }

    u32 length = skb->len;
    int result = dev->netdev_ops->ndo_start_xmit(skb, dev);

    if (result == NETDEV_TX_OK) {
        dev_stat_inc(dev, tx_packets);
        dev_stat_add(dev, tx_bytes, length);
    }

    return result;
}

// With tx_lock held
static void run_queue(struct net_device* dev) {
    while (!netif_queue_stopped(dev) && netif_running(dev)) {
        struct sk_buff* skb = NULL;
        int band = 0;

        while (band < 3 && !(skb = __skb_dequeue(&dev->txq[band])))
            band++;

        if (!skb) return;

        if (xmit_one(skb, dev) != NETDEV_TX_OK) {
            __skb_queue_head(&dev->txq[band], skb);
            return;
        }

        __atomic_store_n(&dev->trans_start, timer_ticks(), __ATOMIC_RELAXED);
    }
}

// As in Linux: which queue belongs to which priority
static const u8 prio2band[16] = { 1, 2, 2, 2, 1, 2, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1 };

int dev_queue_xmit(struct sk_buff* skb) {
    struct net_device* dev = skb->dev;
    int result = 0;

    skb_reset_mac_header(skb);
    local_bh_disable();

    if (!netif_running(dev)) {
        result = -ENETDOWN;
    } else if (!dev->tx_queue_len) {
        // Interfaces without hardware have no queue, and need no lock
        xmit_one(skb, dev);
    } else {
        struct sk_buff_head* queue = &dev->txq[prio2band[skb->priority & 15]];

        lock_acquire(&dev->tx_lock);

        if (dev->txq[0].qlen + dev->txq[1].qlen + dev->txq[2].qlen >= dev->tx_queue_len) {
            result = -ENOBUFS;
        } else {
            __skb_queue_tail(queue, skb);
            run_queue(dev);
        }

        lock_release(&dev->tx_lock);
    }

    if (result) {
        dev_stat_inc(dev, tx_dropped);
        kfree_skb(skb);
    }

    local_bh_enable();

    return result;
}

void netif_stop_queue(struct net_device* dev) {
    set_state(dev, __LINK_STATE_XOFF);
}

void netif_wake_queue(struct net_device* dev) {
    u32 before = __atomic_fetch_and(&dev->state, ~__LINK_STATE_XOFF, __ATOMIC_ACQ_REL);

    if (!(before & __LINK_STATE_XOFF)) return;
    if (__atomic_fetch_or(&dev->state, __LINK_STATE_SCHED, __ATOMIC_ACQ_REL) & __LINK_STATE_SCHED) return;

    struct softnet_data* sd = &softnet[smp_cpu_id()];
    u64 flags = lock_acquire_irqsave(&sd->lock);

    dev_hold(dev);
    list_add_tail(&dev->tx_node, &sd->output);
    lock_release_irqrestore(&sd->lock, flags);
    raise_softirq(NET_TX_SOFTIRQ);
}

static void net_tx_action(void) {
    struct softnet_data* sd = &softnet[smp_cpu_id()];

    for (;;) {
        u64 flags = lock_acquire_irqsave(&sd->lock);
        struct net_device* dev = NULL;

        if (!list_empty(&sd->output)) {
            dev = list_entry(sd->output.next, struct net_device, tx_node);
            list_del(&dev->tx_node);
        }

        lock_release_irqrestore(&sd->lock, flags);

        if (!dev) return;

        clear_state(dev, __LINK_STATE_SCHED);
        lock_acquire(&dev->tx_lock);
        run_queue(dev);
        lock_release(&dev->tx_lock);
        dev_put(dev);
    }
}

// A card that takes no packets for so long has a problem
static void watchdog(struct soft_timer* timer) {
    struct net_device* dev = container_of(timer, struct net_device, watchdog);

    if (netif_running(dev)) {
        if (netif_queue_stopped(dev) && netif_carrier_ok(dev) &&
            timer_ticks() - __atomic_load_n(&dev->trans_start, __ATOMIC_RELAXED) > dev->watchdog_timeo) {
            pr_warn("%s: the card does not send\n", dev->name);
            dev_stat_inc(dev, tx_errors);
            dev->netdev_ops->ndo_tx_timeout(dev);
            dev->trans_start = timer_ticks();
        }

        if (mod_soft_timer(timer, timer_ticks() + dev->watchdog_timeo))
            dev_hold(dev);
    }

    dev_put(dev);
}

// Settings ------------------------------------------------------------------------------

static void rx_mode_work(struct work_struct* work) {
    struct net_device* dev = container_of(work, struct net_device, rx_mode_work);

    rtnl_lock();

    if (netif_running(dev) && dev->netdev_ops->ndo_set_rx_mode)
        dev->netdev_ops->ndo_set_rx_mode(dev);

    rtnl_unlock();
    dev_put(dev);
}

static void rx_mode_changed(struct net_device* dev) {
    dev_hold(dev);

    if (!schedule_work(&dev->rx_mode_work))
        dev_put(dev);
}

static void link_work(struct work_struct* work) {
    struct net_device* dev = container_of(work, struct net_device, link_work);

    rtnl_lock();

    if (!(dev->state & __LINK_STATE_DYING)) {
        notify(dev, NETDEV_CHANGE);
        rtmsg_ifinfo(RTM_NEWLINK, dev, 0);
    }

    rtnl_unlock();
    dev_put(dev);
}

static void carrier_changed(struct net_device* dev) {
    dev->carrier_changes++;

    if (!dev->ifindex) return;      // not registered yet

    dev_hold(dev);

    if (!schedule_work(&dev->link_work))
        dev_put(dev);
}

void netif_carrier_on(struct net_device* dev) {
    if (!(__atomic_fetch_and(&dev->state, ~__LINK_STATE_NOCARRIER, __ATOMIC_ACQ_REL) & __LINK_STATE_NOCARRIER))
        return;

    __atomic_store_n(&dev->trans_start, timer_ticks(), __ATOMIC_RELAXED);
    carrier_changed(dev);
}

void netif_carrier_off(struct net_device* dev) {
    if (!(__atomic_fetch_or(&dev->state, __LINK_STATE_NOCARRIER, __ATOMIC_ACQ_REL) & __LINK_STATE_NOCARRIER))
        carrier_changed(dev);
}

u32 dev_get_flags(const struct net_device* dev) {
    u32 flags = dev->flags & ~(IFF_RUNNING | IFF_LOWER_UP);

    if (netif_running(dev) && netif_carrier_ok(dev))
        flags |= IFF_RUNNING | IFF_LOWER_UP;

    return flags;
}

int dev_open(struct net_device* dev) {
    if (dev->flags & IFF_UP) return 0;

    int error = dev->netdev_ops->ndo_open ? dev->netdev_ops->ndo_open(dev) : 0;

    if (error) return error;

    dev->flags |= IFF_UP;
    dev->trans_start = timer_ticks();
    set_state(dev, __LINK_STATE_START);

    if (dev->netdev_ops->ndo_set_rx_mode)
        dev->netdev_ops->ndo_set_rx_mode(dev);

    if (dev->netdev_ops->ndo_tx_timeout && mod_soft_timer(&dev->watchdog, timer_ticks() + dev->watchdog_timeo))
        dev_hold(dev);

    notify(dev, NETDEV_UP);
    rtmsg_ifinfo(RTM_NEWLINK, dev, IFF_UP | IFF_RUNNING);

    return 0;
}

int dev_close(struct net_device* dev) {
    if (!(dev->flags & IFF_UP)) return 0;

    notify(dev, NETDEV_GOING_DOWN);
    clear_state(dev, __LINK_STATE_START);

    if (del_soft_timer(&dev->watchdog))
        dev_put(dev);

    // Nobody sends or receives any more after this
    synchronize_rcu();

    if (dev->netdev_ops->ndo_stop)
        dev->netdev_ops->ndo_stop(dev);

    spin_lock_bh(&dev->tx_lock);

    for (int band = 0; band < 3; band++)
        __skb_queue_purge(&dev->txq[band]);

    spin_unlock_bh(&dev->tx_lock);
    dev->flags &= ~IFF_UP;
    notify(dev, NETDEV_DOWN);
    rtmsg_ifinfo(RTM_NEWLINK, dev, IFF_UP | IFF_RUNNING);

    return 0;
}

int dev_change_flags(struct net_device* dev, u32 flags) {
    u32 plain = IFF_DEBUG | IFF_NOARP | IFF_MULTICAST;
    u32 old = dev->flags;
    int error = 0;

    dev->flags = (dev->flags & ~plain) | (flags & plain);

    if ((old ^ flags) & IFF_UP)
        error = flags & IFF_UP ? dev_open(dev) : dev_close(dev);

    // What the user wants counts once, beside the programs that want it
    if ((flags ^ dev->flags) & IFF_PROMISC) {
        dev->flags ^= IFF_PROMISC;
        dev_set_promiscuity(dev, flags & IFF_PROMISC ? 1 : -1);
    }

    if ((flags ^ dev->flags) & IFF_ALLMULTI) {
        dev->flags ^= IFF_ALLMULTI;
        dev_set_allmulti(dev, flags & IFF_ALLMULTI ? 1 : -1);
    }

    if ((old ^ dev->flags) & ~(IFF_UP | IFF_RUNNING))
        rtmsg_ifinfo(RTM_NEWLINK, dev, old ^ dev->flags);

    return error;
}

void dev_set_promiscuity(struct net_device* dev, int change) {
    dev->promiscuity += change;
    rx_mode_changed(dev);
}

void dev_set_allmulti(struct net_device* dev, int change) {
    dev->allmulti += change;
    rx_mode_changed(dev);
}

int dev_mc_add(struct net_device* dev, const u8* address) {
    struct netdev_hw_addr* new = kzalloc(sizeof(*new));
    struct netdev_hw_addr* entry;

    if (!new) return -ENOMEM;

    spin_lock_bh(&dev->addr_lock);

    list_for_each_entry(entry, &dev->mc_list, node) {
        if (!memcmp(entry->addr, address, dev->addr_len)) {
            entry->users++;
            spin_unlock_bh(&dev->addr_lock);
            kfree(new);
            return 0;
        }
    }

    memcpy(new->addr, address, dev->addr_len);
    new->users = 1;
    list_add_tail(&new->node, &dev->mc_list);
    spin_unlock_bh(&dev->addr_lock);
    rx_mode_changed(dev);

    return 0;
}

void dev_mc_del(struct net_device* dev, const u8* address) {
    struct netdev_hw_addr* entry;
    struct netdev_hw_addr* gone = NULL;

    spin_lock_bh(&dev->addr_lock);

    list_for_each_entry(entry, &dev->mc_list, node) {
        if (memcmp(entry->addr, address, dev->addr_len)) continue;

        if (!--entry->users) {
            list_del(&entry->node);
            gone = entry;
        }
        break;
    }

    spin_unlock_bh(&dev->addr_lock);

    if (gone)
        rx_mode_changed(dev);

    kfree(gone);
}

int dev_set_mtu(struct net_device* dev, u32 mtu) {
    if (mtu == dev->mtu) return 0;
    if (mtu < dev->min_mtu || mtu > dev->max_mtu) return -EINVAL;

    int error = dev->netdev_ops->ndo_change_mtu ? dev->netdev_ops->ndo_change_mtu(dev, mtu) : 0;

    if (error) return error;

    dev->mtu = mtu;
    notify(dev, NETDEV_CHANGEMTU);
    rtmsg_ifinfo(RTM_NEWLINK, dev, 0);

    return 0;
}

int dev_set_mac_address(struct net_device* dev, const u8* address) {
    if (!dev->netdev_ops->ndo_set_mac_address) return -EOPNOTSUPP;
    if (!is_valid_ether_addr(address)) return -EADDRNOTAVAIL;

    int error = dev->netdev_ops->ndo_set_mac_address(dev, address);

    if (error) return error;

    memcpy(dev->dev_addr, address, dev->addr_len);
    notify(dev, NETDEV_CHANGEADDR);
    rtmsg_ifinfo(RTM_NEWLINK, dev, 0);

    return 0;
}

static bool valid_name(cstr name) {
    usize length = strnlen(name, IFNAMSIZ);

    if (!length || length == IFNAMSIZ || !strcmp(name, ".") || !strcmp(name, "..")) return false;

    for (; *name; name++) {
        if (*name == '/' || *name == ':' || *name == ' ' || (*name >= '\t' && *name <= '\r')) return false;
    }

    return true;
}

// Fills in a %d
static int choose_name(const struct net* net, char* out, cstr name) {
    if (!valid_name(name)) return -EINVAL;

    if (!strchr(name, '%')) {
        if (__dev_get_by_name(net, name)) return -EEXIST;

        strncpy(out, name, IFNAMSIZ);
        return 0;
    }

    cstr number = strstr(name, "%d");

    if (!number || strchr(name, '%') != number || strchr(number + 1, '%')) return -EINVAL;

    for (int i = 0; i < 1000; i++) {
        char text[IFNAMSIZ * 2];

        snprintf(text, sizeof(text), "%.*s%d%s", (int)(number - name), name, i, number + 2);

        if (strlen(text) >= IFNAMSIZ) return -ENAMETOOLONG;

        if (!__dev_get_by_name(net, text)) {
            strncpy(out, text, IFNAMSIZ);
            return 0;
        }
    }

    return -ENFILE;
}

int dev_change_name(struct net_device* dev, cstr name) {
    char new[IFNAMSIZ] = "";

    if (!strcmp(dev->name, name)) return 0;

    int error = choose_name(dev->net, new, name);

    if (!error)
        error = netdev_sysfs_rename(dev, new);

    if (error) return error;

    strncpy(dev->name, new, IFNAMSIZ);
    notify(dev, NETDEV_CHANGENAME);
    rtmsg_ifinfo(RTM_NEWLINK, dev, 0);

    return 0;
}

void dev_get_stats(struct net_device* dev, struct rtnl_link_stats64* stats) {
    *stats = dev->stats;

    if (dev->netdev_ops->ndo_get_stats64)
        dev->netdev_ops->ndo_get_stats64(dev, stats);
}

// Life of an interface -------------------------------------------------------------------

struct net_device* alloc_netdev(usize priv_size, cstr name, void (*setup)(struct net_device* dev)) {
    usize size = (sizeof(struct net_device) + 63) & ~63UL;
    struct net_device* dev = kzalloc(size + priv_size);

    if (!dev) return NULL;

    dev->priv = (u8*)dev + size;
    dev->refs = 1;
    dev->net = &init_net;
    dev->watchdog_timeo = WATCHDOG;
    INIT_LIST_HEAD(&dev->dev_list);
    INIT_LIST_HEAD(&dev->mc_list);
    INIT_LIST_HEAD(&dev->tx_node);
    init_work(&dev->rx_mode_work, rx_mode_work);
    init_work(&dev->link_work, link_work);
    soft_timer_setup(&dev->watchdog, watchdog);

    for (int band = 0; band < 3; band++)
        skb_queue_head_init(&dev->txq[band]);

    setup(dev);
    strncpy(dev->name, name, IFNAMSIZ - 1);
    netdev_sysfs_init(dev);

    return dev;
}

// The memory goes with the last reference to the directory in /sys
void free_netdev(struct net_device* dev) {
    put_device(&dev->dev);
}

int register_netdev(struct net_device* dev) {
    static int last_index = LOOPBACK_IFINDEX;
    char name[IFNAMSIZ] = "";

    rtnl_lock();

    int error = choose_name(dev->net, name, dev->name);

    if (!error) {
        strncpy(dev->name, name, IFNAMSIZ);
        memcpy(dev->perm_addr, dev->dev_addr, sizeof(dev->perm_addr));
        dev->ifindex = dev->flags & IFF_LOOPBACK ? LOOPBACK_IFINDEX : ++last_index;
        error = netdev_sysfs_add(dev);
    }

    if (error) {
        dev->ifindex = 0;
        rtnl_unlock();
        return error;
    }

    list_add_tail_rcu(&dev->dev_list, &dev_base_head);
    notify(dev, NETDEV_REGISTER);
    rtmsg_ifinfo(RTM_NEWLINK, dev, ~0U);
    rtnl_unlock();

    return 0;
}

void unregister_netdev(struct net_device* dev) {
    rtnl_lock();
    dev_close(dev);
    set_state(dev, __LINK_STATE_DYING);
    list_del_rcu(&dev->dev_list);
    notify(dev, NETDEV_UNREGISTER);
    rtmsg_ifinfo(RTM_DELLINK, dev, ~0U);
    rtnl_unlock();

    // Packets that came from it can still wait for their turn
    for (usize cpu = 0; cpu < smp_cpu_count(); cpu++) {
        struct sk_buff* skb;
        struct sk_buff* tmp;
        u64 flags = lock_acquire_irqsave(&softnet[cpu].lock);

        skb_queue_walk_safe(&softnet[cpu].input, skb, tmp) {
            if (skb->dev == dev) {
                __skb_unlink(&softnet[cpu].input, skb);
                kfree_skb(skb);
            }
        }

        lock_release_irqrestore(&softnet[cpu].lock, flags);
    }

    synchronize_rcu();
    device_del_netdev(dev);

    for (u32 waited = 0; __atomic_load_n(&dev->refs, __ATOMIC_ACQUIRE) > 1; waited++) {
        // Routes of sockets are only dropped when they are used
        if (waited % 1000 == 999)
            pr_warn("%s: waiting until nobody uses it, %u references\n", dev->name, dev->refs - 1);

        timer_sleep_ms(10);
    }
}

// /proc/net/dev
void dev_seq_show(struct seq_file* m) {
    struct net_device* dev;

    seq_puts(m, "Inter-|   Receive                                                |  Transmit\n"
                " face |bytes    packets errs drop fifo frame compressed multicast|"
                "bytes    packets errs drop fifo colls carrier compressed\n");
    rtnl_lock();

    for_each_netdev(current_net(), dev) {
        struct rtnl_link_stats64 s;

        dev_get_stats(dev, &s);
        seq_printf(m, "%6s: %7llu %7llu %4llu %4llu %4llu %5llu %10llu %9llu %8llu %7llu %4llu %4llu %4llu %5llu %7llu "
                   "%10llu\n", dev->name, s.rx_bytes, s.rx_packets, s.rx_errors, s.rx_dropped + s.rx_missed_errors,
                   s.rx_fifo_errors, s.rx_length_errors + s.rx_over_errors + s.rx_crc_errors + s.rx_frame_errors,
                   s.rx_compressed, s.multicast, s.tx_bytes, s.tx_packets, s.tx_errors, s.tx_dropped,
                   s.tx_fifo_errors, s.collisions, s.tx_carrier_errors + s.tx_aborted_errors + s.tx_window_errors +
                   s.tx_heartbeat_errors, s.tx_compressed);
    }

    rtnl_unlock();
}

void dev_mcast_seq_show(struct seq_file* m) {
    struct net_device* dev;

    rtnl_lock();

    for_each_netdev(current_net(), dev) {
        struct netdev_hw_addr* entry;

        spin_lock_bh(&dev->addr_lock);

        list_for_each_entry(entry, &dev->mc_list, node) {
            seq_printf(m, "%-4d %-15s %-5d %-5d ", dev->ifindex, dev->name, entry->users, 0);

            for (int i = 0; i < dev->addr_len; i++)
                seq_printf(m, "%02x", entry->addr[i]);

            seq_putc(m, '\n');
        }

        spin_unlock_bh(&dev->addr_lock);
    }

    rtnl_unlock();
}

static int net_dev_init(void) {
    for (usize i = 0; i < SMP_MAX_CPUS; i++) {
        skb_queue_head_init(&softnet[i].input);
        INIT_LIST_HEAD(&softnet[i].poll_list);
        INIT_LIST_HEAD(&softnet[i].output);
    }

    open_softirq(NET_RX_SOFTIRQ, net_rx_action);
    open_softirq(NET_TX_SOFTIRQ, net_tx_action);

    return 0;
}

subsys_initcall(net_dev_init);

#ifndef _NETDEVICE_H
#define _NETDEVICE_H

#include <nucleus/dev/device.h>
#include <nucleus/net/skbuff.h>
#include <nucleus/net/socket.h>
#include <nucleus/proc/softirq.h>
#include <nucleus/util/rcu.h>
#include <nucleus/util/workqueue.h>

// Network interfaces. A driver fills in a net_device with the functions of its card and
// calls register_netdev(). It gives packets that arrive to netif_receive_skb() or
// netif_rx(), and gets those that leave in ndo_start_xmit().

#define IFNAMSIZ 16
#define MAX_ADDR_LEN 32

#define ETH_ALEN     6
#define ETH_HLEN     14
#define ETH_ZLEN     60             // the shortest frame, without the checksum
#define ETH_DATA_LEN 1500
#define ETH_MIN_MTU  68
#define ETH_MAX_MTU  65535

#define ETH_P_LOOP 0x0060
#define ETH_P_IP   0x0800
#define ETH_P_ARP  0x0806
#define ETH_P_IPV6 0x86DD
#define ETH_P_ALL  0x0003

struct ethhdr {
    u8 h_dest[ETH_ALEN];
    u8 h_source[ETH_ALEN];
    be16_t h_proto;
} __attribute__((packed));

// net_device.type
#define ARPHRD_ETHER    1
#define ARPHRD_LOOPBACK 772
#define ARPHRD_NONE     0xFFFE

// net_device.flags
#define IFF_UP          0x1
#define IFF_BROADCAST   0x2
#define IFF_DEBUG       0x4
#define IFF_LOOPBACK    0x8
#define IFF_POINTOPOINT 0x10
#define IFF_RUNNING     0x40
#define IFF_NOARP       0x80
#define IFF_PROMISC     0x100
#define IFF_ALLMULTI    0x200
#define IFF_MULTICAST   0x1000
#define IFF_LOWER_UP    0x10000

// net_device.operstate
#define IF_OPER_UNKNOWN 0
#define IF_OPER_DOWN    2
#define IF_OPER_UP      6

// net_device.features
#define NETIF_F_HW_CSUM 0x1         // finishes checksums of any protocol
#define NETIF_F_RXCSUM  0x2
#define NETIF_F_LOOPBACK 0x4        // nothing leaves the machine

// Bits of net_device.state
#define __LINK_STATE_START     0x1  // it is up
#define __LINK_STATE_NOCARRIER 0x2
#define __LINK_STATE_XOFF      0x4  // the card can take no more packets
#define __LINK_STATE_SCHED     0x8  // waits for its turn to send
#define __LINK_STATE_DYING     0x10

typedef int netdev_tx_t;
#define NETDEV_TX_OK   0
#define NETDEV_TX_BUSY 0x10         // not taken: the queue was stopped

struct rtnl_link_stats64 {
    u64 rx_packets, tx_packets, rx_bytes, tx_bytes;
    u64 rx_errors, tx_errors, rx_dropped, tx_dropped;
    u64 multicast, collisions;
    u64 rx_length_errors, rx_over_errors, rx_crc_errors, rx_frame_errors, rx_fifo_errors, rx_missed_errors;
    u64 tx_aborted_errors, tx_carrier_errors, tx_fifo_errors, tx_heartbeat_errors, tx_window_errors;
    u64 rx_compressed, tx_compressed;
    u64 rx_nohandler;
};

struct net_device;
struct neighbour;

struct ethtool_drvinfo {
    u32 cmd;
    char driver[32], version[32], fw_version[32], bus_info[32], erom_version[32], reserved2[12];
    u32 n_priv_flags, n_stats, testinfo_len, eedump_len, regdump_len;
};

struct ethtool_ops {
    void (*get_drvinfo)(struct net_device* dev, struct ethtool_drvinfo* info);
    // In Mbit/s, or a negative number if that is unknown. duplex: 0 half, 1 full, 0xFF unknown
    int (*get_link_speed)(struct net_device* dev, u8* duplex);
};

struct net_device_ops {
    int (*ndo_open)(struct net_device* dev);                    // can sleep, like the next one
    int (*ndo_stop)(struct net_device* dev);
    // Sends a packet, and frees it afterwards. Never called twice at the same time.
    netdev_tx_t (*ndo_start_xmit)(struct sk_buff* skb, struct net_device* dev);
    // The flags or the list of multicast addresses have changed. In a thread, can sleep.
    void (*ndo_set_rx_mode)(struct net_device* dev);
    int (*ndo_set_mac_address)(struct net_device* dev, const u8* address);
    int (*ndo_change_mtu)(struct net_device* dev, u32 mtu);
    void (*ndo_tx_timeout)(struct net_device* dev);             // in a softirq
    void (*ndo_get_stats64)(struct net_device* dev, struct rtnl_link_stats64* stats);
};

struct header_ops {
    // Puts a header in front. `from` can be NULL for the own address.
    int (*create)(struct sk_buff* skb, struct net_device* dev, u16 type, const void* to, const void* from);
    int (*parse)(const struct sk_buff* skb, u8* address);       // gets the sender, returns the length
};

// An address that the card has to listen to
struct netdev_hw_addr {
    struct list_head node;
    u8 addr[MAX_ADDR_LEN];
    u32 users;
};

struct net;

#define LOOPBACK_IFINDEX 1          // of lo in every namespace

struct net_device {
    char name[IFNAMSIZ];
    int ifindex;                    // unique in all namespaces, except for lo
    struct net* net;                // it lives as long as that
    struct list_head dev_list;      // changes with rtnl_lock(), read with RCU
    u32 refs;
    u32 state;                      // __LINK_STATE_*, atomic
    u32 flags;                      // IFF_*
    u32 features;
    u16 type;                       // ARPHRD_*
    u16 hard_header_len;
    u8 addr_len;
    u8 dev_addr[MAX_ADDR_LEN];
    u8 perm_addr[MAX_ADDR_LEN];
    u8 broadcast[MAX_ADDR_LEN];
    u32 mtu, min_mtu, max_mtu;
    u32 tx_queue_len;
    u32 group;
    u32 promiscuity, allmulti;      // how many want it
    u32 carrier_changes;
    char* ifalias;

    const struct net_device_ops* netdev_ops;
    const struct header_ops* header_ops;
    const struct ethtool_ops* ethtool_ops;

    struct list_head mc_list;       // of netdev_hw_addr
    spinlock_t addr_lock;
    struct work_struct rx_mode_work;

    // Three queues by priority: those in the first one always go first (pfifo_fast)
    struct sk_buff_head txq[3];
    spinlock_t tx_lock;             // for the queues and ndo_start_xmit()
    struct list_head tx_node;       // while __LINK_STATE_SCHED is set
    u64 trans_start;                // tick of the last packet that was sent
    u32 watchdog_timeo;             // in ticks
    struct soft_timer watchdog;

    struct rtnl_link_stats64 stats; // use dev_stat_add()

    struct in_device* ip_ptr;       // what IPv4 and IPv6 know about it

    struct device dev;              // /sys/class/net/NAME
    struct work_struct link_work;
    struct rcu_head rcu;
    void* priv;
};

#define to_net_dev(d) container_of(d, struct net_device, dev)

static inline void* netdev_priv(const struct net_device* dev) {
    return dev->priv;
}

#define dev_stat_add(dev, name, value) __atomic_add_fetch(&(dev)->stats.name, (value), __ATOMIC_RELAXED)
#define dev_stat_inc(dev, name) dev_stat_add(dev, name, 1)

// Changes of interfaces, addresses and routes, one at a time. It is a mutex, so it cannot be
// taken in a softirq.
void rtnl_lock(void);
void rtnl_unlock(void);

// Life of an interface. The name can have a %d for the first free number.
struct net_device* alloc_netdev(usize priv_size, cstr name, void (*setup)(struct net_device* dev));
struct net_device* alloc_etherdev(usize priv_size);
int register_netdev(struct net_device* dev);
void unregister_netdev(struct net_device* dev);
void free_netdev(struct net_device* dev);           // after unregistering, or without registering

static inline struct net_device* dev_hold(struct net_device* dev) {
    __atomic_add_fetch(&dev->refs, 1, __ATOMIC_RELAXED);
    return dev;
}

static inline void dev_put(struct net_device* dev) {
    if (dev)
        __atomic_sub_fetch(&dev->refs, 1, __ATOMIC_RELEASE);
}

extern struct list_head dev_base_head;

// Those of a namespace, or all if it is NULL
#define for_each_netdev(space, dev)                                                                 \
    list_for_each_entry(dev, &dev_base_head, dev_list)                                              \
        if ((space) && (dev)->net != (space)) {} else

#define for_each_netdev_rcu(space, dev)                                                             \
    list_for_each_entry_rcu(dev, &dev_base_head, dev_list)                                          \
        if ((space) && (dev)->net != (space)) {} else

int loopback_create(struct net* net);

// Without a reference: with rtnl_lock(), or until the caller sleeps
struct net_device* __dev_get_by_index(const struct net* net, int ifindex);
struct net_device* __dev_get_by_name(const struct net* net, cstr name);
// With one, for dev_put()
struct net_device* dev_get_by_index(const struct net* net, int ifindex);

// Settings, with rtnl_lock()
int dev_open(struct net_device* dev);
int dev_close(struct net_device* dev);
int dev_change_flags(struct net_device* dev, u32 flags);
int dev_set_mtu(struct net_device* dev, u32 mtu);
int dev_set_mac_address(struct net_device* dev, const u8* address);
int dev_change_name(struct net_device* dev, cstr name);
u32 dev_get_flags(const struct net_device* dev);    // as programs see them
void dev_get_stats(struct net_device* dev, struct rtnl_link_stats64* stats);
void dev_set_promiscuity(struct net_device* dev, int change);
void dev_set_allmulti(struct net_device* dev, int change);
int dev_mc_add(struct net_device* dev, const u8* address);      // these two also elsewhere
void dev_mc_del(struct net_device* dev, const u8* address);

static inline bool netif_running(const struct net_device* dev) {
    return __atomic_load_n(&dev->state, __ATOMIC_ACQUIRE) & __LINK_STATE_START;
}

static inline bool netif_carrier_ok(const struct net_device* dev) {
    return !(__atomic_load_n(&dev->state, __ATOMIC_ACQUIRE) & __LINK_STATE_NOCARRIER);
}

// For drivers, also in interrupts
void netif_carrier_on(struct net_device* dev);
void netif_carrier_off(struct net_device* dev);
void netif_stop_queue(struct net_device* dev);
void netif_wake_queue(struct net_device* dev);

static inline bool netif_queue_stopped(const struct net_device* dev) {
    return __atomic_load_n(&dev->state, __ATOMIC_ACQUIRE) & __LINK_STATE_XOFF;
}

static inline void netif_start_queue(struct net_device* dev) {
    __atomic_and_fetch(&dev->state, ~__LINK_STATE_XOFF, __ATOMIC_ACQ_REL);
}

// Receiving --------------------------------------------------------------------------

// Instead of one interrupt for each packet, a card gets a softirq that collects packets for
// as long as there are some, with its interrupt off. poll() returns how many it has
// handled. If that is less than `budget`, it has to call napi_complete_done() first, and
// then turn the interrupt on.
struct napi_struct {
    struct list_head poll_list;
    u32 state;
    int weight;
    int (*poll)(struct napi_struct* napi, int budget);
    struct net_device* dev;
};

#define NAPI_POLL_WEIGHT 64

void netif_napi_add(struct net_device* dev, struct napi_struct* napi, int (*poll)(struct napi_struct*, int));
void napi_enable(struct napi_struct* napi);
void napi_disable(struct napi_struct* napi);        // waits until it does not run
bool napi_schedule_prep(struct napi_struct* napi);  // whether the caller may schedule it
void __napi_schedule(struct napi_struct* napi);
bool napi_complete_done(struct napi_struct* napi, int work);    // false: it is scheduled again

static inline bool napi_schedule(struct napi_struct* napi) {
    if (!napi_schedule_prep(napi)) return false;

    __napi_schedule(napi);

    return true;
}

// Give a packet to the protocols: at once in a softirq, or later from anywhere
void netif_receive_skb(struct sk_buff* skb);
int netif_rx(struct sk_buff* skb);

// Who wants which packets. dev_add_pack() with ETH_P_ALL gets all of them, also those that
// leave. The function owns the packet.
struct packet_type {
    struct net* net;                // only of this namespace, or NULL
    be16_t type;
    struct net_device* dev;         // or NULL for all
    int (*func)(struct sk_buff* skb, struct net_device* dev, struct packet_type* pt);
    void* af_packet_priv;
    struct list_head list;
};

void dev_add_pack(struct packet_type* pt);
void dev_remove_pack(struct packet_type* pt);       // sleeps

// Sending ----------------------------------------------------------------------------

// Sends a complete packet, with a header for the card, over skb->dev. Always takes it.
int dev_queue_xmit(struct sk_buff* skb);

static inline int dev_hard_header(struct sk_buff* skb, struct net_device* dev, u16 type, const void* to,
                                  const void* from) {
    return dev->header_ops ? dev->header_ops->create(skb, dev, type, to, from) : 0;
}

// Ethernet
void ether_setup(struct net_device* dev);
be16_t eth_type_trans(struct sk_buff* skb, struct net_device* dev);
void eth_random_addr(u8* address);

static inline bool is_multicast_ether_addr(const u8* address) {
    return address[0] & 1;
}

static inline bool is_valid_ether_addr(const u8* address) {
    static const u8 zero[ETH_ALEN];

    return !is_multicast_ether_addr(address) && memcmp(address, zero, ETH_ALEN);
}

// Messages about interfaces ----------------------------------------------------------

enum netdev_event {
    NETDEV_REGISTER, NETDEV_UP, NETDEV_CHANGE, NETDEV_GOING_DOWN, NETDEV_DOWN, NETDEV_CHANGEMTU,
    NETDEV_CHANGEADDR, NETDEV_CHANGENAME, NETDEV_UNREGISTER,
};

struct notifier_block {
    void (*call)(struct net_device* dev, enum netdev_event event);  // with rtnl_lock()
    struct list_head node;
};

// The function hears about existing interfaces, too
void register_netdevice_notifier(struct notifier_block* nb);

// rtnetlink
void rtmsg_ifinfo(u16 type, struct net_device* dev, u32 change);

// ioctl() for interfaces. -ENOIOCTLCMD if it is none of these.
int dev_ioctl(struct net* net, u64 cmd, void* arg);

struct seq_file;
void dev_seq_show(struct seq_file* m);

#endif // _NETDEVICE_H

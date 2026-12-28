#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/dev/virtio.h>
#include <nucleus/mem/slab.h>
#include <nucleus/net/netdevice.h>
#include <nucleus/time/timer.h>
#include <nucleus/util/mutex.h>

// The network card of virtual machines [5.1]. It has a queue for each direction, and one for
// commands. In front of each packet there is a small header, which says what is still to be
// done with its checksum.

#define VIRTIO_NET_F_CSUM           0       // it finishes checksums
#define VIRTIO_NET_F_GUEST_CSUM     1       // and may leave them to us
#define VIRTIO_NET_F_MTU            3
#define VIRTIO_NET_F_MAC            5
#define VIRTIO_NET_F_STATUS         16
#define VIRTIO_NET_F_CTRL_VQ        17
#define VIRTIO_NET_F_CTRL_RX        18
#define VIRTIO_NET_F_CTRL_MAC_ADDR  23
#define VIRTIO_NET_F_SPEED_DUPLEX   63

#define VIRTIO_NET_S_LINK_UP 1

struct virtio_net_config {
    u8 mac[ETH_ALEN];
    u16 status, max_pairs, mtu;
    u32 speed;
    u8 duplex;
};

#define VIRTIO_NET_HDR_F_NEEDS_CSUM 1
#define VIRTIO_NET_HDR_F_DATA_VALID 2

struct virtio_net_hdr {
    u8 flags, gso_type;
    u16 hdr_len, gso_size, csum_start, csum_offset, num_buffers;
};

#define CTRL_RX          0
#define CTRL_RX_PROMISC  0
#define CTRL_RX_ALLMULTI 1
#define CTRL_MAC         1
#define CTRL_MAC_TABLE   0
#define CTRL_MAC_ADDR    1
#define CTRL_OK          0
#define CTRL_TIMEOUT     1000       // ms
#define MAC_ENTRIES      64

#define VLAN_HLEN 4
#define RX_ALIGN  2                 // so that the IP header starts at a multiple of 4
#define RX_MEMORY (4U << 20)        // for the buffers of large packets
#define TX_PIECES 2                 // of a packet

enum { VQ_RX, VQ_TX, VQ_CTRL, VQ_COUNT };

struct ctrl_command {
    u8 class, cmd;
    u8 ack;
    u8 data[4 + MAC_ENTRIES * ETH_ALEN + 4];
    u8 second[4 + MAC_ENTRIES * ETH_ALEN];
};

struct virtnet {
    struct virtio_device* vdev;
    struct net_device* dev;
    struct virtqueue* vqs[VQ_COUNT];
    struct napi_struct napi;
    u32 rx_size, rx_max;            // of a buffer, and how many
    u32 rx_count;
    struct soft_timer refill_timer; // when there was no memory
    struct work_struct config_work;
    mutex_t ctrl_lock;
    struct ctrl_command* ctrl;
};

// Receiving -----------------------------------------------------------------------------------

static void refill(struct virtnet* vi) {
    struct virtqueue* vq = vi->vqs[VQ_RX];

    while (vq->num_free && vi->rx_count < vi->rx_max) {
        struct sk_buff* skb = alloc_skb(RX_ALIGN + vi->rx_size);

        if (!skb) break;

        skb_reserve(skb, RX_ALIGN);

        struct virtio_buf buf = { skb->data, vi->rx_size };

        if (virtqueue_add(vq, &buf, 0, 1, skb)) {
            kfree_skb(skb);
            break;
        }

        vi->rx_count++;
    }

    virtqueue_kick(vq);

    // Without any buffer there will be no interrupt, and nobody would try again
    if (!vi->rx_count)
        mod_soft_timer(&vi->refill_timer, timer_ticks() + TIMER_HZ / 10);
}

static void refill_later(struct soft_timer* timer) {
    napi_schedule(&container_of(timer, struct virtnet, refill_timer)->napi);
}

static void receive(struct virtnet* vi, struct sk_buff* skb, u32 length) {
    struct net_device* dev = vi->dev;

    if (length < sizeof(struct virtio_net_hdr) + ETH_HLEN || length > vi->rx_size) {
        dev_stat_inc(dev, rx_errors);
        dev_stat_inc(dev, rx_length_errors);
        kfree_skb(skb);
        return;
    }

    skb_put(skb, length);

    const struct virtio_net_hdr* hdr = (const struct virtio_net_hdr*)skb->data;

    skb_pull(skb, sizeof(*hdr));

    if (hdr->flags & VIRTIO_NET_HDR_F_NEEDS_CSUM) {
        if ((u32)hdr->csum_start + hdr->csum_offset + 2 > skb->len) {
            dev_stat_inc(dev, rx_errors);
            dev_stat_inc(dev, rx_frame_errors);
            kfree_skb(skb);
            return;
        }

        skb->ip_summed = CHECKSUM_PARTIAL;
        skb->csum_start = skb_headroom(skb) + hdr->csum_start;
        skb->csum_offset = hdr->csum_offset;
    } else if (hdr->flags & VIRTIO_NET_HDR_F_DATA_VALID) {
        skb->ip_summed = CHECKSUM_UNNECESSARY;
    }

    skb->protocol = eth_type_trans(skb, dev);
    netif_receive_skb(skb);
}

static int virtnet_poll(struct napi_struct* napi, int budget) {
    struct virtnet* vi = container_of(napi, struct virtnet, napi);
    struct virtqueue* vq = vi->vqs[VQ_RX];
    struct sk_buff* skb;
    u32 length;
    int work = 0;

    while (work < budget && (skb = virtqueue_get_buf(vq, &length))) {
        vi->rx_count--;
        receive(vi, skb, length);
        work++;
    }

    refill(vi);

    if (work < budget && napi_complete_done(napi, work)) {
        // Something could have arrived in between
        if (!virtqueue_enable_cb(vq) && napi_schedule_prep(napi)) {
            virtqueue_disable_cb(vq);
            __napi_schedule(napi);
        }
    }

    return work;
}

static void rx_done(struct virtqueue* vq) {
    struct virtnet* vi = vq->vdev->priv;

    if (napi_schedule_prep(&vi->napi)) {
        virtqueue_disable_cb(vq);
        __napi_schedule(&vi->napi);
    }
}

// Sending --------------------------------------------------------------------------------------

static void free_sent(struct virtnet* vi) {
    struct sk_buff* skb;
    u32 length;

    while ((skb = virtqueue_get_buf(vi->vqs[VQ_TX], &length)))
        kfree_skb(skb);
}

static void tx_done(struct virtqueue* vq) {
    struct virtnet* vi = vq->vdev->priv;

    virtqueue_disable_cb(vq);
    netif_wake_queue(vi->dev);
}

static netdev_tx_t virtnet_xmit(struct sk_buff* skb, struct net_device* dev) {
    struct virtnet* vi = netdev_priv(dev);
    struct virtqueue* vq = vi->vqs[VQ_TX];
    struct virtio_net_hdr* hdr = (struct virtio_net_hdr*)skb->cb;

    free_sent(vi);
    // It can stay in the queue for long, and its socket must not wait for that
    skb_orphan(skb);
    skb_dst_drop(skb);
    memset(hdr, 0, sizeof(*hdr));

    if (skb->ip_summed == CHECKSUM_PARTIAL) {
        hdr->flags = VIRTIO_NET_HDR_F_NEEDS_CSUM;
        hdr->csum_start = skb->csum_start - skb_headroom(skb);
        hdr->csum_offset = skb->csum_offset;
    }

    struct virtio_buf bufs[TX_PIECES] = { { hdr, sizeof(*hdr) }, { skb->data, skb->len } };

    if (virtqueue_add(vq, bufs, TX_PIECES, 0, skb)) {
        dev_stat_inc(dev, tx_dropped);
        dev_stat_inc(dev, tx_fifo_errors);
        kfree_skb(skb);
        return NETDEV_TX_OK;
    }

    // Interrupts are only needed when there is no more room
    if (vq->num_free < TX_PIECES) {
        netif_stop_queue(dev);

        if (!virtqueue_enable_cb(vq)) {
            free_sent(vi);

            if (vq->num_free >= TX_PIECES) {
                netif_start_queue(dev);
                virtqueue_disable_cb(vq);
            }
        }
    }

    virtqueue_kick(vq);

    return NETDEV_TX_OK;
}

static void virtnet_tx_timeout(struct net_device* dev) {
    struct virtnet* vi = netdev_priv(dev);

    pr_warn("%s: the host does not take any packets\n", dev->name);
    vring_interrupt(vi->vqs[VQ_TX]);
}

// Commands ------------------------------------------------------------------------------------------

// The data is in vi->ctrl already. With ctrl_lock.
static int command(struct virtnet* vi, u8 class, u8 cmd, u32 size, u32 second) {
    struct virtqueue* vq = vi->vqs[VQ_CTRL];
    struct ctrl_command* c = vi->ctrl;
    struct virtio_buf bufs[4] = { { &c->class, 2 }, { c->data, size } };
    u32 out = 2;
    u32 length;

    if (second)
        bufs[out++] = (struct virtio_buf) { c->second, second };

    bufs[out] = (struct virtio_buf) { &c->ack, 1 };
    c->class = class;
    c->cmd = cmd;
    c->ack = 0xFF;

    int error = virtqueue_add(vq, bufs, out, 1, c);

    if (error) return error;

    virtqueue_kick(vq);

    for (u32 waited = 0; !virtqueue_get_buf(vq, &length); waited++) {
        if (waited == CTRL_TIMEOUT || vi->vdev->broken) {
            // It still has the memory, so there can be no more commands
            pr_err("%s: no answer to a command\n", vi->dev->name);
            vi->ctrl = NULL;
            return -ETIMEDOUT;
        }

        timer_sleep_ms(1);
    }

    return __atomic_load_n(&c->ack, __ATOMIC_ACQUIRE) == CTRL_OK ? 0 : -EIO;
}

static bool can_command(const struct virtnet* vi, u32 feature) {
    return vi->ctrl && virtio_has_feature(vi->vdev, feature);
}

static void virtnet_set_rx_mode(struct net_device* dev) {
    struct virtnet* vi = netdev_priv(dev);
    struct netdev_hw_addr* entry;
    u32 count = 0;
    int error = 0;

    mutex_lock(&vi->ctrl_lock);

    if (!can_command(vi, VIRTIO_NET_F_CTRL_RX)) goto out;

    vi->ctrl->data[0] = !!(dev->flags & IFF_PROMISC);
    error = command(vi, CTRL_RX, CTRL_RX_PROMISC, 1, 0);

    if (!vi->ctrl) goto out;

    spin_lock_bh(&dev->addr_lock);

    list_for_each_entry(entry, &dev->mc_list, node) {
        if (count < MAC_ENTRIES)
            memcpy(vi->ctrl->second + 4 + count * ETH_ALEN, entry->addr, ETH_ALEN);

        count++;
    }

    spin_unlock_bh(&dev->addr_lock);

    bool all = (dev->flags & IFF_ALLMULTI) || count > MAC_ENTRIES;

    vi->ctrl->data[0] = all;
    error |= command(vi, CTRL_RX, CTRL_RX_ALLMULTI, 1, 0);

    if (!vi->ctrl || all) goto out;

    // A list of other addresses of this machine, which is empty, and one of groups
    memset(vi->ctrl->data, 0, 4);
    memcpy(vi->ctrl->second, &count, sizeof(count));
    error |= command(vi, CTRL_MAC, CTRL_MAC_TABLE, 4, 4 + count * ETH_ALEN);

out:
    mutex_unlock(&vi->ctrl_lock);

    if (error)
        pr_warn("%s: the host does not change what it sends to us\n", dev->name);
}

static int virtnet_set_mac(struct net_device* dev, const u8* address) {
    struct virtnet* vi = netdev_priv(dev);
    int error = -EOPNOTSUPP;

    mutex_lock(&vi->ctrl_lock);

    if (can_command(vi, VIRTIO_NET_F_CTRL_MAC_ADDR)) {
        memcpy(vi->ctrl->data, address, ETH_ALEN);
        error = command(vi, CTRL_MAC, CTRL_MAC_ADDR, ETH_ALEN, 0);
    }

    mutex_unlock(&vi->ctrl_lock);

    return error;
}

// Up and down --------------------------------------------------------------------------------------------

static int virtnet_open(struct net_device* dev) {
    struct virtnet* vi = netdev_priv(dev);
    struct sk_buff* skb;
    u32 length;

    // What came while it was down is too old
    while ((skb = virtqueue_get_buf(vi->vqs[VQ_RX], &length))) {
        vi->rx_count--;
        kfree_skb(skb);
    }

    refill(vi);
    napi_enable(&vi->napi);
    // Does the first look, and switches the interrupt on
    napi_schedule(&vi->napi);
    netif_start_queue(dev);

    return 0;
}

static int virtnet_stop(struct net_device* dev) {
    struct virtnet* vi = netdev_priv(dev);

    del_soft_timer(&vi->refill_timer);
    napi_disable(&vi->napi);
    virtqueue_disable_cb(vi->vqs[VQ_RX]);

    return 0;
}

static void check_link(struct virtnet* vi) {
    u16 status = VIRTIO_NET_S_LINK_UP;

    if (virtio_has_feature(vi->vdev, VIRTIO_NET_F_STATUS))
        virtio_cread(vi->vdev, struct virtio_net_config, status, &status);

    if (status & VIRTIO_NET_S_LINK_UP)
        netif_carrier_on(vi->dev);
    else
        netif_carrier_off(vi->dev);
}

static void config_worker(struct work_struct* work) {
    check_link(container_of(work, struct virtnet, config_work));
}

static void virtnet_config_changed(struct virtio_device* vdev) {
    struct virtnet* vi = vdev->priv;

    if (vi)
        schedule_work(&vi->config_work);
}

static void virtnet_drvinfo(struct net_device* dev, struct ethtool_drvinfo* info) {
    struct virtnet* vi = netdev_priv(dev);

    strncpy(info->driver, "virtio_net", sizeof(info->driver) - 1);
    strncpy(info->version, "1.0.0", sizeof(info->version) - 1);
    strncpy(info->bus_info, vi->vdev->dev.parent->name, sizeof(info->bus_info) - 1);
}

static int virtnet_link_speed(struct net_device* dev, u8* duplex) {
    struct virtnet* vi = netdev_priv(dev);
    u32 speed = ~0U;

    *duplex = 0xFF;

    if (virtio_has_feature(vi->vdev, VIRTIO_NET_F_SPEED_DUPLEX)) {
        virtio_cread(vi->vdev, struct virtio_net_config, speed, &speed);
        virtio_cread(vi->vdev, struct virtio_net_config, duplex, duplex);
    }

    return speed;
}

static const struct net_device_ops virtnet_ops = {
    .ndo_open = virtnet_open,
    .ndo_stop = virtnet_stop,
    .ndo_start_xmit = virtnet_xmit,
    .ndo_set_rx_mode = virtnet_set_rx_mode,
    .ndo_set_mac_address = virtnet_set_mac,
    .ndo_tx_timeout = virtnet_tx_timeout,
};

static const struct ethtool_ops virtnet_ethtool_ops = {
    .get_drvinfo = virtnet_drvinfo, .get_link_speed = virtnet_link_speed,
};

static void set_sizes(struct virtnet* vi) {
    struct net_device* dev = vi->dev;
    u16 mtu = ETH_DATA_LEN;

    // The host sends nothing that is larger
    if (virtio_has_feature(vi->vdev, VIRTIO_NET_F_MTU))
        virtio_cread(vi->vdev, struct virtio_net_config, mtu, &mtu);

    dev->mtu = dev->max_mtu = mtu < ETH_MIN_MTU ? ETH_MIN_MTU : mtu;

    u32 largest = mtu > ETH_DATA_LEN ? mtu : ETH_DATA_LEN;

    vi->rx_size = sizeof(struct virtio_net_hdr) + ETH_HLEN + VLAN_HLEN + largest;
    vi->rx_max = RX_MEMORY / vi->rx_size;
}

static int virtnet_probe(struct virtio_device* vdev) {
    static const struct virtqueue_info info[VQ_COUNT] = { { "input.0", rx_done }, { "output.0", tx_done }, { "control", NULL } };
    bool has_ctrl = virtio_has_feature(vdev, VIRTIO_NET_F_CTRL_VQ);
    struct net_device* dev = alloc_etherdev(sizeof(struct virtnet));

    if (!dev) return -ENOMEM;

    struct virtnet* vi = netdev_priv(dev);

    vi->vdev = vdev;
    vi->dev = dev;
    dev->netdev_ops = &virtnet_ops;
    dev->ethtool_ops = &virtnet_ethtool_ops;
    dev->watchdog_timeo = 5 * TIMER_HZ;
    dev->dev.parent = &vdev->dev;
    mutex_init(&vi->ctrl_lock);
    init_work(&vi->config_work, config_worker);
    soft_timer_setup(&vi->refill_timer, refill_later);
    netif_napi_add(dev, &vi->napi, virtnet_poll);
    set_sizes(vi);

    if (virtio_has_feature(vdev, VIRTIO_NET_F_CSUM))
        dev->features |= NETIF_F_HW_CSUM;
    if (virtio_has_feature(vdev, VIRTIO_NET_F_GUEST_CSUM))
        dev->features |= NETIF_F_RXCSUM;

    if (virtio_has_feature(vdev, VIRTIO_NET_F_MAC))
        virtio_cread(vdev, struct virtio_net_config, mac, dev->dev_addr);
    if (!is_valid_ether_addr(dev->dev_addr))
        eth_random_addr(dev->dev_addr);

    if (has_ctrl)
        vi->ctrl = kzalloc(sizeof(*vi->ctrl));

    int error = vdev->config->find_vqs(vdev, has_ctrl ? VQ_COUNT : VQ_CTRL, vi->vqs, info);

    if (error) goto free;

    vdev->priv = vi;
    virtqueue_disable_cb(vi->vqs[VQ_RX]);
    virtqueue_disable_cb(vi->vqs[VQ_TX]);
    // It is not known before the device was asked
    netif_carrier_off(dev);
    virtio_device_ready(vdev);
    check_link(vi);
    error = register_netdev(dev);

    if (error) goto remove;

    pr_info("%s: virtio network card, %02x:%02x:%02x:%02x:%02x:%02x\n", dev->name, dev->dev_addr[0], dev->dev_addr[1],
            dev->dev_addr[2], dev->dev_addr[3], dev->dev_addr[4], dev->dev_addr[5]);

    return 0;

remove:
    vdev->config->reset(vdev);
    vdev->config->del_vqs(vdev);
free:
    vdev->priv = NULL;
    kfree(vi->ctrl);
    free_netdev(dev);

    return error;
}

static void virtnet_remove(struct virtio_device* vdev) {
    struct virtnet* vi = vdev->priv;
    struct sk_buff* skb;

    unregister_netdev(vi->dev);
    vdev->config->reset(vdev);
    cancel_work_sync(&vi->config_work);

    for (int i = VQ_RX; i <= VQ_TX; i++) {
        while ((skb = virtqueue_detach_unused_buf(vi->vqs[i])))
            kfree_skb(skb);
    }

    vdev->config->del_vqs(vdev);
    vdev->priv = NULL;
    kfree(vi->ctrl);
    free_netdev(vi->dev);
}

static const struct virtio_device_id virtnet_ids[] = { { VIRTIO_ID_NET, VIRTIO_ID_ANY }, { 0 } };
static const u32 virtnet_features[] = {
    VIRTIO_NET_F_CSUM, VIRTIO_NET_F_GUEST_CSUM, VIRTIO_NET_F_MTU, VIRTIO_NET_F_MAC, VIRTIO_NET_F_STATUS,
    VIRTIO_NET_F_CTRL_VQ, VIRTIO_NET_F_CTRL_RX, VIRTIO_NET_F_CTRL_MAC_ADDR, VIRTIO_NET_F_SPEED_DUPLEX,
};

static struct virtio_driver virtnet_driver = {
    .driver = { .name = "virtio_net" }, .id_table = virtnet_ids, .feature_table = virtnet_features,
    .feature_count = sizeof(virtnet_features) / sizeof(virtnet_features[0]), .probe = virtnet_probe,
    .remove = virtnet_remove, .config_changed = virtnet_config_changed,
};

static int virtnet_init(void) {
    return register_virtio_driver(&virtnet_driver);
}

device_initcall(virtnet_init);

#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/net/net_namespace.h>
#include <nucleus/net/netdevice.h>

// The interface "lo": what is sent arrives at once

static netdev_tx_t loopback_xmit(struct sk_buff* skb, struct net_device* dev) {
    // The sender gets its memory back, as if the packet had left
    skb_orphan(skb);
    skb_dst_drop(skb);
    skb->tstamp = 0;
    skb->pkt_type = PACKET_HOST;
    skb->protocol = eth_type_trans(skb, dev);
    netif_rx(skb);

    return NETDEV_TX_OK;
}

static const struct net_device_ops loopback_ops = { .ndo_start_xmit = loopback_xmit };

static void loopback_setup(struct net_device* dev) {
    ether_setup(dev);
    dev->type = ARPHRD_LOOPBACK;
    dev->flags = IFF_LOOPBACK;
    dev->mtu = 65536;
    dev->min_mtu = 0;
    dev->max_mtu = 0x7FFFFFFF;
    dev->tx_queue_len = 0;
    dev->features = NETIF_F_HW_CSUM | NETIF_F_LOOPBACK;
    dev->netdev_ops = &loopback_ops;
    memset(dev->broadcast, 0, sizeof(dev->broadcast));
}

int loopback_create(struct net* net) {
    struct net_device* dev = alloc_netdev(0, "lo", loopback_setup);

    if (!dev) return -ENOMEM;

    dev->net = net;

    int error = register_netdev(dev);

    if (error)
        free_netdev(dev);
    else
        net->loopback_dev = dev;

    return error;
}

static int loopback_init(void) {
    return loopback_create(&init_net);
}

// The first one, so that it has the number 1
fs_initcall(loopback_init);

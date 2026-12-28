#include <nucleus/errno.h>
#include <nucleus/random.h>
#include <nucleus/net/netdevice.h>

static int eth_header(struct sk_buff* skb, struct net_device* dev, u16 type, const void* to, const void* from) {
    struct ethhdr* eth = skb_push(skb, ETH_HLEN);

    memcpy(eth->h_dest, to ? to : dev->dev_addr, ETH_ALEN);
    memcpy(eth->h_source, from ? from : dev->dev_addr, ETH_ALEN);
    eth->h_proto = htons(type);

    return ETH_HLEN;
}

static int eth_header_parse(const struct sk_buff* skb, u8* address) {
    memcpy(address, ((struct ethhdr*)skb_mac_header(skb))->h_source, ETH_ALEN);

    return ETH_ALEN;
}

static const struct header_ops eth_header_ops = { .create = eth_header, .parse = eth_header_parse };

// Takes the header away from a frame that arrived, and returns the protocol
be16_t eth_type_trans(struct sk_buff* skb, struct net_device* dev) {
    struct ethhdr* eth = (struct ethhdr*)skb->data;

    skb->dev = dev;
    skb_reset_mac_header(skb);

    if (!skb_pull(skb, ETH_HLEN)) return 0;

    if (is_multicast_ether_addr(eth->h_dest))
        skb->pkt_type = memcmp(eth->h_dest, dev->broadcast, ETH_ALEN) ? PACKET_MULTICAST : PACKET_BROADCAST;
    else if (memcmp(eth->h_dest, dev->dev_addr, ETH_ALEN))
        skb->pkt_type = PACKET_OTHERHOST;

    // Smaller numbers are the length of an old kind of frame, which nobody here wants
    return ntohs(eth->h_proto) >= 0x600 ? eth->h_proto : htons(0x0004);
}

void eth_random_addr(u8* address) {
    get_random_bytes(address, ETH_ALEN);
    address[0] = (address[0] & 0xFE) | 0x02;    // for one machine, and made up
}

void ether_setup(struct net_device* dev) {
    dev->header_ops = &eth_header_ops;
    dev->type = ARPHRD_ETHER;
    dev->hard_header_len = ETH_HLEN;
    dev->addr_len = ETH_ALEN;
    dev->mtu = ETH_DATA_LEN;
    dev->min_mtu = ETH_MIN_MTU;
    dev->max_mtu = ETH_DATA_LEN;
    dev->tx_queue_len = 1000;
    dev->flags = IFF_BROADCAST | IFF_MULTICAST;
    memset(dev->broadcast, 0xFF, ETH_ALEN);
}

struct net_device* alloc_etherdev(usize priv_size) {
    return alloc_netdev(priv_size, "eth%d", ether_setup);
}

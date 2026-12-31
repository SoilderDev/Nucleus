#include <nucleus/init.h>
#include <nucleus/net/ip.h>

// Address resolution for IPv4 over Ethernet [RFC 826]

#define ARPOP_REQUEST 1
#define ARPOP_REPLY   2

struct arphdr {
    be16_t hrd, pro;
    u8 hln, pln;
    be16_t op;
    u8 sha[ETH_ALEN];
    be32_t sip;
    u8 tha[ETH_ALEN];
    be32_t tip;
} __attribute__((packed));

static void arp_send(struct net_device* dev, u16 op, be32_t tip, be32_t sip, const u8* dest, const u8* tha) {
    if (dev->flags & IFF_NOARP) return;

    struct sk_buff* skb = alloc_skb(MAX_HEADER + sizeof(struct arphdr));

    if (!skb) return;

    skb_reserve(skb, MAX_HEADER);
    skb_reset_network_header(skb);

    struct arphdr* arp = skb_put_zero(skb, sizeof(*arp));

    arp->hrd = htons(ARPHRD_ETHER);
    arp->pro = htons(ETH_P_IP);
    arp->hln = ETH_ALEN;
    arp->pln = 4;
    arp->op = htons(op);
    memcpy(arp->sha, dev->dev_addr, ETH_ALEN);
    arp->sip = sip;
    arp->tip = tip;

    if (tha)
        memcpy(arp->tha, tha, ETH_ALEN);

    skb->dev = dev;
    skb->protocol = htons(ETH_P_ARP);
    dev_hard_header(skb, dev, ETH_P_ARP, dest ? dest : dev->broadcast, NULL);
    dev_queue_xmit(skb);
}

void arp_solicit(struct neighbour* n, const u8* ha) {
    be32_t target = in6_to_v4(&n->key);

    arp_send(n->dev, ARPOP_REQUEST, target, inet_select_addr(n->dev, target, RT_SCOPE_LINK), ha, NULL);
}

void arp_send_gratuitous(struct net_device* dev, be32_t address) {
    arp_send(dev, ARPOP_REQUEST, address, address, NULL, NULL);
}

static int arp_rcv(struct sk_buff* skb, struct net_device* dev, struct packet_type* pt) {
    struct arphdr arp;

    (void)pt;

    if (skb->len < sizeof(arp) || skb->pkt_type == PACKET_OTHERHOST || skb->pkt_type == PACKET_LOOPBACK ||
        (dev->flags & (IFF_NOARP | IFF_LOOPBACK))) goto out;

    memcpy(&arp, skb->data, sizeof(arp));

    if (arp.hrd != htons(ARPHRD_ETHER) || arp.pro != htons(ETH_P_IP) || arp.hln != ETH_ALEN || arp.pln != 4) goto out;
    if (arp.op != htons(ARPOP_REQUEST) && arp.op != htons(ARPOP_REPLY)) goto out;
    if (ipv4_is_multicast(arp.tip) || ipv4_is_loopback(arp.tip)) goto out;

    struct in6_addr sender = v4_to_in6(arp.sip), target = v4_to_in6(arp.tip);
    bool ours = arp.tip && inet_addr_type(dev->net, &target, NULL) == RTN_LOCAL;
    bool request = arp.op == htons(ARPOP_REQUEST);

    // Somebody asks whether an address is free
    if (!arp.sip) {
        if (request && ours)
            arp_send(dev, ARPOP_REPLY, 0, arp.tip, arp.sha, arp.sha);
        goto out;
    }

    // Our own request, that came back
    if (inet_addr_type(dev->net, &sender, dev) == RTN_LOCAL) goto out;

    // Who asks for us will soon hear from us, so remember it
    struct neighbour* n = neigh_lookup(&sender, dev, request && ours);

    if (request && ours)
        arp_send(dev, ARPOP_REPLY, arp.sip, arp.tip, arp.sha, arp.sha);

    if (n) {
        bool answer = !request && skb->pkt_type == PACKET_HOST;

        neigh_update(n, arp.sha, answer ? NUD_REACHABLE : NUD_STALE, NEIGH_UPDATE_F_OVERRIDE);
        neigh_release(n);
    }

out:
    kfree_skb(skb);

    return 0;
}

static struct packet_type arp_packet_type = { .type = htons(ETH_P_ARP), .func = arp_rcv };

static int arp_init(void) {
    dev_add_pack(&arp_packet_type);

    return 0;
}

fs_initcall(arp_init);

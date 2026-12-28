# Networking

Network interfaces, IPv4 and IPv6, and the drivers of network cards. How programs open sockets is on the page about [sockets](sockets.md).

| Path | Contents |
|---|---|
| `kernel/net/core/` | Interfaces, packets, NAPI, sending queues, `rtnetlink`, `/sys/class/net`, filters, the part of a socket that all protocols share |
| `kernel/net/inet/` | IPv4 and IPv6 with ICMP, UDP, TCP, raw and ping sockets |
| `kernel/net/packet/` | Packet sockets (`AF_PACKET`) |
| `drivers/net/` | `lo`, and the network card of virtual machines |
| `drivers/virtio/` | Virtio devices on the PCI bus |

The options `INET`, `IPV6`, `PACKET`, `VIRTIO_PCI` and `VIRTIO_NET` in `make menuconfig` leave parts out.

## Trying it

`make test` starts QEMU with a network card, and sets it up. By hand:

```sh
ip link set lo up
udhcpc -i eth0                      # an IPv4 address; for IPv6, `ip link set eth0 up` is enough
ip addr; ip route; ip -6 route
wget -O - http://example.org
```

QEMU needs `-nic user,model=virtio-net-pci`. In its user network the host is `10.0.2.2`. For connections to the guest, add for example `hostfwd=tcp::8080-:80`.

## The way of a packet

A packet is a `struct sk_buff` (`<nucleus/net/skbuff.h>`). Its data has free room in front, so that each layer can add its header without copying.

**Arriving:** the interrupt of the card only calls `napi_schedule`. The poll function of the driver then runs in a [softirq](interrupts.md#softirqs), with the interrupt of the card off, for as long as there are packets. It passes each one to `netif_receive_skb`, which gives it to packet sockets and to the protocol for its type: ARP, IPv4 or IPv6. `route_input` decides whether it is for this machine, and the protocol finds the socket and puts the packet into its queue.

**Leaving:** a protocol builds its segment and calls `ip_xmit` with a route from `route_output`. The packet gets an IP header, and is cut into fragments if it has to be. The neighbour cache finds the hardware address, with ARP or neighbour discovery, and keeps the packet until it is there. `dev_queue_xmit` puts it into one of three queues by priority, and calls the driver.

**IPv4 and IPv6** share routes, neighbours, sockets and TCP and UDP. Addresses are always a `struct in6_addr`, in which IPv4 addresses look like `::ffff:10.0.2.15`. Only what is on the wire differs: `ip.c` and `ip6.c`, `arp.c` and `ndisc.c`, `icmp.c` and `icmpv6.c`, `igmp.c`.

## Addresses and routes

Programs change them with `NETLINK_ROUTE` messages (`ip`) or the old `ioctl` calls (`ifconfig`, `route`). The files in `/proc/net` and `/sys/class/net` show them.

- `lo` gets `127.0.0.1` and `::1` when it is switched on. Without it, a machine cannot talk to itself, and programs do not hear about unreachable addresses.
- An interface with IPv6 gets a link-local address as soon as it is up, asks for routers, and makes addresses from what they announce. Each address is tested first and is `tentative` for a second. Nobody has to configure anything.
- Routes are in three tables: `local`, `main` and `default`. The longest prefix wins, then the lowest metric.

Settings in `/proc/sys/net` have the names from Linux, such as `net/ipv4/ip_forward`. Those for IPv6 are in `ipv6/conf/all` and `ipv6/conf/default`.

## TCP

| File | Contents |
|---|---|
| `tcp.c` | System calls, listening sockets, the life of a connection |
| `tcp_input.c` | Segments that arrive, loss detection |
| `tcp_output.c` | Segments that leave, windows, sending again |
| `tcp_timer.c` | Timeouts, keepalive, `TIME_WAIT` |
| `tcp_cong.c` | How fast to send: CUBIC |

It has window scaling, timestamps, selective acknowledgements and path MTU discovery. A segment counts as lost when one that was sent later has arrived, and a quarter of the round trip has passed since. If the last ones of a row are missing, one is sent again after two round trips, long before the timeout. Both are from RFC 8985.

## Writing a driver for a network card

`<nucleus/net/netdevice.h>`

```c
static netdev_tx_t nic_xmit(struct sk_buff* skb, struct net_device* dev) {
    /* give skb->data and skb->len to the card; free the packet with kfree_skb() when it is sent */
    /* no more room: netif_stop_queue(dev), and netif_wake_queue(dev) in the interrupt */
    return NETDEV_TX_OK;
}

static int nic_poll(struct napi_struct* napi, int budget) {
    int work = 0;

    while (work < budget && (skb = next_packet(nic))) {
        skb->protocol = eth_type_trans(skb, nic->dev);
        netif_receive_skb(skb);
        work++;
    }

    if (work < budget && napi_complete_done(napi, work))
        turn_interrupt_on(nic);

    return work;
}

static const struct net_device_ops nic_ops = { .ndo_open = nic_open, .ndo_stop = nic_stop, .ndo_start_xmit = nic_xmit };

/* in probe() */
struct net_device* dev = alloc_etherdev(sizeof(struct nic));

dev->netdev_ops = &nic_ops;
dev->dev.parent = &pdev->dev;
memcpy(dev->dev_addr, address, ETH_ALEN);
netif_napi_add(dev, &nic->napi, nic_poll);
error = register_netdev(dev);           /* it is now eth0, eth1, ... */
```

- `ndo_open` runs when the interface is switched on: start the card and call `napi_enable`. `ndo_stop` does the opposite.
- `ndo_start_xmit` always takes the packet, and is never called twice at the same time for one card.
- Packets to send need a checksum if `skb->ip_summed` is `CHECKSUM_PARTIAL`. Only a driver that sets `NETIF_F_HW_CSUM` sees that; for others it is finished before.
- Tell with `netif_carrier_on` and `netif_carrier_off` whether a cable is connected.
- Count errors with `dev_stat_inc(dev, rx_errors)` and so on. If the card counts itself, use `ndo_get_stats64`.
- In `remove` and `shutdown`, make sure that the card has stopped writing to memory before you return.

`drivers/net/virtio_net.c` is a complete example.

## Virtio

`<nucleus/dev/virtio.h>`

Virtio devices exist only in virtual machines. `virtio_pci.c` finds them and puts them on a bus of their own, where drivers register with `register_virtio_driver`. A driver lists the features it knows, gets its queues with `find_vqs`, and exchanges buffers through them with `virtqueue_add`, `virtqueue_kick` and `virtqueue_get_buf`. Other devices, such as disks, need only a driver.

## Testing

| Command | Tests |
|---|---|
| `tests/run.sh` | Among others `net.c`: everything that works over `lo`, compared with Linux |
| `tests/nic.sh` | The network card. On the other end of the cable is the network stack of your Linux, in a namespace of its own, so it needs no privileges and changes nothing |

```sh
tests/nic.sh -enable-kvm -cpu host
NETEM="loss 5%" tests/nic.sh -enable-kvm -cpu host          # a bad cable, see tc-netem(8)
MTU=1280 tests/nic.sh -enable-kvm -cpu host
DEVICE=virtio-net-pci,netdev=net,vectors=0 tests/nic.sh -enable-kvm -cpu host     # without MSI-X
```

It needs `unshare`, `ip` and `tc`, and access to `/dev/net/tun`. Run it with a bad cable for every change to TCP.

## Limitations

- The only network card is `virtio-net`, so real computers have no network yet. It uses one queue in each direction, needs virtio 1.0, and has no segmentation offload.
- There are no packet filters (`iptables`, `nft`), bridges, VLANs, tunnels, network namespaces, routing rules or routes with several gateways.
- Routes are found in a list, which is slow with thousands of them.
- TCP has no urgent data, SYN cookies, Fast Open or congestion control other than CUBIC.
- IPv6 has no temporary addresses, and does not tell programs about DNS servers that a router announces. Extension headers other than fragments are skipped.
- Redirects from routers are ignored, and so are IPv4 options.
- Multicast groups cannot be limited to certain senders.
- `sock_diag` is missing. `ss` reads `/proc/net` instead.
- `/proc/sys/net/ipv6/conf` has no directories for single interfaces, and the counters in `/proc/net/snmp` include IPv6.

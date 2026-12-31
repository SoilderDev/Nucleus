# Networking

Network interfaces, IPv4 and IPv6, and the drivers of network cards. How programs open sockets is on the page about [sockets](sockets.md).

| Path | Contents |
|---|---|
| `kernel/net/core/` | Interfaces, packets, NAPI, sending queues, `rtnetlink`, `/sys/class/net`, filters, the part of a socket that all protocols share |
| `kernel/net/inet/` | IPv4 and IPv6 with ICMP, UDP, TCP, raw and ping sockets |
| `kernel/net/packet/` | Packet sockets (`AF_PACKET`) |
| `drivers/net/` | `lo` and network cards |
| `drivers/virtio/` | Virtio devices on the PCI bus |

The options `INET`, `IPV6`, `PACKET`, `VIRTIO_PCI`, `VIRTIO_NET`, `R8169`, `E1000` and `IGB` in `make menuconfig` leave parts out.

## Network cards

| Driver | Cards | Speed in Mbit/s |
|---|---|---|
| `r8169` | Realtek RTL8125A and RTL8125B | 2500 |
| | Realtek RTL8111, RTL8168, RTL8411, RTL8169 and RTL8110 | 1000 |
| | Realtek RTL810x, RTL840x and RTL8139C+ | 100 |
| `e1000` | Intel 82540, 82541, 82545, 82546, 82547, 82571, 82572, 82573, 82574, 82583 | 1000 |
| | Intel chipsets: 82567, 82577, 82578, 82579, I217, I218, I219 | 1000 |
| `igb` | Intel 82575, 82576, 82580, I350, I210, I211 | 1000 |
| | Intel I220, I221, I225, I226 | 2500 |
| `virtio_net` | Virtual machines | |

The log says which card was found, and when a cable is connected:

```
eth0: RTL8125B, 52:54:00:12:34:56
eth0: link is up, 2500 Mbit/s, full duplex
```

They were tested in QEMU: `e1000` as 82540, 82545 and 82574, `igb` as 82576, `r8169` as RTL8139C+. The RTL8125 and RTL8168 were tested with [a model](#testing) that is part of this project. The other chips differ in how they are started, and that has not been tried.

## Trying it

`make test` starts QEMU with a network card, and sets it up. By hand:

```sh
ip link set lo up
udhcpc -i eth0                      # an IPv4 address; for IPv6, `ip link set eth0 up` is enough
ip addr; ip route; ip -6 route
wget -O - http://example.org
```

QEMU needs `-nic user,model=virtio-net-pci`, or another model such as `e1000`, `e1000e`, `igb` or `rtl8139`. In its user network the host is `10.0.2.2`. For connections to the guest, add for example `hostfwd=tcp::8080-:80`.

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

### Cards with rings

Nearly all real cards read a ring of descriptors from memory, and most of a driver for them is always the same. `drivers/net/nic.c` does this part: it allocates rings and buffers, handles the interrupt, starts the card again when it hangs or the MTU changes, and stops it. The driver fills in a `struct nic_ops`:

| Function | Task |
|---|---|
| `start`, `stop` | Resets the card, and tells it about the rings. Afterwards nothing writes to memory |
| `interrupt`, `interrupt_on` | Finds out whether the card has caused the interrupt and turns it off, turns it on again |
| `poll` | Looks at the rings: `nic_receive` for packets that arrived, `nic_tx_done` for those that were sent |
| `xmit` | Writes one descriptor, for the memory from `nic_tx_map` |
| `check_link` | Reports the cable with `nic_set_link` |
| `set_rx_mode`, `set_mac` | Which packets the card accepts |

In `probe`, call `nic_alloc`, find the address of the card and call `nic_register`. `nic_remove` and `nic_shutdown` go into the `struct pci_driver`. Select `NIC_RINGS` in the Kconfig file. `igb.c` is a short example.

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
DEVICE=e1000e,netdev=net tests/nic.sh -enable-kvm -cpu host   # or e1000, igb, rtl8139
MTU=9000 DEVICE=igb,netdev=net tests/nic.sh -enable-kvm -cpu host
MODEL=8125b tests/nic.sh -enable-kvm -cpu host                # or 8125a, 8168h, 8168e
```

QEMU has no Realtek card newer than the RTL8139. `tests/rtl8168.c` is a model of four of them, which QEMU (10.1 or later) uses through `vfio-user-pci`. It starts in the state that firmware can leave behind, and the test fails if the driver uses it in a wrong way. The driver of Linux passes the same test. But the model only knows what is known about these cards, so a real one can still behave differently. `TRACE=1` writes each access into `build/nic/model.log`.

It needs `unshare`, `ip` and `tc`, and access to `/dev/net/tun`. Run it with a bad cable for every change to TCP.

## Limitations

- Cards use one queue in each direction, and there is no segmentation offload. `virtio-net` needs virtio 1.0.
- `r8169` does not know the RTL8125D, RTL8126 and RTL8127, and does not load the corrections that Realtek has for the programs inside its chips. The RTL8139 without a C+, and cards with a plug for glass fibre, do not work.
- There is no WiFi. It needs firmware from the manufacturer, the protocols of 802.11 and WPA encryption, and none of this exists yet.
- [Network namespaces](namespaces.md#network) have only `lo`: interfaces cannot move between them.
- Cards are switched off with the computer: there is no wake on LAN.
- There are no packet filters (`iptables`, `nft`), bridges, VLANs, tunnels, routing rules or routes with several gateways.
- Routes are found in a list, which is slow with thousands of them.
- TCP has no urgent data, SYN cookies, Fast Open or congestion control other than CUBIC.
- IPv6 has no temporary addresses, and does not tell programs about DNS servers that a router announces. Extension headers other than fragments are skipped.
- Redirects from routers are ignored, and so are IPv4 options.
- Multicast groups cannot be limited to certain senders.
- `NETLINK_SOCK_DIAG` only has lists of TCP, UDP and UNIX sockets. For others, `ss` reads `/proc/net`.
- `/proc/sys/net/ipv6/conf` has no directories for single interfaces, and the counters in `/proc/net/snmp` include IPv6.

#include "nic.h"
#include <nucleus/errno.h>
#include <nucleus/stdio.h>
#include <nucleus/arch/io.h>
#include <nucleus/irq/irq.h>
#include <nucleus/mem/dma.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/time/timer.h>

#define RX_ALIGN 2                  // so that the IP header starts at a multiple of 4
#define SMALL_BUFFER 2048

#define PCI_CAP_ID_EXP   0x10
#define PCI_EXP_LNKCTL   0x10
#define LNKCTL_ASPM      0x103      // both sleep states, and stopping the clock

// Registers -------------------------------------------------------------------------------

u8 nic_inb(struct nic* nic, u32 reg) {
    return nic->regs ? nic->regs[reg] : inb(nic->port + reg);
}

u16 nic_inw(struct nic* nic, u32 reg) {
    return nic->regs ? *(volatile u16*)(nic->regs + reg) : inw(nic->port + reg);
}

u32 nic_inl(struct nic* nic, u32 reg) {
    return nic->regs ? *(volatile u32*)(nic->regs + reg) : inl(nic->port + reg);
}

void nic_outb(struct nic* nic, u32 reg, u8 value) {
    if (nic->regs)
        nic->regs[reg] = value;
    else
        outb(nic->port + reg, value);
}

void nic_outw(struct nic* nic, u32 reg, u16 value) {
    if (nic->regs)
        *(volatile u16*)(nic->regs + reg) = value;
    else
        outw(nic->port + reg, value);
}

void nic_outl(struct nic* nic, u32 reg, u32 value) {
    if (nic->regs)
        *(volatile u32*)(nic->regs + reg) = value;
    else
        outl(nic->port + reg, value);
}

// Memory ----------------------------------------------------------------------------------

static void free_pool(struct nic_pool* pool) {
    for (int i = 0; i < NIC_CHUNKS; i++) {
        if (pool->chunks[i])
            dma_free_coherent(pool->chunks[i], NIC_CHUNK);
    }

    memset(pool, 0, sizeof(*pool));
}

static bool alloc_pool(struct nic_pool* pool, u32 count, u32 size, u64 mask) {
    u32 chunks = ((u64)count * size + NIC_CHUNK - 1) / NIC_CHUNK;

    pool->count = count;
    pool->size = size;

    for (u32 i = 0; i < chunks && i < NIC_CHUNKS; i++) {
        if (!(pool->chunks[i] = dma_alloc_coherent(NIC_CHUNK, mask, &pool->dma[i]))) {
            free_pool(pool);
            return false;
        }
    }

    return true;
}

static void free_rings(struct nic* nic) {
    if (nic->rx_ring)
        dma_free_coherent(nic->rx_ring, NIC_RX_COUNT * nic->ops->rx_desc);
    if (nic->tx_ring)
        dma_free_coherent(nic->tx_ring, NIC_TX_COUNT * nic->ops->tx_desc);

    nic->rx_ring = nic->tx_ring = NULL;
    free_pool(&nic->rx);
    free_pool(&nic->tx_copies);
}

static bool alloc_rings(struct nic* nic) {
    u32 size = SMALL_BUFFER;

    while (size < nic->dev->mtu + NIC_OVERHEAD)
        size *= 2;

    // A card that cannot reach all memory needs copies of every packet
    u32 copy = nic->dma_mask == DMA_BIT_MASK(64) ? NIC_SHORT : size;
    u32 count = size > SMALL_BUFFER ? nic->rx_max / 4 : nic->rx_max;

    nic->rx_ring = dma_alloc_coherent(NIC_RX_COUNT * nic->ops->rx_desc, nic->dma_mask, &nic->rx_dma);
    nic->tx_ring = dma_alloc_coherent(NIC_TX_COUNT * nic->ops->tx_desc, nic->dma_mask, &nic->tx_dma);

    if (nic->rx_ring && nic->tx_ring && alloc_pool(&nic->rx, count, size, nic->dma_mask) &&
        alloc_pool(&nic->tx_copies, nic->tx_count, copy, nic->dma_mask))
        return true;

    free_rings(nic);

    return false;
}

// Packets ---------------------------------------------------------------------------------

void nic_receive(struct nic* nic, const void* data, u32 length, bool checked) {
    struct net_device* dev = nic->dev;

    if (length < ETH_HLEN || length > nic->rx.size) {
        dev_stat_inc(dev, rx_errors);
        dev_stat_inc(dev, rx_length_errors);
        return;
    }

    struct sk_buff* skb = alloc_skb(RX_ALIGN + length);

    if (!skb) {
        dev_stat_inc(dev, rx_dropped);
        return;
    }

    skb_reserve(skb, RX_ALIGN);
    skb_put_data(skb, data, length);

    if (checked)
        skb->ip_summed = CHECKSUM_UNNECESSARY;

    skb->protocol = eth_type_trans(skb, dev);
    netif_receive_skb(skb);
}

u32 nic_tx_map(struct nic* nic, struct sk_buff* skb, u32 extra, u32 min, u64* dma) {
    u32 slot = (nic->tx_next + extra) % nic->tx_count;
    u32 length = skb->len > min ? skb->len : min;

    // It can stay in the ring for long, and its socket must not wait for that
    skb_orphan(skb);
    skb_dst_drop(skb);

    if (netif_carrier_ok(nic->dev)) {
        if (skb->len >= min && dma_map(skb->data, skb->len, nic->dma_mask, dma)) {
            nic->tx_skbs[slot] = skb;
            return length;
        }

        if (length <= nic->tx_copies.size) {
            u8* copy = nic_buffer(&nic->tx_copies, slot);

            memcpy(copy, skb->data, skb->len);
            memset(copy + skb->len, 0, length - skb->len);
            *dma = nic_buffer_dma(&nic->tx_copies, slot);
            kfree_skb(skb);

            return length;
        }
    } else {
        // It would only leave when the cable is plugged in again, which can be hours later
        dev_stat_inc(nic->dev, tx_carrier_errors);
    }

    dev_stat_inc(nic->dev, tx_dropped);
    kfree_skb(skb);

    return 0;
}

void nic_tx_advance(struct nic* nic, u32 slots, u32 need) {
    __atomic_store_n(&nic->tx_next, nic->tx_next + slots, __ATOMIC_RELEASE);

    if (nic_tx_room(nic) >= need) return;

    netif_stop_queue(nic->dev);

    // poll() may have made room before it could see that the queue is stopped
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    if (nic_tx_room(nic) >= need)
        netif_start_queue(nic->dev);
}

void nic_tx_done(struct nic* nic) {
    u32 slot = nic_tx_oldest(nic);
    u32 slots = nic->tx_extra[nic->tx_clean % nic->tx_count] ? 2 : 1;

    if (nic->tx_skbs[slot])
        kfree_skb(nic->tx_skbs[slot]);

    nic->tx_skbs[slot] = NULL;
    nic->tx_extra[nic->tx_clean % nic->tx_count] = false;
    __atomic_store_n(&nic->tx_clean, nic->tx_clean + slots, __ATOMIC_RELEASE);
}

void nic_tx_wake(struct nic* nic, u32 need) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    if (netif_queue_stopped(nic->dev) && nic_tx_room(nic) >= need)
        netif_wake_queue(nic->dev);
}

u32 ether_crc(const u8* address) {
    u32 crc = ~0U;

    for (int i = 0; i < ETH_ALEN; i++) {
        for (int bit = 0; bit < 8; bit++) {
            bool carry = crc >> 31 ^ (address[i] >> bit & 1);

            crc = crc << 1 ^ (carry ? 0x04C11DB7 : 0);
        }
    }

    return crc;
}

// Interrupts --------------------------------------------------------------------------------

static void nic_interrupt(interrupt_frame_t* frame, void* ctx) {
    struct nic* nic = ctx;

    (void)frame;

    // Others can have the same line
    if (nic->ops->interrupt(nic))
        napi_schedule(&nic->napi);
}

static int nic_poll(struct napi_struct* napi, int budget) {
    struct nic* nic = container_of(napi, struct nic, napi);

    if (__atomic_exchange_n(&nic->link_changed, false, __ATOMIC_ACQ_REL))
        nic->ops->check_link(nic);

    int work = nic->ops->poll(nic, budget);

    if (work < budget && napi_complete_done(napi, work))
        nic->ops->interrupt_on(nic);

    return work;
}

void nic_set_link(struct nic* nic, bool up, int speed, bool full_duplex) {
    bool before = netif_carrier_ok(nic->dev);

    nic->speed = up ? speed : -1;
    nic->full_duplex = full_duplex;

    if (up && !before) {
        pr_info("%s: link is up, %d Mbit/s, %s duplex\n", nic->dev->name, speed, full_duplex ? "full" : "half");
        netif_carrier_on(nic->dev);
    } else if (!up && before) {
        pr_info("%s: link is down\n", nic->dev->name);
        netif_carrier_off(nic->dev);
    }
}

// Up and down ---------------------------------------------------------------------------------

static int nic_up(struct nic* nic) {
    if (!alloc_rings(nic)) return -ENOMEM;

    nic->rx_next = nic->tx_next = nic->tx_clean = 0;
    pci_set_master(nic->pdev);

    int error = nic->ops->start(nic);

    if (error) {
        pr_err("%s: the card does not start\n", nic->dev->name);
        nic->ops->stop(nic);
        free_rings(nic);
        return error;
    }

    nic->running = nic->link_changed = true;
    napi_enable(&nic->napi);
    // Looks for the link, and switches the interrupt on
    napi_schedule(&nic->napi);

    return 0;
}

// Nobody sends any more
static void nic_down(struct nic* nic) {
    if (!nic->running) return;

    nic->running = false;
    // Must be first, because poll() switches the interrupt on
    napi_disable(&nic->napi);
    nic->ops->stop(nic);
    netif_carrier_off(nic->dev);

    while (nic->tx_clean != nic->tx_next)
        nic_tx_done(nic);

    free_rings(nic);
}

static int nic_open(struct net_device* dev) {
    struct nic* nic = netdev_priv(dev);
    int error = nic->gone ? -ENODEV : nic_up(nic);

    if (!error)
        netif_start_queue(dev);

    return error;
}

static int nic_stop(struct net_device* dev) {
    nic_down(netdev_priv(dev));

    return 0;
}

static void stop_queue(struct nic* nic) {
    spin_lock_bh(&nic->dev->tx_lock);
    netif_stop_queue(nic->dev);
    spin_unlock_bh(&nic->dev->tx_lock);
}

// With rtnl_lock()
static int restart(struct nic* nic) {
    stop_queue(nic);
    nic_down(nic);

    int error = nic_up(nic);

    if (!error) {
        nic->ops->set_rx_mode(nic);
        netif_wake_queue(nic->dev);
    }

    return error;
}

static void reset_worker(struct work_struct* work) {
    struct nic* nic = container_of(work, struct nic, reset_work);

    rtnl_lock();

    if (netif_running(nic->dev) && !nic->gone)
        restart(nic);

    rtnl_unlock();
}

void nic_reset_later(struct nic* nic) {
    schedule_work(&nic->reset_work);
}

static void nic_tx_timeout(struct net_device* dev) {
    pr_warn("%s: the card does not send, resetting it\n", dev->name);
    nic_reset_later(netdev_priv(dev));
}

static int nic_change_mtu(struct net_device* dev, u32 mtu) {
    struct nic* nic = netdev_priv(dev);
    u32 before = dev->mtu;

    if (!netif_running(dev)) return 0;

    // The buffers have the right size only afterwards
    dev->mtu = mtu;

    int error = restart(nic);

    if (error) {
        dev->mtu = before;
        restart(nic);
    }

    return error;
}

static int nic_set_mac_address(struct net_device* dev, const u8* address) {
    struct nic* nic = netdev_priv(dev);

    // Otherwise start() does it
    if (nic->running)
        nic->ops->set_mac(nic, address);

    return 0;
}

static void nic_get_stats(struct net_device* dev, struct rtnl_link_stats64* stats) {
    struct nic* nic = netdev_priv(dev);

    if (!nic->ops->missed || !nic->running) return;

    stats->rx_missed_errors = dev_stat_add(dev, rx_missed_errors, nic->ops->missed(nic));
}

static void nic_drvinfo(struct net_device* dev, struct ethtool_drvinfo* info) {
    struct nic* nic = netdev_priv(dev);

    strncpy(info->driver, nic->ops->name, sizeof(info->driver) - 1);
    strncpy(info->version, "1.0.0", sizeof(info->version) - 1);
    strncpy(info->bus_info, nic->pdev->dev.name, sizeof(info->bus_info) - 1);
}

static int nic_link_speed(struct net_device* dev, u8* duplex) {
    struct nic* nic = netdev_priv(dev);

    *duplex = nic->speed < 0 ? 0xFF : nic->full_duplex;

    return nic->speed;
}

static netdev_tx_t nic_xmit(struct sk_buff* skb, struct net_device* dev) {
    struct nic* nic = netdev_priv(dev);

    return nic->ops->xmit(nic, skb);
}

static void nic_set_rx_mode(struct net_device* dev) {
    struct nic* nic = netdev_priv(dev);

    if (nic->running)
        nic->ops->set_rx_mode(nic);
}

static const struct net_device_ops nic_netdev_ops = {
    .ndo_open = nic_open, .ndo_stop = nic_stop, .ndo_start_xmit = nic_xmit, .ndo_set_rx_mode = nic_set_rx_mode,
    .ndo_set_mac_address = nic_set_mac_address, .ndo_change_mtu = nic_change_mtu,
    .ndo_tx_timeout = nic_tx_timeout, .ndo_get_stats64 = nic_get_stats,
};

static const struct ethtool_ops nic_ethtool_ops = {
    .get_drvinfo = nic_drvinfo, .get_link_speed = nic_link_speed,
};

// Finding cards -------------------------------------------------------------------------------

// Links that sleep while nothing happens are a common reason for cards that hang
static void disable_aspm(struct pci_dev* pdev) {
    u8 cap = pci_find_capability(pdev, PCI_CAP_ID_EXP);

    if (!cap) return;

    // The upper half are bits that are cleared by writing 1
    u32 control = pci_read32(pdev->address, cap + PCI_EXP_LNKCTL) & 0xFFFF;

    pci_write32(pdev->address, cap + PCI_EXP_LNKCTL, control & ~LNKCTL_ASPM);
}

struct nic* nic_alloc(struct pci_dev* pdev, const struct nic_ops* ops, usize size, int bar) {
    struct pci_area* area = &pdev->areas[bar];
    struct net_device* dev = alloc_etherdev(size);
    struct nic* nic = dev ? netdev_priv(dev) : NULL;

    if (!nic) return NULL;

    pci_enable_device(pdev);
    disable_aspm(pdev);

    if (area->flags & IORESOURCE_MEM)
        nic->regs = ioremap(area->start, area->end - area->start + 1);
    else if (area->flags & IORESOURCE_IO)
        nic->port = area->start;

    if (!nic->regs && !nic->port) {
        pr_err("%s %s: no registers\n", ops->name, pdev->dev.name);
        free_netdev(dev);
        return NULL;
    }

    nic->ops = ops;
    nic->pdev = pdev;
    nic->dev = dev;
    nic->dma_mask = DMA_BIT_MASK(64);
    nic->irq_types = PCI_IRQ_ALL_TYPES;
    nic->speed = -1;
    nic->rx_max = NIC_RX_COUNT;
    nic->tx_count = NIC_TX_COUNT;
    dev->netdev_ops = &nic_netdev_ops;
    dev->ethtool_ops = &nic_ethtool_ops;
    dev->watchdog_timeo = 5 * TIMER_HZ;
    dev->max_mtu = ETH_DATA_LEN;
    dev->dev.parent = &pdev->dev;
    init_work(&nic->reset_work, reset_worker);
    netif_napi_add(dev, &nic->napi, nic_poll);
    // It is not known before the card was started
    netif_carrier_off(dev);

    return nic;
}

void nic_free(struct nic* nic) {
    if (nic->regs)
        iounmap((void*)nic->regs);

    free_netdev(nic->dev);
}

void nic_set_address(struct nic* nic, const u8* address) {
    if (is_valid_ether_addr(address)) {
        memcpy(nic->dev->dev_addr, address, ETH_ALEN);
        return;
    }

    pr_warn("%s %s: it has no valid address, using a random one\n", nic->ops->name, nic->pdev->dev.name);
    eth_random_addr(nic->dev->dev_addr);
}

int nic_register(struct nic* nic) {
    struct pci_dev* pdev = nic->pdev;
    const u8* mac = nic->dev->dev_addr;

    if (pci_alloc_irq_vectors(pdev, 1, 1, nic->irq_types) < 1) {
        pr_err("%s %s: it has no interrupt\n", nic->ops->name, pdev->dev.name);
        return -EIO;
    }

    u32 irq = pci_irq_vector(pdev, 0);
    int error = irq_register(irq, nic_interrupt, nic, nic->ops->name) ? 0 : -EIO;

    if (!error) {
        dev_set_drvdata(&pdev->dev, nic);
        error = register_netdev(nic->dev);

        if (error) {
            dev_set_drvdata(&pdev->dev, NULL);
            irq_unregister(irq, nic_interrupt, nic);
        }
    }

    if (error) {
        pr_err("%s %s: cannot be set up: %d\n", nic->ops->name, pdev->dev.name, error);
        pci_free_irq_vectors(pdev);
        return error;
    }

    pr_info("%s: %s, %02x:%02x:%02x:%02x:%02x:%02x\n", nic->dev->name, nic->model, mac[0], mac[1], mac[2], mac[3],
            mac[4], mac[5]);

    return 0;
}

void nic_remove(struct pci_dev* pdev) {
    struct nic* nic = dev_get_drvdata(&pdev->dev);

    if (!nic) return;

    unregister_netdev(nic->dev);
    cancel_work_sync(&nic->reset_work);
    irq_unregister(pci_irq_vector(pdev, 0), nic_interrupt, nic);
    pci_free_irq_vectors(pdev);
    pci_clear_master(pdev);
    dev_set_drvdata(&pdev->dev, NULL);
    nic_free(nic);
}

// So that it does not write into the memory of the next system
void nic_shutdown(struct pci_dev* pdev) {
    struct nic* nic = dev_get_drvdata(&pdev->dev);

    if (!nic) return;

    rtnl_lock();
    nic->gone = true;
    dev_close(nic->dev);
    rtnl_unlock();
    pci_clear_master(pdev);
    pr_info("%s %s: shut down\n", nic->ops->name, pdev->dev.name);
}

#include "e1000.h"
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/arch/pci.h>
#include <nucleus/time/timer.h>

// Cards from Intel with the newer kind of descriptors: 82575, 82576, 82580, I350, I210 and I211
// with 1 Gbit/s, and I225 and I226 with 2.5 Gbit/s. They have several queues; one is used.

#define EITR            0x1680
#define MSIXBM          0x1600      // which queue causes which interrupt: 82575
#define MSIXBM_ALL      0x80000101
#define IVAR            0x1700      // and on all others
#define IVAR_ALL        0x00008080

#define SRRCTL_ONE      0x02000000  // the whole packet in one buffer
#define RX_THRESHOLDS   0x00010808
#define TX_THRESHOLDS   0x00010108

#define EITR_50US       (50 << 2)

union rx_desc {
    struct {
        u64 address, header;
    } read;
    struct {
        u32 info, hash;
        u32 status;
        u16 length, vlan;
    } done;
};

#define RX_DONE       0x00000001
#define RX_LAST       0x00000002
#define RX_CHECKED    0x00000030    // TCP or UDP
#define RX_BAD_SUMS   0x60000000
#define RX_BAD_FRAME  0x97000000

struct tx_desc {
    u64 address;
    u32 command;                    // and the length
    u32 status;                     // and the length of the packet
};

struct context_desc {
    u32 lengths;                    // of the headers
    u32 unused;
    u32 command;
    u32 segments;
};

#define TX_DATA       0x00300000
#define TX_CONTEXT    0x00200000
#define TX_CONTEXT_TCP 0x00000800
#define TX_LAST       0x01000000
#define TX_FCS        0x02000000
#define TX_REPORT     0x08000000    // sets TX_DONE afterwards
#define TX_EXTENDED   0x20000000
#define TX_CHECKSUM   0x00000200
#define TX_LENGTH(n)  ((n) << 14)
#define TX_DONE       0x00000001

// Where the checksum is in the header
#define TCP_CHECK     16
#define UDP_CHECK     6
#define MAX_IP_HEADER 511

static bool set_ring(struct nic* nic, u32 base, u64 address, u32 size, u32 thresholds) {
    nic_outl(nic, base + RING_CONTROL, 0);
    nic_inl(nic, STATUS);
    nic_outl(nic, base + RING_LOW, address);
    nic_outl(nic, base + RING_HIGH, address >> 32);
    nic_outl(nic, base + RING_SIZE, size);

    if (base == RX_BASE)
        nic_outl(nic, base + RING_SRRCTL, SRRCTL_ONE | nic->rx.size / 1024);

    nic_outl(nic, base + RING_HEAD, 0);
    nic_outl(nic, base + RING_TAIL, 0);
    nic_outl(nic, base + RING_CONTROL, RING_ENABLE | thresholds);

    // It forgets the tail until this is done
    for (int i = 0; i < 100; i++) {
        if (nic_inl(nic, base + RING_CONTROL) & RING_ENABLE) return true;

        timer_sleep_ms(1);
    }

    return false;
}

static void give_buffer(struct nic* nic, u32 i) {
    union rx_desc* desc = &((union rx_desc*)nic->rx_ring)[i];

    desc->read.address = nic_buffer_dma(&nic->rx, i);
    // Also clears the status
    __atomic_store_n(&desc->read.header, 0, __ATOMIC_RELEASE);
}

static int igb_start(struct nic* nic) {
    struct e1000* hw = to_e1000(nic);
    int error = e1000_reset(hw);

    if (error) return error;

    for (u32 i = 0; i < nic->rx.count; i++)
        give_buffer(nic, i);

    nic_outl(nic, CTRL_EXT, nic_inl(nic, CTRL_EXT) | CTRL_EXT_LOADED);
    nic_outl(nic, WUC, 0);
    e1000_set_mac(nic, nic->dev->dev_addr);

    if (hw->chip == IGB_82575)
        nic_outl(nic, MSIXBM, MSIXBM_ALL);
    else
        nic_outl(nic, IVAR, IVAR_ALL);

    nic_outl(nic, EITR, hw->chip == IGB_82575 ? EITR_50US | EITR_50US << 16 : EITR_50US);

    if (!set_ring(nic, TX_BASE, nic->tx_dma, nic->tx_count * sizeof(struct tx_desc), TX_THRESHOLDS)) return -EIO;

    nic_outl(nic, TCTL, TCTL_EN | TCTL_PSP | TCTL_NORMAL);
    nic_outl(nic, RXCSUM, (nic_inl(nic, RXCSUM) & ~RXCSUM_PCSD) | RXCSUM_ALL);
    nic_outl(nic, RLPML, nic->rx.size);
    nic_outl(nic, RCTL, RCTL_BAM | RCTL_SECRC | RCTL_LPE);
    e1000_set_rx_mode(nic);
    nic_outl(nic, RCTL, nic_inl(nic, RCTL) | RCTL_EN);

    if (!set_ring(nic, RX_BASE, nic->rx_dma, nic->rx.count * sizeof(union rx_desc), RX_THRESHOLDS)) return -EIO;

    // One is always missing, because it would look like an empty ring
    nic_outl(nic, RX_BASE + RING_TAIL, nic->rx.count - 1);
    e1000_start_phy(hw);

    return 0;
}

static void igb_stop(struct nic* nic) {
    nic_outl(nic, IMC, ~0U);
    e1000_reset(to_e1000(nic));
    nic_outl(nic, CTRL_EXT, nic_inl(nic, CTRL_EXT) & ~CTRL_EXT_LOADED);
}

static int igb_poll(struct nic* nic, int budget) {
    union rx_desc* rx = nic->rx_ring;
    struct tx_desc* tx = nic->tx_ring;
    u32 next = __atomic_load_n(&nic->tx_next, __ATOMIC_ACQUIRE);
    int work = 0;

    while (nic->tx_clean != next && (__atomic_load_n(&tx[nic_tx_oldest(nic)].status, __ATOMIC_ACQUIRE) & TX_DONE))
        nic_tx_done(nic);

    nic_tx_wake(nic, nic->tx_count / 4);

    for (; work < budget; work++) {
        u32 i = nic->rx_next;
        u32 status = __atomic_load_n(&rx[i].done.status, __ATOMIC_ACQUIRE);

        if (!(status & RX_DONE)) break;

        if (!(status & RX_LAST) || (status & RX_BAD_FRAME))
            dev_stat_inc(nic->dev, rx_errors);
        else
            nic_receive(nic, nic_buffer(&nic->rx, i), rx[i].done.length,
                        (status & RX_CHECKED) && !(status & RX_BAD_SUMS));

        give_buffer(nic, i);
        nic->rx_next = (i + 1) % nic->rx.count;

        // In groups, because each write takes time
        if (nic->rx_next % 16 == 0)
            nic_outl(nic, RX_BASE + RING_TAIL, i);
    }

    if (work)
        nic_outl(nic, RX_BASE + RING_TAIL, (nic->rx_next + nic->rx.count - 1) % nic->rx.count);

    return work;
}

static netdev_tx_t igb_xmit(struct nic* nic, struct sk_buff* skb) {
    struct tx_desc* ring = nic->tx_ring;
    u32 slot = nic->tx_next % nic->tx_count;
    bool partial = skb->ip_summed == CHECKSUM_PARTIAL;
    u32 start = skb->csum_start - skb_headroom(skb);
    u32 offset = skb->csum_offset;
    u64 dma;

    // It only knows TCP and UDP
    if (partial && ((offset != TCP_CHECK && offset != UDP_CHECK) || start - ETH_HLEN > MAX_IP_HEADER)) {
        if (skb_checksum_help(skb)) {
            dev_stat_inc(nic->dev, tx_dropped);
            kfree_skb(skb);
            return NETDEV_TX_OK;
        }

        partial = false;
    }

    u32 length = nic_tx_map(nic, skb, partial, 1, &dma);

    if (!length) return NETDEV_TX_OK;

    if (partial) {
        struct context_desc* context = (struct context_desc*)&ring[slot];

        *context = (struct context_desc) {
            .lengths = ETH_HLEN << 9 | (start - ETH_HLEN),
            .command = TX_CONTEXT | TX_EXTENDED | (offset == TCP_CHECK ? TX_CONTEXT_TCP : 0),
        };
        nic->tx_extra[slot] = true;
        slot = (slot + 1) % nic->tx_count;
    }

    ring[slot].address = dma;
    ring[slot].command = TX_LAST | TX_FCS | TX_REPORT | TX_EXTENDED | TX_DATA | length;
    ring[slot].status = TX_LENGTH(length) | (partial ? TX_CHECKSUM : 0);
    nic_tx_advance(nic, partial ? 2 : 1, 3);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    nic_outl(nic, TX_BASE + RING_TAIL, (slot + 1) % nic->tx_count);

    return NETDEV_TX_OK;
}

static const struct nic_ops igb_ops = {
    .name = "igb", .rx_desc = sizeof(union rx_desc), .tx_desc = sizeof(struct tx_desc), .start = igb_start,
    .stop = igb_stop, .interrupt = e1000_interrupt, .interrupt_on = e1000_interrupt_on, .poll = igb_poll,
    .check_link = e1000_check_link, .xmit = igb_xmit, .set_rx_mode = e1000_set_rx_mode, .set_mac = e1000_set_mac,
    .missed = e1000_missed,
};

static const struct e1000_id igb_ids[] = {
    { 0x10A7, IGB_82575, "Intel 82575" }, { 0x10A9, IGB_82575, "Intel 82575" }, { 0x10C9, IGB_82576, "Intel 82576" },
    { 0x10D6, IGB_82575, "Intel 82575" }, { 0x10E8, IGB_82576, "Intel 82576" }, { 0x150A, IGB_82576, "Intel 82576" },
    { 0x150E, IGB_82580, "Intel 82580" }, { 0x1516, IGB_82580, "Intel 82580" }, { 0x1521, IGB_82580, "Intel I350" },
    { 0x1526, IGB_82576, "Intel 82576" }, { 0x1533, IGB_I210, "Intel I210" }, { 0x1539, IGB_I210, "Intel I211" },
    { 0x157B, IGB_I210, "Intel I210" },
    { 0x15F2, IGC_I225, "Intel I225" }, { 0x15F3, IGC_I225, "Intel I225" }, { 0x15F7, IGC_I225, "Intel I220" },
    { 0x15F8, IGC_I225, "Intel I225" }, { 0x15FD, IGC_I225, "Intel I225" }, { 0x3100, IGC_I225, "Intel I225" },
    { 0x3101, IGC_I225, "Intel I225" }, { 0x5502, IGC_I225, "Intel I225" }, { 0x0D9F, IGC_I225, "Intel I225" },
    { 0x125B, IGC_I225, "Intel I226" }, { 0x125C, IGC_I225, "Intel I226" }, { 0x125D, IGC_I225, "Intel I226" },
    { 0x125E, IGC_I225, "Intel I221" }, { 0x125F, IGC_I225, "Intel I226" }, { 0x3102, IGC_I225, "Intel I226" },
    { 0x5503, IGC_I225, "Intel I226" }, { 0 }
};

static int igb_probe(struct pci_dev* pdev) {
    return e1000_probe_id(pdev, &igb_ops, igb_ids, 9000);
}

static const struct pci_device_id igb_pci_ids[] = {
    { 0x8086, PCI_ANY_ID, 0x020000, 0xFFFFFF }, { 0 }
};

static struct pci_driver igb_driver = {
    .name = "igb", .id_table = igb_pci_ids, .probe = igb_probe, .remove = nic_remove, .shutdown = nic_shutdown,
};

static int igb_init(void) {
    return pci_register_driver(&igb_driver);
}

device_initcall(igb_init);

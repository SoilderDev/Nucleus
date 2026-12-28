#include "e1000.h"
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/arch/pci.h>
#include <nucleus/time/timer.h>

// Cards from Intel with 1 Gbit/s and the older kind of descriptors: those for PCI (82540 and
// so on, also in QEMU, VMware and VirtualBox), for PCI Express (8257x), and those in chipsets
// (82567, 82577 to 82579, I217 to I219).

#define TIPG            0x0410
#define TIPG_COPPER     0x00602008  // the pause between two packets
#define IOSFPC          0x0F28
#define IOSFPC_HEX      0x00010000
#define TARC0           0x3840
#define FEXTNVM11       0x5BBC
#define FEXTNVM11_NO_FIX 0x00002000
#define RFCTL           0x5008
#define RFCTL_EXTENDED  0x00008000  // the other kind of descriptors
#define SWSM_LOADED     0x00000008
#define TX_CONTROL_COUNT 0x00400000 // counts descriptors, not cache lines
#define RX_CONTROL_UNIT 0x01000000
#define TCTL_MULR       0x10000000  // several requests at the same time
#define PCI_RING_STATUS 0xE4        // in the configuration space
#define RING_STATUS_FLUSH 0x100

#define ITR_50US        195         // in units of 256 ns

struct rx_desc {
    u64 address;
    u16 length, checksum;
    u8 status, errors;
    u16 vlan;
};

#define RX_DONE       0x01
#define RX_LAST       0x02
#define RX_NO_CHECK   0x04
#define RX_CHECKED    0x20          // TCP or UDP
#define RX_BAD_SUMS   0x60
#define RX_BAD_FRAME  0x97

struct tx_desc {
    u64 address;
    u32 command;                    // and the length
    u32 status;
};

struct context_desc {
    u8 ip_start, ip_offset;
    u16 ip_end;
    u8 start, offset;               // of the checksum
    u16 end;
    u32 command;
    u32 segments;
};

#define TX_LAST       0x01000000
#define TX_FCS        0x02000000
#define TX_REPORT     0x08000000    // sets TX_DONE afterwards
#define TX_EXTENDED   0x20000000
#define TX_DATA       0x00100000
#define TX_DONE       0x01
#define TX_CHECKSUM   0x0200

static u32 buffer_size(const struct nic* nic) {
    switch (nic->rx.size) {
    case 4096: return 0x02030000;
    case 8192: return 0x02020000;
    case 16384: return 0x02010000;
    default: return 0;
    }
}

// Bits that the manuals want to have set
static void set_magic_bits(struct e1000* hw) {
    struct nic* nic = &hw->nic;
    u32 tarc = nic_inl(nic, TARC0) & ~0x78000000;

    if (hw->chip == E1000_82571)
        tarc |= 0x07800000;
    if (hw->chip == E1000_82574)
        nic_outl(nic, CTRL_EXT, (nic_inl(nic, CTRL_EXT) & ~0x00800000) | 0x00400000);

    if (hw->chip >= E1000_ICH9) {
        tarc |= 0x0D800000;
        nic_outl(nic, CTRL_EXT, nic_inl(nic, CTRL_EXT) | 0x00400000 | (hw->chip >= E1000_PCH ? 0x00100000 : 0));
    }

    if (hw->chip == E1000_SPT) {
        // Otherwise it can damage packets
        nic_outl(nic, IOSFPC, nic_inl(nic, IOSFPC) | IOSFPC_HEX);
        tarc = (tarc & ~0x30000000) | 0x20000000;
    }

    nic_outl(nic, TARC0, tarc);
    nic_outl(nic, RFCTL, nic_inl(nic, RFCTL) & ~RFCTL_EXTENDED);
}

static void set_loaded(struct e1000* hw, bool loaded) {
    u32 reg = hw->chip == E1000_82574 ? SWSM : CTRL_EXT;
    u32 bit = hw->chip == E1000_82574 ? SWSM_LOADED : CTRL_EXT_LOADED;

    if (hw->chip == E1000_82540) return;

    nic_outl(&hw->nic, reg, (nic_inl(&hw->nic, reg) & ~bit) | (loaded ? bit : 0));
}

static void set_ring(struct nic* nic, u32 base, u64 address, u32 size) {
    nic_outl(nic, base + RING_LOW, address);
    nic_outl(nic, base + RING_HIGH, address >> 32);
    nic_outl(nic, base + RING_SIZE, size);
    nic_outl(nic, base + RING_HEAD, 0);
    nic_outl(nic, base + RING_TAIL, 0);
}

static int e1000_start(struct nic* nic) {
    struct e1000* hw = to_e1000(nic);
    struct rx_desc* ring = nic->rx_ring;
    int error = e1000_reset(hw);

    if (error) return error;

    for (u32 i = 0; i < nic->rx.count; i++)
        ring[i] = (struct rx_desc) { .address = nic_buffer_dma(&nic->rx, i) };

    set_loaded(hw, true);
    nic_outl(nic, WUC, 0);
    e1000_set_mac(nic, nic->dev->dev_addr);

    if (hw->chip != E1000_82540) {
        set_magic_bits(hw);
        nic_outl(nic, TX_BASE + RING_CONTROL, nic_inl(nic, TX_BASE + RING_CONTROL) | TX_CONTROL_COUNT);
    }

    nic_outl(nic, ITR, ITR_50US);
    set_ring(nic, TX_BASE, nic->tx_dma, nic->tx_count * sizeof(struct tx_desc));
    nic_outl(nic, TIPG, TIPG_COPPER);
    nic_outl(nic, TCTL, TCTL_EN | TCTL_PSP | TCTL_NORMAL | (hw->chip != E1000_82540 ? TCTL_MULR : 0));

    set_ring(nic, RX_BASE, nic->rx_dma, nic->rx.count * sizeof(struct rx_desc));
    nic_outl(nic, RXCSUM, nic_inl(nic, RXCSUM) | RXCSUM_ALL);
    nic_outl(nic, RCTL, RCTL_BAM | RCTL_SECRC | buffer_size(nic) | (nic->rx.size > 2048 ? RCTL_LPE : 0));
    e1000_set_rx_mode(nic);
    nic_outl(nic, RCTL, nic_inl(nic, RCTL) | RCTL_EN);
    // One is always missing, because it would look like an empty ring
    nic_outl(nic, RX_BASE + RING_TAIL, nic->rx.count - 1);
    e1000_start_phy(hw);

    return 0;
}

static bool needs_flush(struct nic* nic) {
    return pci_read32(nic->pdev->address, PCI_RING_STATUS) & RING_STATUS_FLUSH;
}

// An I219 hangs in the next reset if there is still something in its rings
static void flush_rings(struct nic* nic) {
    nic_outl(nic, FEXTNVM11, nic_inl(nic, FEXTNVM11) | FEXTNVM11_NO_FIX);

    if (!nic_inl(nic, TX_BASE + RING_SIZE) || !needs_flush(nic)) return;

    // One more packet, which goes nowhere
    u32 tail = nic_inl(nic, TX_BASE + RING_TAIL) % nic->tx_count;
    struct tx_desc* desc = &((struct tx_desc*)nic->tx_ring)[tail];

    nic_outl(nic, TCTL, nic_inl(nic, TCTL) | TCTL_EN);
    *desc = (struct tx_desc) { .address = nic->tx_dma, .command = TX_FCS | 512 };
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    nic_outl(nic, TX_BASE + RING_TAIL, (tail + 1) % nic->tx_count);
    udelay(250);

    if (!needs_flush(nic)) return;

    u32 control = nic_inl(nic, RCTL);

    nic_outl(nic, RCTL, control & ~RCTL_EN);
    nic_inl(nic, STATUS);
    udelay(150);
    nic_outl(nic, RX_BASE + RING_CONTROL,
             (nic_inl(nic, RX_BASE + RING_CONTROL) & 0xFFFFC000) | 0x11F | RX_CONTROL_UNIT);
    nic_outl(nic, RCTL, control | RCTL_EN);
    nic_inl(nic, STATUS);
    udelay(150);
    nic_outl(nic, RCTL, control & ~RCTL_EN);
}

static void e1000_stop(struct nic* nic) {
    struct e1000* hw = to_e1000(nic);

    nic_outl(nic, IMC, ~0U);

    if (hw->chip == E1000_SPT)
        flush_rings(nic);

    e1000_reset(hw);
    set_loaded(hw, false);
}

static int e1000_poll(struct nic* nic, int budget) {
    struct rx_desc* rx = nic->rx_ring;
    struct tx_desc* tx = nic->tx_ring;
    u32 next = __atomic_load_n(&nic->tx_next, __ATOMIC_ACQUIRE);
    int work = 0;

    while (nic->tx_clean != next && (__atomic_load_n(&tx[nic_tx_oldest(nic)].status, __ATOMIC_ACQUIRE) & TX_DONE))
        nic_tx_done(nic);

    nic_tx_wake(nic, nic->tx_count / 4);

    for (; work < budget; work++) {
        u32 i = nic->rx_next;
        struct rx_desc* desc = &rx[i];
        u8 status = __atomic_load_n(&desc->status, __ATOMIC_ACQUIRE);

        if (!(status & RX_DONE)) break;

        if (!(status & RX_LAST) || (desc->errors & RX_BAD_FRAME))
            dev_stat_inc(nic->dev, rx_errors);
        else
            nic_receive(nic, nic_buffer(&nic->rx, i), desc->length,
                        (status & (RX_CHECKED | RX_NO_CHECK)) == RX_CHECKED && !(desc->errors & RX_BAD_SUMS));

        __atomic_store_n(&desc->status, 0, __ATOMIC_RELEASE);
        nic->rx_next = (i + 1) % nic->rx.count;

        // In groups, because each write takes time
        if (nic->rx_next % 16 == 0)
            nic_outl(nic, RX_BASE + RING_TAIL, i);
    }

    if (work)
        nic_outl(nic, RX_BASE + RING_TAIL, (nic->rx_next + nic->rx.count - 1) % nic->rx.count);

    return work;
}

static netdev_tx_t e1000_xmit(struct nic* nic, struct sk_buff* skb) {
    struct tx_desc* ring = nic->tx_ring;
    u32 slot = nic->tx_next % nic->tx_count;
    bool partial = skb->ip_summed == CHECKSUM_PARTIAL;
    u32 start = skb->csum_start - skb_headroom(skb);
    u32 offset = start + skb->csum_offset;
    u64 dma;

    if (partial && offset > 0xFF) {
        // Too many headers for the card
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

        *context = (struct context_desc) { .start = start, .offset = offset, .command = TX_EXTENDED };
        nic->tx_extra[slot] = true;
        slot = (slot + 1) % nic->tx_count;
    }

    ring[slot].address = dma;
    ring[slot].command = TX_LAST | TX_FCS | TX_REPORT | TX_EXTENDED | TX_DATA | length;
    ring[slot].status = partial ? TX_CHECKSUM : 0;
    nic_tx_advance(nic, partial ? 2 : 1, 3);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    nic_outl(nic, TX_BASE + RING_TAIL, (slot + 1) % nic->tx_count);

    return NETDEV_TX_OK;
}

static const struct nic_ops e1000_ops = {
    .name = "e1000", .rx_desc = sizeof(struct rx_desc), .tx_desc = sizeof(struct tx_desc), .start = e1000_start,
    .stop = e1000_stop, .interrupt = e1000_interrupt, .interrupt_on = e1000_interrupt_on, .poll = e1000_poll,
    .check_link = e1000_check_link, .xmit = e1000_xmit, .set_rx_mode = e1000_set_rx_mode, .set_mac = e1000_set_mac,
    .missed = e1000_missed,
};

static const struct e1000_id e1000_ids[] = {
    { 0x100E, E1000_82540, "Intel 82540" }, { 0x1015, E1000_82540, "Intel 82540" },
    { 0x1016, E1000_82540, "Intel 82540" }, { 0x1017, E1000_82540, "Intel 82540" },
    { 0x101E, E1000_82540, "Intel 82540" }, { 0x1013, E1000_82540, "Intel 82541" },
    { 0x1014, E1000_82540, "Intel 82541" }, { 0x1018, E1000_82540, "Intel 82541" },
    { 0x1076, E1000_82540, "Intel 82541" }, { 0x1077, E1000_82540, "Intel 82541" },
    { 0x1078, E1000_82540, "Intel 82541" }, { 0x107C, E1000_82540, "Intel 82541" },
    { 0x100F, E1000_82540, "Intel 82545" }, { 0x1026, E1000_82540, "Intel 82545" },
    { 0x1010, E1000_82540, "Intel 82546" }, { 0x101D, E1000_82540, "Intel 82546" },
    { 0x1079, E1000_82540, "Intel 82546" }, { 0x108A, E1000_82540, "Intel 82546" },
    { 0x1099, E1000_82540, "Intel 82546" }, { 0x10B5, E1000_82540, "Intel 82546" },
    { 0x1019, E1000_82540, "Intel 82547" }, { 0x101A, E1000_82540, "Intel 82547" },
    { 0x1075, E1000_82540, "Intel 82547" }, { 0x105E, E1000_82571, "Intel 82571" },
    { 0x10A4, E1000_82571, "Intel 82571" }, { 0x10BC, E1000_82571, "Intel 82571" },
    { 0x10D5, E1000_82571, "Intel 82571" }, { 0x107D, E1000_82571, "Intel 82572" },
    { 0x10B9, E1000_82571, "Intel 82572" }, { 0x108B, E1000_82574, "Intel 82573" },
    { 0x108C, E1000_82574, "Intel 82573" }, { 0x109A, E1000_82574, "Intel 82573" },
    { 0x10D3, E1000_82574, "Intel 82574" }, { 0x10F6, E1000_82574, "Intel 82574" },
    { 0x150C, E1000_82574, "Intel 82583" }, { 0x10C0, E1000_ICH9, "Intel 82562" },
    { 0x10C2, E1000_ICH9, "Intel 82562" }, { 0x10C3, E1000_ICH9, "Intel 82562" }, { 0x10BD, E1000_ICH9, "Intel 82567" },
    { 0x10BF, E1000_ICH9, "Intel 82567" }, { 0x10CB, E1000_ICH9, "Intel 82567" }, { 0x10CC, E1000_ICH9, "Intel 82567" },
    { 0x10CD, E1000_ICH9, "Intel 82567" }, { 0x10CE, E1000_ICH9, "Intel 82567" }, { 0x10DE, E1000_ICH9, "Intel 82567" },
    { 0x10DF, E1000_ICH9, "Intel 82567" }, { 0x10E5, E1000_ICH9, "Intel 82567" }, { 0x10F5, E1000_ICH9, "Intel 82567" },
    { 0x1525, E1000_ICH9, "Intel 82567" }, { 0x294C, E1000_ICH9, "Intel 82567" }, { 0x10EA, E1000_PCH, "Intel 82577" },
    { 0x10EB, E1000_PCH, "Intel 82577" }, { 0x10EF, E1000_PCH, "Intel 82578" }, { 0x10F0, E1000_PCH, "Intel 82578" },
    { 0x1502, E1000_PCH, "Intel 82579" }, { 0x1503, E1000_PCH, "Intel 82579" }, { 0x153A, E1000_LPT, "Intel I217" },
    { 0x153B, E1000_LPT, "Intel I217" }, { 0x1559, E1000_LPT, "Intel I218" }, { 0x155A, E1000_LPT, "Intel I218" },
    { 0x15A0, E1000_LPT, "Intel I218" }, { 0x15A1, E1000_LPT, "Intel I218" }, { 0x15A2, E1000_LPT, "Intel I218" },
    { 0x15A3, E1000_LPT, "Intel I218" }, { 0x0D4C, E1000_SPT, "Intel I219" }, { 0x0D4D, E1000_SPT, "Intel I219" },
    { 0x0D4E, E1000_SPT, "Intel I219" }, { 0x0D4F, E1000_SPT, "Intel I219" }, { 0x0D53, E1000_SPT, "Intel I219" },
    { 0x0D55, E1000_SPT, "Intel I219" }, { 0x0DC5, E1000_SPT, "Intel I219" }, { 0x0DC6, E1000_SPT, "Intel I219" },
    { 0x0DC7, E1000_SPT, "Intel I219" }, { 0x0DC8, E1000_SPT, "Intel I219" }, { 0x156F, E1000_SPT, "Intel I219" },
    { 0x1570, E1000_SPT, "Intel I219" }, { 0x15B7, E1000_SPT, "Intel I219" }, { 0x15B8, E1000_SPT, "Intel I219" },
    { 0x15B9, E1000_SPT, "Intel I219" }, { 0x15BB, E1000_SPT, "Intel I219" }, { 0x15BC, E1000_SPT, "Intel I219" },
    { 0x15BD, E1000_SPT, "Intel I219" }, { 0x15BE, E1000_SPT, "Intel I219" }, { 0x15D6, E1000_SPT, "Intel I219" },
    { 0x15D7, E1000_SPT, "Intel I219" }, { 0x15D8, E1000_SPT, "Intel I219" }, { 0x15DF, E1000_SPT, "Intel I219" },
    { 0x15E0, E1000_SPT, "Intel I219" }, { 0x15E1, E1000_SPT, "Intel I219" }, { 0x15E2, E1000_SPT, "Intel I219" },
    { 0x15E3, E1000_SPT, "Intel I219" }, { 0x15F4, E1000_SPT, "Intel I219" }, { 0x15F5, E1000_SPT, "Intel I219" },
    { 0x15F9, E1000_SPT, "Intel I219" }, { 0x15FA, E1000_SPT, "Intel I219" }, { 0x15FB, E1000_SPT, "Intel I219" },
    { 0x15FC, E1000_SPT, "Intel I219" }, { 0x1A1C, E1000_SPT, "Intel I219" }, { 0x1A1D, E1000_SPT, "Intel I219" },
    { 0x1A1E, E1000_SPT, "Intel I219" }, { 0x1A1F, E1000_SPT, "Intel I219" }, { 0x550A, E1000_SPT, "Intel I219" },
    { 0x550B, E1000_SPT, "Intel I219" }, { 0x550C, E1000_SPT, "Intel I219" }, { 0x550D, E1000_SPT, "Intel I219" },
    { 0x550E, E1000_SPT, "Intel I219" }, { 0x550F, E1000_SPT, "Intel I219" }, { 0x5510, E1000_SPT, "Intel I219" },
    { 0x5511, E1000_SPT, "Intel I219" }, { 0x57A0, E1000_SPT, "Intel I219" }, { 0x57A1, E1000_SPT, "Intel I219" },
    { 0x57B3, E1000_SPT, "Intel I219" }, { 0x57B4, E1000_SPT, "Intel I219" }, { 0x57B7, E1000_SPT, "Intel I219" },
    { 0x57B8, E1000_SPT, "Intel I219" }, { 0 }
};

static int e1000_probe(struct pci_dev* pdev) {
    u32 max_mtu = ETH_DATA_LEN;

    // The others need special care for larger packets, or cannot have any
    for (const struct e1000_id* id = e1000_ids; id->device; id++) {
        if (id->device == pdev->device && (id->chip <= E1000_82571 || id->device == 0x10D3))
            max_mtu = 9000;
    }

    return e1000_probe_id(pdev, &e1000_ops, e1000_ids, max_mtu);
}

static const struct pci_device_id e1000_pci_ids[] = {
    { 0x8086, PCI_ANY_ID, 0x020000, 0xFFFFFF }, { 0 }
};

static struct pci_driver e1000_driver = {
    .name = "e1000", .id_table = e1000_pci_ids, .probe = e1000_probe, .remove = nic_remove, .shutdown = nic_shutdown,
};

static int e1000_init(void) {
    return pci_register_driver(&e1000_driver);
}

device_initcall(e1000_init);

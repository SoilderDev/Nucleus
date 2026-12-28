#include "r8169.h"
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/mem/dma.h>
#include <nucleus/net/ip.h>
#include <nucleus/time/timer.h>

// Cards from Realtek: the RTL8125 with 2.5 Gbit/s, the RTL8111, RTL8168 and RTL8169 with
// 1 Gbit/s, the RTL810x and the RTL8139C+ with 100 Mbit/s. All of them have the same rings
// and nearly the same registers. PCI has the same number for very different chips, which only
// tell in a register what they are.
//
// They could make checksums for packets that leave. Several chips have bugs there, so this is
// left to the CPU.

#define CHIP_FAST    0x01           // only 100 Mbit/s
#define CHIP_OLD     0x02           // a bit in CPLUS_CMD switches the receiver on
#define CHIP_POWER   0x04           // the transceiver may have been switched off
#define CHIP_STOP    0x08           // knows CMD_STOP
#define CHIP_EMPTY   0x10           // and says when it has sent everything
#define CHIP_GATE    0x20           // the 8168G and later: MISC_RX_GATE, MAC_OCP and PHY_OCP
#define CHIP_POLL    0x40           // has to finish sending before it is stopped

#define CPLUS_TX     0x01
#define CPLUS_RX     0x02
#define CPLUS_MRW    0x08           // several words at a time on the bus
#define CPLUS_NO_STATS 0x80

#define EVENT_RX     0x0003         // arrived, or damaged
#define EVENT_TX     0x000C
#define EVENT_LINK   0x0020
#define EVENT_ERROR  0x8000         // on the bus
#define EVENTS       (EVENT_RX | EVENT_TX | EVENT_LINK | EVENT_ERROR)

#define RX_CONFIG_8168   0xFF00     // no thresholds, the largest transfers
#define RX_CONFIG_8168G  0xCF00
#define RX_CONFIG_8139   0xE700

#define TX_POLL_8139     0xD9
#define TX_POLL_NORMAL   0x40
#define MEDIA_8139       0x58
#define MEDIA_NO_LINK    0x04
#define MEDIA_10         0x08
#define BMCR_8139        0x62
#define BMCR_8139_DUPLEX 0x0100

struct rtl_desc {
    u32 status;
    u32 vlan;
    u64 address;
};

#define DESC_OWN   0x80000000       // it belongs to the card
#define DESC_END   0x40000000       // of the ring
#define DESC_FIRST 0x20000000       // piece of a packet
#define DESC_LAST  0x10000000
// Only for packets that arrive. With the RTL8139C+, these are one bit further down.
#define DESC_LENGTH 0x3FFF
#define DESC_ERROR  0x00200000
#define DESC_KIND   0x00060000      // TCP or UDP, both bits for other protocols
#define DESC_TCP    0x00020000
#define DESC_UDP    0x00040000
#define DESC_BAD_IP  0x00010000
#define DESC_BAD_UDP 0x00008000
#define DESC_BAD_TCP 0x00004000

#define FCS_LEN 4

// The bits of TX_CONFIG that say which chip it is
#define CHIP_MASK      0x7C800000
#define CHIP_MASK_8125 0x7CF00000

static const struct {
    u32 id;
    cstr name;
    enum r8169_chip chip;
    u32 flags;
} chips[] = {
    { 0x74800000, "RTL8139C+", RTL8139CP, CHIP_FAST | CHIP_OLD },
    { 0x00000000, "RTL8169", RTL8169, CHIP_OLD },
    { 0x00800000, "RTL8169S", RTL8169, CHIP_OLD },
    { 0x04000000, "RTL8110S", RTL8169, CHIP_OLD },
    { 0x10000000, "RTL8169SB", RTL8169, CHIP_OLD },
    { 0x18000000, "RTL8169SC", RTL8169, CHIP_OLD },
    { 0x7C800000, "RTL8169SBL", RTL8169, CHIP_OLD },
    { 0x24000000, "RTL8401E", RTL8168, CHIP_FAST | CHIP_POWER | CHIP_STOP },
    { 0x24800000, "RTL8102EL", RTL8168, CHIP_FAST | CHIP_STOP },
    { 0x28000000, "RTL8168D", RTL8168, CHIP_POWER | CHIP_STOP },
    { 0x28800000, "RTL8168DP", RTL8168, CHIP_POLL },
    { 0x2C000000, "RTL8168E", RTL8168, CHIP_POWER | CHIP_STOP },
    { 0x2C800000, "RTL8168E-VL", RTL8168, CHIP_POWER | CHIP_STOP | CHIP_EMPTY },
    { 0x30000000, "RTL8168B", RTL8168, 0 },
    { 0x30800000, "RTL8100E", RTL8168, CHIP_FAST | CHIP_OLD },
    { 0x34000000, "RTL8101E", RTL8168, CHIP_FAST | CHIP_OLD },
    { 0x34800000, "RTL8102E", RTL8168, CHIP_FAST | CHIP_STOP },
    { 0x38000000, "RTL8168B", RTL8168, 0 },
    { 0x38800000, "RTL8100E", RTL8168, CHIP_FAST | CHIP_OLD },
    { 0x3C000000, "RTL8168C", RTL8168, CHIP_STOP },
    { 0x3C800000, "RTL8168CP", RTL8168, CHIP_STOP },
    { 0x40800000, "RTL8105E", RTL8168, CHIP_FAST | CHIP_POWER | CHIP_STOP },
    { 0x44000000, "RTL8402", RTL8168, CHIP_FAST | CHIP_POWER | CHIP_STOP | CHIP_EMPTY },
    { 0x44800000, "RTL8106E", RTL8168, CHIP_FAST | CHIP_POWER | CHIP_STOP },
    { 0x48000000, "RTL8168F", RTL8168, CHIP_POWER | CHIP_STOP | CHIP_EMPTY },
    { 0x48800000, "RTL8411", RTL8168, CHIP_POWER | CHIP_STOP | CHIP_EMPTY },
    { 0x4C000000, "RTL8168G", RTL8168, CHIP_POWER | CHIP_STOP | CHIP_EMPTY | CHIP_GATE },
    { 0x50000000, "RTL8168EP", RTL8168, CHIP_POWER | CHIP_STOP | CHIP_EMPTY | CHIP_GATE },
    { 0x50800000, "RTL8168GU", RTL8168, CHIP_POWER | CHIP_STOP | CHIP_EMPTY | CHIP_GATE },
    { 0x54000000, "RTL8168H", RTL8168, CHIP_POWER | CHIP_STOP | CHIP_EMPTY | CHIP_GATE },
    { 0x54800000, "RTL8168FP", RTL8168, CHIP_POWER | CHIP_STOP | CHIP_EMPTY | CHIP_GATE },
    { 0x5C800000, "RTL8411B", RTL8168, CHIP_POWER | CHIP_STOP | CHIP_EMPTY | CHIP_GATE },
    { 0x60900000, "RTL8125A", RTL8125A, CHIP_GATE },
    { 0x64100000, "RTL8125B", RTL8125B, CHIP_GATE },
};

static struct r8169* to_rtl(struct nic* nic) {
    return container_of(nic, struct r8169, nic);
}

static bool is_8125(const struct r8169* rtl) {
    return rtl->chip >= RTL8125A;
}

// Registers behind registers ----------------------------------------------------------------

#define OCP_FLAG 0x80000000
#define OCP_TRIES 1000

// The flag changes when it is done
static u32 wait_flag(struct nic* nic, u32 reg, bool set) {
    u32 value = 0;

    for (int i = 0; i < OCP_TRIES; i++) {
        udelay(1);
        value = nic_inl(nic, reg);

        if (!!(value & OCP_FLAG) == set) return value;
    }

    pr_warn("%s %s: register 0x%x does not answer\n", nic->ops->name, nic->pdev->dev.name, reg);

    return value;
}

void rtl_mac_write(struct nic* nic, u32 reg, u16 value) {
    nic_outl(nic, MAC_OCP, OCP_FLAG | reg << 15 | value);
}

u16 rtl_mac_read(struct nic* nic, u32 reg) {
    nic_outl(nic, MAC_OCP, reg << 15);

    return nic_inl(nic, MAC_OCP);
}

void rtl_mac_change(struct nic* nic, u32 reg, u16 clear, u16 set) {
    rtl_mac_write(nic, reg, (rtl_mac_read(nic, reg) & ~clear) | set);
}

void rtl_phy_write(struct nic* nic, u32 reg, u16 value) {
    nic_outl(nic, PHY_OCP, OCP_FLAG | reg << 15 | value);
    wait_flag(nic, PHY_OCP, false);
}

u16 rtl_phy_read(struct nic* nic, u32 reg) {
    nic_outl(nic, PHY_OCP, reg << 15);

    return wait_flag(nic, PHY_OCP, true);
}

void rtl_phy_change(struct nic* nic, u32 reg, u16 clear, u16 set) {
    rtl_phy_write(nic, reg, (rtl_phy_read(nic, reg) & ~clear) | set);
}

// The transceiver of chips before the 8168G
static void mii_write(struct nic* nic, u32 reg, u16 value) {
    if (to_rtl(nic)->flags & CHIP_GATE) {
        rtl_phy_write(nic, rtl_phy_mii(reg), value);
        return;
    }

    nic_outl(nic, PHY_ACCESS, OCP_FLAG | reg << 16 | value);
    wait_flag(nic, PHY_ACCESS, false);
    // It needs a pause before the next one
    udelay(20);
}

static u16 mii_read(struct nic* nic, u32 reg) {
    if (to_rtl(nic)->flags & CHIP_GATE)
        return rtl_phy_read(nic, rtl_phy_mii(reg));

    nic_outl(nic, PHY_ACCESS, reg << 16);

    u16 value = wait_flag(nic, PHY_ACCESS, true);

    udelay(20);

    return value;
}

bool rtl_wait(struct nic* nic, u32 reg, u32 mask, u32 value, u32 ms) {
    for (u32 i = 0; i <= ms; i++) {
        u32 now = reg % 4 ? nic_inb(nic, reg) : nic_inl(nic, reg);

        if ((now & mask) == value) return true;

        timer_sleep_ms(1);
    }

    return false;
}

// Up and down ----------------------------------------------------------------------------------

bool rtl_reset(struct nic* nic) {
    nic_outb(nic, CHIP_CMD, CMD_RESET);

    return rtl_wait(nic, CHIP_CMD, CMD_RESET, 0, 100);
}

static void interrupt_off(struct nic* nic) {
    if (is_8125(to_rtl(nic)))
        nic_outl(nic, IMR_8125, 0);
    else
        nic_outw(nic, IMR, 0);
}

void rtl_set_mac(struct nic* nic, const u8* address) {
    u32 low, high = 0;

    memcpy(&low, address, 4);
    memcpy(&high, address + 4, 2);
    nic_outb(nic, EE_CMD, EE_UNLOCK);
    nic_outl(nic, MAC0 + 4, high);
    nic_outl(nic, MAC0, low);
    nic_outb(nic, EE_CMD, 0);
}

static void rtl_set_rx_mode(struct nic* nic) {
    struct net_device* dev = nic->dev;
    struct netdev_hw_addr* entry;
    u32 hash[2] = { 0 };
    u32 mode = RX_OWN | RX_BROADCAST | RX_MULTICAST;

    if (dev->flags & IFF_PROMISC)
        mode |= RX_ALL;

    if (dev->flags & (IFF_PROMISC | IFF_ALLMULTI)) {
        hash[0] = hash[1] = ~0U;
    } else {
        spin_lock_bh(&dev->addr_lock);

        list_for_each_entry(entry, &dev->mc_list, node) {
            u32 bit = ether_crc(entry->addr) >> 26;

            hash[bit / 32] |= 1U << bit % 32;
        }

        spin_unlock_bh(&dev->addr_lock);
    }

    // Chips for PCI Express have the bytes the other way round
    if (to_rtl(nic)->chip >= RTL8168) {
        u32 first = hash[0];

        hash[0] = __builtin_bswap32(hash[1]);
        hash[1] = __builtin_bswap32(first);
    }

    nic_outl(nic, MAR0 + 4, hash[1]);
    nic_outl(nic, MAR0, hash[0]);
    nic_outl(nic, RX_CONFIG, (nic_inl(nic, RX_CONFIG) & ~RX_FILTER) | mode);
}

static void rtl_stop(struct nic* nic) {
    struct r8169* rtl = to_rtl(nic);

    interrupt_off(nic);
    nic_outl(nic, RX_CONFIG, nic_inl(nic, RX_CONFIG) & ~RX_FILTER);

    if (is_8125(rtl)) {
        rtl8125_stop(rtl);
        return;
    }

    if (rtl->flags & CHIP_GATE)
        nic_outl(nic, MISC, nic_inl(nic, MISC) | MISC_RX_GATE);
    if (rtl->flags & CHIP_POLL)
        rtl_wait(nic, TX_POLL, TX_POLL_NORMAL, 0, 40);
    if (rtl->flags & CHIP_STOP)
        nic_outb(nic, CHIP_CMD, CMD_STOP | CMD_TX | CMD_RX);
    if (rtl->flags & CHIP_EMPTY)
        rtl_wait(nic, TX_CONFIG, TX_CONFIG_EMPTY, TX_CONFIG_EMPTY, 40);

    timer_sleep_ms(1);

    if (!rtl_reset(nic))
        pr_warn("%s: cannot be reset\n", nic->dev->name);

    nic_outw(nic, ISR, 0xFFFF);
}

// Takes the card from the firmware, which can use it while the computer is off
static void leave_out_of_band(struct nic* nic) {
    nic_outb(nic, MCU, nic_inb(nic, MCU) & ~MCU_OUT_OF_BAND);
    rtl_mac_change(nic, 0xE8DE, 0x4000, 0);
    rtl_wait(nic, MCU, MCU_LISTS_READY, MCU_LISTS_READY, 5);
    rtl_mac_change(nic, 0xE8DE, 0, 0x8000);
    rtl_wait(nic, MCU, MCU_LISTS_READY, MCU_LISTS_READY, 5);
}

static void start_phy(struct r8169* rtl) {
    struct nic* nic = &rtl->nic;

    if (rtl->chip == RTL8139CP) return;     // starts on its own

    if (rtl->flags & CHIP_POWER)
        nic_outb(nic, PM_CONTROL, nic_inb(nic, PM_CONTROL) | (rtl->flags & CHIP_GATE ? 0xC0 : 0x80));

    // The registers have several pages, and the firmware may have left another one
    if (!(rtl->flags & CHIP_GATE))
        mii_write(nic, 0x1F, 0);

    mii_write(nic, MII_BMCR, mii_read(nic, MII_BMCR) & ~BMCR_POWER_DOWN);
    mii_write(nic, MII_ADVERTISE, mii_read(nic, MII_ADVERTISE) | ADVERTISE_FAST | ADVERTISE_PAUSE);

    if (!(rtl->flags & CHIP_FAST))
        mii_write(nic, MII_CTRL1000, mii_read(nic, MII_CTRL1000) | ADVERTISE_1000);

    mii_write(nic, MII_BMCR, BMCR_AUTO | BMCR_RESTART);
}

static void set_ring(struct nic* nic, u32 reg, u64 address) {
    nic_outl(nic, reg + 4, address >> 32);
    nic_outl(nic, reg, address);
}

static u32 rx_status(struct nic* nic, u32 i) {
    // 16 KB are one more than fits
    u32 size = nic->rx.size > DESC_LENGTH ? DESC_LENGTH : nic->rx.size;

    return DESC_OWN | (i == nic->rx.count - 1 ? DESC_END : 0) | size;
}

static void fill_rx_ring(struct nic* nic) {
    struct rtl_desc* ring = nic->rx_ring;

    for (u32 i = 0; i < nic->rx.count; i++) {
        ring[i].address = nic_buffer_dma(&nic->rx, i);
        ring[i].status = rx_status(nic, i);
    }
}

static int start_8168(struct r8169* rtl) {
    struct nic* nic = &rtl->nic;
    bool cplus = rtl->chip == RTL8139CP;
    u32 mode = CPLUS_TX | CPLUS_MRW | CPLUS_RX_CHECK | (rtl->flags & CHIP_OLD || cplus ? CPLUS_RX : 0);

    if (!rtl_reset(nic)) return -EIO;

    if (rtl->chip == RTL8168 && !(rtl->flags & CHIP_OLD))
        mode |= CPLUS_NO_STATS;
    if (rtl->flags & CHIP_GATE)
        leave_out_of_band(nic);

    // Has to be the first one: other registers mean something else before
    nic_outw(nic, CPLUS_CMD, mode);
    rtl_set_mac(nic, nic->dev->dev_addr);
    set_ring(nic, RX_RING, nic->rx_dma);
    set_ring(nic, TX_RING, nic->tx_dma);

    if (rtl->flags & CHIP_GATE)
        nic_outl(nic, MISC, nic_inl(nic, MISC) & ~MISC_RX_GATE);

    if (!cplus) {
        nic_outw(nic, RX_MAX_SIZE, nic->rx.size);
        nic_outw(nic, INT_MITIGATION, 0);
    }

    nic_outb(nic, TX_MAX_SIZE, 16);
    // Some chips ignore the settings while it is off, and others the ring
    nic_outb(nic, CHIP_CMD, CMD_TX | CMD_RX);
    nic_outl(nic, TX_CONFIG, TX_CONFIG_NORMAL);
    nic_outl(nic, RX_CONFIG, cplus ? RX_CONFIG_8139 : rtl->flags & CHIP_GATE ? RX_CONFIG_8168G : RX_CONFIG_8168);
    start_phy(rtl);

    return 0;
}

static int rtl_start(struct nic* nic) {
    struct r8169* rtl = to_rtl(nic);

    interrupt_off(nic);
    fill_rx_ring(nic);

    int error = is_8125(rtl) ? rtl8125_start(rtl) : start_8168(rtl);

    if (error) return error;

    rtl_set_rx_mode(nic);

    return 0;
}

static void rtl_check_link(struct nic* nic) {
    struct r8169* rtl = to_rtl(nic);

    if (rtl->chip == RTL8139CP) {
        u8 media = nic_inb(nic, MEDIA_8139);

        nic_set_link(nic, !(media & MEDIA_NO_LINK), media & MEDIA_10 ? 10 : 100,
                     nic_inw(nic, BMCR_8139) & BMCR_8139_DUPLEX);
        return;
    }

    u32 status = is_8125(rtl) ? nic_inw(nic, PHY_STATUS) : nic_inb(nic, PHY_STATUS);
    int speed = status & STATUS_2500 ? 2500 : status & STATUS_1000 ? 1000 : status & STATUS_100 ? 100 : 10;

    nic_set_link(nic, status & STATUS_LINK, speed, status & STATUS_DUPLEX);
}

// Packets --------------------------------------------------------------------------------------

static bool rtl_interrupt(struct nic* nic) {
    bool new = is_8125(to_rtl(nic));
    u32 events = new ? nic_inl(nic, ISR_8125) : nic_inw(nic, ISR);

    // All bits are set if it is gone
    if (!(events & EVENTS) || (events & 0xFFFF) == 0xFFFF || !nic->running) return false;

    interrupt_off(nic);

    if (new)
        nic_outl(nic, ISR_8125, events);
    else
        nic_outw(nic, ISR, events);

    if (events & EVENT_LINK)
        __atomic_store_n(&nic->link_changed, true, __ATOMIC_RELEASE);

    if (events & EVENT_ERROR) {
        pr_warn("%s: error on the bus, resetting it\n", nic->dev->name);
        nic_reset_later(nic);
    }

    return true;
}

static void rtl_interrupt_on(struct nic* nic) {
    if (is_8125(to_rtl(nic)))
        nic_outl(nic, IMR_8125, EVENTS);
    else
        nic_outw(nic, IMR, EVENTS);
}

static void send_now(struct nic* nic) {
    struct r8169* rtl = to_rtl(nic);

    if (is_8125(rtl))
        nic_outw(nic, TX_POLL_8125, 1);
    else
        nic_outb(nic, rtl->chip == RTL8139CP ? TX_POLL_8139 : TX_POLL, TX_POLL_NORMAL);
}

static bool is_checked(u32 status) {
    u32 kind = status & (DESC_KIND | DESC_BAD_IP | DESC_BAD_TCP | DESC_BAD_UDP);

    // The bit of the other protocol means nothing
    return (kind & ~DESC_BAD_UDP) == DESC_TCP || (kind & ~DESC_BAD_TCP) == DESC_UDP;
}

static void receive(struct nic* nic, u32 i, u32 status) {
    u32 pieces = status & (DESC_FIRST | DESC_LAST);

    if (to_rtl(nic)->chip == RTL8139CP)
        status = (status & 0x0FFF) | (status & 0x0FFFE000) << 1;

    u32 length = status & DESC_LENGTH;

    // One that does not fit into a buffer comes in several pieces
    if ((status & DESC_ERROR) || pieces != (DESC_FIRST | DESC_LAST) || length < FCS_LEN) {
        dev_stat_inc(nic->dev, rx_errors);
        return;
    }

    nic_receive(nic, nic_buffer(&nic->rx, i), length - FCS_LEN, is_checked(status));
}

static int rtl_poll(struct nic* nic, int budget) {
    struct rtl_desc* rx = nic->rx_ring;
    struct rtl_desc* tx = nic->tx_ring;
    u32 next = __atomic_load_n(&nic->tx_next, __ATOMIC_ACQUIRE);
    u32 before = nic->tx_clean;
    int work = 0;

    while (nic->tx_clean != next) {
        if (__atomic_load_n(&tx[nic_tx_oldest(nic)].status, __ATOMIC_ACQUIRE) & DESC_OWN) break;

        nic_tx_done(nic);
    }

    if (nic->tx_clean != before) {
        nic_tx_wake(nic, nic->tx_count / 4);

        // Some chips miss the order to send if it comes at the wrong moment
        if (nic->tx_clean != next)
            send_now(nic);
    }

    while (work < budget) {
        u32 i = nic->rx_next;
        u32 status = __atomic_load_n(&rx[i].status, __ATOMIC_ACQUIRE);

        if (status & DESC_OWN) break;

        receive(nic, i, status);
        rx[i].vlan = 0;
        __atomic_store_n(&rx[i].status, rx_status(nic, i), __ATOMIC_RELEASE);
        nic->rx_next = (i + 1) % nic->rx.count;
        work++;
    }

    return work;
}

#define UDP_PORT_PTP 319            // and the one after it
#define PTP_MIN_LENGTH 47           // with the UDP header

// The RTL8125 stops working after short packets for the exact time over UDP
static u32 min_length(struct nic* nic, const struct sk_buff* skb) {
    const u8* data = skb->data;
    u32 udp = 0;

    if (!is_8125(to_rtl(nic)) || skb->len >= NIC_SHORT - PTP_MIN_LENGTH || skb->len < ETH_HLEN + 28) return ETH_ZLEN;

    if (get_be16(data + 12) == ETH_P_IP && data[ETH_HLEN + 9] == IPPROTO_UDP)
        udp = ETH_HLEN + (data[ETH_HLEN] & 15) * 4;
    else if (get_be16(data + 12) == ETH_P_IPV6 && data[ETH_HLEN + 6] == IPPROTO_UDP)
        udp = ETH_HLEN + 40;

    if (!udp || udp + 8 > skb->len || (get_be16(data + udp + 2) & ~1) != (UDP_PORT_PTP & ~1)) return ETH_ZLEN;

    return udp + PTP_MIN_LENGTH > ETH_ZLEN ? udp + PTP_MIN_LENGTH : ETH_ZLEN;
}

static netdev_tx_t rtl_xmit(struct nic* nic, struct sk_buff* skb) {
    u32 slot = nic->tx_next % nic->tx_count;
    struct rtl_desc* desc = &((struct rtl_desc*)nic->tx_ring)[slot];
    u64 dma;
    u32 length = nic_tx_map(nic, skb, 0, min_length(nic, skb), &dma);

    if (!length) return NETDEV_TX_OK;

    desc->address = dma;
    desc->vlan = 0;
    __atomic_store_n(&desc->status, DESC_OWN | DESC_FIRST | DESC_LAST | (slot == nic->tx_count - 1 ? DESC_END : 0) |
                     length, __ATOMIC_RELEASE);
    nic_tx_advance(nic, 1, 1);
    // The card must see the descriptor first
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    send_now(nic);

    return NETDEV_TX_OK;
}

// Finding cards --------------------------------------------------------------------------------

static const struct nic_ops rtl_ops = {
    .name = "r8169", .rx_desc = sizeof(struct rtl_desc), .tx_desc = sizeof(struct rtl_desc), .start = rtl_start,
    .stop = rtl_stop, .interrupt = rtl_interrupt, .interrupt_on = rtl_interrupt_on, .poll = rtl_poll,
    .check_link = rtl_check_link, .xmit = rtl_xmit, .set_rx_mode = rtl_set_rx_mode, .set_mac = rtl_set_mac,
};

static bool identify(struct r8169* rtl) {
    u32 config = nic_inl(&rtl->nic, TX_CONFIG);
    // Later chips use more bits, and must not be taken for older ones
    bool new = (config & CHIP_MASK) >= 0x60000000 && (config & CHIP_MASK) < 0x74000000;

    for (u32 i = 0; config != ~0U && i < sizeof(chips) / sizeof(chips[0]); i++) {
        if ((config & (new ? CHIP_MASK_8125 : CHIP_MASK)) != chips[i].id) continue;

        rtl->chip = chips[i].chip;
        rtl->flags = chips[i].flags;
        rtl->nic.model = chips[i].name;

        return true;
    }

    pr_warn("r8169 %s: this chip is not supported, please report the number 0x%08x\n", rtl->nic.pdev->dev.name, config);

    return false;
}

// Memory if there is some, else ports
static int find_registers(struct pci_dev* pdev) {
    for (int i = 0; i < PCI_BARS; i++) {
        if (pdev->areas[i].flags & IORESOURCE_MEM) return i;
    }

    return 0;
}

static int rtl_probe(struct pci_dev* pdev) {
    // The other chips with this number are the RTL8139, which has no rings
    if (pdev->device == 0x8139 && pdev->revision < 0x20) return -ENODEV;

    struct nic* nic = nic_alloc(pdev, &rtl_ops, sizeof(struct r8169), find_registers(pdev));

    if (!nic) return -ENOMEM;

    struct r8169* rtl = to_rtl(nic);
    u8 address[ETH_ALEN];

    if (!identify(rtl)) {
        nic_free(nic);
        return -ENODEV;
    }

    interrupt_off(nic);

    if (is_8125(rtl)) {
        nic->dev->max_mtu = 9000;
        rtl8125_prepare(rtl);
    }

    for (int i = 0; i < ETH_ALEN; i++)
        address[i] = nic_inb(nic, (is_8125(rtl) ? MAC0_BACKUP : MAC0) + i);

    // Not every board has the copy
    for (int i = 0; i < ETH_ALEN && !is_valid_ether_addr(address); i++)
        address[i] = nic_inb(nic, MAC0 + i);

    nic_set_address(nic, address);

    // On PCI, only some boards can reach memory above 4 GiB
    if (rtl->chip < RTL8168)
        nic->dma_mask = DMA_BIT_MASK(32);

    if (rtl->chip == RTL8139CP)
        nic->rx_max = nic->tx_count = 64;

    int error = nic_register(nic);

    if (error)
        nic_free(nic);

    return error;
}

static const struct pci_device_id rtl_ids[] = {
    { 0x10EC, 0x8125, 0, 0 }, { 0x10EC, 0x8168, 0, 0 }, { 0x10EC, 0x8161, 0, 0 }, { 0x10EC, 0x8162, 0, 0 },
    { 0x10EC, 0x8136, 0, 0 }, { 0x10EC, 0x8167, 0, 0 }, { 0x10EC, 0x8169, 0, 0 }, { 0x10EC, 0x8139, 0, 0 },
    { 0x10EC, 0x3000, 0, 0 }, { 0x10EC, 0x2502, 0, 0 }, { 0x10EC, 0x2600, 0, 0 }, { 0x10FF, 0x8168, 0, 0 },
    { 0x1186, 0x4300, 0, 0 }, { 0x1186, 0x4302, 0, 0 }, { 0x1259, 0xC107, 0, 0 }, { 0x16EC, 0x0116, 0, 0 }, { 0 }
};

static struct pci_driver rtl_driver = {
    .name = "r8169", .id_table = rtl_ids, .probe = rtl_probe, .remove = nic_remove, .shutdown = nic_shutdown,
};

static int rtl_init(void) {
    return pci_register_driver(&rtl_driver);
}

device_initcall(rtl_init);

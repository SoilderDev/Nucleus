#include "e1000.h"
#include <nucleus/errno.h>
#include <nucleus/stdio.h>
#include <nucleus/arch/io.h>
#include <nucleus/mem/dma.h>
#include <nucleus/time/timer.h>

// What all cards from Intel with 1 Gbit/s have in common: the reset, the transceiver, filters
// for addresses, and interrupts

#define MANC              0x5820
#define MANC_ARP          0x2000
#define KABGTXD           0x3004
#define KABGTXD_BIAS      0x00050000
#define IO_ADDRESS        0         // ports that lead to all registers
#define IO_DATA           4

#define MTA_LONG  128               // registers, of 32 bits
#define MTA_SHORT 32

static bool is_chipset(const struct e1000* hw) {
    return hw->chip >= E1000_ICH9 && hw->chip <= E1000_SPT;
}

static bool wait_register(struct nic* nic, u32 reg, u32 mask, u32 value, u32 ms) {
    for (u32 i = 0; i <= ms; i++) {
        if ((nic_inl(nic, reg) & mask) == value) return true;

        timer_sleep_ms(1);
    }

    return false;
}

// The transceiver ------------------------------------------------------------------------------

// The firmware uses it as well, for remote management
static u32 phy_bit(struct nic* nic) {
    static const u8 bits[4] = { 0x02, 0x04, 0x20, 0x40 };

    return bits[STATUS_PORT(nic_inl(nic, STATUS))];
}

static void unlock_swsm(struct nic* nic) {
    nic_outl(nic, SWSM, nic_inl(nic, SWSM) & ~SWSM_BOTH);
}

static bool lock_swsm(struct nic* nic) {
    // Reading it takes the first one
    wait_register(nic, SWSM, SWSM_SMBI, 0, 50);

    for (int i = 0; i < 50; i++) {
        nic_outl(nic, SWSM, nic_inl(nic, SWSM) | SWSM_SWESMBI);

        if (nic_inl(nic, SWSM) & SWSM_SWESMBI) return true;

        timer_sleep_ms(1);
    }

    unlock_swsm(nic);

    return false;
}

static bool lock_phy(struct e1000* hw) {
    struct nic* nic = &hw->nic;

    if (is_chipset(hw) || hw->chip == E1000_82574) {
        if (is_chipset(hw) && !wait_register(nic, EXTCNF_CTRL, EXTCNF_SWFLAG, 0, 200)) return false;

        for (int i = 0; i < 1000; i++) {
            nic_outl(nic, EXTCNF_CTRL, nic_inl(nic, EXTCNF_CTRL) | EXTCNF_SWFLAG);

            if (nic_inl(nic, EXTCNF_CTRL) & EXTCNF_SWFLAG) return true;

            timer_sleep_ms(1);
        }

        return false;
    }

    if (hw->chip < IGB_82575) return true;

    u32 bit = phy_bit(nic);

    for (int i = 0; i < 100; i++) {
        if (!lock_swsm(nic)) return false;

        u32 sync = nic_inl(nic, SW_FW_SYNC);
        bool mine = !(sync & (bit | bit << 16));

        if (mine)
            nic_outl(nic, SW_FW_SYNC, sync | bit);

        unlock_swsm(nic);

        if (mine) return true;

        timer_sleep_ms(5);
    }

    return false;
}

static void unlock_phy(struct e1000* hw) {
    struct nic* nic = &hw->nic;

    if (is_chipset(hw) || hw->chip == E1000_82574) {
        nic_outl(nic, EXTCNF_CTRL, nic_inl(nic, EXTCNF_CTRL) & ~EXTCNF_SWFLAG);
    } else if (hw->chip >= IGB_82575 && lock_swsm(nic)) {
        nic_outl(nic, SW_FW_SYNC, nic_inl(nic, SW_FW_SYNC) & ~phy_bit(nic));
        unlock_swsm(nic);
    }
}

// Returns the value, or -1
static int access_phy(struct nic* nic, int phy, u32 reg, u32 command) {
    u32 answer = 0;

    nic_outl(nic, MDIC, command | phy << 21 | reg << 16);

    for (int i = 0; i < 100 && !(answer & MDIC_READY); i++) {
        udelay(50);
        answer = nic_inl(nic, MDIC);
    }

    // Some chips need a pause before the next one
    udelay(100);

    return (answer & (MDIC_READY | MDIC_ERROR)) == MDIC_READY ? (int)(answer & 0xFFFF) : -1;
}

static int phy_read(struct e1000* hw, u32 reg) {
    return access_phy(&hw->nic, hw->phy, reg, MDIC_READ);
}

static void phy_write(struct e1000* hw, u32 reg, u16 value) {
    access_phy(&hw->nic, hw->phy, reg, MDIC_WRITE | value);
}

static void find_phy(struct e1000* hw) {
    static const u8 numbers[] = { 1, 2, 0 };

    for (u32 i = 0; i < sizeof(numbers); i++) {
        int id = access_phy(&hw->nic, numbers[i], MII_PHYSID1, MDIC_READ);

        if (id > 0 && id != 0xFFFF) {
            hw->phy = numbers[i];
            return;
        }
    }
}

// Returns whether something has changed
static bool offer(struct e1000* hw, u32 reg, u16 bits) {
    int value = phy_read(hw, reg);

    if (value < 0 || (value & bits) == bits) return false;

    phy_write(hw, reg, value | bits);

    return true;
}

static bool offer_2500(struct e1000* hw) {
    phy_write(hw, MII_MMD_CTRL, MMD_AN);
    phy_write(hw, MII_MMD_DATA, MMD_AN_2500);
    phy_write(hw, MII_MMD_CTRL, MMD_AN | MMD_IS_DATA);

    bool changed = offer(hw, MII_MMD_DATA, ADVERTISE_2500);

    phy_write(hw, MII_MMD_CTRL, 0);

    return changed;
}

// It works on its own after the power was switched on. But another system may have switched it
// off, or limited the speed to save power.
void e1000_start_phy(struct e1000* hw) {
    struct nic* nic = &hw->nic;

    nic_outl(nic, CTRL, (nic_inl(nic, CTRL) & ~(CTRL_FORCE | CTRL_ILOS | CTRL_LRST | CTRL_VME)) | CTRL_SLU |
             (hw->chip == E1000_82540 ? CTRL_ASDE : 0));

    if (hw->chip >= IGB_82580)
        nic_outl(nic, PHPM, nic_inl(nic, PHPM) & ~PHPM_GO_LINKD);

    if (!lock_phy(hw)) {
        pr_warn("%s: the firmware does not let go of the transceiver\n", nic->dev->name);
        return;
    }

    if (hw->phy < 0)
        find_phy(hw);

    int control = hw->phy < 0 ? -1 : phy_read(hw, MII_BMCR);

    if (control >= 0) {
        bool changed = !(control & BMCR_AUTO) || (control & (BMCR_POWER_DOWN | BMCR_ISOLATE));

        if (control & BMCR_POWER_DOWN) {
            phy_write(hw, MII_BMCR, control & ~BMCR_POWER_DOWN);
            timer_sleep_ms(1);
        }

        changed |= offer(hw, MII_ADVERTISE, ADVERTISE_FAST);
        changed |= offer(hw, MII_CTRL1000, ADVERTISE_1000);

        if (hw->chip == IGC_I225)
            changed |= offer_2500(hw);

        if (changed || !(nic_inl(nic, STATUS) & STATUS_LU))
            phy_write(hw, MII_BMCR, BMCR_AUTO | BMCR_RESTART);
    } else {
        pr_warn("%s: the transceiver does not answer\n", nic->dev->name);
    }

    unlock_phy(hw);
}

// Reset ----------------------------------------------------------------------------------------

// Old chips cannot answer to a write that resets them, but there is another way in
static bool reset_with_ports(struct nic* nic, u32 control) {
    for (int i = 1; i < PCI_BARS; i++) {
        struct pci_area* area = &nic->pdev->areas[i];

        if (!(area->flags & IORESOURCE_IO)) continue;

        outl(area->start + IO_ADDRESS, CTRL);
        outl(area->start + IO_DATA, control);

        return true;
    }

    return false;
}

int e1000_reset(struct e1000* hw) {
    struct nic* nic = &hw->nic;
    bool pcie = hw->chip != E1000_82540;

    if (pcie) {
        nic_outl(nic, CTRL, nic_inl(nic, CTRL) | CTRL_NO_MASTER);
        wait_register(nic, STATUS, STATUS_MASTER, 0, 80);
    }

    nic_outl(nic, IMC, ~0U);
    nic_outl(nic, RCTL, 0);
    nic_outl(nic, TCTL, TCTL_PSP);
    nic_inl(nic, STATUS);
    timer_sleep_ms(10);

    // The firmware must not be in the middle of something
    if ((is_chipset(hw) || hw->chip == E1000_82574) && !lock_phy(hw))
        pr_warn("%s %s: the firmware does not let go of the card\n", nic->ops->name, nic->pdev->dev.name);

    u32 control = nic_inl(nic, CTRL) | (hw->chip == IGC_I225 ? CTRL_DEV_RST : CTRL_RST);

    if (hw->chip != E1000_82540 || !reset_with_ports(nic, control))
        nic_outl(nic, CTRL, control);

    // It does not answer at first
    timer_sleep_ms(20);

    if (pcie && !is_chipset(hw))
        wait_register(nic, EECD, EECD_READ_DONE, EECD_READ_DONE, 20);

    if (nic_inl(nic, STATUS) == ~0U) return -EIO;

    if (is_chipset(hw))
        nic_outl(nic, KABGTXD, nic_inl(nic, KABGTXD) | KABGTXD_BIAS);
    else if (hw->chip == E1000_82574)
        unlock_phy(hw);
    else if (hw->chip == E1000_82540)
        nic_outl(nic, MANC, nic_inl(nic, MANC) & ~MANC_ARP);

    nic_outl(nic, IMC, ~0U);
    nic_inl(nic, ICR);

    return 0;
}

// Addresses --------------------------------------------------------------------------------------

void e1000_set_mac(struct nic* nic, const u8* address) {
    u32 low, high = 0;

    memcpy(&low, address, 4);
    memcpy(&high, address + 4, 2);
    nic_outl(nic, RAH, 0);
    nic_outl(nic, RAL, low);
    nic_outl(nic, RAH, high | RAH_VALID);
}

void e1000_set_rx_mode(struct nic* nic) {
    struct net_device* dev = nic->dev;
    struct netdev_hw_addr* entry;
    u32 mode = nic_inl(nic, RCTL) & ~(RCTL_UPE | RCTL_MPE);
    u32 count = is_chipset(to_e1000(nic)) ? MTA_SHORT : MTA_LONG;
    u32 shift = count == MTA_SHORT ? 2 : 4;
    u32 table[MTA_LONG] = { 0 };

    if (dev->flags & IFF_PROMISC)
        mode |= RCTL_UPE | RCTL_MPE;
    if (dev->flags & IFF_ALLMULTI)
        mode |= RCTL_MPE;

    spin_lock_bh(&dev->addr_lock);

    list_for_each_entry(entry, &dev->mc_list, node) {
        u32 hash = (entry->addr[4] >> (8 - shift) | entry->addr[5] << shift) % (count * 32);

        table[hash / 32] |= 1U << hash % 32;
    }

    spin_unlock_bh(&dev->addr_lock);

    for (u32 i = 0; i < count; i++)
        nic_outl(nic, MTA + i * 4, table[i]);

    nic_outl(nic, RCTL, mode);
}

// Interrupts -------------------------------------------------------------------------------------

void e1000_check_link(struct nic* nic) {
    u32 status = nic_inl(nic, STATUS);
    int speed = status & STATUS_1000 ? 1000 : status & STATUS_100 ? 100 : 10;

    if (to_e1000(nic)->chip == IGC_I225 && speed == 1000 && (status & STATUS_2500))
        speed = 2500;

    nic_set_link(nic, status & STATUS_LU, speed, status & STATUS_FD);
}

bool e1000_interrupt(struct nic* nic) {
    u32 causes = nic_inl(nic, ICR);

    // All bits are set if it is gone
    if (!(causes & INTERRUPTS) || causes == ~0U || !nic->running) return false;

    nic_outl(nic, IMC, ~0U);

    if (causes & INT_LINK)
        __atomic_store_n(&nic->link_changed, true, __ATOMIC_RELEASE);

    return true;
}

void e1000_interrupt_on(struct nic* nic) {
    nic_outl(nic, IMS, INTERRUPTS);
}

u32 e1000_missed(struct nic* nic) {
    return nic_inl(nic, MPC);
}

// Finding cards -------------------------------------------------------------------------------------

int e1000_probe_id(struct pci_dev* pdev, const struct nic_ops* ops, const struct e1000_id* ids, u32 max_mtu) {
    while (ids->device && ids->device != pdev->device)
        ids++;

    if (!ids->device) return -ENODEV;

    struct nic* nic = nic_alloc(pdev, ops, sizeof(struct e1000), 0);

    if (!nic) return -ENOMEM;

    struct e1000* hw = to_e1000(nic);
    u32 address[2];

    hw->chip = ids->chip;
    hw->phy = -1;
    nic->model = ids->name;
    // With MSI-X, each kind of interrupt would need its own
    nic->irq_types = PCI_IRQ_MSI | PCI_IRQ_INTX;
    nic->dev->max_mtu = max_mtu;
    nic->dev->features |= NETIF_F_HW_CSUM;

    int error = e1000_reset(hw);

    if (error) {
        pr_err("%s %s: cannot be reset\n", ops->name, pdev->dev.name);
        nic_free(nic);
        return error;
    }

    // The reset has fetched it from the memory of the card
    address[0] = nic_inl(nic, RAL);
    address[1] = nic_inl(nic, RAH);
    nic_set_address(nic, (const u8*)address);
    error = nic_register(nic);

    if (error)
        nic_free(nic);

    return error;
}

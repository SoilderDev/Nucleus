#ifndef _E1000_H
#define _E1000_H

#include "nic.h"

// Registers of all cards from Intel with 1 Gbit/s and 2.5 Gbit/s, and what their drivers share

#define CTRL            0x0000
#define CTRL_NO_MASTER  0x00000004  // finishes what it does on the bus
#define CTRL_LRST       0x00000008
#define CTRL_ASDE       0x00000020  // finds the speed
#define CTRL_SLU        0x00000040  // link up
#define CTRL_ILOS       0x00000080
#define CTRL_FORCE      0x00001800  // a certain speed and duplex
#define CTRL_RST        0x04000000
#define CTRL_DEV_RST    0x20000000  // the same for the I225
#define CTRL_VME        0x40000000  // takes VLAN tags away
#define CTRL_PHY_RST    0x80000000
#define STATUS          0x0008
#define STATUS_FD       0x00000001
#define STATUS_LU       0x00000002
#define STATUS_PORT(s)  ((s) >> 2 & 3)
#define STATUS_100      0x00000040
#define STATUS_1000     0x00000080
#define STATUS_2500     0x00400000  // together with STATUS_1000
#define STATUS_MASTER   0x00080000
#define EECD            0x0010
#define EECD_READ_DONE  0x00000200
#define CTRL_EXT        0x0018
#define CTRL_EXT_LOADED 0x10000000  // for the firmware: there is a driver
#define MDIC            0x0020
#define MDIC_WRITE      0x04000000
#define MDIC_READ       0x08000000
#define MDIC_READY      0x10000000
#define MDIC_ERROR      0x40000000
#define ICR             0x00C0      // reading it clears it
#define ITR             0x00C4
#define IMS             0x00D0
#define IMC             0x00D8
#define INT_TX          0x00000001
#define INT_LINK        0x00000004
#define INT_RX_LOW      0x00000010
#define INT_RX_OVERRUN  0x00000040
#define INT_RX          0x00000080
#define INTERRUPTS      (INT_TX | INT_LINK | INT_RX_LOW | INT_RX_OVERRUN | INT_RX)
#define RCTL            0x0100
#define RCTL_EN         0x00000002
#define RCTL_UPE        0x00000008  // everything for other machines
#define RCTL_MPE        0x00000010  // all multicast addresses
#define RCTL_LPE        0x00000020  // more than 1522 bytes
#define RCTL_BAM        0x00008000  // broadcast
#define RCTL_SECRC      0x04000000  // without the checksum of the frame
#define TCTL            0x0400
#define TCTL_EN         0x00000002
#define TCTL_PSP        0x00000008  // fills short packets up
#define TCTL_NORMAL     0x0103F0F0  // collisions, only with half duplex
#define PHPM            0x0E14
#define PHPM_GO_LINKD   0x00000020
#define EXTCNF_CTRL     0x0F00
#define EXTCNF_SWFLAG   0x00000020
#define RX_BASE         0x2800      // the ring for packets that arrive
#define TX_BASE         0x3800
#define RING_LOW        0x00
#define RING_HIGH       0x04
#define RING_SIZE       0x08
#define RING_SRRCTL     0x0C
#define RING_HEAD       0x10
#define RING_TAIL       0x18
#define RING_CONTROL    0x28
#define RING_ENABLE     0x02000000
#define MPC             0x4010      // packets for which there was no buffer
#define RXCSUM          0x5000
#define RXCSUM_ALL      0x00000300
#define RXCSUM_PCSD     0x00002000
#define RLPML           0x5004
#define MTA             0x5200
#define RAL             0x5400
#define RAH             0x5404
#define RAH_VALID       0x80000000
#define WUC             0x5800
#define SWSM            0x5B50
#define SWSM_BOTH       0x00000003
#define SWSM_SMBI       0x00000001
#define SWSM_SWESMBI    0x00000002
#define SW_FW_SYNC      0x5B5C

// Registers of all transceivers for copper
#define MII_BMCR        0
#define BMCR_ISOLATE    0x0400
#define BMCR_RESTART    0x0200
#define BMCR_POWER_DOWN 0x0800
#define BMCR_AUTO       0x1000
#define MII_PHYSID1     2
#define MII_ADVERTISE   4
#define ADVERTISE_FAST  0x01E0      // 10 and 100 Mbit/s
#define MII_CTRL1000    9
#define ADVERTISE_1000  0x0200
#define MII_MMD_CTRL    13
#define MII_MMD_DATA    14
#define MMD_IS_DATA     0x4000
#define MMD_AN          7
#define MMD_AN_2500     32
#define ADVERTISE_2500  0x0080

enum e1000_chip {
    E1000_82540,                    // PCI: 82540, 82545, 82546, 82541, 82547
    E1000_82571,                    // 82571, 82572
    E1000_82574,                    // 82573, 82574, 82583
    E1000_ICH9,                     // part of the chipset, with a transceiver outside: 82567
    E1000_PCH,                      // 82577, 82578, 82579
    E1000_LPT,                      // I217, I218
    E1000_SPT,                      // I219
    IGB_82575, IGB_82576, IGB_82580,    // the last one is also for the I350
    IGB_I210,
    IGC_I225,
};

struct e1000 {
    struct nic nic;
    enum e1000_chip chip;
    int phy;                        // number of the transceiver, or -1
};

struct e1000_id {
    u16 device;
    u8 chip;
    cstr name;
};

static inline struct e1000* to_e1000(struct nic* nic) {
    return container_of(nic, struct e1000, nic);
}

int e1000_reset(struct e1000* hw);
void e1000_start_phy(struct e1000* hw);
// Parts of struct nic_ops
void e1000_set_mac(struct nic* nic, const u8* address);
void e1000_set_rx_mode(struct nic* nic);
void e1000_check_link(struct nic* nic);
bool e1000_interrupt(struct nic* nic);
void e1000_interrupt_on(struct nic* nic);
u32 e1000_missed(struct nic* nic);
// Everything that probe() does
int e1000_probe_id(struct pci_dev* pdev, const struct nic_ops* ops, const struct e1000_id* ids, u32 max_mtu);

#endif // _E1000_H

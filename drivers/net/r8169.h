#ifndef _R8169_H
#define _R8169_H

#include "nic.h"

// Registers of Realtek cards

#define MAC0            0x00
#define MAR0            0x08        // filter for multicast addresses, 8 bytes
#define TX_RING         0x20
#define TX_POLL         0x38        // 8169 and later
#define CHIP_CMD        0x37
#define CMD_TX          0x04
#define CMD_RX          0x08
#define CMD_RESET       0x10
#define CMD_STOP        0x80
#define IMR             0x3C
#define ISR             0x3E
#define TX_CONFIG       0x40        // with the kind of chip in the upper bits
#define TX_CONFIG_EMPTY 0x800
#define TX_CONFIG_NORMAL 0x03000700
#define RX_CONFIG       0x44
#define RX_ALL          0x01
#define RX_OWN          0x02
#define RX_MULTICAST    0x04
#define RX_BROADCAST    0x08
#define RX_FILTER       0x3F
#define EE_CMD          0x50
#define EE_UNLOCK       0xC0        // the registers with settings
#define CONFIG2         0x53
#define CONFIG2_CLKREQ  0x80
#define CONFIG5         0x56
#define CSI_DATA        0x64
#define CSI_ADDRESS     0x68
#define PHY_ACCESS      0x60
#define PHY_STATUS      0x6C
#define STATUS_DUPLEX   0x0001
#define STATUS_LINK     0x0002
#define STATUS_10       0x0004
#define STATUS_100      0x0008
#define STATUS_1000     0x0010
#define STATUS_2500     0x0400
#define PM_CONTROL      0x6F        // power for the part with the plug
#define PCIE_PHY        0x80
#define MAC_OCP         0xB0        // more registers behind these two
#define PHY_OCP         0xB8
#define MCU             0xD3
#define MCU_LISTS_READY 0x02
#define MCU_RX_EMPTY    0x10
#define MCU_TX_EMPTY    0x20
#define MCU_OUT_OF_BAND 0x80        // the card works for the firmware
#define RX_MAX_SIZE     0xDA
#define CPLUS_CMD       0xE0
#define CPLUS_RX_CHECK  0x20
#define INT_MITIGATION  0xE2
#define RX_RING         0xE4
#define TX_MAX_SIZE     0xEC
#define MISC            0xF0
#define MISC_RX_GATE    0x00080000  // nothing arrives while it is set

#define IMR_8125        0x38
#define ISR_8125        0x3C
#define TX_POLL_8125    0x90
#define MAC0_BACKUP     0x19E0

// Registers of all transceivers for copper
#define MII_BMCR        0
#define BMCR_RESTART    0x0200
#define BMCR_POWER_DOWN 0x0800
#define BMCR_AUTO       0x1000
#define BMCR_RESET      0x8000
#define MII_ADVERTISE   4
#define ADVERTISE_FAST  0x01E0      // 10 and 100 Mbit/s
#define ADVERTISE_PAUSE 0x0C00
#define MII_CTRL1000    9
#define ADVERTISE_1000  0x0300

enum r8169_chip { RTL8139CP, RTL8169, RTL8168, RTL8125A, RTL8125B };

struct r8169 {
    struct nic nic;
    enum r8169_chip chip;
    u32 flags;                      // CHIP_* in r8169.c
};

// More registers of the 8168G and later
void rtl_mac_write(struct nic* nic, u32 reg, u16 value);
u16 rtl_mac_read(struct nic* nic, u32 reg);
void rtl_mac_change(struct nic* nic, u32 reg, u16 clear, u16 set);
void rtl_phy_write(struct nic* nic, u32 reg, u16 value);
u16 rtl_phy_read(struct nic* nic, u32 reg);
void rtl_phy_change(struct nic* nic, u32 reg, u16 clear, u16 set);
static inline u32 rtl_phy_mii(u32 reg) { return 0xA400 + reg * 2; }

// Waits up to `ms` for the bits of a register. Sleeps.
bool rtl_wait(struct nic* nic, u32 reg, u32 mask, u32 value, u32 ms);
bool rtl_reset(struct nic* nic);
void rtl_set_mac(struct nic* nic, const u8* address);

// r8125.c: what an RTL8125 needs once, and after each reset
void rtl8125_prepare(struct r8169* rtl);
int rtl8125_start(struct r8169* rtl);
void rtl8125_stop(struct r8169* rtl);

#endif // _R8169_H

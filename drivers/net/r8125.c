/*
 * The order of the steps, and the numbers in the tables, are from the rge driver of OpenBSD
 * (if_rge.c):
 *
 * Copyright (c) 2019, 2020, 2023-2026
 *      Kevin Lo <kevlo@openbsd.org>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include "r8169.h"
#include <nucleus/errno.h>
#include <nucleus/stdio.h>
#include <nucleus/time/timer.h>

// Starting an RTL8125. Realtek does not explain most of its registers, so many steps are only
// known to be necessary. Corrections for the programs inside the chip (microcode), which other
// systems load from files, are left out: it works with what it has.

#define INT_CONFIG      0x34
#define INT_CONFIG1     0x7A
#define CONFIG1         0x52
#define CONFIG1_SLOW    0x10
#define TX_FETCH        0x57
#define TIMER0          0x58
#define TIMER1          0x5C
#define TIMER2          0x8C
#define TIMER3          0xF4
#define EPHY_ACCESS     0x80        // the side with the bus
#define DLL_POWER       0xD0
#define INT_DELAYS      0xA00       // up to 0xB00
#define RSS_CONTROL     0x4500
#define RX_QUEUES       0x4800
#define EEE_TX_IDLE     0x6048

#define PM_POWER        0xC0
#define MISC_BYTE       0xF2        // of MISC
#define MISC_GATE_BYTE  0x08

#define PHY_STATE       0xA420
#define PHY_STATE_LAN   3
#define PHY_ADVERTISE_2500 0xA5D4
#define ADVERTISE_2500  0x0080
#define PHY_PATCH       0xB820      // asks for permission to change its memory
#define PHY_PATCH_ASK   0x0010
#define PHY_PATCH_STATE 0xB800
#define PHY_PATCH_READY 0x0040

#define RX_CONFIG_8125A 0x40000400
#define RX_CONFIG_8125B 0x40000C00

#define FLAG 0x80000000

struct change {
    u16 reg, clear, set;
};

#define ALL 0xFFFF                  // writes a value without looking at the old one

#define COUNT(array) (sizeof(array) / sizeof((array)[0]))
#define CHANGE(function, nic, table) do {                                   \
        for (u32 n = 0; n < COUNT(table); n++)                              \
            function(nic, table[n].reg, table[n].clear, table[n].set);      \
    } while (0)

static void change_mac(struct nic* nic, u32 reg, u16 clear, u16 set) {
    if (clear == ALL)
        rtl_mac_write(nic, reg, set);
    else
        rtl_mac_change(nic, reg, clear, set);
}

static void change_phy(struct nic* nic, u32 reg, u16 clear, u16 set) {
    if (clear == ALL)
        rtl_phy_write(nic, reg, set);
    else
        rtl_phy_change(nic, reg, clear, set);
}

static bool wait_flag(struct nic* nic, u32 reg, bool set) {
    for (int i = 0; i < 1000; i++) {
        udelay(10);

        if (!!(nic_inl(nic, reg) & FLAG) == set) return true;
    }

    return false;
}

static void change_ephy(struct nic* nic, u32 reg, u16 clear, u16 set) {
    u16 value = 0;

    if (clear != ALL) {
        nic_outl(nic, EPHY_ACCESS, reg << 16);
        wait_flag(nic, EPHY_ACCESS, true);
        value = nic_inl(nic, EPHY_ACCESS);
        udelay(20);
    }

    nic_outl(nic, EPHY_ACCESS, FLAG | reg << 16 | (u16)((value & ~clear) | set));
    wait_flag(nic, EPHY_ACCESS, false);
    udelay(20);
}

// The configuration space of the card, also the part that needs other means on PCI
static void change_csi(struct nic* nic, u32 reg, u32 clear, u32 set) {
    nic_outl(nic, CSI_ADDRESS, reg | 0xF000);

    if (!wait_flag(nic, CSI_ADDRESS, true)) return;

    udelay(20);
    nic_outl(nic, CSI_DATA, (nic_inl(nic, CSI_DATA) & ~clear) | set);
    nic_outl(nic, CSI_ADDRESS, FLAG | 0xF000 | reg);
    wait_flag(nic, CSI_ADDRESS, false);
    udelay(20);
}

static void change_byte(struct nic* nic, u32 reg, u8 clear, u8 set) {
    nic_outb(nic, reg, (nic_inb(nic, reg) & ~clear) | set);
}

static bool wait_phy(struct nic* nic, u32 reg, u16 mask, u16 value, u32 ms) {
    for (u32 i = 0; i <= ms; i++) {
        if ((rtl_phy_read(nic, reg) & mask) == value) return true;

        timer_sleep_ms(1);
    }

    return false;
}

// Reset --------------------------------------------------------------------------------------

static bool stop_and_reset(struct nic* nic) {
    nic_outl(nic, RX_CONFIG, nic_inl(nic, RX_CONFIG) & ~RX_FILTER);
    change_byte(nic, MISC_BYTE, 0, MISC_GATE_BYTE);
    change_byte(nic, CHIP_CMD, 0, CMD_STOP);
    udelay(200);
    rtl_wait(nic, MCU, MCU_RX_EMPTY | MCU_TX_EMPTY, MCU_RX_EMPTY | MCU_TX_EMPTY, 150);

    // Both queues in both directions
    for (int i = 0; container_of(nic, struct r8169, nic)->chip != RTL8125A && i < 150; i++) {
        if ((nic_inw(nic, INT_MITIGATION) & 0x0103) == 0x0103) break;

        timer_sleep_ms(1);
    }

    return rtl_reset(nic);
}

static void timers_off(struct nic* nic) {
    nic_outl(nic, TIMER0, 0);
    nic_outl(nic, TIMER1, 0);
    nic_outl(nic, TIMER2, 0);
    nic_outl(nic, TIMER3, 0);
}

static void sleep_off(struct nic* nic) {
    nic_outb(nic, EE_CMD, EE_UNLOCK);
    change_byte(nic, CONFIG2, CONFIG2_CLKREQ, 0);
    change_byte(nic, CONFIG5, 0x01, 0);
    nic_outb(nic, EE_CMD, 0);
}

// The firmware can use the card while the computer is off
static bool leave_out_of_band(struct r8169* rtl) {
    struct nic* nic = &rtl->nic;

    rtl_mac_write(nic, 0xC0BC, 0x00FF);

    if (!stop_and_reset(nic)) return false;

    change_byte(nic, MCU, MCU_OUT_OF_BAND, 0);
    rtl_mac_change(nic, 0xE8DE, 0x4000, 0);
    rtl_wait(nic, MCU, MCU_LISTS_READY, MCU_LISTS_READY, 5);
    // When its memory for packets is nearly empty, and nearly full
    rtl_mac_write(nic, 0xC0AA, 0x06BE);
    rtl_mac_write(nic, 0xC0A6, (14125 + nic->dev->mtu) >> 4);
    rtl_mac_write(nic, 0xC01E, 0x5555);
    rtl_wait(nic, MCU, MCU_LISTS_READY, MCU_LISTS_READY, 5);

    // It was in deep sleep
    if (rtl_mac_read(nic, 0xD42C) & 0x0100) {
        wait_phy(nic, PHY_STATE, 7, 2, 100);
        rtl_mac_change(nic, 0xD42C, 0x0100, 0);

        if (rtl->chip != RTL8125A)
            rtl_phy_change(nic, 0xA466, 0x0001, 0);

        rtl_phy_change(nic, 0xA468, 0x000A, 0);
    }

    return true;
}

static void patch_phy(struct nic* nic, bool begin) {
    rtl_phy_change(nic, PHY_PATCH, begin ? 0 : PHY_PATCH_ASK, begin ? PHY_PATCH_ASK : 0);

    if (!wait_phy(nic, PHY_PATCH_STATE, PHY_PATCH_READY, begin ? PHY_PATCH_READY : 0, 100))
        pr_warn("r8169 %s: the transceiver does not answer\n", nic->pdev->dev.name);
}

void rtl8125_prepare(struct r8169* rtl) {
    struct nic* nic = &rtl->nic;

    if (!leave_out_of_band(rtl)) {
        pr_warn("r8169 %s: cannot be reset\n", nic->pdev->dev.name);
        return;
    }

    change_byte(nic, PM_CONTROL, 0, PM_POWER);
    rtl_phy_write(nic, rtl_phy_mii(MII_BMCR), BMCR_AUTO);
    wait_phy(nic, PHY_STATE, 7, PHY_STATE_LAN, 100);

    sleep_off(nic);
    change_byte(nic, 0xF1, 0x80, 0);
    rtl_mac_change(nic, 0xD40A, 0x0010, 0);

    // No corrections for the program of the chip
    rtl_mac_write(nic, 0xFC48, 0);

    for (u32 reg = 0xFC28; reg < 0xFC48; reg += 2)
        rtl_mac_write(nic, reg, 0);

    timer_sleep_ms(3);
    rtl_mac_write(nic, 0xFC26, 0);

    if (rtl->chip == RTL8125A && rtl_phy_read(nic, 0xC416) != 0x0500) {
        patch_phy(nic, true);
        rtl_phy_write(nic, 0xC416, 0);
        rtl_phy_write(nic, 0xC416, 0x0500);
        patch_phy(nic, false);
    }

    change_csi(nic, 0x108, 0, 0x00100000);
}

void rtl8125_stop(struct r8169* rtl) {
    struct nic* nic = &rtl->nic;

    timers_off(nic);

    if (!stop_and_reset(nic))
        pr_warn("%s: cannot be reset\n", nic->dev->name);

    rtl_mac_change(nic, 0xC0AC, 0x1F80, 0);
    nic_outl(nic, ISR_8125, ~0U);
}

// The transceiver ------------------------------------------------------------------------------

static const struct change ephy_8125a[] = {
    { 0x04, ALL, 0xD000 }, { 0x0A, ALL, 0x8653 }, { 0x23, ALL, 0xAB66 }, { 0x20, ALL, 0x9455 }, { 0x21, ALL, 0x99FF },
    { 0x29, ALL, 0xFE04 }, { 0x44, ALL, 0xD000 }, { 0x4A, ALL, 0x8653 }, { 0x63, ALL, 0xAB66 }, { 0x60, ALL, 0x9455 },
    { 0x61, ALL, 0x99FF }, { 0x69, ALL, 0xFE04 }, { 0x2A, 0x7000, 0x3000 }, { 0x19, 0x0040, 0 },
    { 0x1B, 0x7000, 0x0E00 }, { 0x02, ALL, 0x6042 }, { 0x06, ALL, 0x0014 }, { 0x6A, 0x7000, 0x3000 },
    { 0x59, 0x0040, 0 }, { 0x5B, 0x7000, 0x0E00 }, { 0x42, ALL, 0x6042 }, { 0x46, ALL, 0x0014 },
};

static const struct change ephy_8125b[] = {
    { 0x0B, ALL, 0xA908 }, { 0x1E, ALL, 0x20EB }, { 0x22, ALL, 0x0023 }, { 0x02, ALL, 0x60C2 }, { 0x29, ALL, 0xFF00 },
    { 0x4B, ALL, 0xA908 }, { 0x5E, ALL, 0x28EB }, { 0x62, ALL, 0x0023 }, { 0x42, ALL, 0x60C2 }, { 0x69, ALL, 0xFF00 },
};

// Behind 0xB87C and 0xA436 are the addresses of parameters, and their values behind the next ones
static const struct change phy_8125a[] = {
    { 0xAD4E, 0, 0x0010 }, { 0xAD16, 0x03FF, 0x03FF }, { 0xAD32, 0x003F, 0x0006 }, { 0xAC08, 0x1100, 0 },
    { 0xACC0, 0x0003, 0x0002 }, { 0xAD40, 0x00E7, 0x0044 }, { 0xAC14, 0x0080, 0 }, { 0xAC80, 0x0300, 0 },
    { 0xAC5E, 0x0007, 0x0002 }, { 0xAD4C, ALL, 0x00A8 }, { 0xAC5C, ALL, 0x01FF }, { 0xAC8A, 0x00F0, 0x0030 },
    { 0xB87C, ALL, 0x8157 }, { 0xB87E, 0xFF00, 0x0500 }, { 0xB87C, ALL, 0x8159 }, { 0xB87E, 0xFF00, 0x0700 },
    { 0xB87C, ALL, 0x80A2 }, { 0xB87E, ALL, 0x0153 }, { 0xB87C, ALL, 0x809C }, { 0xB87E, ALL, 0x0153 },
};

// The address counts up by itself
static const u16 phy_8125a_81b3[40] = {
    0x0043, 0x00A7, 0x00D6, 0x00EC, 0x00F6, 0x00FB, 0x00FD, 0x00FF, 0x00BB, 0x0058, 0x0029, 0x0013, 0x0009, 0x0004,
    0x0002,
};

static const u16 phy_8125a_patch[][2] = {
    { 0xC091, 0x6E12 }, { 0xC092, 0x1214 }, { 0xC094, 0x1516 }, { 0xC096, 0x171B }, { 0xC098, 0x1B1C },
    { 0xC09A, 0x1F1F }, { 0xC09C, 0x2021 }, { 0xC09E, 0x2224 }, { 0xC0A0, 0x2424 }, { 0xC0A2, 0x2424 },
    { 0xC0A4, 0x2424 }, { 0xC018, 0x0AF2 }, { 0xC01A, 0x0D4A }, { 0xC01C, 0x0F26 }, { 0xC01E, 0x118D },
    { 0xC020, 0x14F3 }, { 0xC022, 0x175A }, { 0xC024, 0x19C0 }, { 0xC026, 0x1C26 }, { 0xC089, 0x6050 },
    { 0xC08A, 0x5F6E }, { 0xC08C, 0x6E6E }, { 0xC08E, 0x6E6E }, { 0xC090, 0x6E12 },
};

static const struct change phy_8125a_end[] = {
    { 0xD068, 0, 0x2000 }, { 0xA436, ALL, 0x81A2 }, { 0xA438, 0, 0x0100 }, { 0xB54C, 0xFF00, 0xDB00 },
    { 0xA454, 0x0001, 0 }, { 0xA5D4, 0, 0x0020 }, { 0xAD4E, 0x0010, 0 }, { 0xA86A, 0x0001, 0 }, { 0xA442, 0, 0x0800 },
    { 0xA424, 0, 0x0008 },
};

static const struct change phy_8125b[] = {
    { 0xA442, 0, 0x0800 }, { 0xAC46, 0x00F0, 0x0090 }, { 0xAD30, 0x0003, 0x0001 }, { 0xB87C, ALL, 0x80F5 },
    { 0xB87E, ALL, 0x760E }, { 0xB87C, ALL, 0x8107 }, { 0xB87E, ALL, 0x360E }, { 0xB87C, ALL, 0x8551 },
    { 0xB87E, 0xFF00, 0x0800 }, { 0xBF00, 0xE000, 0xA000 }, { 0xBF46, 0x0F00, 0x0300 },
};

static const struct change phy_8125b_end[] = {
    { 0xA4CA, 0, 0x0040 }, { 0xBF84, 0xE000, 0xA000 }, { 0xA436, ALL, 0x8170 }, { 0xA438, 0x2700, 0xD800 },
    { 0xB87C, ALL, 0x8015 }, { 0xB87E, 0, 0x0100 }, { 0xA424, 0, 0x0008 },
};

static const struct change phy_no_saving[] = {
    { 0xA5D0, 0x0006, 0 }, { 0xA6D4, 0x0001, 0 }, { 0xA6D8, 0x0010, 0 }, { 0xA428, 0x0080, 0 }, { 0xA4A2, 0x0200, 0 },
    { 0xA442, 0x3000, 0 }, { 0xA430, 0x8000, 0 },
};

static bool start_phy(struct r8169* rtl) {
    struct nic* nic = &rtl->nic;

    if (rtl->chip == RTL8125A)
        CHANGE(change_ephy, nic, ephy_8125a);
    else
        CHANGE(change_ephy, nic, ephy_8125b);

    // Without anything to offer, there is no link while it changes
    rtl_phy_change(nic, rtl_phy_mii(MII_ADVERTISE), ADVERTISE_FAST, 0);
    rtl_phy_change(nic, rtl_phy_mii(MII_CTRL1000), ADVERTISE_1000, 0);
    rtl_phy_change(nic, PHY_ADVERTISE_2500, ADVERTISE_2500, 0);
    rtl_phy_write(nic, rtl_phy_mii(MII_BMCR), BMCR_RESET | BMCR_AUTO | BMCR_RESTART);

    if (!wait_phy(nic, rtl_phy_mii(MII_BMCR), BMCR_RESET, 0, 2500)) {
        pr_err("%s: the transceiver cannot be reset\n", nic->dev->name);
        return false;
    }

    if (rtl->chip == RTL8125A) {
        CHANGE(change_phy, nic, phy_8125a);
        rtl_phy_write(nic, 0xA436, 0x81B3);

        for (u32 i = 0; i < COUNT(phy_8125a_81b3); i++)
            rtl_phy_write(nic, 0xA438, phy_8125a_81b3[i]);

        rtl_phy_write(nic, 0xA436, 0x8257);
        rtl_phy_write(nic, 0xA438, 0x020F);
        rtl_phy_write(nic, 0xA436, 0x80EA);
        rtl_phy_write(nic, 0xA438, 0x7843);
        patch_phy(nic, true);
        rtl_phy_change(nic, 0xB896, 0x0001, 0);
        rtl_phy_change(nic, 0xB892, 0xFF00, 0);

        for (u32 i = 0; i < COUNT(phy_8125a_patch); i++) {
            rtl_phy_write(nic, 0xB88E, phy_8125a_patch[i][0]);
            rtl_phy_write(nic, 0xB890, phy_8125a_patch[i][1]);
        }

        rtl_phy_change(nic, 0xB896, 0, 0x0001);
        patch_phy(nic, false);
        CHANGE(change_phy, nic, phy_8125a_end);
    } else {
        CHANGE(change_phy, nic, phy_8125b);

        for (int i = 0; i < 10; i++) {
            rtl_phy_write(nic, 0xA436, 0x8044 + i * 6);
            rtl_phy_write(nic, 0xA438, 0x2417);
        }

        CHANGE(change_phy, nic, phy_8125b_end);
    }

    // No power saving on the cable, which other ends often do badly
    rtl_phy_change(nic, 0xA5B4, 0x8000, 0);
    rtl_mac_change(nic, 0xE040, 0x0003, 0);

    if (rtl->chip == RTL8125A) {
        rtl_mac_change(nic, 0xEB62, 0x0006, 0);
        rtl_phy_change(nic, 0xA432, 0x0010, 0);
    } else {
        rtl_phy_change(nic, 0xA432, 0, 0x0010);
    }

    CHANGE(change_phy, nic, phy_no_saving);
    rtl_mac_change(nic, 0xE052, 0x0001, 0);

    return true;
}

static void find_link(struct nic* nic) {
    // Links with 1 Gbit/s over only two of the four pairs
    rtl_phy_change(nic, 0xA428, 0x0200, 0);
    rtl_phy_change(nic, 0xA5EA, 0x0001, 0);
    rtl_phy_change(nic, rtl_phy_mii(MII_ADVERTISE), 0, ADVERTISE_FAST | ADVERTISE_PAUSE);
    rtl_phy_change(nic, rtl_phy_mii(MII_CTRL1000), 0, ADVERTISE_1000);
    rtl_phy_change(nic, PHY_ADVERTISE_2500, 0, ADVERTISE_2500);
    rtl_phy_write(nic, rtl_phy_mii(MII_BMCR), BMCR_AUTO | BMCR_RESTART);
}

// Up -------------------------------------------------------------------------------------------

// Between setting up the rings and switching it on
static const struct change mac_start[] = {
    { 0xC140, ALL, 0xFFFF }, { 0xC142, ALL, 0xFFFF },
    { 0xEB58, 0x0001, 0 },          // descriptors with 16 bytes
};

static const struct change mac_start_2[] = {
    { 0xE63E, 0x0C30, 0x0020 },     // one queue
    { 0xC0B4, 0x0001, 0 }, { 0xC0B4, 0, 0x000D }, { 0xEB6A, 0x00FF, 0x0033 }, { 0xEB50, 0x03E0, 0x0040 },
    { 0xE056, 0x00F0, 0 },
};

static const struct change mac_start_3[] = {
    { 0xE040, 0x1000, 0 }, { 0xEA1C, 0x0003, 0x0001 }, { 0xE0C0, ALL, 0x4400 }, { 0xE052, 0x0088, 0x0060 },
    { 0xD430, 0x0FFF, 0x045F },
};

static void set_ring(struct nic* nic, u32 reg, u64 address) {
    nic_outl(nic, reg + 4, address >> 32);
    nic_outl(nic, reg, address);
}

int rtl8125_start(struct r8169* rtl) {
    struct nic* nic = &rtl->nic;
    bool first = rtl->chip == RTL8125A;

    rtl8125_prepare(rtl);
    timers_off(nic);

    if (!stop_and_reset(nic)) return -EIO;

    nic_outl(nic, ISR_8125, ~0U);
    rtl_set_mac(nic, nic->dev->dev_addr);

    if (!start_phy(rtl)) return -EIO;

    sleep_off(nic);
    nic_outb(nic, EE_CMD, EE_UNLOCK);
    change_byte(nic, 0xF1, 0x80, 0);
    nic_outw(nic, EEE_TX_IDLE, nic->dev->mtu + ETH_HLEN + 32);
    set_ring(nic, RX_RING, nic->rx_dma);
    set_ring(nic, TX_RING, nic->tx_dma);
    nic_outl(nic, RX_CONFIG, first ? RX_CONFIG_8125A : RX_CONFIG_8125B);
    nic_outl(nic, TX_CONFIG, TX_CONFIG_NORMAL);

    change_csi(nic, 0x70C, 0x3F000000, 0x27000000);
    nic_outw(nic, 0x382, 0x221B);
    nic_outl(nic, RSS_CONTROL, 0);
    nic_outw(nic, RX_QUEUES, nic_inw(nic, RX_QUEUES) & ~0x001C);
    change_byte(nic, CONFIG1, CONFIG1_SLOW, 0);

    CHANGE(change_mac, nic, mac_start);
    rtl_mac_change(nic, 0xE614, 0x0700, first ? 0x0300 : 0x0200);
    CHANGE(change_mac, nic, mac_start_2);
    nic_outb(nic, TX_FETCH, 0x10);
    CHANGE(change_mac, nic, mac_start_3);

    change_byte(nic, DLL_POWER, 0, 0xC0);
    change_byte(nic, MISC_BYTE, 0, 0x40);

    if (first)
        change_byte(nic, MCU, 0, 0x01);

    rtl_mac_change(nic, 0xE080, 0x0002, 0);
    rtl_mac_change(nic, 0xEA1C, 0x0004, 0);
    // Forgets old filters
    rtl_mac_change(nic, 0xEB54, 0, 0x0001);
    udelay(1);
    rtl_mac_change(nic, 0xEB54, 0x0001, 0);
    nic_outw(nic, 0x1880, nic_inw(nic, 0x1880) & ~0x0030);

    // One interrupt for everything, without delay
    if (!first)
        change_byte(nic, INT_CONFIG, 0x07, 0);

    timers_off(nic);

    for (int i = 0; i < (first ? 64 : 32); i++)
        nic_outl(nic, INT_DELAYS + i * 4, 0);

    if (!first)
        nic_outw(nic, INT_CONFIG1, 0);

    nic_outw(nic, INT_MITIGATION, 0);
    rtl_mac_change(nic, 0xC0AC, 0, 0x1F80);
    rtl_mac_write(nic, 0xE098, 0xC302);
    rtl_mac_change(nic, 0xE032, 0x0003, 0);
    change_csi(nic, 0x98, 0x0000FF00, 0);
    rtl_mac_change(nic, 0xE092, 0x00FF, 0);

    nic_outw(nic, CPLUS_CMD, nic_inw(nic, CPLUS_CMD) | CPLUS_RX_CHECK);
    nic_inw(nic, CPLUS_CMD);
    nic_outw(nic, RX_MAX_SIZE, nic->rx.size);
    change_byte(nic, MISC_BYTE, MISC_GATE_BYTE, 0);
    nic_outb(nic, EE_CMD, 0);
    udelay(10);

    find_link(nic);
    nic_outb(nic, CHIP_CMD, CMD_TX | CMD_RX);

    return 0;
}

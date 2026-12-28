// A model of Realtek network cards for QEMU, which has none newer than the RTL8139. It is a
// program of its own: QEMU connects to it with vfio-user-pci, and packets go to a tap device.
//
//   rtl8168 CHIP SOCKET TAP [trace]       CHIP: 8125b, 8125a, 8168h or 8168e
//
// It starts in the state that firmware can leave behind: used for remote management, with the
// transceiver off. It prints what a driver does wrong. What the hundreds of registers without an
// explanation do is not known, so they only keep their value. The driver of Linux works with it.

#include <errno.h>
#include <fcntl.h>
#include <linux/if_tun.h>
#include <linux/vfio.h>
#include <net/if.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;

static int sock, tap, trace, is_8125, is_8125b, has_ocp;
static u32 chip_id;

static u8 regs[0x10000];
static u16 mac_ocp[0x10000], phy_ocp[0x10000], ephy[0x100];
static u32 csi[0x1000 / 4], eri[0x1000], mac_reg;
static u8 config[0x1000];
static int phy_page, vector = -1;
static u32 tx_pos, rx_pos;
static u64 link_at, sent, received, missed, interrupts;
static int link_up, complaints;

#define R8(r) regs[r]
#define R16(r) (*(u16*)&regs[r])
#define R32(r) (*(u32*)&regs[r])

static void complain(const char* format, ...) {
    va_list args;

    va_start(args, format);
    if (complaints++ < 50) {
        printf("rtl8168: ");
        vprintf(format, args);
        printf("\n");
    }
    va_end(args);
}

static u64 now_ms(void) {
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000ULL + t.tv_nsec / 1000000;
}

// Memory of the machine -------------------------------------------------------------------------

static struct { u64 iova, size; u8* data; } maps[256];

static void* memory(u64 address, u64 size) {
    for (int i = 0; i < 256; i++)
        if (maps[i].data && address >= maps[i].iova && address + size <= maps[i].iova + maps[i].size)
            return maps[i].data + (address - maps[i].iova);

    complain("no memory at %llx", (unsigned long long)address);
    return NULL;
}

// Interrupts --------------------------------------------------------------------------------------

static u32 isr(void) { return is_8125 ? R32(0x3C) : R16(0x3E); }
static u32 imr(void) { return is_8125 ? R32(0x38) : R16(0x3C); }

static void signal_irq(void) {
    static int was;
    int is = (isr() & imr()) != 0;

    if (is && !was && vector >= 0) {
        u64 one = 1;
        interrupts++;
        write(vector, &one, 8);
    }

    was = is;
}

static void event(u32 bits) {
    if (is_8125) R32(0x3C) |= bits; else R16(0x3E) |= bits;
    signal_irq();
}

// The transceiver ---------------------------------------------------------------------------------

#define MII(n) phy_ocp[0xA400 + (n) * 2]

static void set_link(int up) {
    int speed = phy_ocp[0xA5D4] & 0x80 && is_8125 ? 2500 : MII(9) & 0x200 ? 1000 : MII(4) & 0x100 ? 100 : 10;

    if (up == link_up) return;

    link_up = up;
    MII(1) = 0x7949 | (up ? 0x24 : 0);
    MII(5) = up ? 0xCDE1 : 0;
    MII(10) = up ? 0x3C00 : 0;
    phy_ocp[0xA5D6] = up && is_8125 ? 0x20 : 0;
    phy_ocp[0xA434] = !up ? 0 : 0x0C | (speed == 2500 ? 0x210 : speed == 1000 ? 0x20 : speed == 100 ? 0x10 : 0);
    R16(0x6C) = !up ? 0 : 0x03 | (speed == 2500 ? 0x400 : speed == 1000 ? 0x10 : speed == 100 ? 8 : 4);

    if (trace) printf("link %d %d\n", up, speed);
    event(0x20);
}

static void phy_write(u32 reg, u16 value) {
    phy_ocp[reg] = value;

    if (reg == 0xA400) {
        phy_ocp[reg] &= ~0x8200;

        if (value & 0x8000) {
            MII(4) |= 0x1E1;
            MII(9) |= 0x200;
        }

        if ((value & 0x8200) || (value & 0x800)) {
            set_link(0);
            link_at = value & 0x800 ? 0 : now_ms() + 700;
        } else if (!link_up && !link_at) {
            link_at = now_ms() + 700;
        }
    }

    if (reg == 0xB820)
        phy_ocp[0xB800] = (phy_ocp[0xB800] & ~0x40) | (value & 0x10 ? 0x40 : 0);

    phy_ocp[0xA420] = (phy_ocp[0xA420] & ~7) | (MII(0) & 0x800 ? 5 : 3);
}

// Packets --------------------------------------------------------------------------------------------

struct desc { u32 status, vlan; u64 address; };

#define OWN 0x80000000
#define END 0x40000000

static void transmit(void) {
    static u8 packet[70000];
    static u32 length;

    if (!(R8(0x37) & 0x04)) {
        complain("told to send while the transmitter is off");
        return;
    }

    for (int n = 0; n < 1024; n++) {
        struct desc* desc = memory((R32(0x20) | (u64)R32(0x24) << 32) + tx_pos * 16, 16);

        if (!desc || !(__atomic_load_n(&desc->status, __ATOMIC_ACQUIRE) & OWN)) break;

        u32 status = desc->status, size = status & 0xFFFF;
        void* data = memory(desc->address, size);

        if (status & 0x20000000) length = 0;
        if (!size) complain("an empty piece to send");
        if (desc->vlan & 0xE0000000 || status & 0x06000000) complain("asked for checksums, which the model cannot do");
        if (data && length + size <= sizeof(packet)) memcpy(packet + length, data, size);
        length += size;

        if (status & 0x10000000) {
            if (length < 60 && !is_8125) { memset(packet + length, 0, 60 - length); length = 60; }
            if (length < 60) complain("a packet with %u bytes", length);
            if (link_up) write(tap, packet, length); else complain("a packet without a cable");
            sent++;
        }

        __atomic_store_n(&desc->status, status & ~OWN, __ATOMIC_RELEASE);
        tx_pos = status & END ? 0 : tx_pos + 1;
        if (status & 0x10000000) event(0x04);
    }

    event(0x80);
}

static u32 crc32(const u8* data, int length) {
    u32 crc = ~0U;

    for (int i = 0; i < length; i++)
        for (int bit = 0; bit < 8; bit++)
            crc = crc << 1 ^ ((crc >> 31 ^ data[i] >> bit) & 1 ? 0x04C11DB7 : 0);

    return crc;
}

static int wanted(const u8* packet) {
    u32 filter = R32(0x44);

    if (filter & 0x01) return 1;
    if (!memcmp(packet, "\xff\xff\xff\xff\xff\xff", 6)) return filter & 0x08;

    if (packet[0] & 1) {
        u32 bit = crc32(packet, 6) >> 26;
        return filter & 0x04 && R8(0x08 + 7 - bit / 8) >> bit % 8 & 1;
    }

    return filter & 0x02 && !memcmp(packet, regs, 6);
}

static u32 sum(const u8* data, u32 length, u32 start) {
    for (u32 i = 0; i < length; i++) start += i & 1 ? data[i] : data[i] << 8;
    while (start >> 16) start = (start & 0xFFFF) + (start >> 16);
    return start;
}

// What the card says about the checksums
static u32 check(const u8* p, u32 length) {
    u32 type = p[12] << 8 | p[13], proto, size, start, bits = 0, pseudo;

    if (type == 0x0800) {
        u32 header = (p[14] & 15) * 4;
        if (sum(p + 14, header, 0) != 0xFFFF) bits |= 0x10000;
        bits |= 0x60000;
        if ((p[20] & 0x3F) || p[21]) return bits;
        proto = p[23]; size = (p[16] << 8 | p[17]) - header; start = 14 + header;
        pseudo = sum(p + 26, 8, proto + size);
    } else if (type == 0x86DD) {
        proto = p[20]; size = p[18] << 8 | p[19]; start = 54;
        pseudo = sum(p + 22, 32, proto + size);
        bits |= 0x60000;
    } else return 0;

    if ((proto != 6 && proto != 17) || start + size > length) return bits;
    bits = (bits & ~0x60000) | (proto == 6 ? 0x20000 : 0x40000);
    if (proto == 17 && !p[start + 6] && !p[start + 7]) return bits;
    if (sum(p + start, size, pseudo) != 0xFFFF) bits |= proto == 6 ? 0x4000 : 0x8000;
    return bits;
}

static void receive(void) {
    static u8 packet[70000];

    for (int n = 0; n < 64; n++) {
        int length = read(tap, packet, sizeof(packet) - 64);

        if (length <= 0) return;
        if (length < 60) { memset(packet + length, 0, 60 - length); length = 60; }
        if (!link_up || !(R8(0x37) & 0x08) || !wanted(packet)) continue;
        // The gate, and it works for the firmware
        if ((has_ocp && R32(0xF0) & 0x00080000) || (has_ocp && R8(0xD3) & 0x80)) { complain("the receiver is on but closed"); continue; }
        if (is_8125 && mac_ocp[0xEB58] & 1) complain("the ring has large descriptors");
        if (is_8125 && R32(0x44) & 0x01000000) complain("RX_CONFIG asks for large descriptors");
        if (length + 4 > R16(0xDA)) { missed++; continue; }

        struct desc* desc = memory((R32(0xE4) | (u64)R32(0xE8) << 32) + rx_pos * 16, 16);
        u32 status = desc ? __atomic_load_n(&desc->status, __ATOMIC_ACQUIRE) : 0;

        if (!(status & OWN)) { missed++; event(0x10); return; }
        if ((status & 0x3FFF) < length + 4) { complain("a buffer with %u bytes for %d", status & 0x3FFF, length); missed++; continue; }

        void* data = memory(desc->address, length + 4);

        if (!data) continue;
        memcpy(data, packet, length);
        memset((u8*)data + length, 0xEE, 4);
        desc->vlan = 0;
        __atomic_store_n(&desc->status, (status & END) | 0x30000000 | (length + 4) | (R16(0xE0) & 0x20 ? check(packet, length) : 0), __ATOMIC_RELEASE);
        rx_pos = status & END ? 0 : rx_pos + 1;
        received++;
        event(0x01);
    }
}

// Registers -------------------------------------------------------------------------------------------

static void reset(void) {
    R8(0x37) = 0;
    if (is_8125) R32(0x38) = R32(0x3C) = 0; else R32(0x3C) = 0;
    R32(0x44) &= ~0x3F;
    R32(0x20) = R32(0x24) = R32(0xE4) = R32(0xE8) = 0;
    tx_pos = rx_pos = 0;
    signal_irq();
}

static void power_on(void) {
    static const u8 mac[6] = { 0x52, 0x54, 0, 0x12, 0x34, 0x56 };

    memcpy(regs, mac, 6);
    memcpy(regs + 0x19E0, mac, 6);
    R32(0x40) = chip_id;
    R8(0xD3) = has_ocp ? 0x80 : 0;
    R32(0xF0) = has_ocp ? 0x00080000 : 0;
    mac_ocp[0xEB58] = 1;
    mac_ocp[0xD42C] = 0x0100;
    MII(0) = 0x1800;
    MII(1) = 0x7949;
    MII(2) = 0x001C;
    MII(3) = is_8125b ? 0xC840 : 0xC800;
    MII(4) = 0x01E1;
    MII(15) = 0x2000;
    phy_ocp[0xA616] = is_8125 ? 0x2000 : 0;
    phy_ocp[0xA420] = 2;
    reset();
}

static u32 reg_read(u32 reg, u32 size) {
    if (trace) printf("r%u %04x\n", size * 8, reg);
    if (reg >= sizeof(regs) - 4) return ~0U;

    if (reg == 0xB0 && has_ocp) return mac_ocp[mac_reg];

    u32 value = size == 1 ? R8(reg) : size == 2 ? R16(reg) : R32(reg);

    if (reg <= 0xD3 && reg + size > 0xD3) value |= 0x32U << (0xD3 - reg) * 8;    // empty and ready
    if (reg == 0x40) value |= 0x800;
    if (reg == 0xE2 && is_8125) value |= 0x0103;
    return value;
}

static void reg_write(u32 reg, u32 value, u32 size) {
    if (trace) printf("w%u %04x %x\n", size * 8, reg, value);
    if (reg >= sizeof(regs) - 4) return;

    u32 old = R32(reg & ~3);
    int unlocked = (R8(0x50) & 0xC0) == 0xC0;

    if ((reg < 6 || (reg >= 0x51 && reg <= 0x56)) && !unlocked) {
        complain("register %x is locked", reg);
        return;
    }

    if (is_8125 ? reg == 0x3C : reg == 0x3E) {
        if (is_8125) R32(0x3C) &= ~value; else R16(0x3E) &= ~value;
        signal_irq();
        return;
    }

    if (reg == 0xB0 && has_ocp) {
        mac_reg = value >> 15 & 0xFFFF;
        if (value >> 31) mac_ocp[mac_reg] = value;
        return;
    }

    if (size == 1) R8(reg) = value; else if (size == 2) R16(reg) = value; else R32(reg) = value;

    // Above the interrupt mask of old chips is the state
    if (!is_8125 && reg == 0x3C && size == 4) R16(0x3E) = (old >> 16) & ~(value >> 16);

    switch (reg) {
    case 0x37:
        if (value & 0x10) reset();
        if (value & 0x0C && has_ocp && R8(0xD3) & 0x80) complain("switched on while it works for the firmware");
        if (value & 0x08 && !R32(0xE4) && !R32(0xE8)) complain("the receiver has no ring");
        break;
    case 0x3C: case 0x38:
        if (is_8125 == (reg == 0x38)) signal_irq();
        else if (reg == 0x38 && value & 0x40) { transmit(); R8(0x38) = 0; }
        break;
    case 0x90:
        if (is_8125 && value & 1) { transmit(); R16(0x90) = 0; }
        break;
    case 0x20: case 0x24: case 0xE4: case 0xE8:
        if (R8(0x37) & (reg < 0x30 ? 0x04 : 0x08)) complain("the ring changes while it is used");
        if (reg < 0x30) tx_pos = 0; else rx_pos = 0;
        break;
    case 0x40:
        R32(0x40) = (value & ~0x7CF00000) | chip_id;
        break;
    case 0x60: {
        u32 mii = value >> 16 & 31, address = phy_page ? phy_page << 4 | (mii & 15) << 1 : 0xA400 + mii * 2;
        if (has_ocp) break;
        if (value >> 31) {
            if (mii == 0x1F) phy_page = value & 0xFFFF; else phy_write(address & 0xFFFF, value);
            R32(0x60) = value & 0x7FFFFFFF;
        } else R32(0x60) = 0x80000000 | value | (mii == 0x1F ? phy_page : phy_ocp[address & 0xFFFF]);
        break;
    }
    case 0xB8:
        if (!has_ocp) break;
        if (value >> 31) { phy_write(value >> 15 & 0xFFFF, value); R32(0xB8) = value & 0x7FFFFFFF; }
        else R32(0xB8) = 0x80000000 | (value & 0x7FFF0000) | phy_ocp[value >> 15 & 0xFFFF];
        break;
    case 0x80:
        if (value >> 31) { ephy[value >> 16 & 0xFF] = value; R32(0x80) = value & 0x7FFFFFFF; }
        else R32(0x80) = 0x80000000 | value | ephy[value >> 16 & 0xFF];
        break;
    case 0x10:                          // counters for packets go to memory
        R32(0x10) &= ~0x09;
        break;
    case 0x74:                          // more registers of the RTL8168E to RTL8168H
        if (value >> 31) { eri[value & 0xFFF] = R32(0x70); R32(0x74) = value & 0x7FFFFFFF; }
        else { R32(0x70) = eri[value & 0xFFF]; R32(0x74) = value | 0x80000000; }
        break;
    case 0x68:
        if (value >> 31) { csi[(value & 0xFFF) / 4] = R32(0x64); R32(0x68) = value & 0x7FFFFFFF; }
        else { R32(0x64) = csi[(value & 0xFFF) / 4]; R32(0x68) = value | 0x80000000; }
        break;
    }
}

// The configuration space ------------------------------------------------------------------------------

static void fill_config(int msix) {
    static const u8 power[] = { 0x01, 0x50, 0x03, 0x00 }, msi[] = { 0x05, 0x70, 0x80, 0x00 };
    static const u8 express[] = { 0x10, 0xB0, 0x02, 0x00 }, more[] = { 0x11, 0x00, 0x00, 0x00, 4, 0, 0, 0, 4, 8, 0, 0 };

    *(u16*)config = 0x10EC;
    *(u16*)(config + 2) = is_8125 ? 0x8125 : 0x8168;
    config[0x06] = 0x10;
    config[0x08] = is_8125 ? 5 : 0x15;
    config[0x0B] = 0x02;
    config[0x10] = 1;                   // ports
    config[0x18] = config[0x20] = 4;    // memory, 64 bit
    *(u32*)(config + 0x2C) = 0x012310EC;
    config[0x34] = 0x40;
    memcpy(config + 0x40, power, sizeof(power));
    memcpy(config + 0x50, msi, sizeof(msi));
    memcpy(config + 0x70, express, sizeof(express));
    *(u16*)(config + 0x70 + 0x0C) = 0x5C12;
    *(u16*)(config + 0x70 + 0x10) = 0x0003;  // sleeps when it can
    if (msix) memcpy(config + 0xB0, more, sizeof(more)); else config[0x71] = 0;
}

// The protocol -----------------------------------------------------------------------------------------

struct header { u16 id, command; u32 size, flags, error; };

static u8 body[0x20000];

static int read_all(void* data, u32 size) {
    for (u32 done = 0; done < size;) {
        ssize_t n = read(sock, (u8*)data + done, size - done);
        if (n <= 0) return 0;
        done += n;
    }
    return 1;
}

static void reply(struct header* header, u32 size) {
    static u8 all[sizeof(body) + 16];

    if (header->flags & 0x10) return;
    header->flags = 1;
    header->size = 16 + size;
    header->error = 0;
    memcpy(all, header, 16);
    memcpy(all + 16, body, size);
    write(sock, all, 16 + size);
}

static int request(void) {
    struct header header;
    char control[CMSG_SPACE(8 * sizeof(int))];
    struct iovec part = { &header, 16 };
    struct msghdr message = { .msg_iov = &part, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control) };
    int fds[8], count = 0;

    if (recvmsg(sock, &message, MSG_WAITALL) != 16) return 0;

    for (struct cmsghdr* c = CMSG_FIRSTHDR(&message); c; c = CMSG_NXTHDR(&message, c)) {
        count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        memcpy(fds, CMSG_DATA(c), count * sizeof(int));
    }

    u32 size = header.size - 16;

    if (size > sizeof(body) || !read_all(body, size)) return 0;

    u32* w = (u32*)body;
    u64* q = (u64*)body;

    if (trace) printf("c%u flags %x size %u: %x %x %x %x\n", header.command, header.flags, header.size, w[0], w[1], w[2], w[3]);
    switch (header.command) {
    case 1:                                 // version
        w[0] = 0;
        strcpy((char*)body + 4, "{\"capabilities\":{\"max_msg_fds\":8}}");
        reply(&header, 4 + strlen((char*)body + 4) + 1);
        break;
    case 2:                                 // memory: argsz, flags, offset, address, size
        for (int i = 0; count && i < 256; i++) {
            if (maps[i].data) continue;
            void* data = mmap(NULL, q[3], PROT_READ | PROT_WRITE, MAP_SHARED, fds[0], q[1]);
            if (data != MAP_FAILED) { maps[i].iova = q[2]; maps[i].size = q[3]; maps[i].data = data; }
            break;
        }
        reply(&header, 0);
        break;
    case 3:
        for (int i = 0; i < 256; i++) {
            if (!maps[i].data || maps[i].iova < q[1] || maps[i].iova >= q[1] + q[2]) continue;
            munmap(maps[i].data, maps[i].size);
            maps[i].data = NULL;
        }
        reply(&header, size);
        break;
    case 4:                                 // the device
        w[0] = 20; w[1] = VFIO_DEVICE_FLAGS_PCI | VFIO_DEVICE_FLAGS_RESET; w[2] = 9; w[3] = 5; w[4] = 0;
        reply(&header, size < 20 ? size : 20);
        break;
    case 5: {                               // a region
        static const u32 sizes[9] = { 0x100, 0, 0x10000, 0, 0x4000, 0, 0, sizeof(config), 0 };
        w[0] = 32; w[1] = w[2] < 9 && sizes[w[2]] ? 3 : 0; w[3] = 0; q[2] = w[2] < 9 ? sizes[w[2]] : 0; q[3] = 0;
        reply(&header, 32);
        break;
    }
    case 7:                                 // an interrupt
        w[1] = VFIO_IRQ_INFO_EVENTFD | VFIO_IRQ_INFO_NORESIZE;
        w[3] = w[2] == VFIO_PCI_MSI_IRQ_INDEX ? 1 : w[2] == VFIO_PCI_MSIX_IRQ_INDEX && config[0x71] ? 5 : 0;
        reply(&header, 16);
        break;
    case 8:                                 // argsz, flags, index, start, count
        if (w[2] == VFIO_PCI_MSI_IRQ_INDEX || w[2] == VFIO_PCI_MSIX_IRQ_INDEX) {
            if (w[1] & VFIO_IRQ_SET_ACTION_TRIGGER && w[3] == 0) {
                if (vector >= 0) close(vector);
                vector = count ? fds[0] : -1;
                for (int i = 1; i < count; i++) close(fds[i]);
                count = 0;
            }
        }
        for (int i = 0; i < count; i++) close(fds[i]);
        count = 0;
        reply(&header, 0);
        break;
    case 9: {                               // read: offset, region, count
        u32 offset = q[0], length = w[3], value = 0;
        if (length > 4096) return 0;
        memset(body + 16, 0, length);
        if (w[2] == 7 && offset + length <= sizeof(config)) memcpy(body + 16, config + offset, length);
        else if (w[2] == 0 || w[2] == 2) { value = reg_read(offset, length); memcpy(body + 16, &value, length < 4 ? length : 4); }
        reply(&header, 16 + length);
        break;
    }
    case 10: {
        u32 offset = q[0], length = w[3], value = 0;
        memcpy(&value, body + 16, length < 4 ? length : 4);
        if (w[2] == 7 && (offset == 4 || offset >= 0x3C) && offset + length <= sizeof(config)) memcpy(config + offset, &value, length < 4 ? length : 4);
        if (w[2] == 0 || w[2] == 2) reg_write(offset, value, length);
        reply(&header, 16);
        break;
    }
    case 13:
        power_on();
        reply(&header, 0);
        break;
    default:
        header.flags = 0x21; header.size = 16; header.error = ENOSYS;
        write(sock, &header, 16);
    }

    for (int i = 0; i < count; i++) close(fds[i]);
    return 1;
}

int main(int argc, char** argv) {
    static const struct { const char* name; u32 id; int is_8125, ocp; } chips[] = {
        { "8125b", 0x64100000, 1, 1 }, { "8125a", 0x60900000, 1, 1 }, { "8168h", 0x54100000, 0, 1 }, { "8168e", 0x2C200000, 0, 0 },
    };
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    struct ifreq request_tap = { .ifr_flags = IFF_TAP | IFF_NO_PI };
    int server = socket(AF_UNIX, SOCK_STREAM, 0);

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 4) return 1;

    for (int i = 0; i < 4; i++) {
        if (strcmp(chips[i].name, argv[1])) continue;
        chip_id = chips[i].id; is_8125 = chips[i].is_8125; has_ocp = chips[i].ocp; is_8125b = i == 0;
    }

    if (!chip_id) return 1;

    trace = argc > 4;
    strncpy(address.sun_path, argv[2], sizeof(address.sun_path) - 1);
    strncpy(request_tap.ifr_name, argv[3], IFNAMSIZ - 1);
    unlink(argv[2]);
    tap = open("/dev/net/tun", O_RDWR | O_NONBLOCK);

    if (tap < 0 || ioctl(tap, TUNSETIFF, &request_tap) || bind(server, (void*)&address, sizeof(address)) || listen(server, 1)) {
        perror("rtl8168");
        return 1;
    }

    // Only the RTL8168E uses MSI here, so that both kinds are tested
    fill_config(strcmp(argv[1], "8168e"));
    power_on();
    sock = accept(server, NULL, NULL);

    while (sock >= 0) {
        struct pollfd files[2] = { { sock, POLLIN }, { tap, POLLIN } };

        poll(files, 2, link_at ? 20 : -1);
        if (files[0].revents && !request()) break;
        if (link_at && now_ms() >= link_at) { link_at = 0; set_link(1); }
        if (files[1].revents) receive();
    }

    printf("rtl8168: %llu sent, %llu received, %llu missed, %llu interrupts, %d complaints; at the end %s\n",
           (unsigned long long)sent, (unsigned long long)received, (unsigned long long)missed, (unsigned long long)interrupts, complaints,
           R8(0x37) & 0x0C ? "still on" : "off");
    return 0;
}

#ifndef _NIC_H
#define _NIC_H

#include <nucleus/dev/pci.h>
#include <nucleus/net/netdevice.h>

// What the drivers of real network cards have in common. All of these cards work with two
// rings of descriptors in memory: one with buffers for packets that arrive, one with packets
// that leave. The drivers only know the registers and the format of the descriptors.
//
// Packets that arrive are copied out of buffers that always stay with the card. So it
// never runs out of buffers, and it does not matter which memory it can reach.

#define NIC_CHUNK      0x10000
#define NIC_CHUNKS     32
#define NIC_TX_COUNT   256
#define NIC_RX_COUNT   512          // a quarter of it with large packets
#define NIC_OVERHEAD   (ETH_HLEN + 4 + 4)   // a VLAN tag and the checksum of the frame
#define NIC_SHORT      256          // packets up to this size can be copied before sending

// `count` buffers of the same size, a power of two
struct nic_pool {
    u32 count, size;
    u8* chunks[NIC_CHUNKS];
    u64 dma[NIC_CHUNKS];
};

struct nic;

struct nic_ops {
    cstr name;
    u32 rx_desc, tx_desc;           // sizes
    // Resets the card and prepares it for the empty rings, with interrupts off. Can sleep.
    int (*start)(struct nic* nic);
    // Afterwards the card is silent and does not touch memory. Can sleep.
    void (*stop)(struct nic* nic);
    // Whether the interrupt is from this card. It is off afterwards. Sets `link_changed`.
    bool (*interrupt)(struct nic* nic);
    void (*interrupt_on)(struct nic* nic);
    // In a softirq: handles what was sent, and up to `budget` packets that arrived
    int (*poll)(struct nic* nic, int budget);
    // In a softirq, calls nic_set_link()
    void (*check_link)(struct nic* nic);
    netdev_tx_t (*xmit)(struct nic* nic, struct sk_buff* skb);
    void (*set_rx_mode)(struct nic* nic);
    void (*set_mac)(struct nic* nic, const u8* address);
    u32 (*missed)(struct nic* nic); // packets that were lost since the last call, or NULL
};

// The first member of what a driver knows about a card
struct nic {
    const struct nic_ops* ops;
    struct pci_dev* pdev;
    struct net_device* dev;
    volatile u8* regs;              // or NULL with only ports
    u16 port;
    cstr model;
    u64 dma_mask;
    u32 irq_types;                  // PCI_IRQ_*
    struct napi_struct napi;
    struct work_struct reset_work;
    bool running, gone;
    bool link_changed;
    int speed;                      // Mbit/s, or -1
    bool full_duplex;

    void* rx_ring;
    void* tx_ring;
    u64 rx_dma, tx_dma;
    struct nic_pool rx;
    u32 rx_next;                    // the descriptor to look at
    u32 rx_max, tx_count;           // sizes of the rings, powers of two; a driver can make them smaller

    struct sk_buff* tx_skbs[NIC_TX_COUNT];
    bool tx_extra[NIC_TX_COUNT];    // the slot says something about the packet in the next one
    struct nic_pool tx_copies;
    // These only grow. The first one belongs to xmit(), the other one to poll().
    u32 tx_next, tx_clean;
};

// Registers -----------------------------------------------------------------------------

u8 nic_inb(struct nic* nic, u32 reg);
u16 nic_inw(struct nic* nic, u32 reg);
u32 nic_inl(struct nic* nic, u32 reg);
void nic_outb(struct nic* nic, u32 reg, u8 value);
void nic_outw(struct nic* nic, u32 reg, u16 value);
void nic_outl(struct nic* nic, u32 reg, u32 value);

// Life ----------------------------------------------------------------------------------

// Switches the device on and maps area `bar`. `size` is that of the driver's structure. Returns
// NULL if it is not possible. The driver then finds out what it is, fills in `model`,
// `dma_mask`, the address and the largest MTU, and calls nic_register().
struct nic* nic_alloc(struct pci_dev* pdev, const struct nic_ops* ops, usize size, int bar);
void nic_free(struct nic* nic);
int nic_register(struct nic* nic);
// For struct pci_driver
void nic_remove(struct pci_dev* pdev);
void nic_shutdown(struct pci_dev* pdev);
// Starts it again later. Can be called anywhere.
void nic_reset_later(struct nic* nic);
void nic_set_link(struct nic* nic, bool up, int speed, bool full_duplex);
void nic_set_address(struct nic* nic, const u8* address);   // or a random one if it is not valid

// Memory --------------------------------------------------------------------------------

static inline void* nic_buffer(struct nic_pool* pool, u32 i) {
    u64 at = (u64)i * pool->size;

    return pool->chunks[at / NIC_CHUNK] + at % NIC_CHUNK;
}

static inline u64 nic_buffer_dma(struct nic_pool* pool, u32 i) {
    u64 at = (u64)i * pool->size;

    return pool->dma[at / NIC_CHUNK] + at % NIC_CHUNK;
}

// Gives a copy of a packet to the protocols. `checked`: the card has found its checksum right.
void nic_receive(struct nic* nic, const void* data, u32 length, bool checked);

// Sending -------------------------------------------------------------------------------

static inline u32 nic_tx_room(struct nic* nic) {
    return nic->tx_count - (__atomic_load_n(&nic->tx_next, __ATOMIC_ACQUIRE) -
                            __atomic_load_n(&nic->tx_clean, __ATOMIC_ACQUIRE));
}

// Puts a packet into the slot `tx_next`, or behind `extra` others. Returns how many bytes there
// are to send, at least `min`, or 0 if it cannot be sent; it is freed then.
u32 nic_tx_map(struct nic* nic, struct sk_buff* skb, u32 extra, u32 min, u64* dma);
// After the descriptors were written: moves on, and stops the queue if there may be less than
// `need` slots for the next packet
void nic_tx_advance(struct nic* nic, u32 slots, u32 need);
// In poll(): the slot whose descriptor says if the oldest packet was sent
static inline u32 nic_tx_oldest(struct nic* nic) {
    u32 slot = nic->tx_clean % nic->tx_count;

    return nic->tx_extra[slot] ? (slot + 1) % nic->tx_count : slot;
}

// And it was sent
void nic_tx_done(struct nic* nic);
void nic_tx_wake(struct nic* nic, u32 need);

// The number of a multicast address in filters: the checksum of Ethernet
u32 ether_crc(const u8* address);

#endif // _NIC_H

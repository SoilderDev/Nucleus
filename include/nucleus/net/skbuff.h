#ifndef _SKBUFF_H
#define _SKBUFF_H

#include <nucleus/kernel.h>
#include <nucleus/string.h>
#include <nucleus/util/byteorder.h>
#include <nucleus/util/list.h>
#include <nucleus/util/spinlock.h>

struct sock;
struct net_device;
struct dst_entry;

// A packet on its way through the layers. The data is always in one piece:
//
//   head        data              tail       end
//    | headroom | headers, payload | tailroom |
//
// On the way out, each layer puts its header in front with skb_push(). On the way in,
// each one takes its header away with skb_pull(). Several sk_buffs can share the memory
// with the data, see skb_clone().
struct sk_buff {
    struct list_head node;
    struct sock* sk;                // whose memory it counts for
    void (*destructor)(struct sk_buff* skb);
    struct net_device* dev;         // where it arrived or leaves
    struct dst_entry* dst;          // its route, with a reference
    u8 cb[64] __attribute__((aligned(8)));  // for the layer that has it

    u32 users;
    u32 len;
    u32 truesize;
    be16_t protocol;                // ETH_P_*
    u8 pkt_type;                    // PACKET_*
    u8 ip_summed;                   // CHECKSUM_*
    int skb_iif;                    // where it arrived first
    int loop_iif;                   // to this machine: the interface that has the address, or 0
    u32 priority;
    u32 hash;
    i64 tstamp;                     // real time in ns, or 0

    // From head
    u32 mac_header, network_header, transport_header;
    u32 csum_start;                 // with CHECKSUM_PARTIAL: sum from here
    u16 csum_offset;                // to the end, and add it there

    u8* head;
    u8* data;
    u8* tail;
    u8* end;
};

// ip_summed. On the way out, PARTIAL means that the card has to finish the checksum. On the
// way in, UNNECESSARY means that it has been checked, and so does PARTIAL: such a packet
// comes from this machine or its host, and was never on a wire.
#define CHECKSUM_NONE        0
#define CHECKSUM_UNNECESSARY 1
#define CHECKSUM_PARTIAL     3

#define PACKET_HOST      0
#define PACKET_BROADCAST 1
#define PACKET_MULTICAST 2
#define PACKET_OTHERHOST 3
#define PACKET_OUTGOING  4
#define PACKET_LOOPBACK  5

// Room for the headers of all layers
#define MAX_HEADER 128

struct sk_buff_head {
    struct list_head list;
    u32 qlen;
    spinlock_t lock;                // for the owner, the functions do not take it
};

// Never sleeps. `size` is the room between head and end.
struct sk_buff* alloc_skb(usize size);
void kfree_skb(struct sk_buff* skb);
// Another sk_buff for the same data. Nobody may change the data then.
struct sk_buff* skb_clone(struct sk_buff* skb);
// Another one with its own data
struct sk_buff* skb_copy(const struct sk_buff* skb, usize headroom, usize tailroom);
// Makes sure that the data belongs only to this one and has room in front. Pointers to the
// data change. Returns 0 or -ENOMEM.
int skb_cow(struct sk_buff* skb, usize headroom);
// Gives back the memory that counts for a socket
void skb_orphan(struct sk_buff* skb);
void skb_dst_drop(struct sk_buff* skb);
bool skb_cloned(const struct sk_buff* skb);

static inline struct sk_buff* skb_get(struct sk_buff* skb) {
    __atomic_add_fetch(&skb->users, 1, __ATOMIC_RELAXED);
    return skb;
}

static inline usize skb_headroom(const struct sk_buff* skb) {
    return skb->data - skb->head;
}

static inline usize skb_tailroom(const struct sk_buff* skb) {
    return skb->end - skb->tail;
}

static inline void skb_reserve(struct sk_buff* skb, usize size) {
    skb->data += size;
    skb->tail += size;
}

void skb_over_panic(const struct sk_buff* skb, usize size, cstr what);

static inline void* skb_put(struct sk_buff* skb, usize size) {
    u8* old = skb->tail;

    if (size > skb_tailroom(skb))
        skb_over_panic(skb, size, "put");

    skb->tail += size;
    skb->len += size;

    return old;
}

static inline void* skb_put_zero(struct sk_buff* skb, usize size) {
    return memset(skb_put(skb, size), 0, size);
}

static inline void* skb_put_data(struct sk_buff* skb, const void* data, usize size) {
    return memcpy(skb_put(skb, size), data, size);
}

static inline void* skb_push(struct sk_buff* skb, usize size) {
    if (size > skb_headroom(skb))
        skb_over_panic(skb, size, "push");

    skb->data -= size;
    skb->len += size;

    return skb->data;
}

// NULL if there is less
static inline void* skb_pull(struct sk_buff* skb, usize size) {
    if (size > skb->len) return NULL;

    skb->data += size;
    skb->len -= size;

    return skb->data;
}

static inline void skb_trim(struct sk_buff* skb, usize size) {
    if (size < skb->len) {
        skb->len = size;
        skb->tail = skb->data + size;
    }
}

static inline void skb_reset_mac_header(struct sk_buff* skb) {
    skb->mac_header = skb->data - skb->head;
}

static inline void skb_reset_network_header(struct sk_buff* skb) {
    skb->network_header = skb->data - skb->head;
}

static inline void skb_reset_transport_header(struct sk_buff* skb) {
    skb->transport_header = skb->data - skb->head;
}

static inline void* skb_mac_header(const struct sk_buff* skb) {
    return skb->head + skb->mac_header;
}

static inline void* skb_network_header(const struct sk_buff* skb) {
    return skb->head + skb->network_header;
}

static inline void* skb_transport_header(const struct sk_buff* skb) {
    return skb->head + skb->transport_header;
}

// Queues

static inline void skb_queue_head_init(struct sk_buff_head* queue) {
    INIT_LIST_HEAD(&queue->list);
    queue->qlen = 0;
    lock_init(&queue->lock);
}

static inline bool skb_queue_empty(const struct sk_buff_head* queue) {
    return __atomic_load_n(&queue->list.next, __ATOMIC_ACQUIRE) == &queue->list;
}

static inline struct sk_buff* skb_peek(const struct sk_buff_head* queue) {
    return skb_queue_empty(queue) ? NULL : list_entry(queue->list.next, struct sk_buff, node);
}

static inline struct sk_buff* skb_peek_tail(const struct sk_buff_head* queue) {
    return skb_queue_empty(queue) ? NULL : list_entry(queue->list.prev, struct sk_buff, node);
}

static inline struct sk_buff* skb_queue_next(const struct sk_buff_head* queue, const struct sk_buff* skb) {
    return skb->node.next == &queue->list ? NULL : list_entry(skb->node.next, struct sk_buff, node);
}

static inline void __skb_queue_tail(struct sk_buff_head* queue, struct sk_buff* skb) {
    list_add_tail(&skb->node, &queue->list);
    queue->qlen++;
}

static inline void __skb_queue_head(struct sk_buff_head* queue, struct sk_buff* skb) {
    list_add(&skb->node, &queue->list);
    queue->qlen++;
}

// Puts it behind another one
static inline void __skb_queue_after(struct sk_buff_head* queue, struct sk_buff* before, struct sk_buff* skb) {
    list_add(&skb->node, &before->node);
    queue->qlen++;
}

static inline void __skb_unlink(struct sk_buff_head* queue, struct sk_buff* skb) {
    list_del(&skb->node);
    queue->qlen--;
}

static inline struct sk_buff* __skb_dequeue(struct sk_buff_head* queue) {
    struct sk_buff* skb = skb_peek(queue);

    if (skb)
        __skb_unlink(queue, skb);

    return skb;
}

void __skb_queue_purge(struct sk_buff_head* queue);

#define skb_queue_walk(queue, skb) list_for_each_entry(skb, &(queue)->list, node)
#define skb_queue_walk_safe(queue, skb, tmp) list_for_each_entry_safe(skb, tmp, &(queue)->list, node)

// Checksums [RFC 1071] ----------------------------------------------------------------

// Adds up memory. The sum is not complete before csum_fold(), and always in network order.
u32 csum_partial(const void* data, usize size, u32 sum);

static inline u32 csum_add(u32 a, u32 b) {
    a += b;
    return a + (a < b);
}

static inline be16_t csum_fold(u32 sum) {
    sum = (sum & 0xFFFF) + (sum >> 16);
    sum = (sum & 0xFFFF) + (sum >> 16);

    return ~sum;
}

// Finishes a checksum that was left to the card
int skb_checksum_help(struct sk_buff* skb);

#endif // _SKBUFF_H

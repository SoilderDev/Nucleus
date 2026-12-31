#include <nucleus/init.h>
#include <nucleus/mem/slab.h>
#include <nucleus/net/ip.h>
#include <nucleus/time/timer.h>

// Puts fragments together again, for both versions of IP

#define FRAG_MEMORY  (4U << 20)     // for all packets that are not complete
#define FRAG_TIMEOUT (30 * TIMER_HZ)
#define MAX_PACKET   65535

struct frag_queue {
    struct list_head node;
    struct frag_key key;
    struct net_device* dev;         // of the first one that arrived, which keeps a reference to it
    struct sk_buff_head parts;      // sorted by offset, which is in skb->hash
    u32 length;                     // of the whole, once the last part is there
    u32 have;
    bool gone;
    u32 refs;                       // the table, and the timer
    u32 memory;
    struct soft_timer timer;
};

static LIST_HEAD(queues);
static spinlock_t frag_lock = SPINLOCK_INIT;
static u32 frag_memory = 0;

static void put_queue(struct frag_queue* q) {
    if (__atomic_sub_fetch(&q->refs, 1, __ATOMIC_ACQ_REL)) return;

    __skb_queue_purge(&q->parts);
    dev_put(q->dev);
    kfree(q);
}

// With frag_lock held
static void remove_queue(struct frag_queue* q) {
    if (q->gone) return;

    q->gone = true;
    list_del(&q->node);
    frag_memory -= q->memory;

    if (del_soft_timer(&q->timer))
        put_queue(q);

    put_queue(q);
}

static void timed_out(struct soft_timer* timer) {
    struct frag_queue* q = container_of(timer, struct frag_queue, timer);
    struct sk_buff* first = NULL;

    spin_lock_bh(&frag_lock);

    if (!q->gone) {
        SNMP_INC(IP_REASMTIMEOUT);
        SNMP_INC(IP_REASMFAILS);
        first = skb_peek(&q->parts);

        if (first && !first->hash)
            __skb_unlink(&q->parts, first);
        else
            first = NULL;

        remove_queue(q);
    }

    spin_unlock_bh(&frag_lock);

    if (first) {
        icmp_send_error(first, ICMP_ERR_REASSEMBLY, 0);
        kfree_skb(first);
    }

    put_queue(q);
}

static struct frag_queue* get_queue(const struct frag_key* key, struct net_device* dev) {
    struct frag_queue* q;

    list_for_each_entry(q, &queues, node) {
        if (q->dev->net == dev->net && q->key.id == key->id && q->key.proto == key->proto && q->key.iif == key->iif &&
            ipv6_addr_equal(&q->key.saddr, &key->saddr) && ipv6_addr_equal(&q->key.daddr, &key->daddr)) return q;
    }

    // The oldest ones make room
    while (frag_memory > FRAG_MEMORY && !list_empty(&queues))
        remove_queue(list_entry(queues.next, struct frag_queue, node));

    q = kzalloc(sizeof(*q));

    if (!q) return NULL;

    q->key = *key;
    q->dev = dev_hold(dev);
    q->refs = 2;
    skb_queue_head_init(&q->parts);
    soft_timer_setup(&q->timer, timed_out);
    mod_soft_timer(&q->timer, timer_ticks() + FRAG_TIMEOUT);
    list_add_tail(&q->node, &queues);

    return q;
}

// Those of an interface that goes away
void ip_frag_flush(struct net_device* dev) {
    struct frag_queue* q;
    struct frag_queue* tmp;

    spin_lock_bh(&frag_lock);

    list_for_each_entry_safe(q, tmp, &queues, node) {
        struct sk_buff* part;
        bool uses = q->dev == dev;

        skb_queue_walk(&q->parts, part)
            uses |= part->dev == dev;

        if (uses)
            remove_queue(q);
    }

    spin_unlock_bh(&frag_lock);
}

static struct sk_buff* join(struct frag_queue* q) {
    struct sk_buff* first = skb_peek(&q->parts);
    u8* headers = skb_network_header(first);
    u32 size = first->data - headers;
    struct sk_buff* whole = alloc_skb(MAX_HEADER + size + q->length);
    struct sk_buff* part;

    if (!whole) return NULL;

    skb_reserve(whole, MAX_HEADER);
    skb_reset_mac_header(whole);
    skb_reset_network_header(whole);
    skb_put_data(whole, headers, size);
    skb_pull(whole, size);
    whole->dev = first->dev;
    whole->dst = first->dst ? dst_hold(first->dst) : NULL;
    whole->protocol = first->protocol;
    whole->pkt_type = first->pkt_type;
    whole->tstamp = first->tstamp;
    whole->skb_iif = first->skb_iif;
    whole->loop_iif = first->loop_iif;
    memcpy(whole->cb, first->cb, sizeof(whole->cb));

    skb_queue_walk(&q->parts, part)
        skb_put_data(whole, part->data, part->len);

    return whole;
}

struct sk_buff* ip_frag_queue(struct sk_buff* skb, const struct frag_key* key, u32 offset, bool more) {
    struct sk_buff* whole = NULL;
    struct sk_buff* before = NULL;
    struct sk_buff* part;
    u32 end = offset + skb->len;

    SNMP_INC(IP_REASMREQDS);
    spin_lock_bh(&frag_lock);

    struct frag_queue* q = get_queue(key, skb->dev);

    if (!q) goto drop;

    // Only the last one can have another length than a multiple of 8
    if (!skb->len || end > MAX_PACKET || (more && (skb->len & 7)) || (!more && q->length && q->length != end) ||
        (q->length && end > q->length)) goto discard;

    skb_queue_walk(&q->parts, part) {
        if (part->hash >= offset) break;

        before = part;
    }

    struct sk_buff* next = before ? skb_queue_next(&q->parts, before) : skb_peek(&q->parts);

    // The same once more
    if (next && next->hash == offset && next->len == skb->len) goto drop;

    // Parts that overlap are an attack [RFC 5722]
    if ((before && before->hash + before->len > offset) || (next && next->hash < end) || (!more && next)) goto discard;

    skb->hash = offset;
    skb_orphan(skb);

    if (before)
        __skb_queue_after(&q->parts, before, skb);
    else
        __skb_queue_head(&q->parts, skb);

    q->have += skb->len;
    q->memory += skb->truesize;
    frag_memory += skb->truesize;

    if (!more)
        q->length = end;

    if (q->length && q->have == q->length) {
        whole = join(q);
        remove_queue(q);

        if (whole)
            SNMP_INC(IP_REASMOKS);
        else
            SNMP_INC(IP_REASMFAILS);
    }

    spin_unlock_bh(&frag_lock);

    return whole;

discard:
    SNMP_INC(IP_REASMFAILS);
    remove_queue(q);
drop:
    spin_unlock_bh(&frag_lock);
    kfree_skb(skb);

    return NULL;
}

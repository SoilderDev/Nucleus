#include <nucleus/errno.h>
#include <nucleus/stdio.h>
#include <nucleus/mem/slab.h>
#include <nucleus/net/ip.h>
#include <nucleus/net/skbuff.h>

// Behind the data, for all that share it
struct skb_shared {
    u32 dataref;
};

static kmem_cache_t* cache;

static struct skb_shared* shared(const struct sk_buff* skb) {
    return (struct skb_shared*)skb->end;
}

static struct sk_buff* alloc_head(void) {
    kmem_cache_t* c = __atomic_load_n(&cache, __ATOMIC_ACQUIRE);

    if (!c) {
        kmem_cache_t* expected = NULL;

        c = kmem_cache_create("skbuff_head_cache", sizeof(struct sk_buff), 64, NULL);
        if (!c) return NULL;

        // Another CPU can be faster; then this one stays unused
        if (!__atomic_compare_exchange_n(&cache, &expected, c, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            c = expected;
    }

    return kmem_cache_alloc(c);
}

struct sk_buff* alloc_skb(usize size) {
    size = (size + 7) & ~7UL;

    struct sk_buff* skb = alloc_head();
    if (!skb) return NULL;

    u8* data = kmalloc(size + sizeof(struct skb_shared));

    if (!data) {
        kmem_cache_free(cache, skb);
        return NULL;
    }

    memset(skb, 0, sizeof(*skb));
    INIT_LIST_HEAD(&skb->node);
    skb->users = 1;
    skb->head = skb->data = skb->tail = data;
    skb->end = data + size;
    skb->truesize = size + sizeof(*skb) + sizeof(struct skb_shared);
    shared(skb)->dataref = 1;

    return skb;
}

void skb_orphan(struct sk_buff* skb) {
    if (skb->destructor)
        skb->destructor(skb);

    skb->destructor = NULL;
    skb->sk = NULL;
}

void skb_dst_drop(struct sk_buff* skb) {
    if (skb->dst)
        dst_release(skb->dst);

    skb->dst = NULL;
}

static void release_data(struct sk_buff* skb) {
    if (!__atomic_sub_fetch(&shared(skb)->dataref, 1, __ATOMIC_ACQ_REL))
        kfree(skb->head);
}

void kfree_skb(struct sk_buff* skb) {
    if (!skb || __atomic_sub_fetch(&skb->users, 1, __ATOMIC_ACQ_REL)) return;

    skb_orphan(skb);
    skb_dst_drop(skb);
    release_data(skb);
    kmem_cache_free(cache, skb);
}

bool skb_cloned(const struct sk_buff* skb) {
    return __atomic_load_n(&shared(skb)->dataref, __ATOMIC_ACQUIRE) > 1;
}

// Everything but the data and the owner
static void copy_header(struct sk_buff* to, const struct sk_buff* from) {
    to->dev = from->dev;
    to->dst = from->dst ? dst_hold(from->dst) : NULL;
    memcpy(to->cb, from->cb, sizeof(to->cb));
    to->protocol = from->protocol;
    to->pkt_type = from->pkt_type;
    to->ip_summed = from->ip_summed;
    to->skb_iif = from->skb_iif;
    to->loop_iif = from->loop_iif;
    to->priority = from->priority;
    to->hash = from->hash;
    to->tstamp = from->tstamp;
    to->mac_header = from->mac_header;
    to->network_header = from->network_header;
    to->transport_header = from->transport_header;
    to->csum_start = from->csum_start;
    to->csum_offset = from->csum_offset;
}

struct sk_buff* skb_clone(struct sk_buff* skb) {
    struct sk_buff* clone = alloc_head();
    if (!clone) return NULL;

    memset(clone, 0, sizeof(*clone));
    INIT_LIST_HEAD(&clone->node);
    clone->users = 1;
    clone->len = skb->len;
    clone->truesize = skb->truesize;
    clone->head = skb->head;
    clone->data = skb->data;
    clone->tail = skb->tail;
    clone->end = skb->end;
    copy_header(clone, skb);
    __atomic_add_fetch(&shared(skb)->dataref, 1, __ATOMIC_RELAXED);

    return clone;
}

// Moves the positions in the headers, for data that begins `shift` bytes later
static void shift_headers(struct sk_buff* skb, i64 shift) {
    skb->mac_header += shift;
    skb->network_header += shift;
    skb->transport_header += shift;
    skb->csum_start += shift;
}

struct sk_buff* skb_copy(const struct sk_buff* skb, usize headroom, usize tailroom) {
    // Headers that were taken away already are behind data, and are copied as well
    usize before = skb_headroom(skb);
    usize room = before > headroom ? before : headroom;
    struct sk_buff* copy = alloc_skb(room + skb->len + tailroom);

    if (!copy) return NULL;

    skb_reserve(copy, room);
    memcpy(copy->data - before, skb->head, before + skb->len);
    copy->tail += skb->len;
    copy->len = skb->len;
    copy_header(copy, skb);
    shift_headers(copy, room - before);

    return copy;
}

int skb_cow(struct sk_buff* skb, usize headroom) {
    usize before = skb_headroom(skb);

    if (before >= headroom && !skb_cloned(skb)) return 0;

    usize room = before >= headroom ? before : headroom + 32;
    usize tail = skb_tailroom(skb);
    usize size = (room + skb->len + tail + 7) & ~7UL;
    u8* data = kmalloc(size + sizeof(struct skb_shared));

    if (!data) return -ENOMEM;

    memcpy(data + room - before, skb->head, before + skb->len);
    release_data(skb);
    skb->head = data;
    skb->data = data + room;
    skb->tail = skb->data + skb->len;
    skb->end = data + size;
    shared(skb)->dataref = 1;
    shift_headers(skb, room - before);

    return 0;
}

void skb_over_panic(const struct sk_buff* skb, usize size, cstr what) {
    pr_emerg("skb_%s: no room for %lu bytes: len %u, headroom %lu, tailroom %lu\n", what, size, skb->len,
             skb_headroom(skb), skb_tailroom(skb));
}

void __skb_queue_purge(struct sk_buff_head* queue) {
    struct sk_buff* skb;

    while ((skb = __skb_dequeue(queue)))
        kfree_skb(skb);
}

u32 csum_partial(const void* data, usize size, u32 start) {
    const u8* p = data;
    u64 sum = start;
    usize words = size / 8;

    // The carry goes from one addition to the next, and lea and dec do not touch it
    if (words) {
        __asm__("clc\n"
                "1:\tadcq (%1), %0\n\t"
                "leaq 8(%1), %1\n\t"
                "decq %2\n\t"
                "jnz 1b\n\t"
                "adcq $0, %0"
                : "+r"(sum), "+r"(p), "+r"(words) :: "memory", "cc");
    }

    u64 rest = 0;

    memcpy(&rest, p, size % 8);
    sum += rest;
    sum += sum < rest;
    sum = (sum & 0xFFFFFFFF) + (sum >> 32);
    sum = (sum & 0xFFFFFFFF) + (sum >> 32);

    return sum;
}

int skb_checksum_help(struct sk_buff* skb) {
    if (skb->ip_summed != CHECKSUM_PARTIAL) return 0;

    if (skb_cow(skb, 0)) return -ENOMEM;

    u8* start = skb->head + skb->csum_start;
    be16_t* where = (be16_t*)(start + skb->csum_offset);
    be16_t sum = csum_fold(csum_partial(start, skb->tail - start, 0));

    // 0 would mean that there is none, and is the same number
    *where = sum ? sum : 0xFFFF;
    skb->ip_summed = CHECKSUM_NONE;

    return 0;
}

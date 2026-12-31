#include <nucleus/bpf.h>
#include <nucleus/errno.h>
#include <nucleus/mem/slab.h>
#include <nucleus/net/sock.h>
#include <nucleus/uaccess.h>
#include <nucleus/util/rcu.h>

// Filters with which a socket chooses its packets, see <nucleus/bpf.h>

// Offsets that mean something else than the packet from skb->data
#define SKF_AD_OFF  (-0x1000)
#define SKF_NET_OFF (-0x100000)
#define SKF_LL_OFF  (-0x200000)

struct sk_filter {
    struct rcu_head rcu;
    u32 len;
    struct sock_filter insns[];
};

static void free_filter(struct rcu_head* head) {
    kfree(container_of(head, struct sk_filter, rcu));
}

void filter_replace(struct sk_filter** slot, struct sk_filter* filter) {
    struct sk_filter* old = __atomic_exchange_n(slot, filter, __ATOMIC_ACQ_REL);

    if (old)
        call_rcu(&old->rcu, free_filter);
}

int filter_create(const void* value, socklen_t len, struct sk_filter** out) {
    struct sock_fprog prog;

    if (len != sizeof(prog)) return -EINVAL;

    memcpy(&prog, value, sizeof(prog));

    if (!prog.len || prog.len > BPF_MAXINSNS) return -EINVAL;

    struct sk_filter* filter = kmalloc(sizeof(*filter) + prog.len * sizeof(struct sock_filter));

    if (!filter) return -ENOMEM;

    int error = 0;

    filter->len = prog.len;

    if (copy_from_user(filter->insns, prog.filter, prog.len * sizeof(struct sock_filter)))
        error = -EFAULT;
    else if (!bpf_check(filter->insns, prog.len))
        error = -EINVAL;

    if (error) {
        kfree(filter);
        return error;
    }

    *out = filter;

    return 0;
}

int sk_attach_filter(struct sock* sk, const void* value, socklen_t len) {
    struct sk_filter* filter;

    if (sk->filter_locked) return -EPERM;

    int error = filter_create(value, len, &filter);

    if (!error)
        filter_replace(&sk->filter, filter);

    return error;
}

int sk_detach_filter(struct sock* sk) {
    if (sk->filter_locked) return -EPERM;
    if (!sk->filter) return -ENOENT;

    filter_replace(&sk->filter, NULL);

    return 0;
}

// Reads 1, 2 or 4 bytes. False if they are not there, which ends the program.
static bool load(const void* data, i32 offset, u32 size, u32* out) {
    const struct sk_buff* skb = data;
    const u8* p = skb->data + offset;

    if (offset < 0) {
        if (offset >= SKF_AD_OFF) {
            switch (offset - SKF_AD_OFF) {
            case 0:
                *out = ntohs(skb->protocol);
                return true;
            case 4:
                *out = skb->pkt_type;
                return true;
            case 8:
                *out = skb->dev ? skb->dev->ifindex : 0;
                return true;
            case 28:
                *out = skb->dev ? skb->dev->type : 0;
                return true;
            case 44:                        // VLAN tag, and whether there is one
            case 48:
            case 60:
                *out = 0;
                return true;
            default:
                return false;
            }
        }

        if (offset >= SKF_NET_OFF)
            p = (u8*)skb_network_header(skb) + (offset - SKF_NET_OFF);
        else if (offset >= SKF_LL_OFF)
            p = (u8*)skb_mac_header(skb) + (offset - SKF_LL_OFF);
        else
            return false;
    }

    if (p < skb->head || p > skb->tail || size > (usize)(skb->tail - p)) return false;

    *out = size == 1 ? *p : size == 2 ? get_be16(p) : get_be32(p);

    return true;
}

u32 filter_run(const struct sk_filter* filter, const struct sk_buff* skb) {
    return filter ? bpf_run(filter->insns, filter->len, load, skb, skb->len) : ~0U;
}

u32 sk_run_filter(struct sock* sk, const struct sk_buff* skb) {
    return filter_run(rcu_dereference(sk->filter), skb);
}

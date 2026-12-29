#include <nucleus/errno.h>
#include <nucleus/mem/slab.h>
#include <nucleus/net/sock.h>
#include <nucleus/uaccess.h>
#include <nucleus/util/rcu.h>

// Small programs with which a socket chooses its packets (classic BPF). They run on an
// imaginary machine with two registers and 16 words of memory, and can only jump forward, so
// they always end.

#define MAX_INSNS 4096
#define MEM_WORDS 16

// Class
#define BPF_CLASS(code) ((code) & 7)
#define BPF_LD   0
#define BPF_LDX  1
#define BPF_ST   2
#define BPF_STX  3
#define BPF_ALU  4
#define BPF_JMP  5
#define BPF_RET  6
#define BPF_MISC 7
// Loads: size and mode
#define BPF_SIZE(code) ((code) & 0x18)
#define BPF_W    0x00
#define BPF_H    0x08
#define BPF_B    0x10
#define BPF_MODE(code) ((code) & 0xE0)
#define BPF_IMM  0x00
#define BPF_ABS  0x20
#define BPF_IND  0x40
#define BPF_MEM  0x60
#define BPF_LEN  0x80
#define BPF_MSH  0xA0
// Arithmetic and jumps
#define BPF_OP(code) ((code) & 0xF0)
#define BPF_X    0x08
#define BPF_RVAL(code) ((code) & 0x18)
#define BPF_TAX_TXA(code) ((code) & 0xF8)

// Offsets that mean something else than the packet from skb->data
#define SKF_AD_OFF  (-0x1000)
#define SKF_NET_OFF (-0x100000)
#define SKF_LL_OFF  (-0x200000)

struct sock_filter {
    u16 code;
    u8 jt, jf;
    u32 k;
};

struct sock_fprog {
    u16 len;
    struct sock_filter* filter;
};

struct sk_filter {
    struct rcu_head rcu;
    u32 len;
    struct sock_filter insns[];
};

// Whether the program can only do what it should
static bool check(const struct sock_filter* insns, u32 count) {
    for (u32 i = 0; i < count; i++) {
        const struct sock_filter* f = &insns[i];
        u16 op = BPF_OP(f->code);

        switch (BPF_CLASS(f->code)) {
        case BPF_LD:
            if (BPF_MODE(f->code) == BPF_MSH || BPF_MODE(f->code) > BPF_LEN || BPF_SIZE(f->code) == 0x18) return false;
            if (BPF_MODE(f->code) == BPF_MEM && f->k >= MEM_WORDS) return false;
            break;
        case BPF_LDX:
            if (BPF_MODE(f->code) == BPF_ABS || BPF_MODE(f->code) == BPF_IND || BPF_MODE(f->code) > BPF_MSH) return false;
            if (BPF_MODE(f->code) == BPF_MEM && f->k >= MEM_WORDS) return false;
            break;
        case BPF_ST:
        case BPF_STX:
            if (f->k >= MEM_WORDS) return false;
            break;
        case BPF_ALU:
            if (op > 0xA0) return false;
            // Division by 0
            if ((op == 0x30 || op == 0x90) && !(f->code & BPF_X) && !f->k) return false;
            if ((op == 0x60 || op == 0x70) && !(f->code & BPF_X) && f->k >= 32) return false;
            break;
        case BPF_JMP:
            if (op > 0x40) return false;
            if (op == 0x00 ? f->k >= count - i - 1 : i + f->jt + 1 >= count || i + f->jf + 1 >= count) return false;
            break;
        case BPF_RET:
            if (BPF_RVAL(f->code) == 0x18) return false;
            break;
        case BPF_MISC:
            if (BPF_TAX_TXA(f->code) != 0x00 && BPF_TAX_TXA(f->code) != 0x80) return false;
            break;
        }
    }

    return BPF_CLASS(insns[count - 1].code) == BPF_RET;
}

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

    if (!prog.len || prog.len > MAX_INSNS) return -EINVAL;

    struct sk_filter* filter = kmalloc(sizeof(*filter) + prog.len * sizeof(struct sock_filter));

    if (!filter) return -ENOMEM;

    int error = 0;

    filter->len = prog.len;

    if (copy_from_user(filter->insns, prog.filter, prog.len * sizeof(struct sock_filter)))
        error = -EFAULT;
    else if (!check(filter->insns, prog.len))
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
static bool load(const struct sk_buff* skb, i32 offset, u32 size, u32* out) {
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

static u32 alu(u16 op, u32 a, u32 b, bool* error) {
    switch (op) {
    case 0x00: return a + b;
    case 0x10: return a - b;
    case 0x20: return a * b;
    case 0x30: *error = !b; return b ? a / b : 0;
    case 0x40: return a | b;
    case 0x50: return a & b;
    case 0x60: return a << (b & 31);
    case 0x70: return a >> (b & 31);
    case 0x80: return -a;
    case 0x90: *error = !b; return b ? a % b : 0;
    default:   return a ^ b;
    }
}

u32 filter_run(const struct sk_filter* filter, const struct sk_buff* skb) {
    u32 a = 0, x = 0;
    u32 mem[MEM_WORDS] = { 0 };

    if (!filter) return ~0U;

    for (u32 i = 0; i < filter->len; i++) {
        const struct sock_filter* f = &filter->insns[i];
        u32 size = BPF_SIZE(f->code) == BPF_W ? 4 : BPF_SIZE(f->code) == BPF_H ? 2 : 1;
        u32 operand = f->code & BPF_X ? x : f->k;
        bool error = false;

        switch (BPF_CLASS(f->code)) {
        case BPF_LD:
            switch (BPF_MODE(f->code)) {
            case BPF_IMM: a = f->k; break;
            case BPF_ABS: error = !load(skb, f->k, size, &a); break;
            case BPF_IND: error = !load(skb, x + f->k, size, &a); break;
            case BPF_MEM: a = mem[f->k]; break;
            default:      a = skb->len; break;
            }
            break;
        case BPF_LDX:
            switch (BPF_MODE(f->code)) {
            case BPF_IMM: x = f->k; break;
            case BPF_MEM: x = mem[f->k]; break;
            case BPF_LEN: x = skb->len; break;
            default:                        // the length of an IPv4 header
                error = !load(skb, f->k, 1, &x);
                x = (x & 0xF) * 4;
                break;
            }
            break;
        case BPF_ST:
            mem[f->k] = a;
            break;
        case BPF_STX:
            mem[f->k] = x;
            break;
        case BPF_ALU:
            a = alu(BPF_OP(f->code), a, operand, &error);
            break;
        case BPF_JMP:
            switch (BPF_OP(f->code)) {
            case 0x00: i += f->k; break;
            case 0x10: i += a == operand ? f->jt : f->jf; break;
            case 0x20: i += a > operand ? f->jt : f->jf; break;
            case 0x30: i += a >= operand ? f->jt : f->jf; break;
            default:   i += a & operand ? f->jt : f->jf; break;
            }
            break;
        case BPF_RET:
            return BPF_RVAL(f->code) == 0x10 ? a : BPF_RVAL(f->code) == 0x08 ? x : f->k;
        default:
            if (BPF_TAX_TXA(f->code))
                a = x;
            else
                x = a;
            break;
        }

        if (error) return 0;
    }

    return 0;
}

u32 sk_run_filter(struct sock* sk, const struct sk_buff* skb) {
    return filter_run(rcu_dereference(sk->filter), skb);
}

#include <nucleus/bpf.h>

bool bpf_check(const struct sock_filter* insns, u32 count) {
    for (u32 i = 0; i < count; i++) {
        const struct sock_filter* f = &insns[i];
        u16 op = BPF_OP(f->code);

        switch (BPF_CLASS(f->code)) {
        case BPF_LD:
            if (BPF_MODE(f->code) == BPF_MSH || BPF_MODE(f->code) > BPF_LEN || BPF_SIZE(f->code) == 0x18) return false;
            if (BPF_MODE(f->code) == BPF_MEM && f->k >= BPF_MEMWORDS) return false;
            break;
        case BPF_LDX:
            if (BPF_MODE(f->code) == BPF_ABS || BPF_MODE(f->code) == BPF_IND || BPF_MODE(f->code) > BPF_MSH) return false;
            if (BPF_MODE(f->code) == BPF_MEM && f->k >= BPF_MEMWORDS) return false;
            break;
        case BPF_ST:
        case BPF_STX:
            if (f->k >= BPF_MEMWORDS) return false;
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

u32 bpf_run(const struct sock_filter* insns, u32 count, bpf_load_t load, const void* data, u32 length) {
    u32 a = 0, x = 0;
    u32 mem[BPF_MEMWORDS] = { 0 };

    for (u32 i = 0; i < count; i++) {
        const struct sock_filter* f = &insns[i];
        u32 size = BPF_SIZE(f->code) == BPF_W ? 4 : BPF_SIZE(f->code) == BPF_H ? 2 : 1;
        u32 operand = f->code & BPF_X ? x : f->k;
        bool error = false;

        switch (BPF_CLASS(f->code)) {
        case BPF_LD:
            switch (BPF_MODE(f->code)) {
            case BPF_IMM: a = f->k; break;
            case BPF_ABS: error = !load(data, f->k, size, &a); break;
            case BPF_IND: error = !load(data, x + f->k, size, &a); break;
            case BPF_MEM: a = mem[f->k]; break;
            default:      a = length; break;
            }
            break;
        case BPF_LDX:
            switch (BPF_MODE(f->code)) {
            case BPF_IMM: x = f->k; break;
            case BPF_MEM: x = mem[f->k]; break;
            case BPF_LEN: x = length; break;
            default:                        // the length of an IPv4 header
                error = !load(data, f->k, 1, &x);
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


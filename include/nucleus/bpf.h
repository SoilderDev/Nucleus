#ifndef _BPF_H
#define _BPF_H

#include <nucleus/kernel.h>

// Classic BPF: small programs with which programs filter packets and system calls. They run on
// an imaginary machine with two registers and 16 words of memory, and can only jump forward, so
// they always end.

#define BPF_MAXINSNS 4096
#define BPF_MEMWORDS 16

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

struct sock_filter {
    u16 code;
    u8 jt, jf;
    u32 k;
};

struct sock_fprog {
    u16 len;
    struct sock_filter* filter;
};

// Reads 1, 2 or 4 bytes of what the program is about. False if they are not there, which ends it.
typedef bool (*bpf_load_t)(const void* data, i32 offset, u32 size, u32* out);

// Whether the program can only do what it should
bool bpf_check(const struct sock_filter* insns, u32 count);
// Returns what the program returns, or 0 if it was ended
u32 bpf_run(const struct sock_filter* insns, u32 count, bpf_load_t load, const void* data, u32 length);

#endif // _BPF_H

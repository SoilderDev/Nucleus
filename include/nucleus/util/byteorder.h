#ifndef _BYTEORDER_H
#define _BYTEORDER_H

#include <nucleus/kernel.h>

// Numbers in network headers have the most significant byte first. These types are for
// such numbers, and only documentation: the compiler does not check them.
typedef u16 be16_t;
typedef u32 be32_t;

// Usable for constants, too
#define htons(x) ((be16_t)__builtin_bswap16((u16)(x)))
#define htonl(x) ((be32_t)__builtin_bswap32((u32)(x)))
#define ntohs(x) ((u16)__builtin_bswap16((be16_t)(x)))
#define ntohl(x) ((u32)__builtin_bswap32((be32_t)(x)))

// From memory of any alignment
static inline u16 get_be16(const void* p) {
    const u8* b = p;

    return b[0] << 8 | b[1];
}

static inline u32 get_be32(const void* p) {
    return (u32)get_be16(p) << 16 | get_be16((const u8*)p + 2);
}

static inline void put_be16(u16 value, void* p) {
    ((u8*)p)[0] = value >> 8;
    ((u8*)p)[1] = value;
}

static inline void put_be32(u32 value, void* p) {
    put_be16(value >> 16, p);
    put_be16(value, (u8*)p + 2);
}

#endif // _BYTEORDER_H

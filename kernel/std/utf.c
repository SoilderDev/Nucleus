#include <nucleus/errno.h>
#include <nucleus/string.h>
#include <nucleus/util/utf.h>

int utf8_to_utf16(cstr text, u16* out, usize max) {
    const u8* in = (const u8*)text;
    usize length = 0;

    while (*in) {
        u32 c = *in++;

        if (c >= 0x80) {
            int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : 1;

            if (c < 0xC2 || c >= 0xF5) return -EINVAL;

            c &= 0x3F >> more;

            for (int i = 0; i < more; i++) {
                if ((*in & 0xC0) != 0x80) return -EINVAL;

                c = c << 6 | (*in++ & 0x3F);
            }

            // Longer than necessary, a surrogate, or not a character
            if ((more == 2 && c < 0x800) || (more == 3 && c < 0x10000) || (c >= 0xD800 && c < 0xE000) || c > 0x10FFFF)
                return -EINVAL;
        }

        if (length + (c >= 0x10000 ? 2 : 1) > max) return -ENAMETOOLONG;

        if (c >= 0x10000) {
            out[length++] = 0xD800 | (c - 0x10000) >> 10;
            out[length++] = 0xDC00 | ((c - 0x10000) & 0x3FF);
        } else {
            out[length++] = c;
        }
    }

    return length;
}

usize utf16_to_utf8(const u16* in, usize count, char* out, usize size) {
    usize length = 0;

    for (usize i = 0; i < count; i++) {
        u32 c = in[i];
        char text[4];

        if (c >= 0xD800 && c < 0xDC00 && i + 1 < count && in[i + 1] >= 0xDC00 && in[i + 1] < 0xE000)
            c = 0x10000 + ((c & 0x3FF) << 10 | (in[++i] & 0x3FF));
        else if (c >= 0xD800 && c < 0xE000)
            c = 0xFFFD;

        usize bytes = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;

        for (usize j = bytes; j-- > 1; c >>= 6)
            text[j] = 0x80 | (c & 0x3F);

        text[0] = (bytes == 1 ? 0 : bytes == 2 ? 0xC0 : bytes == 3 ? 0xE0 : 0xF0) | c;

        if (length + bytes >= size) return 0;

        memcpy(out + length, text, bytes);
        length += bytes;
    }

    out[length] = '\0';

    return length;
}

#ifndef _NUCLEUS_UTF_H
#define _NUCLEUS_UTF_H

#include <nucleus/kernel.h>

// Returns the length, -EINVAL for what is no valid text, or -ENAMETOOLONG
int utf8_to_utf16(cstr in, u16* out, usize max);

// Returns the length, or 0 if it does not fit. Halves of a character become U+FFFD.
usize utf16_to_utf8(const u16* in, usize count, char* out, usize size);

#endif // _NUCLEUS_UTF_H

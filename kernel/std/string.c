#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/string.h>
#include <nucleus/smp/smp.h>

usize strlen(cstr s) {
    usize i = 0;
    while (s[i]) i++;
    return i;
}

int strcmp(cstr s1, cstr s2) {
    usize i = 0;
    while (s1[i] && s2[i] && s1[i] == s2[i]) i++;
    return (unsigned char)s1[i] - (unsigned char)s2[i];
}

void strcpy(char* dst, cstr src) {
    usize i = 0;
    while (src[i]) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0; // null terminator
}

char* strstr(cstr haystack, cstr needle) {
    if (!*needle)  // Empty needle
        return (char*)haystack;

    for (; *haystack; haystack++) {

        cstr h = haystack;
        cstr n = needle;

        while (*h && *n && (*h == *n)) {
            h++;
            n++;
        }

        if (!*n)  // Reached end of needle → match
            return (char*)haystack;
    }

    return NULL;
}


char *strchr(cstr s, int c) {
    while (*s) {
        if (*s == (char)c) {
            return (char *)s; // cast to remove const
        }
        s++;
    }
    if (c == '\0') {
        return (char *)s; // return pointer to null terminator
    }
    return NULL;
}

void *memcpy(void *dest, const void *src, usize n) {
    unsigned char *d = dest;
    const unsigned char *s = src;
    for (usize i = 0; i < n; i++) d[i] = s[i];
    return dest;
}

void *memmove(void *dest, const void *src, usize n) {
    unsigned char *d = dest;
    const unsigned char *s = src;
    if (d < s) {
        for (usize i = 0; i < n; i++) d[i] = s[i];
    } else if (d > s) {
        for (usize i = n; i != 0; i--) d[i - 1] = s[i - 1];
    }
    return dest;
}

void *memset(void *s, int c, usize n) {
    unsigned char *p = s;
    for (usize i = 0; i < n; i++) p[i] = (unsigned char)c;
    return s;
}

int memcmp(const void *s1, const void *s2, usize n) {
    const unsigned char *a = s1;
    const unsigned char *b = s2;
    for (usize i = 0; i < n; i++) {
        if (a[i] != b[i]) return a[i] - b[i];
    }
    return 0;
}

void *memchr(const void *s, int c, usize n) {
    const unsigned char *p = s;
    for (usize i = 0; i < n; i++) {
        if (p[i] == (unsigned char)c) return (void *)(p + i);
    }
    return NULL;
}

void *memccpy(void *dest, const void *src, int c, usize n) {
    unsigned char *d = dest;
    const unsigned char *s = src;
    for (usize i = 0; i < n; i++) {
        d[i] = s[i];
        if (s[i] == (unsigned char)c) return d + i + 1;
    }
    return NULL;
}

usize strnlen(cstr s, usize maxlen)
{
    cstr p = s;

    while (maxlen-- && *p)
        p++;

    return (usize)(p - s);
}

char *strncpy(char *dest, cstr src, usize n) {
    usize i = 0;

    // Copy characters from src to dest
    while (i < n && src[i] != '\0') {
        dest[i] = src[i];
        i++;
    }

    // Pad with null bytes if src is shorter than n
    while (i < n) {
        dest[i] = '\0';
        i++;
    }

    return dest;
}

int strncmp(cstr s1, cstr s2, usize n) {
    usize i = 0;

    while (i < n && s1[i] && s2[i] && s1[i] == s2[i]) {
        i++;
    }

    if (i == n) {
        return 0;
    }

    return (unsigned char)s1[i] - (unsigned char)s2[i];
}

char* strtok_r(char* str, cstr delim, char** save)
{
    char* next = *save;
    if (str)
        next = str;     // Initialize on first call
    if (!next)
    {
        *save = NULL;
        return NULL;    // No more tokens
    }

    // Skip leading delimiters
    while (*next)
    {
        cstr d = delim;
        int is_delim = 0;
        while (*d)
        {
            if (*next == *d)
            {
                is_delim = 1;
                break;
            }
            d++;
        }
        if (!is_delim)
            break;
        next++;
    }

    if (*next == '\0')  // No more tokens
    {
        *save = NULL;
        return NULL;
    }

    // Start of token
    char* start = next;

    // Find the end of the token
    while (*next)
    {
        cstr d = delim;
        int is_delim = 0;
        while (*d)
        {
            if (*next == *d)
            {
                is_delim = 1;
                break;
            }
            d++;
        }
        if (is_delim)
        {
            *next = '\0';
            next++;
            *save = next;
            return start;
        }
        next++;
    }

    // Last token (no delimiter at end)
    *save = NULL;
    return start;
}

char* strtok(char* str, cstr delim)
{
    static char* next[SMP_MAX_CPUS];
    usize cpu = smp_online_count() > 1 ? smp_cpu_id() : 0;

    return strtok_r(str, delim, &next[cpu]);
}

char *strrchr(cstr s, int c) {
    cstr last = NULL;

    while (*s) {
        if (*s == (char)c)
            last = s;
        s++;
    }

    if ((char)c == '\0')
        return (char *)s;

    return (char *)last;
}

void append(char *dest, cstr src)
{
    while (*dest != '\0') {
        dest++;
    }

    while (*src != '\0') {
        *dest = *src;
        dest++;
        src++;
    }

    *dest = '\0';
}

int kstrtou32(cstr text, u32 base, u32* out) {
    bool hex = text[0] == '0' && (text[1] | 0x20) == 'x';
    u64 value = 0;

    if (!base)
        base = hex ? 16 : text[0] == '0' ? 8 : 10;
    if (base == 16 && hex)
        text += 2;

    cstr start = text;

    for (; *text && *text != '\n'; text++) {
        u32 lower = *text | 0x20;
        u32 digit = *text >= '0' && *text <= '9' ? (u32)(*text - '0')
                  : lower >= 'a' && lower <= 'f' ? lower - 'a' + 10 : 16;

        if (digit >= base) return -EINVAL;

        value = value * base + digit;
        if (value > UINT32_MAX) return -ERANGE;
    }

    if (text == start || (*text == '\n' && text[1])) return -EINVAL;

    *out = value;

    return 0;
}

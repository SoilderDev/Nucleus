#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/arch/arch.h>
#include <nucleus/util/spinlock.h>

#ifdef X86_64
#include <nucleus/arch/e9.h>
#include <nucleus/arch/serial.h>
#endif // X86_64

static spinlock_t debug_lock = SPINLOCK_INIT;

void debug_write(char *buf, int len)
{
#ifdef X86_64
    u64 flags = lock_acquire_irqsave(&debug_lock);
    e9_write(buf, len);
    serial_write(buf, len);
    lock_release_irqrestore(&debug_lock, flags);
#endif // X86_64
}

void debug_break_lock(void)
{
    panic_in_progress = true;
    lock_release(&debug_lock);
}

struct printer
{
    char *out;
    usize size;
    usize pos;
};

static void put(struct printer *p, char c)
{
    if (p->pos < p->size - 1)
        p->out[p->pos++] = c;
}

static void pad(struct printer *p, char c, int count)
{
    while (count-- > 0)
        put(p, c);
}

// Writes text with its sign or prefix, filled up to the width
static void put_field(struct printer *p, cstr prefix, cstr text, int length, int width, bool left, bool zeros)
{
    int fill = width - length - (int)strlen(prefix);

    if (!left && !zeros)
        pad(p, ' ', fill);

    while (*prefix)
        put(p, *prefix++);

    if (!left && zeros)
        pad(p, '0', fill);

    for (int i = 0; i < length; i++)
        put(p, text[i]);

    if (left)
        pad(p, ' ', fill);
}

int kvprintf(char *out, usize size, cstr fmt, va_list args)
{
    if (size == 0) return 0;

    struct printer p = { out, size, 0 };

    for (; *fmt; fmt++)
    {
        if (*fmt != '%')
        {
            put(&p, *fmt);
            continue;
        }

        bool left = false, zeros = false, alternate = false, plus = false;

        for (fmt++;; fmt++)
        {
            if (*fmt == '-')      left = true;
            else if (*fmt == '0') zeros = true;
            else if (*fmt == '#') alternate = true;
            else if (*fmt == '+') plus = true;
            else break;
        }

        int width = 0;
        int precision = -1;

        if (*fmt == '*')
        {
            width = va_arg(args, int);
            fmt++;

            if (width < 0)
            {
                left = true;
                width = -width;
            }
        }

        while (*fmt >= '0' && *fmt <= '9')
            width = width * 10 + (*fmt++ - '0');

        if (*fmt == '.')
        {
            fmt++;
            precision = 0;

            if (*fmt == '*')
            {
                precision = va_arg(args, int);
                fmt++;
            }

            while (*fmt >= '0' && *fmt <= '9')
                precision = precision * 10 + (*fmt++ - '0');
        }

        // 0: int, 1: long, 2: long long, -1: short, -2: char
        int length = 0;

        for (;; fmt++)
        {
            if (*fmt == 'l')                      length++;
            else if (*fmt == 'z' || *fmt == 't')  length = 1;
            else if (*fmt == 'h')                 length--;
            else break;
        }

        char digits[32];
        cstr prefix = "";
        unsigned base = 10;
        bool upper = false;
        unsigned long long value = 0;

        switch (*fmt)
        {
        case '\0':
            fmt--;
            continue;

        case 'c':
            digits[0] = (char)va_arg(args, int);
            put_field(&p, "", digits, 1, width, left, false);
            continue;

        case 's':
        {
            cstr s = va_arg(args, cstr);
            if (!s) s = "(null)";
            put_field(&p, "", s, precision >= 0 ? strnlen(s, precision) : strlen(s), width, left, false);
            continue;
        }

        case '%':
            put(&p, '%');
            continue;

        case 'd':
        case 'i':
        {
            long long v = length >= 2 ? va_arg(args, long long) : length == 1 ? va_arg(args, long) : va_arg(args, int);

            if (length == -1) v = (short)v;
            if (length <= -2) v = (signed char)v;

            prefix = v < 0 ? "-" : plus ? "+" : "";
            value = v < 0 ? -(unsigned long long)v : (unsigned long long)v;
            break;
        }

        case 'p':
            value = (unsigned long long)(uintptr_t)va_arg(args, void *);
            base = 16;
            break;

        case 'X':
            upper = true;
            // fall through
        case 'x':
        case 'o':
        case 'u':
            value = length >= 2 ? va_arg(args, unsigned long long) :
                    length == 1 ? va_arg(args, unsigned long) : va_arg(args, unsigned int);

            if (length == -1) value = (unsigned short)value;
            if (length <= -2) value = (unsigned char)value;

            base = *fmt == 'u' ? 10 : *fmt == 'o' ? 8 : 16;

            if (alternate && value)
                prefix = base == 8 ? "0" : upper ? "0X" : base == 16 ? "0x" : "";
            break;

        default:
            put(&p, '%');
            put(&p, *fmt);
            continue;
        }

        int count = 0;

        do
        {
            unsigned digit = value % base;

            digits[sizeof(digits) - ++count] = digit < 10 ? '0' + digit : (upper ? 'A' : 'a') + digit - 10;
            value /= base;
        } while (value || (count < precision && count < (int)sizeof(digits)));

        put_field(&p, prefix, digits + sizeof(digits) - count, count, width, left, zeros);
    }

    out[p.pos] = '\0';
    return (int)p.pos;
}

int vsprintf(char *out, cstr fmt, va_list args)
{
    return kvprintf(out, 4096, fmt, args);
}

int sprintf(char *out, cstr fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    int r = kvprintf(out, 4096, fmt, args);
    va_end(args);
    return r;
}

int snprintf(char *out, usize size, cstr fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    int r = kvprintf(out, size, fmt, args);
    va_end(args);
    return r;
}

void vdebugf(cstr fmt, va_list args)
{
    char buf[1024];
    int  n = kvprintf(buf, sizeof(buf), fmt, args);
    if (n > 0)
    {
        debug_write(buf, n);
    }
}

void debugf(cstr fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    vdebugf(fmt, args);
    va_end(args);
}
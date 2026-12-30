/* lib.c -- memory/string helpers and a small printf for the kernel. */
#include "kernel.h"

/* Under /Oi these are intrinsics; this pragma lets us define the real
   functions the compiler emits calls to. They are built on rep movsb /
   rep stosb so they can never be compiled into calls to themselves. */
#pragma function(memcpy, memset, memmove, memcmp)

void *memcpy(void *dst, const void *src, usize n)
{
    __movsb((u8 *)dst, (const u8 *)src, n);
    return dst;
}

void *memset(void *dst, int c, usize n)
{
    __stosb((u8 *)dst, (u8)c, n);
    return dst;
}

void *memmove(void *dst, const void *src, usize n)
{
    u8 *d = dst;

    const u8 *s = src;
    if (d <= s || d >= s + n) { /* forward copy is safe */
        __movsb(d, s, n);
        return dst;
    }

    /* dst overlaps the tail of src: copy from the end. From a distance of
       512 bytes on, in chunks no longer than the distance (each chunk's source
       bytes are still intact), one rep movsb per chunk. Below that, 8 bytes at
       a time from the end: each load completes before its store, and a store
       lands only on source bytes that were already read. */
    usize dist = (usize)(d - s);
    if (dist >= 512) {
        while (n) {
            usize k = n < dist ? n : dist;
            n -= k;
            __movsb(d + n, s + n, k);
        }
        return dst;
    }

    while (n >= 8) {
        n -= 8;
        *(u64 *)(d + n) = *(const u64 *)(s + n);
    }
    while (n) {
        n--;
        d[n] = s[n];
    }
    return dst;
}

/* 8 bytes at a time; the first differing byte (lowest address, little
   endian: lowest set bit of the XOR) decides. */
int memcmp(const void *a, const void *b, usize n)
{
    const u8 *x = a, *y = b;
    usize i = 0;
    for (; i + 8 <= n; i += 8) {
        u64 v = *(const u64 *)(x + i) ^ *(const u64 *)(y + i);
        if (v) {
            unsigned long bit;
            _BitScanForward64(&bit, v);
            i += bit / 8;
            return x[i] - y[i];
        }
    }
    for (; i < n; i++) {
        if (x[i] != y[i]) {
            return x[i] - y[i];
        }
    }
    return 0;
}

usize kstrlen(const char *s)
{
    usize n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

int kstrcmp(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++, b++;
    }
    return (u8)*a - (u8)*b;
}

static int lower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

int kstrnicmp(const char *a, const char *b, usize n)
{
    for (; n; n--, a++, b++) {
        int d = lower((u8)*a) - lower((u8)*b);
        if (d || !*a) {
            return d;
        }
    }
    return 0;
}

int kstricmp(const char *a, const char *b) { return kstrnicmp(a, b, (usize)-1); }

usize kstrlcpy(char *dst, const char *src, usize cap)
{
    usize n = 0;

    if (!cap) {
        return 0;
    }

    while (n + 1 < cap && src[n]) {
        dst[n] = src[n];
        n++;
    }
    dst[n] = 0;
    return n;
}

/* ------------------------------------------------------------ printf */

typedef struct Out {
    char *buf;
    usize cap, len;
} Out;

static void put(Out *o, char c)
{
    if (o->len + 1 < o->cap) {
        o->buf[o->len++] = c;
    }
}

static void pad(Out *o, char c, int n)
{
    while (n-- > 0) {
        put(o, c);
    }
}

/* Writes the digits of v ending just before end; returns the first digit. */
static char *utoa(char *end, u64 v, u32 base, int upper)
{
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    do {
        *--end = digits[v % base];
        v /= base;
    } while (v);
    return end;
}

int kvsnprintf(char *buf, usize cap, const char *fmt, va_list ap)
{
    Out o = {buf, cap, 0};
    char tmp[24];
    char *end = tmp + sizeof tmp;

    while (*fmt) {
        char c = *fmt++;
        if (c != '%') {
            put(&o, c);
            continue;
        }

        int left = 0, zero = 0, width = 0, wide = 0;
        for (;; fmt++) {
            if (*fmt == '-') {
                left = 1;
            } else if (*fmt == '0') {
                zero = 1;
            } else {
                break;
            }
        }
        for (; *fmt >= '0' && *fmt <= '9'; fmt++) {
            if (width < 100000) {
                width = width * 10 + (*fmt - '0'); /* clamp absurd widths */
            }
        }

        if (*fmt == 'l') {
            if (*++fmt == 'l') {
                fmt++;
                wide = 1;
            } /* 'l' alone: long is 32-bit */
        } else if (fmt[0] == 'I' && fmt[1] == '6' && fmt[2] == '4') {
            fmt += 3;
            wide = 1;
        }

        if (!*fmt) {
            break;
        }

        c = *fmt++;

        const char *s; /* the converted text */
        int len = 0;   /* its length (numbers: set after the switch) */
        int zeros = 0; /* leading zeros forced by %p */
        int numeric = 0;
        char sign = 0;
        switch (c) {
        case 'c':
            tmp[0] = (char)va_arg(ap, int);
            s = tmp;
            len = 1;
            break;
        case 's':
            s = va_arg(ap, const char *);
            if (!s) {
                s = "(null)";
            }

            len = (int)kstrlen(s);
            break;
        case 'd':
        case 'i': {
            i64 v = wide ? va_arg(ap, i64) : (i64)va_arg(ap, int);
            u64 u = (u64)v;

            if (v < 0) {
                sign = '-';
                u = 0 - u;
            }

            s = utoa(end, u, 10, 0);
            numeric = 1;
            break;
        }
        case 'u':
        case 'x':
        case 'X': {
            u64 v = wide ? va_arg(ap, u64) : (u64)va_arg(ap, u32);
            s = utoa(end, v, c == 'u' ? 10 : 16, c == 'X');
            numeric = 1;
            break;
        }
        case 'p': /* like the MSVC CRT: 16 upper-case hex digits */
            s = utoa(end, (u64)va_arg(ap, void *), 16, 1);
            zeros = 16 - (int)(end - s);
            numeric = 1;
            break;
        default: /* "%%" and unknown conversions print literally */
            if (c != '%') {
                put(&o, '%');
            }

            put(&o, c);
            continue;
        }

        if (numeric) {
            len = (int)(end - s);
        }

        int fill = width - len - zeros - (sign != 0);

        if (!left && !(zero && numeric)) {
            pad(&o, ' ', fill);
        }

        if (sign) {
            put(&o, sign);
        }

        if (!left && zero && numeric) {
            pad(&o, '0', fill);
        }

        pad(&o, '0', zeros);
        for (int i = 0; i < len; i++) {
            put(&o, s[i]);
        }

        if (left) {
            pad(&o, ' ', fill);
        }
    }

    if (cap) {
        buf[o.len] = 0;
    }

    return (int)o.len;
}

int ksnprintf(char *buf, usize cap, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = kvsnprintf(buf, cap, fmt, ap);
    va_end(ap);
    return n;
}

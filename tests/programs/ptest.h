/* ptest.h - helpers shared by the self-checking test programs threads.c,
   avx.c, bigmem.c, disktest.c and matmul.c.  kernel32 only (no user32
   wsprintf, no CRT): line formatting, PASS/FAIL reporting, arguments,
   microsecond timer, CPU feature detection.
   Define TEST_NAME ("threads", ...) before including this file.

   Every line is built in a local buffer and written with ONE WriteFile, so
   lines printed by different threads never interleave. */
#pragma once
#include "mini.h"
#include <intrin.h>

typedef unsigned __int64 u64;
typedef __int64 i64;
typedef unsigned int u32;
typedef unsigned char u8;

/* Tiny formatter: %s %c %d (int) %u (unsigned) %x (unsigned, hex)
   %U (u64) %D (i64) %X (u64, hex) %F (u64 in hundredths: 1234 -> "12.34") */
static int vfmt(char *d, int cap, const char *f, va_list ap)
{
    int n = 0;
    char t[24];
    while (*f && n < cap - 1) {
        u64 v = 0;
        int base = 10, neg = 0, k = 0, frac = 0;

        if (*f != '%') {
            d[n++] = *f++;
            continue;
        }

        f++;
        switch (*f++) {
        case 's': {
            const char *s = va_arg(ap, const char *);
            while (*s && n < cap - 1) {
                d[n++] = *s++;
            }
            continue;
        }
        case 'c': d[n++] = (char)va_arg(ap, int); continue;
        case 'd': {
            int x = va_arg(ap, int);
            if (x < 0) {
                neg = 1;
                v = (u64) - (i64)x;
            } else {
                v = (u64)x;
            }

            break;
        }
        case 'D': {
            i64 x = va_arg(ap, i64);
            if (x < 0) {
                neg = 1;
                v = (u64)-x;
            } else {
                v = (u64)x;
            }

            break;
        }
        case 'u': v = va_arg(ap, unsigned); break;
        case 'x':
            v = va_arg(ap, unsigned);
            base = 16;
            break;
        case 'U': v = va_arg(ap, u64); break;
        case 'X':
            v = va_arg(ap, u64);
            base = 16;
            break;
        case 'F':
            v = va_arg(ap, u64);
            frac = 2;
            break;
        default: d[n++] = '%'; continue;
        }
        do {
            t[k++] = "0123456789abcdef"[v % (unsigned)base];
            v /= (unsigned)base;

            if (frac && k == frac) {
                t[k++] = '.';
            }
        } while (v || (frac && k <= frac + 1));

        if (neg) {
            t[k++] = '-';
        }

        while (k && n < cap - 1) {
            d[n++] = t[--k];
        }
    }
    d[n] = 0;
    return n;
}

static int sfmt(char *d, int cap, const char *f, ...)
{
    int n;
    va_list ap;
    va_start(ap, f);
    n = vfmt(d, cap, f, ap);
    va_end(ap);
    return n;
}

/* "<name>: <message>\r\n" as one write. */
static void vline(const char *prefix, const char *f, va_list ap)
{
    char b[400];
    int n = sfmt(b, 300, "%s: %s", TEST_NAME, prefix);
    n += vfmt(b + n, 396 - n, f, ap);
    b[n++] = '\r';
    b[n++] = '\n';
    outn(b, (DWORD)n);

    if (prefix[0]) { /* a failure: also into the kernel log (dmesg) */
        b[n] = 0;
        OutputDebugStringA(b);
    }
}

static void say(const char *f, ...)
{
    va_list ap;
    va_start(ap, f);
    vline("", f, ap);
    va_end(ap);
}

static void die(const char *f, ...)
{
    va_list ap;
    va_start(ap, f);
    vline("FAIL ", f, ap);
    va_end(ap);
    ExitProcess(1);
}

static void pass(void)
{
    say("PASS");
    ExitProcess(0);
}

/* Arguments after the program name, copied into g_argv[0..]. */
#define MAX_ARGS 4
static char g_argv[MAX_ARGS][260];
static int get_args(void)
{
    const char *p = GetCommandLineA();
    char skip[260];
    int n = 0;
    next_arg(&p, skip, sizeof(skip));
    while (n < MAX_ARGS && next_arg(&p, g_argv[n], 260)) {
        n++;
    }
    return n;
}

/* Decimal number with optional fraction, scaled by `scale` ("0.25", 1000 ->
   250).  Returns 0 on syntax error. */
static int parse_num(const char *s, u64 scale, u64 *out)
{
    u64 v = 0, div = 1;
    int digits = 0, dot = 0;
    for (; *s; s++) {
        if (*s == '.' && !dot) {
            dot = 1;
            continue;
        }

        if (*s < '0' || *s > '9') {
            return 0;
        }

        if (dot) {
            if (div >= scale) {
                continue;
            }

            div *= 10;
        }

        v = v * 10 + (u64)(*s - '0');
        digits++;
    }

    if (!digits) {
        return 0;
    }

    *out = v * (scale / div);
    return 1;
}

static u64 now_us(void)
{
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c);
    QueryPerformanceFrequency(&f);
    return (u64)(c.QuadPart / f.QuadPart) * 1000000u +
           (u64)(c.QuadPart % f.QuadPart) * 1000000u / (u64)f.QuadPart;
}

/* CPUID / XGETBV feature detection. */
typedef struct {
    int sse2, avx, avx2, fma, avx512f; /* present in the CPU (CPUID)      */
    int osxsave;                       /* CPUID.1:ECX.OSXSAVE             */
    u64 xcr0;                          /* XGETBV(0), 0 without OSXSAVE    */
    int avx_ok;                        /* AVX usable: CPU + OS (XCR0 1,2) */
    int avx2fma_ok;                    /* AVX2 and FMA usable as well     */
    int avx512_ok;                     /* AVX-512F usable (XCR0 5,6,7)    */
} CpuFeat;

static void cpu_features(CpuFeat *c)
{
    int r[4], max;
    __cpuid(r, 0);
    max = r[0];
    __cpuid(r, 1);
    c->sse2 = (r[3] >> 26) & 1;
    c->fma = (r[2] >> 12) & 1;
    c->osxsave = (r[2] >> 27) & 1;
    c->avx = (r[2] >> 28) & 1;
    c->avx2 = c->avx512f = 0;

    if (max >= 7) {
        __cpuidex(r, 7, 0);
        c->avx2 = (r[1] >> 5) & 1;
        c->avx512f = (r[1] >> 16) & 1;
    }

    c->xcr0 = c->osxsave ? _xgetbv(0) : 0;
    c->avx_ok = c->avx && c->osxsave && (c->xcr0 & 6) == 6;
    c->avx2fma_ok = c->avx_ok && c->avx2 && c->fma;
    c->avx512_ok = c->avx_ok && c->avx512f && (c->xcr0 & 0xE6) == 0xE6;
}

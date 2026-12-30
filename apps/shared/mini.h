/* mini.h - tiny CRT-free helpers shared by the PetraOS test apps (kernel32/user32 only). */
#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdarg.h> /* compiler header only: va_list/va_start are intrinsics on x64 */

#ifndef MINI_HAVE_CRT /* defined by programs linked with the C runtime (browser.c) */
/* The compiler may emit calls to memset/memcpy (struct init, loop idioms), and
   there is no C runtime to provide them. A plain byte loop here could itself be
   turned into a memset/memcpy call (endless recursion), so the bodies are the
   compiler intrinsics __stosb/__movsb: one `rep stosb` / `rep movsb`
   instruction, no call. `rep movsb` copies upwards one byte after the other,
   so it is also correct for overlapping ranges with d below s. */
void __movsb(unsigned char *d, const unsigned char *s, size_t n);
void __stosb(unsigned char *d, unsigned char c, size_t n);
#pragma intrinsic(__movsb, __stosb)
void *memset(void *d, int c, size_t n);
void *memcpy(void *d, const void *s, size_t n);
void *memmove(void *d, const void *s, size_t n);
#pragma function(memset, memcpy, memmove)
#ifndef MINI_PART /* defined by all files but one of a program with several files */
void *memset(void *d, int c, size_t n)
{
    __stosb((unsigned char *)d, (unsigned char)c, n);
    return d;
}
void *memcpy(void *d, const void *s, size_t n)
{
    __movsb((unsigned char *)d, (const unsigned char *)s, n);
    return d;
}
/* d above s and overlapping: copy downwards, 8 bytes per step. Each 8-byte word
   is read before the step that writes over it. */
void *memmove(void *d, const void *s, size_t n)
{
    unsigned char *p = (unsigned char *)d;

    const unsigned char *q = (const unsigned char *)s;
    if (p <= q || p >= q + n) {
        __movsb(p, q, n);
        return d;
    }

    while (n >= 8) {
        n -= 8;
        *(unsigned __int64 UNALIGNED *)(p + n) = *(const unsigned __int64 UNALIGNED *)(q + n);
    }
    while (n) {
        n--;
        p[n] = q[n];
    }
    return d;
}
#endif
#endif

static __inline int mlen(const char *s)
{
    int n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

/* Write n bytes to stdout (works on a console and when redirected). */
static __inline void outn(const char *s, DWORD n)
{
    DWORD w;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), s, n, &w, NULL);
}

static __inline void out(const char *s) { outn(s, (DWORD)mlen(s)); }

/* printf-alike through user32!wvsprintfA (max 1024 chars of output). */
static __inline void outf(const char *fmt, ...)
{
    char buf[1100];
    int n;
    va_list ap;
    va_start(ap, fmt);
    n = wvsprintfA(buf, fmt, ap);
    va_end(ap);

    if (n > 0) {
        outn(buf, (DWORD)n);
    }
}

/* Split the next argument off *pp using the MS C runtime quoting rules
   (whitespace separates, "..." groups, 2n backslashes + " -> n backslashes
   and a quote toggle, 2n+1 backslashes + " -> n backslashes and a literal ",
   "" inside quotes -> literal ").  The unquoted text goes to dst (cap bytes).
   Returns 0 when there are no more arguments. */
static __inline int next_arg(const char **pp, char *dst, int cap)
{
    const char *p = *pp;
    int n = 0, inq = 0;
#define PUT(c)                    \
    do {                          \
        if (n < cap - 1)          \
            dst[n++] = (char)(c); \
    } while (0)
    while (*p == ' ' || *p == '\t') {
        p++;
    }

    if (!*p) {
        *pp = p;
        dst[0] = 0;
        return 0;
    }

    while (*p && (inq || (*p != ' ' && *p != '\t'))) {
        if (*p == '\\') {
            int bs = 0;
            while (*p == '\\') {
                bs++;
                p++;
            }

            if (*p == '"') {
                for (; bs >= 2; bs -= 2) {
                    PUT('\\');
                }

                if (bs) {
                    PUT('"');
                    p++;
                }
            } else {
                while (bs--) {
                    PUT('\\');
                }
            }
        } else if (*p == '"') {
            if (inq && p[1] == '"') {
                PUT('"');
                p += 2;
            } else {
                inq = !inq;
                p++;
            }
        } else {
            PUT(*p++);
        }
    }
#undef PUT
    dst[n] = 0;
    *pp = p;
    return 1;
}

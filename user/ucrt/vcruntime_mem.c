/* vcruntime_mem.c -- SSE2-accelerated memory & string intrinsics
 * for vcruntime140.dll.
 * Compiled as pure C without CRT headers to avoid C++ const-overload conflicts.
 * Uses #pragma function + SSE2 intrinsics so MSVC never turns loops into self-calls.
 * Avoids rep movsb/stosb startup penalty on small/medium buffers (< 2 KB).
 */
#include <stddef.h>
#include <stdint.h>
#include <intrin.h>
#include <immintrin.h>

#pragma warning(disable : 4273)
#pragma function(memcpy, memmove, memset, memcmp, memchr)

static __forceinline void store_u16(unsigned char *p, uint16_t v) { *(uint16_t *)p = v; }
static __forceinline void store_u32(unsigned char *p, uint32_t v) { *(uint32_t *)p = v; }
static __forceinline void store_u64(unsigned char *p, uint64_t v) { *(uint64_t *)p = v; }
static __forceinline uint16_t load_u16(const unsigned char *p) { return *(const uint16_t *)p; }
static __forceinline uint32_t load_u32(const unsigned char *p) { return *(const uint32_t *)p; }
static __forceinline uint64_t load_u64(const unsigned char *p) { return *(const uint64_t *)p; }

#ifdef _M_IX86
static __forceinline int vcrt_has_avx2(void) { return 0; }
static __forceinline void *vcrt_memmove_large_avx2(unsigned char *d, const unsigned char *s,
                                                   size_t n)
{
    (void)s;
    (void)n;
    return d;
}
static __forceinline void *vcrt_memset_large_avx2(unsigned char *d, int c, size_t n)
{
    (void)c;
    (void)n;
    return d;
}
#else
void *__cdecl vcrt_memmove_large_avx2(unsigned char *d, const unsigned char *s, size_t n);
void *__cdecl vcrt_memset_large_avx2(unsigned char *d, int c, size_t n);

#ifndef XSTATE_MASK_LEGACY_SSE
#define XSTATE_MASK_LEGACY_SSE (1ULL << 1)
#endif
#ifndef XSTATE_MASK_AVX
#define XSTATE_MASK_AVX (1ULL << 2)
#endif

/* 0 = uninitialized, 1 = AVX2 + OSXSAVE + XCR0[2:1]==3 supported, -1 = SSE2 only */
static volatile long g_vcrt_avx2_cap = 0;

static __declspec(noinline) int vcrt_detect_avx2(void)
{
    int info[4] = {0, 0, 0, 0};
    __cpuid(info, 0);
    int cap = -1;

    if (info[0] >= 7) {
        __cpuid(info, 1);

        /* ECX bit 27 = OSXSAVE, bit 28 = AVX */
        if ((info[2] & ((1 << 27) | (1 << 28))) == ((1 << 27) | (1 << 28))) {
            if ((_xgetbv(0) & (XSTATE_MASK_LEGACY_SSE | XSTATE_MASK_AVX)) ==
                (XSTATE_MASK_LEGACY_SSE | XSTATE_MASK_AVX)) {
                __cpuidex(info, 7, 0);

                /* EBX bit 5 = AVX2 */
                if (info[1] & (1 << 5)) {
                    cap = 1;
                }
            }
        }
    }

    _InterlockedExchange(&g_vcrt_avx2_cap, cap);
    return cap;
}

static __forceinline int vcrt_has_avx2(void)
{
    long cap = g_vcrt_avx2_cap;
    if (cap != 0) {
        return cap > 0;
    }

    return vcrt_detect_avx2() > 0;
}
#endif

/* Slow path (> 64 bytes) kept out-of-line so memmove/memcpy <= 64 bytes is a
 * zero-spill leaf function using only volatile registers (no stack frame, no
 * xmm6/xmm7/rsi/rdi saves on millions of small copies per second). */
static __declspec(noinline) void *__cdecl memmove_large(unsigned char *d, const unsigned char *s,
                                                        size_t n)
{
    if (vcrt_has_avx2()) {
        return vcrt_memmove_large_avx2(d, s, n);
    }

    if (n <= 128) {
        __m128i v0 = _mm_loadu_si128((const __m128i *)(s + 0));
        __m128i v1 = _mm_loadu_si128((const __m128i *)(s + 16));
        __m128i v2 = _mm_loadu_si128((const __m128i *)(s + 32));
        __m128i v3 = _mm_loadu_si128((const __m128i *)(s + 48));
        __m128i v4 = _mm_loadu_si128((const __m128i *)(s + n - 64));
        __m128i v5 = _mm_loadu_si128((const __m128i *)(s + n - 48));
        __m128i v6 = _mm_loadu_si128((const __m128i *)(s + n - 32));
        __m128i v7 = _mm_loadu_si128((const __m128i *)(s + n - 16));
        _mm_storeu_si128((__m128i *)(d + 0), v0);
        _mm_storeu_si128((__m128i *)(d + 16), v1);
        _mm_storeu_si128((__m128i *)(d + 32), v2);
        _mm_storeu_si128((__m128i *)(d + 48), v3);
        _mm_storeu_si128((__m128i *)(d + n - 64), v4);
        _mm_storeu_si128((__m128i *)(d + n - 48), v5);
        _mm_storeu_si128((__m128i *)(d + n - 32), v6);
        _mm_storeu_si128((__m128i *)(d + n - 16), v7);
        return d;
    }

    if (d == s) {
        return d;
    }

    if (d < s || d >= s + n) {
        /* Non-overlapping or forward copy */
        if (n >= 2048) {
            __movsb(d, s, n);
            return d;
        }

        /* Save trailing 64 bytes before looping */
        __m128i t0 = _mm_loadu_si128((const __m128i *)(s + n - 64));
        __m128i t1 = _mm_loadu_si128((const __m128i *)(s + n - 48));
        __m128i t2 = _mm_loadu_si128((const __m128i *)(s + n - 32));
        __m128i t3 = _mm_loadu_si128((const __m128i *)(s + n - 16));
        size_t rem = n - 64;
        unsigned char *dp = d;
        const unsigned char *sp = s;
        while (rem >= 64) {
            __m128i v0 = _mm_loadu_si128((const __m128i *)(sp + 0));
            __m128i v1 = _mm_loadu_si128((const __m128i *)(sp + 16));
            __m128i v2 = _mm_loadu_si128((const __m128i *)(sp + 32));
            __m128i v3 = _mm_loadu_si128((const __m128i *)(sp + 48));
            _mm_storeu_si128((__m128i *)(dp + 0), v0);
            _mm_storeu_si128((__m128i *)(dp + 16), v1);
            _mm_storeu_si128((__m128i *)(dp + 32), v2);
            _mm_storeu_si128((__m128i *)(dp + 48), v3);
            sp += 64;
            dp += 64;
            rem -= 64;
        }

        if (rem >= 32) {
            __m128i v0 = _mm_loadu_si128((const __m128i *)(sp + 0));
            __m128i v1 = _mm_loadu_si128((const __m128i *)(sp + 16));
            _mm_storeu_si128((__m128i *)(dp + 0), v0);
            _mm_storeu_si128((__m128i *)(dp + 16), v1);
            sp += 32;
            dp += 32;
            rem -= 32;
        }

        if (rem > 0) {
            __m128i v0 = _mm_loadu_si128((const __m128i *)(sp + 0));
            __m128i v1 = _mm_loadu_si128((const __m128i *)(sp + 16));
            _mm_storeu_si128((__m128i *)(dp + 0), v0);
            _mm_storeu_si128((__m128i *)(dp + 16), v1);
        }

        _mm_storeu_si128((__m128i *)(d + n - 64), t0);
        _mm_storeu_si128((__m128i *)(d + n - 48), t1);
        _mm_storeu_si128((__m128i *)(d + n - 32), t2);
        _mm_storeu_si128((__m128i *)(d + n - 16), t3);
    } else {
        /* Backward overlapping copy using 64-byte SSE2 chunks */
        __m128i h0 = _mm_loadu_si128((const __m128i *)(s + 0));
        __m128i h1 = _mm_loadu_si128((const __m128i *)(s + 16));
        __m128i h2 = _mm_loadu_si128((const __m128i *)(s + 32));
        __m128i h3 = _mm_loadu_si128((const __m128i *)(s + 48));
        unsigned char *dp = d + n;
        const unsigned char *sp = s + n;
        size_t rem = n - 64;
        while (rem >= 64) {
            sp -= 64;
            dp -= 64;
            __m128i v3 = _mm_loadu_si128((const __m128i *)(sp + 48));
            __m128i v2 = _mm_loadu_si128((const __m128i *)(sp + 32));
            __m128i v1 = _mm_loadu_si128((const __m128i *)(sp + 16));
            __m128i v0 = _mm_loadu_si128((const __m128i *)(sp + 0));
            _mm_storeu_si128((__m128i *)(dp + 48), v3);
            _mm_storeu_si128((__m128i *)(dp + 32), v2);
            _mm_storeu_si128((__m128i *)(dp + 16), v1);
            _mm_storeu_si128((__m128i *)(dp + 0), v0);
            rem -= 64;
        }
        while (rem >= 16) {
            sp -= 16;
            dp -= 16;
            _mm_storeu_si128((__m128i *)dp, _mm_loadu_si128((const __m128i *)sp));
            rem -= 16;
        }

        if (rem > 0) {
            sp -= 16;
            dp -= 16;
            _mm_storeu_si128((__m128i *)dp, _mm_loadu_si128((const __m128i *)sp));
        }

        _mm_storeu_si128((__m128i *)(d + 0), h0);
        _mm_storeu_si128((__m128i *)(d + 16), h1);
        _mm_storeu_si128((__m128i *)(d + 32), h2);
        _mm_storeu_si128((__m128i *)(d + 48), h3);
    }

    return d;
}

void *__cdecl memmove(void *dst, const void *src, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;

    /* Small sizes (0..64 bytes): zero-spill leaf path using only volatile regs.
     * Load everything before storing so overlapping forward/backward moves are safe. */
    if (n <= 16) {
        if (n >= 8) {
            uint64_t a = load_u64(s);
            uint64_t b = load_u64(s + n - 8);
            store_u64(d, a);
            store_u64(d + n - 8, b);
            return dst;
        }

        if (n >= 4) {
            uint32_t a = load_u32(s);
            uint32_t b = load_u32(s + n - 4);
            store_u32(d, a);
            store_u32(d + n - 4, b);
            return dst;
        }

        if (n >= 2) {
            uint16_t a = load_u16(s);
            unsigned char b = s[n - 1];
            store_u16(d, a);
            d[n - 1] = b;
            return dst;
        }

        if (n == 1) {
            *d = *s;
        }

        return dst;
    }

    if (n <= 32) {
        __m128i a = _mm_loadu_si128((const __m128i *)s);
        __m128i b = _mm_loadu_si128((const __m128i *)(s + n - 16));
        _mm_storeu_si128((__m128i *)d, a);
        _mm_storeu_si128((__m128i *)(d + n - 16), b);
        return dst;
    }

    if (n <= 64) {
        __m128i a = _mm_loadu_si128((const __m128i *)(s + 0));
        __m128i b = _mm_loadu_si128((const __m128i *)(s + 16));
        __m128i c = _mm_loadu_si128((const __m128i *)(s + n - 32));
        __m128i e = _mm_loadu_si128((const __m128i *)(s + n - 16));
        _mm_storeu_si128((__m128i *)(d + 0), a);
        _mm_storeu_si128((__m128i *)(d + 16), b);
        _mm_storeu_si128((__m128i *)(d + n - 32), c);
        _mm_storeu_si128((__m128i *)(d + n - 16), e);
        return dst;
    }

    return memmove_large(d, s, n);
}

/* Overlap-safe memcpy (identical to memmove, matching modern CRT safety). */
void *__cdecl memcpy(void *dst, const void *src, size_t n) { return memmove(dst, src, n); }

static __declspec(noinline) void *__cdecl memset_large(unsigned char *d, int c, size_t n)
{
    if (vcrt_has_avx2()) {
        return vcrt_memset_large_avx2(d, c, n);
    }

    __m128i v128 = _mm_set1_epi8((char)c);

    if (n <= 128) {
        _mm_storeu_si128((__m128i *)(d + 0), v128);
        _mm_storeu_si128((__m128i *)(d + 16), v128);
        _mm_storeu_si128((__m128i *)(d + 32), v128);
        _mm_storeu_si128((__m128i *)(d + 48), v128);
        _mm_storeu_si128((__m128i *)(d + n - 64), v128);
        _mm_storeu_si128((__m128i *)(d + n - 48), v128);
        _mm_storeu_si128((__m128i *)(d + n - 32), v128);
        _mm_storeu_si128((__m128i *)(d + n - 16), v128);
        return d;
    }

    if (n >= 2048) {
        __stosb(d, (unsigned char)c, n);
        return d;
    }

    unsigned char *end = d + n;
    unsigned char *p = d;
    while (p + 64 <= end) {
        _mm_storeu_si128((__m128i *)(p + 0), v128);
        _mm_storeu_si128((__m128i *)(p + 16), v128);
        _mm_storeu_si128((__m128i *)(p + 32), v128);
        _mm_storeu_si128((__m128i *)(p + 48), v128);
        p += 64;
    }
    _mm_storeu_si128((__m128i *)(end - 64), v128);
    _mm_storeu_si128((__m128i *)(end - 48), v128);
    _mm_storeu_si128((__m128i *)(end - 32), v128);
    _mm_storeu_si128((__m128i *)(end - 16), v128);
    return d;
}

void *__cdecl memset(void *dst, int c, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    uint64_t v64 = (uint64_t)(unsigned char)c * 0x0101010101010101ULL;

    if (n <= 16) {
        if (n >= 8) {
            store_u64(d, v64);
            store_u64(d + n - 8, v64);
            return dst;
        }

        if (n >= 4) {
            store_u32(d, (uint32_t)v64);
            store_u32(d + n - 4, (uint32_t)v64);
            return dst;
        }

        if (n >= 2) {
            store_u16(d, (uint16_t)v64);
            d[n - 1] = (unsigned char)c;
            return dst;
        }

        if (n == 1) {
            *d = (unsigned char)c;
        }

        return dst;
    }

    if (n <= 64) {
        __m128i v128 = _mm_set1_epi8((char)c);

        if (n <= 32) {
            _mm_storeu_si128((__m128i *)d, v128);
            _mm_storeu_si128((__m128i *)(d + n - 16), v128);
            return dst;
        }

        _mm_storeu_si128((__m128i *)(d + 0), v128);
        _mm_storeu_si128((__m128i *)(d + 16), v128);
        _mm_storeu_si128((__m128i *)(d + n - 32), v128);
        _mm_storeu_si128((__m128i *)(d + n - 16), v128);
        return dst;
    }

    return memset_large(d, c, n);
}

int __cdecl memcmp(const void *a, const void *b, size_t n)
{
    const unsigned char *p = (const unsigned char *)a;
    const unsigned char *q = (const unsigned char *)b;

    while (n >= 16) {
        __m128i va = _mm_loadu_si128((const __m128i *)p);
        __m128i vb = _mm_loadu_si128((const __m128i *)q);

        unsigned int m = (unsigned int)_mm_movemask_epi8(_mm_cmpeq_epi8(va, vb));
        if (m != 0xFFFFu) {
            unsigned long idx;
            _BitScanForward(&idx, (~m) & 0xFFFFu);
            return (int)p[idx] - (int)q[idx];
        }

        p += 16;
        q += 16;
        n -= 16;
    }
    while (n >= 8) {
        uint64_t va = load_u64(p);

        uint64_t vb = load_u64(q);
        if (va != vb) {
            unsigned long bit;
#ifdef _M_IX86
            uint64_t diff = va ^ vb;
            if ((uint32_t)diff) {
                _BitScanForward(&bit, (uint32_t)diff);
            } else {
                _BitScanForward(&bit, (uint32_t)(diff >> 32));
                bit += 32u;
            }
#else
            _BitScanForward64(&bit, va ^ vb);
#endif
            size_t idx = bit >> 3;
            return (int)p[idx] - (int)q[idx];
        }

        p += 8;
        q += 8;
        n -= 8;
    }
    while (n--) {
        if (*p != *q) {
            return (int)*p - (int)*q;
        }

        p++;
        q++;
    }
    return 0;
}

void *__cdecl memchr(const void *buf, int c, size_t n)
{
    if (n == 0) {
        return NULL;
    }

    const unsigned char *s = (const unsigned char *)buf;
    unsigned char target = (unsigned char)c;
    uintptr_t addr = (uintptr_t)s;
    uintptr_t mis = addr & 15u;
    const unsigned char *p = (const unsigned char *)(addr - mis);
    __m128i vt = _mm_set1_epi8((char)target);

    unsigned int m =
        ((unsigned int)_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_load_si128((const __m128i *)p), vt))) >>
        mis;
    size_t first_avail = 16u - (size_t)mis;

    if (m != 0) {
        unsigned long idx;
        _BitScanForward(&idx, m);
        return ((size_t)idx < n) ? (void *)(s + idx) : NULL;
    }

    if (n <= first_avail) {
        return NULL;
    }

    size_t checked = first_avail;
    p += 16;
    while (checked < n) {
        m = (unsigned int)_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_load_si128((const __m128i *)p), vt));
        if (m != 0) {
            unsigned long idx;
            _BitScanForward(&idx, m);
            return ((size_t)idx < n - checked) ? (void *)(p + idx) : NULL;
        }

        if (n - checked <= 16u) {
            return NULL;
        }

        checked += 16u;
        p += 16;
    }
    return NULL;
}

char *__cdecl strchr(const char *s, int c)
{
    unsigned char ch = (unsigned char)c;
    uintptr_t addr = (uintptr_t)s;
    uintptr_t mis = addr & 15u;
    const unsigned char *p = (const unsigned char *)(addr - mis);
    __m128i vz = _mm_setzero_si128();
    __m128i vc = _mm_set1_epi8((char)ch);

    __m128i v = _mm_load_si128((const __m128i *)p);
    unsigned int mz = ((unsigned int)_mm_movemask_epi8(_mm_cmpeq_epi8(v, vz))) >> mis;

    unsigned int mc = ((unsigned int)_mm_movemask_epi8(_mm_cmpeq_epi8(v, vc))) >> mis;
    if (mz | mc) {
        unsigned int both = mz | mc;
        unsigned long idx;
        _BitScanForward(&idx, both);
        return (mc & (1u << idx)) ? (char *)(s + idx) : NULL;
    }

    p += 16;
    for (;;) {
        v = _mm_load_si128((const __m128i *)p);
        mz = (unsigned int)_mm_movemask_epi8(_mm_cmpeq_epi8(v, vz));

        mc = (unsigned int)_mm_movemask_epi8(_mm_cmpeq_epi8(v, vc));
        if (mz | mc) {
            unsigned long idx;
            _BitScanForward(&idx, mz | mc);
            return (mc & (1u << idx)) ? (char *)(p + idx) : NULL;
        }

        p += 16;
    }
}

char *__cdecl strrchr(const char *s, int c)
{
    char ch = (char)c;
    const char *last = NULL;
    for (;; s++) {
        if (*s == ch) {
            last = s;
        }

        if (*s == '\0') {
            return (char *)last;
        }
    }
}

char *__cdecl strstr(const char *hay, const char *needle)
{
    if (!*needle) {
        return (char *)hay;
    }

    char first = *needle;
    for (; (hay = strchr(hay, (unsigned char)first)) != NULL; hay++) {
        const char *h = hay + 1, *n = needle + 1;
        while (*n && *h == *n) {
            h++;
            n++;
        }

        if (!*n) {
            return (char *)hay;
        }
    }
    return NULL;
}

wchar_t *__cdecl wcschr(const wchar_t *s, wchar_t c)
{
    for (;; s++) {
        if (*s == c) {
            return (wchar_t *)s;
        }

        if (*s == 0) {
            return NULL;
        }
    }
}

wchar_t *__cdecl wcsrchr(const wchar_t *s, wchar_t c)
{
    const wchar_t *last = NULL;
    for (;; s++) {
        if (*s == c) {
            last = s;
        }

        if (*s == 0) {
            return (wchar_t *)last;
        }
    }
}

wchar_t *__cdecl wcsstr(const wchar_t *hay, const wchar_t *needle)
{
    if (!*needle) {
        return (wchar_t *)hay;
    }

    for (; *hay; hay++) {
        const wchar_t *h = hay, *n = needle;
        while (*h && *n && *h == *n) {
            h++;
            n++;
        }

        if (!*n) {
            return (wchar_t *)hay;
        }
    }
    return NULL;
}

int vcr_strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

size_t vcr_strlen(const char *s)
{
    size_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

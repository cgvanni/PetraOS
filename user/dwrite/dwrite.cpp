/* dwrite.cpp -- Independently written DirectWrite implementation for PetraOS backed by
 * stb_truetype and the system TrueType fonts on X:\fonts\.
 * Built with /nodefaultlib (imports only KERNEL32.dll, zero MSVC CRT). */
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
typedef LONG NTSTATUS;
#include <ntstatus.h>
#include <unknwn.h>
#define DWRITE_EXPORT
#include <dwrite_3.h>
#include <stdint.h>
#include <limits.h>
#include <intrin.h>
#include <emmintrin.h>

extern "C" int _fltused = 1;
extern "C" const GUID IID_IUnknown = {
    0x00000000, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};

extern "C" int __cdecl _purecall(void)
{
    TerminateProcess(GetCurrentProcess(), (DWORD)STATUS_STACK_BUFFER_OVERRUN);
    return 0;
}

extern "C" int __cdecl atexit(void(__cdecl *)(void)) { return 0; }

#pragma function(memset, memcpy)
extern "C" void *__cdecl memset(void *dst, int val, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    uint64_t v64 = (uint64_t)(unsigned char)val * 0x0101010101010101ULL;

    if (n <= 16) {
        if (n >= 8) {
            *(uint64_t *)d = v64;
            *(uint64_t *)(d + n - 8) = v64;
            return dst;
        }

        if (n >= 4) {
            *(uint32_t *)d = (uint32_t)v64;
            *(uint32_t *)(d + n - 4) = (uint32_t)v64;
            return dst;
        }

        if (n >= 2) {
            *(uint16_t *)d = (uint16_t)v64;
            d[n - 1] = (unsigned char)val;
            return dst;
        }

        if (n == 1) {
            *d = (unsigned char)val;
        }

        return dst;
    }

    if (n >= 2048) {
        __stosb(d, (unsigned char)val, n);
        return dst;
    }

    __m128i v128 = _mm_set1_epi8((char)val);
    unsigned char *end = d + n;
    while (d + 16 <= end) {
        _mm_storeu_si128((__m128i *)d, v128);
        d += 16;
    }
    _mm_storeu_si128((__m128i *)(end - 16), v128);
    return dst;
}

extern "C" void *__cdecl memcpy(void *dst, const void *src, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;

    if (n <= 16) {
        if (n >= 8) {
            uint64_t a = *(const uint64_t *)s, b = *(const uint64_t *)(s + n - 8);
            *(uint64_t *)d = a;
            *(uint64_t *)(d + n - 8) = b;
            return dst;
        }

        if (n >= 4) {
            uint32_t a = *(const uint32_t *)s, b = *(const uint32_t *)(s + n - 4);
            *(uint32_t *)d = a;
            *(uint32_t *)(d + n - 4) = b;
            return dst;
        }

        if (n >= 2) {
            uint16_t a = *(const uint16_t *)s;
            unsigned char b = s[n - 1];
            *(uint16_t *)d = a;
            d[n - 1] = b;
            return dst;
        }

        if (n == 1) {
            *d = *s;
        }

        return dst;
    }

    if (n >= 2048) {
        __movsb(d, s, n);
        return dst;
    }

    __m128i tail = _mm_loadu_si128((const __m128i *)(s + n - 16));
    size_t rem = n - 16;
    unsigned char *dp = d;
    const unsigned char *sp = s;
    while (rem >= 16) {
        _mm_storeu_si128((__m128i *)dp, _mm_loadu_si128((const __m128i *)sp));
        sp += 16;
        dp += 16;
        rem -= 16;
    }

    if (rem > 0) {
        _mm_storeu_si128((__m128i *)dp, _mm_loadu_si128((const __m128i *)sp));
    }

    _mm_storeu_si128((__m128i *)(d + n - 16), tail);
    return dst;
}

static void *dw_malloc(size_t sz) { return HeapAlloc(GetProcessHeap(), 0, sz ? sz : 1); }

static void *dw_calloc(size_t cnt, size_t sz)
{
    size_t total = cnt * sz;
    if (cnt != 0 && total / cnt != sz) {
        return nullptr;
    }

    return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, total ? total : 1);
}

static void dw_free(void *p)
{
    if (p) {
        HeapFree(GetProcessHeap(), 0, p);
    }
}

void *__cdecl operator new(size_t sz)
{
    void *p = dw_malloc(sz);
    if (!p) {
        TerminateProcess(GetCurrentProcess(), (DWORD)STATUS_NO_MEMORY);
    }

    return p;
}

void __cdecl operator delete(void *p) noexcept { dw_free(p); }

void __cdecl operator delete(void *p, size_t) noexcept { dw_free(p); }

static size_t dw_strlen(const char *s)
{
    size_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

static size_t dw_wcslen(const WCHAR *s)
{
    size_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

static void dw_wcscpy(WCHAR *dst, const WCHAR *src)
{
    while ((*dst++ = *src++) != 0) {
    }
}

static void dw_wcsncpy(WCHAR *dst, const WCHAR *src, size_t n)
{
    size_t i = 0;
    for (; i < n && src[i]; i++) {
        dst[i] = src[i];
    }
    for (; i < n; i++) {
        dst[i] = 0;
    }
}

static const WCHAR *dw_wcsstr(const WCHAR *hay, const WCHAR *needle)
{
    if (!*needle) {
        return hay;
    }

    for (; *hay; hay++) {
        const WCHAR *h = hay, *n = needle;
        while (*h && *n && *h == *n) {
            h++;
            n++;
        }

        if (!*n) {
            return hay;
        }
    }
    return nullptr;
}

static WCHAR dw_towlower(WCHAR c) { return (c >= L'A' && c <= L'Z') ? (WCHAR)(c + 32) : c; }

static const WCHAR *dw_wcsistr(const WCHAR *hay, const WCHAR *needle)
{
    if (!hay || !needle) {
        return nullptr;
    }

    if (!*needle) {
        return hay;
    }

    for (; *hay; hay++) {
        const WCHAR *h = hay, *n = needle;
        while (*h && *n && dw_towlower(*h) == dw_towlower(*n)) {
            h++;
            n++;
        }

        if (!*n) {
            return hay;
        }
    }
    return nullptr;
}

static void build_font_path(WCHAR *out, size_t cap, const WCHAR *dir, const WCHAR *file)
{
    if (!out || cap == 0) {
        return;
    }

    size_t pos = 0;

    if (dir) {
        while (dir[pos] && pos + 1 < cap) {
            out[pos] = dir[pos];
            pos++;
        }

        if (pos > 0 && out[pos - 1] != L'\\' && pos + 1 < cap) {
            out[pos++] = L'\\';
        }
    }

    if (file) {
        size_t i = 0;
        while (file[i] && pos + 1 < cap) {
            out[pos++] = file[i++];
        }
    }

    out[pos] = 0;
}

/* Math helpers for stb_truetype (non-CRT names avoid /Oi C2169). */
static double dw_fabs(double x)
{
    union {
        double d;
        uint64_t u;
    } v = {x};
    v.u &= 0x7FFFFFFFFFFFFFFFULL;
    return v.d;
}

static float dw_fabsf(float x)
{
    union {
        float f;
        uint32_t u;
    } v = {x};
    v.u &= 0x7FFFFFFFU;
    return v.f;
}

static int dw_ifloor(double x)
{
    if (x != x) {
        return 0;
    }

    if (x >= 2147483647.0) {
        return INT_MAX;
    }

    if (x <= -2147483648.0) {
        return INT_MIN;
    }

    int i = (int)x;
    return (x < (double)i) ? (i - 1) : i;
}

static int dw_iceil(double x)
{
    if (x != x) {
        return 0;
    }

    if (x >= 2147483647.0) {
        return INT_MAX;
    }

    if (x <= -2147483648.0) {
        return INT_MIN;
    }

    int i = (int)x;
    return (x > (double)i) ? (i + 1) : i;
}

static double dw_sqrt(double x)
{
    if (x <= 0.0) {
        return 0.0;
    }

    __m128d v = _mm_set_sd(x);
    return _mm_cvtsd_f64(_mm_sqrt_sd(v, v));
}

static bool dw_isfinite(double x)
{
    union {
        double d;
        uint64_t u;
    } v = {x};
    return ((v.u >> 52) & 0x7FFu) != 0x7FFu;
}

static double dw_nan(void)
{
    union {
        double d;
        uint64_t u;
    } v;
    v.u = 0x7FF8000000000000ULL;
    return v.d;
}

static double dw_inf(void)
{
    union {
        double d;
        uint64_t u;
    } v;
    v.u = 0x7FF0000000000000ULL;
    return v.d;
}

static double dw_fmod(double x, double y)
{
    if (!dw_isfinite(x) || y != y || y == 0.0) {
        return 0.0;
    }

    if (!dw_isfinite(y)) {
        return x;
    }

    double q = x / y;
    if (!dw_isfinite(q) || dw_fabs(q) >= 4503599627370496.0) {
        return 0.0;
    }

    double t = (double)(int64_t)q;
    return x - t * y;
}

static double dw_cos(double x)
{
    const double TWO_PI = 6.28318530717958647692;
    const double PI = 3.14159265358979323846;

    if (!dw_isfinite(x)) {
        return 0.0;
    }

    x = dw_fabs(x);
    if (x > TWO_PI) {
        double q = x / TWO_PI;
        if (!dw_isfinite(q) || q >= 4503599627370496.0) {
            return 1.0;
        }

        x -= (double)(int64_t)q * TWO_PI;

        if (x < 0.0) {
            x = 0.0;
        }

        if (x > TWO_PI) {
            x -= TWO_PI;
        }
    }

    int sign = 1;

    if (x > PI) {
        x = TWO_PI - x;
    }

    if (x > PI * 0.5) {
        x = PI - x;
        sign = -1;
    }

    double x2 = x * x;
    double r =
        1.0 -
        x2 * (0.5 - x2 * (1.0 / 24.0 - x2 * (1.0 / 720.0 - x2 * (1.0 / 40320.0 - x2 / 3628800.0))));
    return sign * r;
}

static double dw_acos(double x)
{
    if (x <= -1.0) {
        return 3.14159265358979323846;
    }

    if (x >= 1.0) {
        return 0.0;
    }

    double neg = (x < 0.0) ? 1.0 : 0.0;
    double ax = dw_fabs(x);
    double r = -0.0187293;
    r = r * ax + 0.0742610;
    r = r * ax - 0.2121144;
    r = r * ax + 1.5707288;
    r *= dw_sqrt(1.0 - ax);
    return neg * 3.14159265358979323846 + (neg ? -r : r);
}

static double dw_pow(double base, double exp)
{
    /* stb_truetype only uses pow(x, 1/3) for cubic bezier solver (rare). */
    if (exp == 0.0) {
        return 1.0;
    }

    if (base != base || exp != exp) {
        return dw_nan();
    }

    if (base == 1.0) {
        return 1.0;
    }

    if (!dw_isfinite(exp)) {
        double ab = dw_fabs(base);
        if (ab == 1.0) {
            return 1.0;
        }

        return ((ab > 1.0) == (exp > 0.0)) ? dw_inf() : 0.0;
    }

    int neg = 0;

    if (base < 0.0) {
        double ae = dw_fabs(exp);
        if (ae < 4503599627370496.0) {
            int64_t ei = (int64_t)exp;
            if ((double)ei != exp) {
                if (dw_isfinite(base)) {
                    return dw_nan();
                }
            } else {
                neg = (ei & 1) != 0;
            }
        } else if (ae < 9007199254740992.0) {
            union {
                double d;
                uint64_t u;
            } ev = {exp};
            neg = (ev.u & 1ULL) != 0;
        }

        base = -base;
    }

    if (!dw_isfinite(base)) {
        double r = (exp > 0.0) ? dw_inf() : 0.0;
        return neg ? -r : r;
    }

    if (base == 0.0) {
        double r = (exp > 0.0) ? 0.0 : dw_inf();
        return neg ? -r : r;
    }

    /* Simple ln(base) via exponent extraction + atanh series, then exp(exp * ln). */
    union {
        double d;
        uint64_t u;
    } v = {base};
    int e;

    if (((v.u >> 52) & 0x7FFu) == 0) {
        /* Normalize subnormal by scaling up by 2^54. */
        v.d *= 18014398509481984.0;
        e = (int)((v.u >> 52) & 0x7FFu) - 1023 - 54;
    } else {
        e = (int)((v.u >> 52) & 0x7FFu) - 1023;
    }

    v.u = (v.u & 0x000FFFFFFFFFFFFFULL) | (1023ULL << 52);
    double m = v.d;
    double t = (m - 1.0) / (m + 1.0);
    double t2 = t * t;
    double lnm =
        2.0 * t * (1.0 + t2 * (1.0 / 3.0 + t2 * (1.0 / 5.0 + t2 * (1.0 / 7.0 + t2 / 9.0))));

    double y = exp * (lnm + (double)e * 0.69314718055994530942);
    if (y != y) {
        return dw_nan();
    }

    if (y < -750.0) {
        return 0.0;
    }

    if (y > 750.0) {
        return neg ? -dw_inf() : dw_inf();
    }

    int k = (int)(y * 1.44269504088896340736 + (y >= 0.0 ? 0.5 : -0.5));
    double f = y - (double)k * 0.69314718055994530942;
    double ef =
        1.0 +
        f * (1.0 + f * (0.5 + f * (1.0 / 6.0 + f * (1.0 / 24.0 + f * (1.0 / 120.0 + f / 720.0)))));

    if (k < -1022) {
        return 0.0;
    }

    if (k > 1023) {
        return neg ? -dw_inf() : dw_inf();
    }

    v.u = (uint64_t)(k + 1023) << 52;
    double res = ef * v.d;
    return neg ? -res : res;
}

#define STBTT_ifloor(x)    dw_ifloor(x)
#define STBTT_iceil(x)     dw_iceil(x)
#define STBTT_sqrt(x)      dw_sqrt(x)
#define STBTT_pow(x, y)    dw_pow(x, y)
#define STBTT_fmod(x, y)   dw_fmod(x, y)
#define STBTT_cos(x)       dw_cos(x)
#define STBTT_acos(x)      dw_acos(x)
#define STBTT_fabs(x)      dw_fabs(x)
#define STBTT_malloc(x, u) ((void)(u), dw_malloc(x))
#define STBTT_free(x, u)   ((void)(u), dw_free(x))
#define STBTT_assert(x)    ((void)0)
#define STBTT_strlen(x)    dw_strlen(x)
#define STBTT_memcpy       memcpy
#define STBTT_memset       memset

#define STB_TRUETYPE_IMPLEMENTATION
#include "../../third_party/stb/stb_truetype.h"

static bool ieq_w(const WCHAR *a, const WCHAR *b)
{
    if (!a || !b) {
        return false;
    }

    while (*a && *b) {
        WCHAR ca = *a++, cb = *b++;
        if (ca >= 'A' && ca <= 'Z') {
            ca += 32;
        }

        if (cb >= 'A' && cb <= 'Z') {
            cb += 32;
        }

        if (ca != cb) {
            return false;
        }
    }
    return *a == 0 && *b == 0;
}

static uint16_t be16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static int16_t bes16(const uint8_t *p) { return (int16_t)be16(p); }

enum {
    FONT_IDX_LIB_SANS_REG = 0,
    FONT_IDX_LIB_SANS_BOLD = 1,
    FONT_IDX_LIB_SANS_ITALIC = 2,
    FONT_IDX_LIB_SANS_BOLDITALIC = 3,
    FONT_IDX_LIB_SERIF_REG = 4,
    FONT_IDX_LIB_SERIF_BOLD = 5,
    FONT_IDX_LIB_SERIF_ITALIC = 6,
    FONT_IDX_LIB_MONO_REG = 7,
    FONT_IDX_LIB_MONO_BOLD = 8,
    FONT_IDX_DEJAVU_SANS = 9,
    FONT_IDX_DEJAVU_MONO = 10,
    FONT_IDX_NOTO_SYMBOLS2 = 11,
    FONT_IDX_NOTO_EMOJI = 12,
    FONT_IDX_UNIFONT = 13,
    BUILTIN_FONT_COUNT = 14,
    MAX_DYNAMIC_FONTS = 32,
    MAX_SYSTEM_FONTS = 64,
    MAX_FAMILIES = 128,
    MAX_FAMILY_FACES = 16
};

struct LoadedFont {
    WCHAR family_name[128];
    WCHAR filename[128];
    WCHAR path[MAX_PATH];
    DWRITE_FONT_WEIGHT weight;
    DWRITE_FONT_STYLE style;
    uint8_t *data;
    size_t size;
    size_t font_offset;
    stbtt_fontinfo stb;
    DWRITE_FONT_METRICS metrics;
    uint16_t num_glyphs;
    DWRITE_UNICODE_RANGE *ranges;
    UINT32 num_ranges;
    volatile LONG load_state;   /* 0 = unloaded, 1 = loading, 2 = done */
    volatile LONG ranges_state; /* 0 = unbuilt, 1 = building, 2 = done */
    bool is_cff;
    bool is_dynamic;
    bool is_mapped;
    bool loaded;
};

static bool find_sfnt_table(const uint8_t *data, size_t size, size_t font_offset, uint32_t tag_le,
                            const uint8_t **out_ptr, uint32_t *out_sz)
{
    if (!data || font_offset > size || size - font_offset < 12) {
        return false;
    }

    const uint8_t *dir = data + font_offset;

    uint16_t ntables = be16(dir + 4);
    if (12 + (size_t)ntables * 16 > size - font_offset) {
        return false;
    }

    /* DWRITE_MAKE_OPENTYPE_TAG puts first char in LSB (little-endian uint32). */
    for (uint16_t i = 0; i < ntables; i++) {
        const uint8_t *rec = dir + 12 + (size_t)i * 16;

        uint32_t t = (uint32_t)rec[0] | ((uint32_t)rec[1] << 8) | ((uint32_t)rec[2] << 16) |
                     ((uint32_t)rec[3] << 24);
        if (t == tag_le) {
            uint32_t off = be32(rec + 8), len = be32(rec + 12);
            if ((size_t)off <= size && (size_t)len <= size - (size_t)off) {
                if (out_ptr) {
                    *out_ptr = data + off;
                }

                if (out_sz) {
                    *out_sz = len;
                }

                return true;
            }
        }
    }
    return false;
}

static bool is_cff_sfnt(const uint8_t *data, size_t size, size_t font_offset)
{
    return data && font_offset <= size && size - font_offset >= 4 && data[font_offset + 0] == 'O' &&
           data[font_offset + 1] == 'T' && data[font_offset + 2] == 'T' &&
           data[font_offset + 3] == 'O';
}

/* Extract family name (name table ID 16 preferred over ID 1; Platform 3 UTF-16BE,
 * Platform 0 UTF-16BE, Platform 1 Mac Roman) and weight/style (OS/2 + head). */
static void extract_sfnt_metadata(const uint8_t *data, size_t size, size_t font_offset,
                                  WCHAR *out_family, size_t family_cap,
                                  DWRITE_FONT_WEIGHT *out_weight, DWRITE_FONT_STYLE *out_style)
{
    if (out_family && family_cap > 0) {
        out_family[0] = 0;
    }

    if (out_weight) {
        *out_weight = DWRITE_FONT_WEIGHT_REGULAR;
    }

    if (out_style) {
        *out_style = DWRITE_FONT_STYLE_NORMAL;
    }

    if (!data || font_offset > size) {
        return;
    }

    const uint8_t *name_tbl = nullptr;

    uint32_t name_sz = 0;
    if (out_family && family_cap > 1 &&
        find_sfnt_table(data, size, font_offset, DWRITE_MAKE_OPENTYPE_TAG('n', 'a', 'm', 'e'),
                        &name_tbl, &name_sz) &&
        name_sz >= 6) {
        uint16_t count = be16(name_tbl + 2);

        uint16_t str_off = be16(name_tbl + 4);
        if ((size_t)str_off <= (size_t)name_sz && 6 + (size_t)count * 12 <= (size_t)name_sz) {
            int best_score = -1;
            const uint8_t *best_ptr = nullptr;
            uint16_t best_len = 0;
            bool best_utf16 = false;
            for (uint16_t i = 0; i < count; i++) {
                const uint8_t *rec = name_tbl + 6 + (size_t)i * 12;
                uint16_t pid = be16(rec + 0);
                uint16_t eid = be16(rec + 2);
                uint16_t lid = be16(rec + 4);
                uint16_t nid = be16(rec + 6);
                uint16_t len = be16(rec + 8);
                uint16_t off = be16(rec + 10);

                if (nid != 16 && nid != 1) {
                    continue;
                }

                if (len == 0) {
                    continue;
                }

                size_t total_off = (size_t)str_off + (size_t)off;
                if (total_off > (size_t)name_sz || (size_t)len > (size_t)name_sz - total_off) {
                    continue;
                }

                int score = (nid == 16) ? 100 : 50;
                bool is_u16 = false;

                if (pid == 3 && (eid == 1 || eid == 10)) {
                    score += 30;

                    if (lid == 0x0409) {
                        score += 10;
                    }

                    is_u16 = true;
                } else if (pid == 0) {
                    score += 25;
                    is_u16 = true;
                } else if (pid == 1 && eid == 0) {
                    score += 10;

                    if (lid == 0) {
                        score += 5;
                    }

                    is_u16 = false;
                } else {
                    continue;
                }

                if (is_u16 && len < 2) {
                    continue;
                }

                if (score > best_score) {
                    best_score = score;
                    best_ptr = name_tbl + total_off;
                    best_len = len;
                    best_utf16 = is_u16;
                }
            }

            if (best_ptr) {
                size_t pos = 0;

                if (best_utf16) {
                    uint16_t nchars = (uint16_t)(best_len / 2);
                    for (uint16_t i = 0; i < nchars && pos + 1 < family_cap; i++) {
                        WCHAR ch = (WCHAR)be16(best_ptr + (size_t)i * 2);
                        if (ch == 0) {
                            break;
                        }

                        out_family[pos++] = ch;
                    }
                } else {
                    for (uint16_t i = 0; i < best_len && pos + 1 < family_cap; i++) {
                        uint8_t b = best_ptr[i];
                        if (b == 0) {
                            break;
                        }

                        out_family[pos++] = (WCHAR)b;
                    }
                }

                out_family[pos] = 0;
            }
        }
    }

    const uint8_t *os2 = nullptr, *head = nullptr;
    uint32_t os2_sz = 0, head_sz = 0;
    find_sfnt_table(data, size, font_offset, DWRITE_MAKE_OPENTYPE_TAG('O', 'S', '/', '2'), &os2,
                    &os2_sz);
    find_sfnt_table(data, size, font_offset, DWRITE_MAKE_OPENTYPE_TAG('h', 'e', 'a', 'd'), &head,
                    &head_sz);

    bool got_weight = false;

    if (os2 && os2_sz >= 6 && out_weight) {
        uint16_t w = be16(os2 + 4);
        if (w >= 1 && w <= 9) {
            w = (uint16_t)(w * 100);
        }

        if (w >= 50 && w <= 999) {
            *out_weight = (DWRITE_FONT_WEIGHT)w;
            got_weight = true;
        }
    }

    if (os2 && os2_sz >= 64 && out_style) {
        uint16_t fs = be16(os2 + 62);
        if (fs & 0x0001u) {
            *out_style = DWRITE_FONT_STYLE_ITALIC;
        } else if (fs & 0x0200u) {
            *out_style = DWRITE_FONT_STYLE_OBLIQUE;
        }
    }

    if (head && head_sz >= 46) {
        uint16_t ms = be16(head + 44);
        if (out_style && *out_style == DWRITE_FONT_STYLE_NORMAL && (ms & 0x0002u)) {
            *out_style = DWRITE_FONT_STYLE_ITALIC;
        }

        if (out_weight && !got_weight && (ms & 0x0001u)) {
            *out_weight = DWRITE_FONT_WEIGHT_BOLD;
        }
    }
}

/* ----------------------------------------------------- SFNT cmap -> DWRITE_UNICODE_RANGE[] */
struct RangeVec {
    DWRITE_UNICODE_RANGE *data;
    UINT32 count;
    UINT32 cap;
};

static bool rv_push(RangeVec *v, UINT32 first, UINT32 last)
{
    if (first > last || first > 0x10FFFFu) {
        return true;
    }

    if (last > 0x10FFFFu) {
        last = 0x10FFFFu;
    }

    if (v->count > 0) {
        DWRITE_UNICODE_RANGE &prev = v->data[v->count - 1];

        if (first >= prev.first && first <= prev.last + 1u) {
            if (last > prev.last) {
                prev.last = last;
            }

            return true;
        }
    }

    if (v->count >= v->cap) {
        UINT32 ncap = v->cap ? (v->cap * 2) : 64;
        if (ncap < v->cap || ncap > 0x200000u) {
            return false;
        }

        DWRITE_UNICODE_RANGE *nd =
            (DWRITE_UNICODE_RANGE *)dw_malloc((size_t)ncap * sizeof(DWRITE_UNICODE_RANGE));
        if (!nd) {
            return false;
        }

        if (v->data && v->count > 0) {
            memcpy(nd, v->data, (size_t)v->count * sizeof(DWRITE_UNICODE_RANGE));
        }

        if (v->data) {
            dw_free(v->data);
        }

        v->data = nd;
        v->cap = ncap;
    }

    v->data[v->count].first = first;
    v->data[v->count].last = last;
    v->count++;
    return true;
}

static bool range_less(const DWRITE_UNICODE_RANGE &a, const DWRITE_UNICODE_RANGE &b)
{
    return (a.first < b.first) || (a.first == b.first && a.last < b.last);
}

static void sift_down_ranges(DWRITE_UNICODE_RANGE *a, UINT32 start, UINT32 end)
{
    UINT32 root = start;
    while (root * 2 + 1 <= end) {
        UINT32 child = root * 2 + 1;

        UINT32 sw = root;
        if (range_less(a[sw], a[child])) {
            sw = child;
        }

        if (child + 1 <= end && range_less(a[sw], a[child + 1])) {
            sw = child + 1;
        }

        if (sw == root) {
            return;
        }

        DWRITE_UNICODE_RANGE tmp = a[root];
        a[root] = a[sw];
        a[sw] = tmp;
        root = sw;
    }
}

static void sort_ranges(DWRITE_UNICODE_RANGE *a, UINT32 n)
{
    if (n < 2) {
        return;
    }

    for (UINT32 i = n / 2; i > 0; i--) {
        sift_down_ranges(a, i - 1, n - 1);
    }
    for (UINT32 end = n - 1; end > 0; end--) {
        DWRITE_UNICODE_RANGE tmp = a[0];
        a[0] = a[end];
        a[end] = tmp;
        sift_down_ranges(a, 0, end - 1);
    }
}

static bool parse_cmap_format12(const uint8_t *sub, size_t sub_rem, RangeVec *rv)
{
    if (sub_rem < 16 || be16(sub) != 12) {
        return false;
    }

    uint32_t sub_len = be32(sub + 4);
    if (sub_len < 16 || (size_t)sub_len > sub_rem) {
        return false;
    }

    sub_rem = (size_t)sub_len;

    uint32_t ngroups = be32(sub + 12);
    if (ngroups == 0 || (size_t)ngroups > (sub_rem - 16) / 12) {
        return false;
    }

    uint32_t prev_end = 0;
    bool has_prev = false;
    uint32_t total_cps = 0;
    for (uint32_t i = 0; i < ngroups; i++) {
        const uint8_t *g = sub + 16 + (size_t)i * 12;
        uint32_t start = be32(g + 0);
        uint32_t end = be32(g + 4);
        uint32_t start_gid = be32(g + 8);

        if (start > end) {
            return false;
        }

        if (has_prev && start <= prev_end) {
            return false;
        }

        prev_end = end;
        has_prev = true;

        if (start > 0x10FFFFu) {
            break;
        }

        if (end > 0x10FFFFu) {
            end = 0x10FFFFu;
        }

        if (start_gid == 0) {
            if (start == end) {
                continue;
            }

            start++;
        }

        if (total_cps >= 0x110000u) {
            break;
        }

        uint32_t span = end - start + 1u;
        if (span > 0x110000u - total_cps) {
            end = start + (0x110000u - total_cps) - 1u;
            span = end - start + 1u;
        }

        total_cps += span;

        if (!rv_push(rv, start, end)) {
            break;
        }
    }
    return rv->count > 0;
}

static bool parse_cmap_format4(const uint8_t *sub, size_t sub_rem, RangeVec *rv)
{
    if (sub_rem < 14 || be16(sub) != 4) {
        return false;
    }

    uint16_t sub_len = be16(sub + 2);
    if (sub_len < 14 || (size_t)sub_len > sub_rem) {
        return false;
    }

    sub_rem = (size_t)sub_len;

    uint16_t seg_x2 = be16(sub + 6);
    if (seg_x2 < 2 || (seg_x2 & 1) != 0) {
        return false;
    }

    uint16_t seg_cnt = (uint16_t)(seg_x2 / 2);

    if (16 + (size_t)seg_x2 * 4 > sub_rem) {
        return false;
    }

    const uint8_t *end_arr = sub + 14;
    const uint8_t *start_arr = sub + 16 + (size_t)seg_x2;
    const uint8_t *delta_arr = sub + 16 + (size_t)seg_x2 * 2;
    const uint8_t *ro_arr = sub + 16 + (size_t)seg_x2 * 3;
    size_t ro_base = 16 + (size_t)seg_x2 * 3;

    uint16_t prev_end = 0;
    bool has_prev = false;
    uint32_t walked = 0;

    for (uint16_t i = 0; i < seg_cnt; i++) {
        uint16_t end = be16(end_arr + (size_t)i * 2);
        uint16_t start = be16(start_arr + (size_t)i * 2);
        uint16_t udelta = be16(delta_arr + (size_t)i * 2);
        uint16_t ro = be16(ro_arr + (size_t)i * 2);

        if (start == 0xFFFFu && end == 0xFFFFu) {
            break;
        }

        if (start > end) {
            return false;
        }

        if (has_prev && start <= prev_end) {
            return false;
        }

        prev_end = end;
        has_prev = true;

        if (ro == 0) {
            uint16_t zero_cp = (uint16_t)(0u - udelta);
            if (zero_cp >= start && zero_cp <= end) {
                if (start == end) {
                    continue;
                }

                if (zero_cp == start) {
                    if (!rv_push(rv, (UINT32)start + 1u, (UINT32)end)) {
                        break;
                    }
                } else if (zero_cp == end) {
                    if (!rv_push(rv, (UINT32)start, (UINT32)end - 1u)) {
                        break;
                    }
                } else {
                    if (!rv_push(rv, (UINT32)start, (UINT32)zero_cp - 1u)) {
                        break;
                    }

                    if (!rv_push(rv, (UINT32)zero_cp + 1u, (UINT32)end)) {
                        break;
                    }
                }
            } else {
                if (!rv_push(rv, (UINT32)start, (UINT32)end)) {
                    break;
                }
            }
        } else {
            size_t ro_pos = ro_base + (size_t)i * 2;
            bool in_run = false;
            UINT32 run_start = 0, run_end = 0;
            for (UINT32 cp = start; cp <= (UINT32)end; cp++) {
                if (++walked > 0x10000u) {
                    break;
                }

                size_t gid_off = ro_pos + (size_t)ro + (size_t)(cp - start) * 2;
                if (gid_off + 2 > sub_rem) {
                    break;
                }

                uint16_t g = be16(sub + gid_off);
                if (g != 0) {
                    g = (uint16_t)(g + udelta);
                }

                if (g != 0) {
                    if (!in_run) {
                        run_start = cp;
                        run_end = cp;
                        in_run = true;
                    } else {
                        run_end = cp;
                    }
                } else if (in_run) {
                    if (!rv_push(rv, run_start, run_end)) {
                        in_run = false;
                        break;
                    }

                    in_run = false;
                }
            }

            if (in_run) {
                if (!rv_push(rv, run_start, run_end)) {
                    break;
                }
            }

            if (walked > 0x10000u) {
                break;
            }
        }
    }
    return rv->count > 0;
}

static void build_unicode_ranges(LoadedFont *f)
{
    if (!f || !f->data) {
        return;
    }

    if (f->ranges) {
        dw_free(f->ranges);
        f->ranges = nullptr;
        f->num_ranges = 0;
    }

    const uint8_t *cmap = nullptr;

    uint32_t cmap_sz = 0;
    if (!find_sfnt_table(f->data, f->size, f->font_offset,
                         DWRITE_MAKE_OPENTYPE_TAG('c', 'm', 'a', 'p'), &cmap, &cmap_sz) ||
        cmap_sz < 4) {
        return;
    }

    uint16_t ntables = be16(cmap + 2);
    if (4 + (size_t)ntables * 8 > (size_t)cmap_sz) {
        return;
    }

    uint32_t fmt12_off = 0, fmt4_off = 0;
    int fmt12_prio = 0, fmt4_prio = 0;

    for (uint16_t i = 0; i < ntables; i++) {
        const uint8_t *rec = cmap + 4 + (size_t)i * 8;
        uint16_t pid = be16(rec + 0);
        uint16_t eid = be16(rec + 2);

        uint32_t off = be32(rec + 4);
        if ((size_t)off + 2 > (size_t)cmap_sz) {
            continue;
        }

        uint16_t fmt = be16(cmap + off);

        if (fmt == 12) {
            int prio = (pid == 3 && eid == 10) ? 2 : ((pid == 0 && eid == 4) ? 1 : 0);
            if (prio > fmt12_prio) {
                fmt12_prio = prio;
                fmt12_off = off;
            }
        } else if (fmt == 4) {
            int prio = (pid == 3 && eid == 1)
                           ? 3
                           : ((pid == 0 && eid == 3) ? 2 : ((pid == 0 && eid <= 2) ? 1 : 0));
            if (prio > fmt4_prio) {
                fmt4_prio = prio;
                fmt4_off = off;
            }
        }
    }

    RangeVec rv = {nullptr, 0, 0};
    bool ok = false;

    if (fmt12_prio > 0) {
        ok = parse_cmap_format12(cmap + fmt12_off, (size_t)cmap_sz - (size_t)fmt12_off, &rv);
    }

    if (!ok && fmt4_prio > 0) {
        rv.count = 0;
        ok = parse_cmap_format4(cmap + fmt4_off, (size_t)cmap_sz - (size_t)fmt4_off, &rv);
    }

    if (!ok || rv.count == 0) {
        if (rv.data) {
            dw_free(rv.data);
        }

        return;
    }

    sort_ranges(rv.data, rv.count);
    UINT32 out = 0;
    for (UINT32 i = 1; i < rv.count; i++) {
        if (rv.data[i].first <= rv.data[out].last + 1u) {
            if (rv.data[i].last > rv.data[out].last) {
                rv.data[out].last = rv.data[i].last;
            }
        } else {
            rv.data[++out] = rv.data[i];
        }
    }
    UINT32 final_cnt = out + 1;

    DWRITE_UNICODE_RANGE *shrunk =
        (DWRITE_UNICODE_RANGE *)dw_malloc((size_t)final_cnt * sizeof(DWRITE_UNICODE_RANGE));
    if (shrunk) {
        memcpy(shrunk, rv.data, (size_t)final_cnt * sizeof(DWRITE_UNICODE_RANGE));
        dw_free(rv.data);
        f->ranges = shrunk;
    } else {
        f->ranges = rv.data;
    }

    f->num_ranges = final_cnt;
}

static void ensure_unicode_ranges(LoadedFont *f)
{
    if (!f || !f->loaded || !f->data) {
        return;
    }

    if (InterlockedCompareExchange(&f->ranges_state, 0, 0) == 2) {
        return;
    }

    if (InterlockedCompareExchange(&f->ranges_state, 1, 0) == 0) {
        build_unicode_ranges(f);
        InterlockedExchange(&f->ranges_state, 2);
    } else {
        while (InterlockedCompareExchange(&f->ranges_state, 0, 0) != 2) {
            Sleep(0);
        }
    }
}

static void init_font_metrics(LoadedFont *f)
{
    memset(&f->metrics, 0, sizeof f->metrics);
    int asc = 0, desc = 0, gap = 0;
    stbtt_GetFontVMetrics(&f->stb, &asc, &desc, &gap);
    const uint8_t *head = nullptr, *os2 = nullptr, *maxp = nullptr;
    uint32_t head_sz = 0, os2_sz = 0, maxp_sz = 0;
    find_sfnt_table(f->data, f->size, f->font_offset, DWRITE_MAKE_OPENTYPE_TAG('h', 'e', 'a', 'd'),
                    &head, &head_sz);
    find_sfnt_table(f->data, f->size, f->font_offset, DWRITE_MAKE_OPENTYPE_TAG('O', 'S', '/', '2'),
                    &os2, &os2_sz);
    find_sfnt_table(f->data, f->size, f->font_offset, DWRITE_MAKE_OPENTYPE_TAG('m', 'a', 'x', 'p'),
                    &maxp, &maxp_sz);

    uint16_t upm = (head && head_sz >= 20) ? be16(head + 18) : 2048;
    if (!upm) {
        upm = 2048;
    }

    f->metrics.designUnitsPerEm = upm;
    f->metrics.ascent = (uint16_t)(asc > 0 ? asc : (upm * 8 / 10));
    f->metrics.descent = (uint16_t)(desc < 0 ? -desc : (upm * 2 / 10));
    f->metrics.lineGap = (int16_t)gap;
    f->metrics.capHeight = (os2 && os2_sz >= 90 && bes16(os2 + 88) > 0) ? (uint16_t)bes16(os2 + 88)
                                                                        : (uint16_t)(upm * 7 / 10);
    f->metrics.xHeight = (os2 && os2_sz >= 88 && bes16(os2 + 86) > 0) ? (uint16_t)bes16(os2 + 86)
                                                                      : (uint16_t)(upm * 5 / 10);
    f->metrics.underlinePosition = (int16_t)(-(int)upm / 10);
    f->metrics.underlineThickness = (uint16_t)(upm / 20 > 0 ? upm / 20 : 1);
    f->metrics.strikethroughPosition = (int16_t)(upm / 3);
    f->metrics.strikethroughThickness = f->metrics.underlineThickness;

    uint16_t maxp_g = (maxp && maxp_sz >= 6) ? be16(maxp + 4) : (uint16_t)f->stb.numGlyphs;
    uint16_t stb_g =
        (f->stb.numGlyphs > 0 && f->stb.numGlyphs <= 65535) ? (uint16_t)f->stb.numGlyphs : maxp_g;
    f->num_glyphs = (stb_g < maxp_g) ? stb_g : maxp_g;
}

static void free_ttf_data(uint8_t *p, bool is_mapped)
{
    if (!p) {
        return;
    }

    if (is_mapped) {
        UnmapViewOfFile(p);
    } else {
        dw_free(p);
    }
}

static bool load_ttf_file(const WCHAR *path, uint8_t **out_data, size_t *out_sz, bool *out_mapped)
{
    if (out_mapped) {
        *out_mapped = false;
    }

    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    LARGE_INTEGER li;

    if (!GetFileSizeEx(h, &li) || li.QuadPart <= 0 || li.QuadPart > (32LL << 20)) {
        CloseHandle(h);
        return false;
    }

    size_t sz = (size_t)li.QuadPart;

    /* Prefer a read-only file mapping (demand-paged & avoids copying into private heap). */
    HANDLE hMap = CreateFileMappingW(h, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (hMap) {
        void *view = MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, sz);
        CloseHandle(hMap);

        if (view) {
            CloseHandle(h);
            *out_data = (uint8_t *)view;
            *out_sz = sz;

            if (out_mapped) {
                *out_mapped = true;
            }

            return true;
        }
    }

    uint8_t *buf = (uint8_t *)dw_malloc(sz);
    if (!buf) {
        CloseHandle(h);
        return false;
    }

    DWORD done = 0;
    while (done < (DWORD)sz) {
        DWORD got = 0;
        if (!ReadFile(h, buf + done, (DWORD)sz - done, &got, nullptr) || got == 0) {
            break;
        }

        done += got;
    }
    CloseHandle(h);

    if (done != (DWORD)sz) {
        dw_free(buf);
        return false;
    }

    *out_data = buf;
    *out_sz = sz;
    return true;
}

struct BuiltinFontSpec {
    const WCHAR *family;
    const WCHAR *filename;
    DWRITE_FONT_WEIGHT weight;
    DWRITE_FONT_STYLE style;
};

static const BuiltinFontSpec kBuiltinFonts[BUILTIN_FONT_COUNT] = {
    {L"Liberation Sans", L"LiberationSans-Regular.ttf", DWRITE_FONT_WEIGHT_REGULAR,
     DWRITE_FONT_STYLE_NORMAL},
    {L"Liberation Sans", L"LiberationSans-Bold.ttf", DWRITE_FONT_WEIGHT_BOLD,
     DWRITE_FONT_STYLE_NORMAL},
    {L"Liberation Sans", L"LiberationSans-Italic.ttf", DWRITE_FONT_WEIGHT_REGULAR,
     DWRITE_FONT_STYLE_ITALIC},
    {L"Liberation Sans", L"LiberationSans-BoldItalic.ttf", DWRITE_FONT_WEIGHT_BOLD,
     DWRITE_FONT_STYLE_ITALIC},
    {L"Liberation Serif", L"LiberationSerif-Regular.ttf", DWRITE_FONT_WEIGHT_REGULAR,
     DWRITE_FONT_STYLE_NORMAL},
    {L"Liberation Serif", L"LiberationSerif-Bold.ttf", DWRITE_FONT_WEIGHT_BOLD,
     DWRITE_FONT_STYLE_NORMAL},
    {L"Liberation Serif", L"LiberationSerif-Italic.ttf", DWRITE_FONT_WEIGHT_REGULAR,
     DWRITE_FONT_STYLE_ITALIC},
    {L"Liberation Mono", L"LiberationMono-Regular.ttf", DWRITE_FONT_WEIGHT_REGULAR,
     DWRITE_FONT_STYLE_NORMAL},
    {L"Liberation Mono", L"LiberationMono-Bold.ttf", DWRITE_FONT_WEIGHT_BOLD,
     DWRITE_FONT_STYLE_NORMAL},
    {L"DejaVu Sans", L"DejaVuSans.ttf", DWRITE_FONT_WEIGHT_REGULAR, DWRITE_FONT_STYLE_NORMAL},
    {L"DejaVu Sans Mono", L"DejaVuSansMono.ttf", DWRITE_FONT_WEIGHT_REGULAR,
     DWRITE_FONT_STYLE_NORMAL},
    {L"Noto Sans Symbols 2", L"NotoSansSymbols2-Regular.ttf", DWRITE_FONT_WEIGHT_REGULAR,
     DWRITE_FONT_STYLE_NORMAL},
    {L"Noto Emoji", L"NotoEmoji-Regular.ttf", DWRITE_FONT_WEIGHT_REGULAR, DWRITE_FONT_STYLE_NORMAL},
    {L"Unifont", L"Unifont.otf", DWRITE_FONT_WEIGHT_REGULAR, DWRITE_FONT_STYLE_NORMAL},
};

static LoadedFont g_fonts[MAX_SYSTEM_FONTS];
static UINT32 g_nfonts = BUILTIN_FONT_COUNT;

struct FamilyEntry {
    WCHAR name[128];
    UINT32 indices[MAX_FAMILY_FACES];
    UINT32 count;
};

static FamilyEntry g_families[MAX_FAMILIES];
static UINT32 g_nfamilies = 0;

static void add_family_alias(const WCHAR *name, const UINT32 *indices, UINT32 count)
{
    if (!name || !name[0] || g_nfamilies >= MAX_FAMILIES) {
        return;
    }

    FamilyEntry &e = g_families[g_nfamilies++];
    dw_wcsncpy(e.name, name, 127);
    e.name[127] = 0;
    e.count = (count < MAX_FAMILY_FACES) ? count : MAX_FAMILY_FACES;
    for (UINT32 i = 0; i < e.count; i++) {
        e.indices[i] = indices[i];
    }
}

static void register_dynamic_family(const WCHAR *family_name, UINT32 font_idx)
{
    if (!family_name || !family_name[0]) {
        return;
    }

    for (UINT32 i = 0; i < g_nfamilies; i++) {
        if (ieq_w(g_families[i].name, family_name)) {
            for (UINT32 j = 0; j < g_families[i].count; j++) {
                if (g_families[i].indices[j] == font_idx) {
                    return;
                }
            }

            if (g_families[i].count < MAX_FAMILY_FACES) {
                g_families[i].indices[g_families[i].count++] = font_idx;
            } else {
                OutputDebugStringA("dwrite: family face limit reached, skipping extra face\n");
            }

            return;
        }
    }

    if (g_nfamilies < MAX_FAMILIES) {
        UINT32 idx = font_idx;
        add_family_alias(family_name, &idx, 1);
    } else {
        OutputDebugStringA("dwrite: family table full, skipping dynamic family\n");
    }
}

static void init_builtin_families()
{
    g_nfamilies = 0;
    static const UINT32 kSansIdx[] = {FONT_IDX_LIB_SANS_REG, FONT_IDX_LIB_SANS_BOLD,
                                      FONT_IDX_LIB_SANS_ITALIC, FONT_IDX_LIB_SANS_BOLDITALIC};
    static const UINT32 kSerifIdx[] = {FONT_IDX_LIB_SERIF_REG, FONT_IDX_LIB_SERIF_BOLD,
                                       FONT_IDX_LIB_SERIF_ITALIC};
    static const UINT32 kMonoIdx[] = {FONT_IDX_LIB_MONO_REG, FONT_IDX_LIB_MONO_BOLD};
    static const UINT32 kDjvSansIdx[] = {FONT_IDX_DEJAVU_SANS};
    static const UINT32 kDjvMonoIdx[] = {FONT_IDX_DEJAVU_MONO};
    static const UINT32 kSym2Idx[] = {FONT_IDX_NOTO_SYMBOLS2};
    static const UINT32 kEmojiIdx[] = {FONT_IDX_NOTO_EMOJI};
    static const UINT32 kUniIdx[] = {FONT_IDX_UNIFONT};

    /* Sans UI (Liberation Sans) */
    static const WCHAR *const kSansNames[] = {
        L"Segoe UI",     L"Segoe WPC",       L"Arial",
        L"Helvetica",    L"Liberation Sans", L"Tahoma",
        L"Verdana",      L"Calibri",         L"Microsoft Sans Serif",
        L"MS Shell Dlg", L"MS Shell Dlg 2",  L"Inter",
        L"Roboto",       L"system-ui"};
    for (UINT32 i = 0; i < sizeof(kSansNames) / sizeof(kSansNames[0]); i++) {
        add_family_alias(kSansNames[i], kSansIdx, 4);
    }

    /* Serif (Liberation Serif) */
    static const WCHAR *const kSerifNames[] = {L"Times New Roman", L"Times", L"Georgia", L"Cambria",
                                               L"Liberation Serif"};
    for (UINT32 i = 0; i < sizeof(kSerifNames) / sizeof(kSerifNames[0]); i++) {
        add_family_alias(kSerifNames[i], kSerifIdx, 3);
    }

    /* Mono (Liberation Mono) */
    static const WCHAR *const kMonoNames[] = {
        L"Consolas",  L"Cascadia Code",  L"Cascadia Mono",   L"Courier New",
        L"Courier",   L"Lucida Console", L"Liberation Mono", L"JetBrains Mono",
        L"Fira Code", L"Menlo",          L"Monaco"};
    for (UINT32 i = 0; i < sizeof(kMonoNames) / sizeof(kMonoNames[0]); i++) {
        add_family_alias(kMonoNames[i], kMonoIdx, 2);
    }

    /* Extended Sans / Symbols (DejaVu Sans) */
    static const WCHAR *const kDjvSansNames[] = {
        L"DejaVu Sans",        L"Segoe UI Symbol", L"Segoe MDL2 Assets",
        L"Segoe Fluent Icons", L"Symbol",          L"Wingdings"};
    for (UINT32 i = 0; i < sizeof(kDjvSansNames) / sizeof(kDjvSansNames[0]); i++) {
        add_family_alias(kDjvSansNames[i], kDjvSansIdx, 1);
    }

    /* Extended Mono (DejaVu Sans Mono) */
    add_family_alias(L"DejaVu Sans Mono", kDjvMonoIdx, 1);

    /* Symbols 2 (Noto Sans Symbols 2) */
    add_family_alias(L"Noto Sans Symbols 2", kSym2Idx, 1);
    add_family_alias(L"Noto Sans Symbols", kSym2Idx, 1);

    /* Emoji (Noto Emoji) */
    static const WCHAR *const kEmojiNames[] = {L"Segoe UI Emoji", L"Noto Emoji",
                                               L"Noto Color Emoji", L"Apple Color Emoji",
                                               L"Twemoji Mozilla"};
    for (UINT32 i = 0; i < sizeof(kEmojiNames) / sizeof(kEmojiNames[0]); i++) {
        add_family_alias(kEmojiNames[i], kEmojiIdx, 1);
    }

    /* Universal / CJK (Unifont) */
    static const WCHAR *const kUniNames[] = {
        L"Unifont",         L"GNU Unifont",      L"Microsoft YaHei",  L"Microsoft YaHei UI",
        L"SimSun",          L"NSimSun",          L"Yu Gothic",        L"Yu Gothic UI",
        L"Meiryo",          L"MS Gothic",        L"MS PGothic",       L"Malgun Gothic",
        L"Gulim",           L"Arial Unicode MS", L"Noto Sans CJK SC", L"Noto Sans CJK JP",
        L"Noto Sans CJK KR"};
    for (UINT32 i = 0; i < sizeof(kUniNames) / sizeof(kUniNames[0]); i++) {
        add_family_alias(kUniNames[i], kUniIdx, 1);
    }
}

static bool init_loaded_font_data(LoadedFont *f, const WCHAR *full_path, uint8_t *d, size_t sz,
                                  bool is_mapped)
{
    int off = stbtt_GetFontOffsetForIndex(d, 0);
    if (off < 0 || (size_t)off + 12 > sz || !stbtt_InitFont(&f->stb, d, off)) {
        return false;
    }

    f->data = d;
    f->size = sz;
    f->font_offset = (size_t)off;
    f->is_cff = is_cff_sfnt(d, sz, (size_t)off);
    f->is_mapped = is_mapped;
    dw_wcsncpy(f->path, full_path, MAX_PATH - 1);
    f->path[MAX_PATH - 1] = 0;
    init_font_metrics(f);
    f->loaded = true;
    return true;
}

static bool filename_already_registered(const WCHAR *fname)
{
    for (UINT32 i = 0; i < g_nfonts; i++) {
        if (ieq_w(g_fonts[i].filename, fname)) {
            return true;
        }
    }
    return false;
}

static void strip_ext_to_family(const WCHAR *fname, WCHAR *out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }

    size_t len = dw_wcslen(fname);
    size_t dot = len;
    for (size_t i = len; i > 0; i--) {
        if (fname[i - 1] == L'.') {
            dot = i - 1;
            break;
        }
    }

    if (dot >= cap) {
        dot = cap - 1;
    }

    for (size_t i = 0; i < dot; i++) {
        out[i] = fname[i];
    }
    out[dot] = 0;
}

/* Bounds-checked SFNT header & required-table validator (RT-8).
   Avoids calling unbounds-checked stbtt_InitFont on every file during directory scan. */
static bool validate_sfnt_tables(const uint8_t *d, size_t sz, size_t off)
{
    if (off > sz || sz - off < 12) {
        return false;
    }

    uint32_t sfnt = be32(d + off);
    if (sfnt != 0x00010000u && sfnt != 0x4F54544Fu /* 'OTTO' */ &&
        sfnt != 0x74727565u /* 'true' */) {
        return false;
    }

    uint16_t ntables = be16(d + off + 4);
    if (ntables == 0 || ntables > 128) {
        return false;
    }

    if ((size_t)ntables * 16 > sz - off - 12) {
        return false;
    }

    bool has_head = false, has_hhea = false, has_hmtx = false;
    bool has_maxp = false, has_cmap = false, has_loca = false, has_glyf = false, has_cff = false;
    for (uint16_t i = 0; i < ntables; i++) {
        const uint8_t *rec = d + off + 12 + (size_t)i * 16;
        uint32_t tag = be32(rec + 0);
        uint32_t toff = be32(rec + 8);

        uint32_t tlen = be32(rec + 12);
        if ((size_t)toff > sz || (size_t)tlen > sz - (size_t)toff) {
            return false;
        }

        switch (tag) {
        case 0x68656164u: has_head = (tlen >= 54); break; /* 'head' */
        case 0x68686561u: has_hhea = (tlen >= 36); break; /* 'hhea' */
        case 0x686D7478u: has_hmtx = (tlen >= 4); break;  /* 'hmtx' */
        case 0x6D617870u: has_maxp = (tlen >= 6); break;  /* 'maxp' */
        case 0x636D6170u: has_cmap = (tlen >= 4); break;  /* 'cmap' */
        case 0x6C6F6361u: has_loca = (tlen >= 4); break;  /* 'loca' */
        case 0x676C7966u: has_glyf = (tlen >= 1); break;  /* 'glyf' */
        case 0x43464620u: has_cff = (tlen >= 4); break;   /* 'CFF ' */
        default: break;
        }
    }
    return has_head && has_hhea && has_hmtx && has_maxp && has_cmap &&
           ((has_loca && has_glyf) || has_cff);
}

static void scan_dynamic_fonts(const WCHAR *dir, const WCHAR *pattern)
{
    WIN32_FIND_DATAW fd;

    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        return;
    }

    bool logged_cap = false;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            continue;
        }

        if (!fd.cFileName[0] || filename_already_registered(fd.cFileName)) {
            continue;
        }

        if (g_nfonts >= BUILTIN_FONT_COUNT + MAX_DYNAMIC_FONTS || g_nfonts >= MAX_SYSTEM_FONTS) {
            if (!logged_cap) {
                OutputDebugStringA("dwrite: dynamic font cap reached, skipping remaining fonts\n");
                logged_cap = true;
            }

            break;
        }

        WCHAR full[MAX_PATH];
        build_font_path(full, MAX_PATH, dir, fd.cFileName);
        uint8_t *d = nullptr;
        size_t sz = 0;

        bool mapped = false;
        if (!load_ttf_file(full, &d, &sz, &mapped)) {
            continue;
        }

        /* Bounds-checked SFNT header & required-table validation before registering. */
        int off = (sz >= 12) ? stbtt_GetFontOffsetForIndex(d, 0) : -1;
        if (off < 0 || !validate_sfnt_tables(d, sz, (size_t)off)) {
            free_ttf_data(d, mapped);
            continue;
        }

        LoadedFont &slot = g_fonts[g_nfonts];
        memset(&slot, 0, sizeof slot);
        dw_wcsncpy(slot.filename, fd.cFileName, 127);
        slot.filename[127] = 0;
        dw_wcsncpy(slot.path, full, MAX_PATH - 1);
        slot.path[MAX_PATH - 1] = 0;
        extract_sfnt_metadata(d, sz, (size_t)off, slot.family_name, 128, &slot.weight, &slot.style);
        free_ttf_data(d, mapped);

        if (!slot.family_name[0]) {
            strip_ext_to_family(fd.cFileName, slot.family_name, 128);
        }

        slot.is_dynamic = true;
        UINT32 new_idx = g_nfonts++;
        register_dynamic_family(slot.family_name, new_idx);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

static volatile LONG g_fonts_state = 0; /* 0 = uninit, 1 = loading, 2 = ready */
static void ensure_fonts_loaded()
{
    if (InterlockedCompareExchange(&g_fonts_state, 0, 0) == 2) {
        return;
    }

    if (InterlockedCompareExchange(&g_fonts_state, 1, 0) == 0) {
        g_nfonts = BUILTIN_FONT_COUNT;
        for (UINT32 i = 0; i < BUILTIN_FONT_COUNT; i++) {
            LoadedFont &f = g_fonts[i];
            memset(&f, 0, sizeof f);
            dw_wcsncpy(f.family_name, kBuiltinFonts[i].family, 127);
            dw_wcsncpy(f.filename, kBuiltinFonts[i].filename, 127);
            build_font_path(f.path, MAX_PATH, L"C:\\PetraOS\\fonts", kBuiltinFonts[i].filename);
            f.weight = kBuiltinFonts[i].weight;
            f.style = kBuiltinFonts[i].style;
        }
        init_builtin_families();
        scan_dynamic_fonts(L"C:\\PetraOS\\fonts", L"C:\\PetraOS\\fonts\\*.ttf");
        scan_dynamic_fonts(L"C:\\PetraOS\\fonts", L"C:\\PetraOS\\fonts\\*.otf");
        InterlockedExchange(&g_fonts_state, 2);
    } else {
        while (InterlockedCompareExchange(&g_fonts_state, 0, 0) != 2) {
            Sleep(0);
        }
    }
}

static bool ensure_font_ready(UINT32 idx)
{
    if (idx >= g_nfonts) {
        return false;
    }

    LoadedFont &f = g_fonts[idx];

    if (InterlockedCompareExchange(&f.load_state, 0, 0) == 2) {
        return f.loaded;
    }

    if (InterlockedCompareExchange(&f.load_state, 1, 0) == 0) {
        if (f.is_dynamic) {
            uint8_t *buf = nullptr;
            size_t sz = 0;

            bool mapped = false;
            if (load_ttf_file(f.path, &buf, &sz, &mapped)) {
                if (!init_loaded_font_data(&f, f.path, buf, sz, mapped)) {
                    free_ttf_data(buf, mapped);
                }
            }
        } else {
            static const WCHAR *const kSearchDirs[2] = {L"C:\\PetraOS\\fonts",
                                                        L"C:\\PetraOS\\system\\fonts"};
            for (UINT32 d_idx = 0; d_idx < 2; d_idx++) {
                WCHAR try_path[MAX_PATH];
                build_font_path(try_path, MAX_PATH, kSearchDirs[d_idx], f.filename);
                uint8_t *buf = nullptr;
                size_t sz = 0;

                bool mapped = false;
                if (load_ttf_file(try_path, &buf, &sz, &mapped)) {
                    if (init_loaded_font_data(&f, try_path, buf, sz, mapped)) {
                        break;
                    }

                    free_ttf_data(buf, mapped);
                }
            }
        }

        InterlockedExchange(&f.load_state, 2);
    } else {
        while (InterlockedCompareExchange(&f.load_state, 0, 0) != 2) {
            Sleep(0);
        }
    }

    return f.loaded;
}

static UINT32 find_exact_family_idx(const WCHAR *name)
{
    if (!name || !name[0]) {
        return 0xFFFFFFFFu;
    }

    for (UINT32 i = 0; i < g_nfamilies; i++) {
        if (ieq_w(g_families[i].name, name)) {
            return i;
        }
    }
    return 0xFFFFFFFFu;
}

static UINT32 pick_best_font_in_family(UINT32 fam_idx, DWRITE_FONT_WEIGHT w, DWRITE_FONT_STYLE st)
{
    if (fam_idx >= g_nfamilies || g_families[fam_idx].count == 0) {
        return 0;
    }

    if ((int)w <= 0) {
        w = DWRITE_FONT_WEIGHT_REGULAR;
    }

    UINT32 best = g_families[fam_idx].indices[0];
    int best_score = 10000000;
    for (UINT32 i = 0; i < g_families[fam_idx].count; i++) {
        UINT32 idx = g_families[fam_idx].indices[i];
        if (idx >= g_nfonts) {
            continue;
        }

        int dw = (int)g_fonts[idx].weight - (int)w;
        if (dw < 0) {
            dw = -dw;
        }

        int ds = (g_fonts[idx].style == st) ? 0 : 1000;
        bool failed = (InterlockedCompareExchange(&g_fonts[idx].load_state, 0, 0) == 2 &&
                       !g_fonts[idx].loaded);
        int unl = failed ? 100000 : 0;

        int sc = dw + ds + unl;
        if (sc < best_score ||
            (sc == best_score && g_fonts[idx].is_dynamic && !g_fonts[best].is_dynamic)) {
            best_score = sc;
            best = idx;
        }
    }
    return best;
}

static bool font_has_cp(UINT32 idx, UINT32 cp)
{
    if (idx >= g_nfonts || cp > 0x10FFFFu) {
        return false;
    }

    if (!ensure_font_ready(idx) || !g_fonts[idx].data) {
        return false;
    }

    return stbtt_FindGlyphIndex(&g_fonts[idx].stb, (int)cp) != 0;
}

static LoadedFont *get_loaded_font(UINT32 idx)
{
    ensure_fonts_loaded();

    if (idx < g_nfonts && ensure_font_ready(idx)) {
        return &g_fonts[idx];
    }

    if (idx < g_nfonts) {
        UINT32 fam = find_exact_family_idx(g_fonts[idx].family_name);
        if (fam < g_nfamilies) {
            UINT32 alt = pick_best_font_in_family(fam, g_fonts[idx].weight, g_fonts[idx].style);
            if (alt != idx && alt < g_nfonts && ensure_font_ready(alt)) {
                return &g_fonts[alt];
            }
        }
    }

    for (UINT32 i = 0; i < g_nfonts; i++) {
        if (ensure_font_ready(i)) {
            return &g_fonts[i];
        }
    }
    return &g_fonts[0];
}

/* ----------------------------------------------------- LocalizedStrings */
struct DwLocalizedStrings final : IDWriteLocalizedStrings {
    volatile LONG ref_ = 1;
    WCHAR str_[128];

    DwLocalizedStrings(const WCHAR *s)
    {
        dw_wcsncpy(str_, s ? s : L"", 127);
        str_[127] = 0;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override
    {
        if (!ppv) {
            return E_POINTER;
        }

        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, __uuidof(IDWriteLocalizedStrings))) {
            *ppv = static_cast<IDWriteLocalizedStrings *>(this);
            AddRef();
            return S_OK;
        }

        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG r = (ULONG)InterlockedDecrement(&ref_);
        if (!r) {
            delete this;
        }

        return r;
    }
    UINT32 STDMETHODCALLTYPE GetCount() override { return 1; }
    HRESULT STDMETHODCALLTYPE FindLocaleName(const WCHAR *, UINT32 *idx, BOOL *exists) override
    {
        if (idx) {
            *idx = 0;
        }

        if (exists) {
            *exists = TRUE;
        }

        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetLocaleNameLength(UINT32, UINT32 *len) override
    {
        if (!len) {
            return E_POINTER;
        }

        *len = 5;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetLocaleName(UINT32, WCHAR *buf, UINT32 size) override
    {
        if (!buf || size < 6) {
            return E_INVALIDARG;
        }

        dw_wcscpy(buf, L"en-US");
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetStringLength(UINT32, UINT32 *len) override
    {
        if (!len) {
            return E_POINTER;
        }

        *len = (UINT32)dw_wcslen(str_);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetString(UINT32, WCHAR *buf, UINT32 size) override
    {
        UINT32 n = (UINT32)dw_wcslen(str_);
        if (!buf || size <= n) {
            return E_INVALIDARG;
        }

        memcpy(buf, str_, (size_t)(n + 1) * sizeof(WCHAR));
        return S_OK;
    }
};

/* ----------------------------------------------------- FontFileStream & FontFile */
struct DwFontFileStream final : IDWriteFontFileStream {
    volatile LONG ref_ = 1;
    uint8_t *owned_data_ = nullptr;
    bool owned_mapped_ = false;
    const uint8_t *data_;
    size_t size_;

    DwFontFileStream(const uint8_t *d, size_t s, uint8_t *owned = nullptr, bool mapped = false)
        : owned_data_(owned), owned_mapped_(mapped), data_(d), size_(s)
    {
    }
    ~DwFontFileStream()
    {
        if (owned_data_) {
            free_ttf_data(owned_data_, owned_mapped_);
        }
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override
    {
        if (!ppv) {
            return E_POINTER;
        }

        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, __uuidof(IDWriteFontFileStream))) {
            *ppv = static_cast<IDWriteFontFileStream *>(this);
            AddRef();
            return S_OK;
        }

        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG r = (ULONG)InterlockedDecrement(&ref_);
        if (!r) {
            delete this;
        }

        return r;
    }
    HRESULT STDMETHODCALLTYPE ReadFileFragment(const void **fragStart, UINT64 fileOff,
                                               UINT64 fragSz, void **ctx) override
    {
        if (!fragStart || !ctx) {
            return E_POINTER;
        }

        if (!data_ || fileOff > size_ || fragSz > size_ - fileOff) {
            return E_INVALIDARG;
        }

        *fragStart = data_ + fileOff;
        *ctx = nullptr;
        return S_OK;
    }
    void STDMETHODCALLTYPE ReleaseFileFragment(void *) override {}
    HRESULT STDMETHODCALLTYPE GetFileSize(UINT64 *fileSize) override
    {
        if (!fileSize) {
            return E_POINTER;
        }

        *fileSize = (UINT64)size_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetLastWriteTime(UINT64 *t) override
    {
        if (t) {
            *t = 0;
        }

        return S_OK;
    }
};

struct DwFontFileLoader final : IDWriteLocalFontFileLoader {
    volatile LONG ref_ = 1;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override
    {
        if (!ppv) {
            return E_POINTER;
        }

        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, __uuidof(IDWriteFontFileLoader)) ||
            IsEqualIID(riid, __uuidof(IDWriteLocalFontFileLoader))) {
            *ppv = static_cast<IDWriteLocalFontFileLoader *>(this);
            AddRef();
            return S_OK;
        }

        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        return (ULONG)InterlockedDecrement(&ref_);
    } /* singleton */
    HRESULT STDMETHODCALLTYPE CreateStreamFromKey(const void *key, UINT32 keySz,
                                                  IDWriteFontFileStream **stream) override
    {
        if (!key || keySz < sizeof(WCHAR) || !stream) {
            return E_INVALIDARG;
        }

        const WCHAR *path = (const WCHAR *)key;
        UINT32 maxChars = keySz / sizeof(WCHAR);
        bool has_nul = false;
        for (UINT32 i = 0; i < maxChars; i++) {
            if (path[i] == 0) {
                has_nul = true;
                break;
            }
        }

        if (!has_nul) {
            return E_INVALIDARG;
        }

        ensure_fonts_loaded();
        for (UINT32 i = 0; i < g_nfonts; i++) {
            if (ieq_w(g_fonts[i].path, path) && ensure_font_ready(i)) {
                *stream = new DwFontFileStream(g_fonts[i].data, g_fonts[i].size);
                return S_OK;
            }
        }
        uint8_t *buf = nullptr;
        size_t sz = 0;

        bool mapped = false;
        if (load_ttf_file(path, &buf, &sz, &mapped)) {
            *stream = new DwFontFileStream(buf, sz, buf, mapped);
            return S_OK;
        }

        return E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE GetFilePathLengthFromKey(const void *key, UINT32,
                                                       UINT32 *len) override
    {
        if (!key || !len) {
            return E_INVALIDARG;
        }

        *len = (UINT32)dw_wcslen((const WCHAR *)key);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetFilePathFromKey(const void *key, UINT32, WCHAR *buf,
                                                 UINT32 sz) override
    {
        if (!key || !buf || !sz) {
            return E_INVALIDARG;
        }

        dw_wcsncpy(buf, (const WCHAR *)key, sz - 1);
        buf[sz - 1] = 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetLastWriteTimeFromKey(const void *, UINT32, FILETIME *ft) override
    {
        if (ft) {
            ft->dwLowDateTime = 0;
            ft->dwHighDateTime = 0;
        }

        return S_OK;
    }
};

static DwFontFileLoader g_local_loader;

struct DwFontFile final : IDWriteFontFile {
    volatile LONG ref_ = 1;
    uint8_t *owned_data_ = nullptr;
    bool owned_mapped_ = false;
    const uint8_t *data_ = nullptr;
    size_t size_ = 0;
    WCHAR path_[MAX_PATH];
    IDWriteFontFileLoader *custom_loader_ = nullptr;
    uint8_t *custom_key_ = nullptr;
    UINT32 custom_key_sz_ = 0;

    DwFontFile(const LoadedFont *lf)
    {
        data_ = lf->data;
        size_ = lf->size;
        dw_wcsncpy(path_, lf->path, MAX_PATH - 1);
        path_[MAX_PATH - 1] = 0;
    }
    DwFontFile(const WCHAR *path, uint8_t *owned, size_t sz, bool mapped = false)
        : owned_data_(owned), owned_mapped_(mapped), data_(owned), size_(sz)
    {
        dw_wcsncpy(path_, path ? path : L"", MAX_PATH - 1);
        path_[MAX_PATH - 1] = 0;
    }
    DwFontFile(const void *key, UINT32 keySz, IDWriteFontFileLoader *loader)
        : custom_loader_(loader), custom_key_sz_(keySz)
    {
        path_[0] = 0;

        if (custom_loader_) {
            custom_loader_->AddRef();
        }

        if (key && keySz) {
            custom_key_ = (uint8_t *)dw_malloc(keySz);
            if (custom_key_) {
                memcpy(custom_key_, key, keySz);
            }
        }

        /* Eagerly read the stream into owned_data_ so stb_truetype can parse it directly. */
        if (custom_loader_) {
            IDWriteFontFileStream *st = nullptr;
            if (SUCCEEDED(custom_loader_->CreateStreamFromKey(custom_key_, custom_key_sz_, &st)) &&
                st) {
                UINT64 fsz = 0;
                if (SUCCEEDED(st->GetFileSize(&fsz)) && fsz > 0 && fsz <= (32ULL << 20)) {
                    const void *frag = nullptr;

                    void *ctx = nullptr;
                    if (SUCCEEDED(st->ReadFileFragment(&frag, 0, fsz, &ctx)) && frag) {
                        owned_data_ = (uint8_t *)dw_malloc((size_t)fsz);
                        if (owned_data_) {
                            memcpy(owned_data_, frag, (size_t)fsz);
                            data_ = owned_data_;
                            size_ = (size_t)fsz;
                        }

                        st->ReleaseFileFragment(ctx);
                    }
                }

                st->Release();
            }
        }
    }
    ~DwFontFile()
    {
        if (owned_data_) {
            free_ttf_data(owned_data_, owned_mapped_);
        }

        if (custom_key_) {
            dw_free(custom_key_);
        }

        if (custom_loader_) {
            custom_loader_->Release();
        }
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override
    {
        if (!ppv) {
            return E_POINTER;
        }

        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, __uuidof(IDWriteFontFile))) {
            *ppv = static_cast<IDWriteFontFile *>(this);
            AddRef();
            return S_OK;
        }

        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG r = (ULONG)InterlockedDecrement(&ref_);
        if (!r) {
            delete this;
        }

        return r;
    }
    HRESULT STDMETHODCALLTYPE GetReferenceKey(const void **key, UINT32 *keySz) override
    {
        if (!key || !keySz) {
            return E_POINTER;
        }

        if (custom_loader_) {
            *key = custom_key_;
            *keySz = custom_key_sz_;
        } else {
            *key = path_;
            *keySz = (UINT32)((dw_wcslen(path_) + 1) * sizeof(WCHAR));
        }

        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetLoader(IDWriteFontFileLoader **loader) override
    {
        if (!loader) {
            return E_POINTER;
        }

        if (custom_loader_) {
            custom_loader_->AddRef();
            *loader = custom_loader_;
        } else {
            g_local_loader.AddRef();
            *loader = &g_local_loader;
        }

        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Analyze(BOOL *isSupported, DWRITE_FONT_FILE_TYPE *fileType,
                                      DWRITE_FONT_FACE_TYPE *faceType, UINT32 *numFaces) override
    {
        BOOL ok = (data_ != nullptr && size_ > 12);
        DWRITE_FONT_FILE_TYPE ft = DWRITE_FONT_FILE_TYPE_TRUETYPE;
        DWRITE_FONT_FACE_TYPE fct = DWRITE_FONT_FACE_TYPE_TRUETYPE;
        UINT32 nf = 1;

        if (ok) {
            if (data_[0] == 'O' && data_[1] == 'T' && data_[2] == 'T' && data_[3] == 'O') {
                ft = DWRITE_FONT_FILE_TYPE_CFF;
                fct = DWRITE_FONT_FACE_TYPE_CFF;
            } else if (data_[0] == 't' && data_[1] == 't' && data_[2] == 'c' && data_[3] == 'f') {
                ft = DWRITE_FONT_FILE_TYPE_TRUETYPE_COLLECTION;
                fct = DWRITE_FONT_FACE_TYPE_TRUETYPE_COLLECTION;

                uint32_t tc = be32(data_ + 8);
                if (tc == 0 || tc > 4096 || 12 + (size_t)tc * 4 > size_) {
                    ok = FALSE;
                } else {
                    nf = tc;
                }
            }

            if (ok) {
                int off = stbtt_GetFontOffsetForIndex(data_, 0);
                if (off < 0 || (size_t)off + 12 > size_) {
                    ok = FALSE;
                }
            }
        }

        if (isSupported) {
            *isSupported = ok;
        }

        if (fileType) {
            *fileType = ok ? ft : DWRITE_FONT_FILE_TYPE_UNKNOWN;
        }

        if (faceType) {
            *faceType = ok ? fct : DWRITE_FONT_FACE_TYPE_UNKNOWN;
        }

        if (numFaces) {
            *numFaces = ok ? nf : 0;
        }

        return S_OK;
    }
};

static void extract_fontfile_metadata(const DwFontFile *ff, UINT32 faceIdx, WCHAR *out_fam,
                                      size_t fam_cap, DWRITE_FONT_WEIGHT *out_w,
                                      DWRITE_FONT_STYLE *out_st)
{
    if (out_fam && fam_cap > 0) {
        out_fam[0] = 0;
    }

    if (out_w) {
        *out_w = DWRITE_FONT_WEIGHT_REGULAR;
    }

    if (out_st) {
        *out_st = DWRITE_FONT_STYLE_NORMAL;
    }

    if (!ff || !ff->data_ || ff->size_ <= 12) {
        return;
    }

    int off = -1;
    bool hdr_ok = true;

    if (ff->data_[0] == 't' && ff->data_[1] == 't' && ff->data_[2] == 'c' && ff->data_[3] == 'f') {
        uint32_t tc = be32(ff->data_ + 8);
        if (faceIdx >= tc || tc > 4096 || 12 + (size_t)tc * 4 > ff->size_) {
            hdr_ok = false;
        }
    }

    if (hdr_ok) {
        off = stbtt_GetFontOffsetForIndex(ff->data_, (int)faceIdx);
    }

    if (off >= 0 && (size_t)off + 12 <= ff->size_) {
        extract_sfnt_metadata(ff->data_, ff->size_, (size_t)off, out_fam, fam_cap, out_w, out_st);
    }
}

/* ----------------------------------------------------- FontFace3 */
struct DwFontFaceReference;

struct DwFontFace final : IDWriteFontFace3 {
    volatile LONG ref_ = 1;
    LoadedFont own_lf_;
    LoadedFont *lf_ = nullptr;
    DwFontFile *file_ = nullptr;
    DWRITE_FONT_SIMULATIONS sims_ = DWRITE_FONT_SIMULATIONS_NONE;
    DWRITE_FONT_FACE_TYPE face_type_ = DWRITE_FONT_FACE_TYPE_TRUETYPE;
    UINT32 face_idx_ = 0;
    UINT32 family_idx_ = 0;

    DwFontFace(LoadedFont *lf, UINT32 fam_idx, DWRITE_FONT_SIMULATIONS sims)
        : lf_(lf), sims_(sims), family_idx_(fam_idx)
    {
        memset(&own_lf_, 0, sizeof own_lf_);

        if (lf_ && is_cff_sfnt(lf_->data, lf_->size, lf_->font_offset)) {
            face_type_ = DWRITE_FONT_FACE_TYPE_CFF;
        }

        file_ = new DwFontFile(lf);
    }
    DwFontFace(DwFontFile *ff, UINT32 faceIdx, DWRITE_FONT_SIMULATIONS sims)
        : sims_(sims), face_idx_(faceIdx), family_idx_(0xFFFFFFFFu)
    {
        memset(&own_lf_, 0, sizeof own_lf_);

        file_ = ff;
        if (file_) {
            file_->AddRef();
        }

        int off = -1;

        if (ff && ff->data_ && ff->size_ > 12) {
            bool hdr_ok = true;

            if (ff->data_[0] == 't' && ff->data_[1] == 't' && ff->data_[2] == 'c' &&
                ff->data_[3] == 'f') {
                uint32_t tc = be32(ff->data_ + 8);
                if (faceIdx >= tc || tc > 4096 || 12 + (size_t)tc * 4 > ff->size_) {
                    hdr_ok = false;
                }
            }

            if (hdr_ok) {
                off = stbtt_GetFontOffsetForIndex(ff->data_, (int)faceIdx);
            }
        }

        if (off >= 0 && (size_t)off + 12 <= ff->size_ &&
            stbtt_InitFont(&own_lf_.stb, ff->data_, off)) {
            if (is_cff_sfnt(ff->data_, ff->size_, (size_t)off)) {
                face_type_ = DWRITE_FONT_FACE_TYPE_CFF;
                own_lf_.is_cff = true;
            }

            own_lf_.data = (uint8_t *)ff->data_;
            own_lf_.size = ff->size_;
            own_lf_.font_offset = (size_t)off;
            extract_sfnt_metadata(own_lf_.data, own_lf_.size, own_lf_.font_offset,
                                  own_lf_.family_name, 128, &own_lf_.weight, &own_lf_.style);

            if (!own_lf_.family_name[0]) {
                dw_wcscpy(own_lf_.family_name, L"WebFont");
            }

            init_font_metrics(&own_lf_);
            own_lf_.loaded = true;
            lf_ = &own_lf_;
        } else {
            lf_ = get_loaded_font(0);
            if (lf_ && is_cff_sfnt(lf_->data, lf_->size, lf_->font_offset)) {
                face_type_ = DWRITE_FONT_FACE_TYPE_CFF;
            }
        }
    }
    ~DwFontFace()
    {
        if (own_lf_.ranges) {
            dw_free(own_lf_.ranges);
            own_lf_.ranges = nullptr;
            own_lf_.num_ranges = 0;
        }

        if (file_) {
            file_->Release();
        }
    }
    const WCHAR *resolved_family_name() const
    {
        if (lf_ != &own_lf_ && family_idx_ < g_nfamilies) {
            return g_families[family_idx_].name;
        }

        if (lf_ && lf_->family_name[0]) {
            return lf_->family_name;
        }

        return L"Liberation Sans";
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override
    {
        if (!ppv) {
            return E_POINTER;
        }

        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, __uuidof(IDWriteFontFace)) ||
            IsEqualIID(riid, __uuidof(IDWriteFontFace1)) ||
            IsEqualIID(riid, __uuidof(IDWriteFontFace2)) ||
            IsEqualIID(riid, __uuidof(IDWriteFontFace3))) {
            *ppv = static_cast<IDWriteFontFace3 *>(this);
            AddRef();
            return S_OK;
        }

        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG r = (ULONG)InterlockedDecrement(&ref_);
        if (!r) {
            delete this;
        }

        return r;
    }
    DWRITE_FONT_FACE_TYPE STDMETHODCALLTYPE GetType() override { return face_type_; }
    HRESULT STDMETHODCALLTYPE GetFiles(UINT32 *numFiles, IDWriteFontFile **files) override
    {
        if (!numFiles) {
            return E_POINTER;
        }

        if (!files) {
            *numFiles = 1;
            return S_OK;
        }

        if (*numFiles < 1) {
            return E_INVALIDARG;
        }

        *numFiles = 1;
        file_->AddRef();
        files[0] = file_;
        return S_OK;
    }
    UINT32 STDMETHODCALLTYPE GetIndex() override { return face_idx_; }
    DWRITE_FONT_SIMULATIONS STDMETHODCALLTYPE GetSimulations() override { return sims_; }
    BOOL STDMETHODCALLTYPE IsSymbolFont() override { return FALSE; }
    void STDMETHODCALLTYPE GetMetrics(DWRITE_FONT_METRICS *m) override
    {
        if (m) {
            *m = lf_->metrics;
        }
    }
    UINT16 STDMETHODCALLTYPE GetGlyphCount() override { return lf_->num_glyphs; }
    HRESULT STDMETHODCALLTYPE GetDesignGlyphMetrics(const UINT16 *gids, UINT32 cnt,
                                                    DWRITE_GLYPH_METRICS *out, BOOL) override
    {
        if (!gids || !out) {
            return E_POINTER;
        }

        if (!lf_ || !lf_->loaded || !lf_->data) {
            memset(out, 0, (size_t)cnt * sizeof(DWRITE_GLYPH_METRICS));
            return S_OK;
        }

        for (UINT32 i = 0; i < cnt; i++) {
            if (gids[i] >= lf_->num_glyphs) {
                memset(&out[i], 0, sizeof(out[i]));
                continue;
            }

            int adv = 0, lsb = 0, x0 = 0, y0 = 0, x1 = 0, y1 = 0;
            stbtt_GetGlyphHMetrics(&lf_->stb, gids[i], &adv, &lsb);
            int has_box = stbtt_GetGlyphBox(&lf_->stb, gids[i], &x0, &y0, &x1, &y1);
            out[i].leftSideBearing = lsb;
            out[i].advanceWidth = (UINT32)(adv > 0 ? adv : 0);
            out[i].rightSideBearing = has_box ? (adv - x1) : 0;
            out[i].topSideBearing = has_box ? ((int)lf_->metrics.ascent - y1) : 0;
            out[i].advanceHeight = (UINT32)(lf_->metrics.ascent + lf_->metrics.descent);
            out[i].bottomSideBearing = has_box ? (y0 + (int)lf_->metrics.descent) : 0;
            out[i].verticalOriginY = (INT32)lf_->metrics.ascent;
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetGlyphIndices(const UINT32 *cps, UINT32 cnt, UINT16 *gids) override
    {
        if (!cps || !gids) {
            return E_POINTER;
        }

        if (!lf_ || !lf_->loaded || !lf_->data) {
            memset(gids, 0, (size_t)cnt * sizeof(UINT16));
            return S_OK;
        }

        for (UINT32 i = 0; i < cnt; i++) {
            gids[i] =
                (cps[i] <= 0x10FFFFu) ? (UINT16)stbtt_FindGlyphIndex(&lf_->stb, (int)cps[i]) : 0;
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE TryGetFontTable(UINT32 tag, const void **tblData, UINT32 *tblSz,
                                              void **ctx, BOOL *exists) override
    {
        const uint8_t *ptr = nullptr;
        uint32_t sz = 0;
        bool ok = (lf_ && lf_->loaded && lf_->data)
                      ? find_sfnt_table(lf_->data, lf_->size, lf_->font_offset, tag, &ptr, &sz)
                      : false;

        if (tblData) {
            *tblData = ok ? ptr : nullptr;
        }

        if (tblSz) {
            *tblSz = ok ? sz : 0;
        }

        if (ctx) {
            *ctx = nullptr;
        }

        if (exists) {
            *exists = ok ? TRUE : FALSE;
        }

        return S_OK;
    }
    void STDMETHODCALLTYPE ReleaseFontTable(void *) override {}
    HRESULT STDMETHODCALLTYPE GetGlyphRunOutline(FLOAT, const UINT16 *, const FLOAT *,
                                                 const DWRITE_GLYPH_OFFSET *, UINT32, BOOL, BOOL,
                                                 IDWriteGeometrySink *) override
    {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetRecommendedRenderingMode(FLOAT, FLOAT, DWRITE_MEASURING_MODE,
                                                          IDWriteRenderingParams *,
                                                          DWRITE_RENDERING_MODE *mode) override
    {
        if (mode) {
            *mode = DWRITE_RENDERING_MODE_NATURAL;
        }

        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetGdiCompatibleMetrics(FLOAT, FLOAT, const DWRITE_MATRIX *,
                                                      DWRITE_FONT_METRICS *m) override
    {
        if (m) {
            *m = lf_->metrics;
        }

        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetGdiCompatibleGlyphMetrics(FLOAT, FLOAT, const DWRITE_MATRIX *,
                                                           BOOL, const UINT16 *gids, UINT32 cnt,
                                                           DWRITE_GLYPH_METRICS *out,
                                                           BOOL isSideways) override
    {
        return GetDesignGlyphMetrics(gids, cnt, out, isSideways);
    }
    /* IDWriteFontFace1 */
    void STDMETHODCALLTYPE GetMetrics(DWRITE_FONT_METRICS1 *m) override
    {
        if (!m) {
            return;
        }

        memset(m, 0, sizeof *m);
        *(DWRITE_FONT_METRICS *)m = lf_->metrics;
    }
    HRESULT STDMETHODCALLTYPE GetGdiCompatibleMetrics(FLOAT, FLOAT, const DWRITE_MATRIX *,
                                                      DWRITE_FONT_METRICS1 *m) override
    {
        GetMetrics(m);
        return S_OK;
    }
    void STDMETHODCALLTYPE GetCaretMetrics(DWRITE_CARET_METRICS *c) override
    {
        if (c) {
            c->slopeRise = 1;
            c->slopeRun = 0;
            c->offset = 0;
        }
    }
    HRESULT STDMETHODCALLTYPE GetUnicodeRanges(UINT32 maxRanges, DWRITE_UNICODE_RANGE *ranges,
                                               UINT32 *actual) override
    {
        if (lf_) {
            ensure_unicode_ranges(lf_);
        }

        UINT32 n = (lf_ && lf_->ranges && lf_->num_ranges > 0) ? lf_->num_ranges : 1;

        if (actual) {
            *actual = n;
        }

        if (maxRanges < n || !ranges) {
            return E_NOT_SUFFICIENT_BUFFER;
        }

        if (lf_ && lf_->ranges && lf_->num_ranges > 0) {
            memcpy(ranges, lf_->ranges, (size_t)n * sizeof(DWRITE_UNICODE_RANGE));
        } else {
            ranges[0].first = 0x0020;
            ranges[0].last = 0x007E;
        }

        return S_OK;
    }
    BOOL STDMETHODCALLTYPE IsMonospacedFont() override
    {
        if (lf_ && lf_->loaded && lf_->data) {
            const uint8_t *post = nullptr;

            uint32_t post_sz = 0;
            if (find_sfnt_table(lf_->data, lf_->size, lf_->font_offset,
                                DWRITE_MAKE_OPENTYPE_TAG('p', 'o', 's', 't'), &post, &post_sz) &&
                post_sz >= 16 && be32(post + 12) != 0) {
                return TRUE;
            }
        }

        const WCHAR *nm = resolved_family_name();
        return (dw_wcsistr(nm, L"Mono") || dw_wcsistr(nm, L"Courier") ||
                dw_wcsistr(nm, L"Consolas"))
                   ? TRUE
                   : FALSE;
    }
    HRESULT STDMETHODCALLTYPE GetDesignGlyphAdvances(UINT32 cnt, const UINT16 *gids, INT32 *advs,
                                                     BOOL) override
    {
        if (!gids || !advs) {
            return E_POINTER;
        }

        if (!lf_ || !lf_->loaded || !lf_->data) {
            memset(advs, 0, (size_t)cnt * sizeof(INT32));
            return S_OK;
        }

        for (UINT32 i = 0; i < cnt; i++) {
            if (gids[i] >= lf_->num_glyphs) {
                advs[i] = 0;
                continue;
            }

            int a = 0, l = 0;
            stbtt_GetGlyphHMetrics(&lf_->stb, gids[i], &a, &l);
            advs[i] = a;
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetGdiCompatibleGlyphAdvances(FLOAT, FLOAT, const DWRITE_MATRIX *,
                                                            BOOL, BOOL isSideways, UINT32 cnt,
                                                            const UINT16 *gids,
                                                            INT32 *advs) override
    {
        return GetDesignGlyphAdvances(cnt, gids, advs, isSideways);
    }
    HRESULT STDMETHODCALLTYPE GetKerningPairAdjustments(UINT32 cnt, const UINT16 *,
                                                        INT32 *out) override
    {
        if (out) {
            memset(out, 0, cnt * sizeof(INT32));
        }

        return S_OK;
    }
    BOOL STDMETHODCALLTYPE HasKerningPairs() override { return FALSE; }
    HRESULT STDMETHODCALLTYPE GetRecommendedRenderingMode(FLOAT, FLOAT, FLOAT,
                                                          const DWRITE_MATRIX *, BOOL,
                                                          DWRITE_OUTLINE_THRESHOLD,
                                                          DWRITE_MEASURING_MODE,
                                                          DWRITE_RENDERING_MODE *m) override
    {
        if (m) {
            *m = DWRITE_RENDERING_MODE_NATURAL;
        }

        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetVerticalGlyphVariants(UINT32 cnt, const UINT16 *in,
                                                       UINT16 *out) override
    {
        if (in && out) {
            memcpy(out, in, cnt * sizeof(UINT16));
        }

        return S_OK;
    }
    BOOL STDMETHODCALLTYPE HasVerticalGlyphVariants() override { return FALSE; }
    /* IDWriteFontFace2 */
    BOOL STDMETHODCALLTYPE IsColorFont() override { return FALSE; }
    UINT32 STDMETHODCALLTYPE GetColorPaletteCount() override { return 0; }
    UINT32 STDMETHODCALLTYPE GetPaletteEntryCount() override { return 0; }
    HRESULT STDMETHODCALLTYPE GetPaletteEntries(UINT32, UINT32, UINT32, DWRITE_COLOR_F *) override
    {
        return DWRITE_E_NOCOLOR;
    }
    HRESULT STDMETHODCALLTYPE GetRecommendedRenderingMode(
        FLOAT, FLOAT, FLOAT, const DWRITE_MATRIX *, BOOL, DWRITE_OUTLINE_THRESHOLD,
        DWRITE_MEASURING_MODE, IDWriteRenderingParams *, DWRITE_RENDERING_MODE *rm,
        DWRITE_GRID_FIT_MODE *gm) override
    {
        if (rm) {
            *rm = DWRITE_RENDERING_MODE_NATURAL;
        }

        if (gm) {
            *gm = DWRITE_GRID_FIT_MODE_ENABLED;
        }

        return S_OK;
    }
    /* IDWriteFontFace3 */
    HRESULT STDMETHODCALLTYPE GetFontFaceReference(IDWriteFontFaceReference **ref) override;
    void STDMETHODCALLTYPE GetPanose(DWRITE_PANOSE *p) override
    {
        if (p) {
            memset(p, 0, sizeof *p);
        }
    }
    DWRITE_FONT_WEIGHT STDMETHODCALLTYPE GetWeight() override { return lf_->weight; }
    DWRITE_FONT_STRETCH STDMETHODCALLTYPE GetStretch() override
    {
        return DWRITE_FONT_STRETCH_NORMAL;
    }
    DWRITE_FONT_STYLE STDMETHODCALLTYPE GetStyle() override { return lf_->style; }
    HRESULT STDMETHODCALLTYPE GetFamilyNames(IDWriteLocalizedStrings **names) override
    {
        if (!names) {
            return E_POINTER;
        }

        *names = new DwLocalizedStrings(resolved_family_name());
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetFaceNames(IDWriteLocalizedStrings **names) override
    {
        if (!names) {
            return E_POINTER;
        }

        const WCHAR *n =
            (lf_->weight >= DWRITE_FONT_WEIGHT_BOLD && lf_->style != DWRITE_FONT_STYLE_NORMAL)
                ? L"Bold Italic"
            : (lf_->weight >= DWRITE_FONT_WEIGHT_BOLD) ? L"Bold"
            : (lf_->style != DWRITE_FONT_STYLE_NORMAL) ? L"Italic"
                                                       : L"Regular";
        *names = new DwLocalizedStrings(n);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetInformationalStrings(DWRITE_INFORMATIONAL_STRING_ID id,
                                                      IDWriteLocalizedStrings **str,
                                                      BOOL *exists) override
    {
        BOOL ok = (id == DWRITE_INFORMATIONAL_STRING_FULL_NAME ||
                   id == DWRITE_INFORMATIONAL_STRING_WIN32_FAMILY_NAMES)
                      ? TRUE
                      : FALSE;

        if (exists) {
            *exists = ok;
        }

        if (str) {
            *str = ok ? new DwLocalizedStrings(resolved_family_name()) : nullptr;
        }

        return S_OK;
    }
    BOOL STDMETHODCALLTYPE HasCharacter(UINT32 cp) override
    {
        if (!lf_ || !lf_->loaded || !lf_->data || cp > 0x10FFFFu) {
            return FALSE;
        }

        return stbtt_FindGlyphIndex(&lf_->stb, (int)cp) != 0;
    }
    HRESULT STDMETHODCALLTYPE GetRecommendedRenderingMode(
        FLOAT, FLOAT, FLOAT, const DWRITE_MATRIX *, BOOL, DWRITE_OUTLINE_THRESHOLD,
        DWRITE_MEASURING_MODE, IDWriteRenderingParams *, DWRITE_RENDERING_MODE1 *rm,
        DWRITE_GRID_FIT_MODE *gm) override
    {
        if (rm) {
            *rm = DWRITE_RENDERING_MODE1_NATURAL;
        }

        if (gm) {
            *gm = DWRITE_GRID_FIT_MODE_ENABLED;
        }

        return S_OK;
    }
    BOOL STDMETHODCALLTYPE IsCharacterLocal(UINT32) override { return TRUE; }
    BOOL STDMETHODCALLTYPE IsGlyphLocal(UINT16) override { return TRUE; }
    HRESULT STDMETHODCALLTYPE AreCharactersLocal(const WCHAR *, UINT32, BOOL,
                                                 BOOL *isLocal) override
    {
        if (isLocal) {
            *isLocal = TRUE;
        }

        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE AreGlyphsLocal(const UINT16 *, UINT32, BOOL, BOOL *isLocal) override
    {
        if (isLocal) {
            *isLocal = TRUE;
        }

        return S_OK;
    }
};

struct DwFontFaceReference final : IDWriteFontFaceReference {
    volatile LONG ref_ = 1;
    DwFontFile *file_ = nullptr;
    UINT32 face_idx_ = 0;
    DWRITE_FONT_SIMULATIONS sims_ = DWRITE_FONT_SIMULATIONS_NONE;

    DwFontFaceReference(DwFontFile *ff, UINT32 idx, DWRITE_FONT_SIMULATIONS sims)
        : file_(ff), face_idx_(idx), sims_(sims)
    {
        if (file_) {
            file_->AddRef();
        }
    }
    ~DwFontFaceReference()
    {
        if (file_) {
            file_->Release();
        }
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override
    {
        if (!ppv) {
            return E_POINTER;
        }

        if (IsEqualIID(riid, IID_IUnknown) ||
            IsEqualIID(riid, __uuidof(IDWriteFontFaceReference))) {
            *ppv = static_cast<IDWriteFontFaceReference *>(this);
            AddRef();
            return S_OK;
        }

        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG r = (ULONG)InterlockedDecrement(&ref_);
        if (!r) {
            delete this;
        }

        return r;
    }
    HRESULT STDMETHODCALLTYPE CreateFontFace(IDWriteFontFace3 **ff) override
    {
        if (!ff) {
            return E_POINTER;
        }

        *ff = new DwFontFace(file_, face_idx_, sims_);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateFontFaceWithSimulations(DWRITE_FONT_SIMULATIONS sims,
                                                            IDWriteFontFace3 **ff) override
    {
        if (!ff) {
            return E_POINTER;
        }

        *ff = new DwFontFace(file_, face_idx_, sims);
        return S_OK;
    }
    BOOL STDMETHODCALLTYPE Equals(IDWriteFontFaceReference *other) override
    {
        if (!other) {
            return FALSE;
        }

        if (other == static_cast<IDWriteFontFaceReference *>(this)) {
            return TRUE;
        }

        DwFontFaceReference *o = static_cast<DwFontFaceReference *>(other);
        return o->file_ == file_ && o->face_idx_ == face_idx_ && o->sims_ == sims_;
    }
    UINT32 STDMETHODCALLTYPE GetFontFaceIndex() override { return face_idx_; }
    DWRITE_FONT_SIMULATIONS STDMETHODCALLTYPE GetSimulations() override { return sims_; }
    HRESULT STDMETHODCALLTYPE GetFontFile(IDWriteFontFile **ff) override
    {
        if (!ff) {
            return E_POINTER;
        }

        if (!file_) {
            *ff = nullptr;
            return E_FAIL;
        }

        file_->AddRef();
        *ff = file_;
        return S_OK;
    }
    UINT64 STDMETHODCALLTYPE GetLocalFileSize() override
    {
        return file_ ? (UINT64)file_->size_ : 0;
    }
    UINT64 STDMETHODCALLTYPE GetFileSize() override { return file_ ? (UINT64)file_->size_ : 0; }
    HRESULT STDMETHODCALLTYPE GetFileTime(FILETIME *ft) override
    {
        if (!ft) {
            return E_POINTER;
        }

        ft->dwLowDateTime = 0;
        ft->dwHighDateTime = 0;
        return S_OK;
    }
    DWRITE_LOCALITY STDMETHODCALLTYPE GetLocality() override { return DWRITE_LOCALITY_LOCAL; }
    HRESULT STDMETHODCALLTYPE EnqueueFontDownloadRequest() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE EnqueueCharacterDownloadRequest(WCHAR const *, UINT32) override
    {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE EnqueueGlyphDownloadRequest(UINT16 const *, UINT32) override
    {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE EnqueueFileFragmentDownloadRequest(UINT64, UINT64) override
    {
        return S_OK;
    }
};

HRESULT STDMETHODCALLTYPE DwFontFace::GetFontFaceReference(IDWriteFontFaceReference **ref)
{
    if (!ref) {
        return E_POINTER;
    }

    *ref = new DwFontFaceReference(file_, face_idx_, sims_);
    return S_OK;
}

/* Custom font collection for downloaded webfonts via CreateCustomFontCollection. */
struct DwCustomFontCollection;
struct DwCustomFontFamily;

struct DwCustomFont final : IDWriteFont {
    volatile LONG ref_ = 1;
    DwFontFile *file_ = nullptr;
    DwFontFace *face_ = nullptr;
    DwCustomFontFamily *fam_ = nullptr;

    DwCustomFont(DwFontFile *ff, DwCustomFontFamily *fam);
    ~DwCustomFont();
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override
    {
        if (!ppv) {
            return E_POINTER;
        }

        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, __uuidof(IDWriteFont))) {
            *ppv = static_cast<IDWriteFont *>(this);
            AddRef();
            return S_OK;
        }

        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG r = (ULONG)InterlockedDecrement(&ref_);
        if (!r) {
            delete this;
        }

        return r;
    }
    HRESULT STDMETHODCALLTYPE GetFontFamily(IDWriteFontFamily **fam) override;
    DWRITE_FONT_WEIGHT STDMETHODCALLTYPE GetWeight() override
    {
        return (face_ && face_->lf_) ? face_->lf_->weight : DWRITE_FONT_WEIGHT_REGULAR;
    }
    DWRITE_FONT_STRETCH STDMETHODCALLTYPE GetStretch() override
    {
        return DWRITE_FONT_STRETCH_NORMAL;
    }
    DWRITE_FONT_STYLE STDMETHODCALLTYPE GetStyle() override
    {
        return (face_ && face_->lf_) ? face_->lf_->style : DWRITE_FONT_STYLE_NORMAL;
    }
    BOOL STDMETHODCALLTYPE IsSymbolFont() override { return FALSE; }
    HRESULT STDMETHODCALLTYPE GetFaceNames(IDWriteLocalizedStrings **names) override
    {
        if (!names) {
            return E_POINTER;
        }

        DWRITE_FONT_WEIGHT w = GetWeight();
        DWRITE_FONT_STYLE st = GetStyle();
        const WCHAR *n = (w >= DWRITE_FONT_WEIGHT_BOLD && st != DWRITE_FONT_STYLE_NORMAL)
                             ? L"Bold Italic"
                         : (w >= DWRITE_FONT_WEIGHT_BOLD)   ? L"Bold"
                         : (st != DWRITE_FONT_STYLE_NORMAL) ? L"Italic"
                                                            : L"Regular";
        *names = new DwLocalizedStrings(n);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetInformationalStrings(DWRITE_INFORMATIONAL_STRING_ID id,
                                                      IDWriteLocalizedStrings **s,
                                                      BOOL *exists) override
    {
        BOOL ok = (id == DWRITE_INFORMATIONAL_STRING_FULL_NAME ||
                   id == DWRITE_INFORMATIONAL_STRING_WIN32_FAMILY_NAMES)
                      ? TRUE
                      : FALSE;

        if (exists) {
            *exists = ok;
        }

        if (s) {
            *s = ok ? new DwLocalizedStrings(face_ ? face_->resolved_family_name() : L"WebFont")
                    : nullptr;
        }

        return S_OK;
    }
    DWRITE_FONT_SIMULATIONS STDMETHODCALLTYPE GetSimulations() override
    {
        return DWRITE_FONT_SIMULATIONS_NONE;
    }
    void STDMETHODCALLTYPE GetMetrics(DWRITE_FONT_METRICS *m) override
    {
        if (m && face_) {
            face_->GetMetrics(m);
        }
    }
    HRESULT STDMETHODCALLTYPE HasCharacter(UINT32 cp, BOOL *exists) override
    {
        if (exists) {
            *exists = face_ ? face_->HasCharacter(cp) : FALSE;
        }

        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateFontFace(IDWriteFontFace **ff) override
    {
        if (!ff) {
            return E_POINTER;
        }

        if (face_) {
            face_->AddRef();
            *ff = face_;
            return S_OK;
        }

        *ff = new DwFontFace(file_, 0, DWRITE_FONT_SIMULATIONS_NONE);
        return S_OK;
    }
};

struct DwCustomFontFamily final : IDWriteFontFamily {
    volatile LONG ref_ = 1;
    DwFontFile *files_[16];
    DWRITE_FONT_WEIGHT weights_[16];
    DWRITE_FONT_STYLE styles_[16];
    WCHAR family_name_[128];
    UINT32 count_ = 0;
    DwCustomFontCollection *col_ = nullptr;

    DwCustomFontFamily(DwFontFile *const *files, UINT32 cnt, const WCHAR *fam_name,
                       DwCustomFontCollection *col);
    ~DwCustomFontFamily();
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override
    {
        if (!ppv) {
            return E_POINTER;
        }

        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, __uuidof(IDWriteFontList)) ||
            IsEqualIID(riid, __uuidof(IDWriteFontFamily))) {
            *ppv = static_cast<IDWriteFontFamily *>(this);
            AddRef();
            return S_OK;
        }

        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG r = (ULONG)InterlockedDecrement(&ref_);
        if (!r) {
            delete this;
        }

        return r;
    }
    HRESULT STDMETHODCALLTYPE GetFontCollection(IDWriteFontCollection **col) override;
    UINT32 STDMETHODCALLTYPE GetFontCount() override { return count_; }
    HRESULT STDMETHODCALLTYPE GetFont(UINT32 idx, IDWriteFont **font) override
    {
        if (!font || idx >= count_) {
            return E_INVALIDARG;
        }

        *font = new DwCustomFont(files_[idx], this);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetFamilyNames(IDWriteLocalizedStrings **names) override
    {
        if (!names) {
            return E_POINTER;
        }

        *names = new DwLocalizedStrings(family_name_[0] ? family_name_ : L"WebFont");
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetFirstMatchingFont(DWRITE_FONT_WEIGHT w, DWRITE_FONT_STRETCH,
                                                   DWRITE_FONT_STYLE st,
                                                   IDWriteFont **font) override
    {
        if (!font || !count_) {
            return E_INVALIDARG;
        }

        if ((int)w <= 0) {
            w = DWRITE_FONT_WEIGHT_REGULAR;
        }

        UINT32 best = 0;
        int best_score = 1000000;
        for (UINT32 i = 0; i < count_; i++) {
            int dw = (int)weights_[i] - (int)w;
            if (dw < 0) {
                dw = -dw;
            }

            int ds = (styles_[i] == st) ? 0 : 1000;

            int sc = dw + ds;
            if (sc < best_score) {
                best_score = sc;
                best = i;
            }
        }
        *font = new DwCustomFont(files_[best], this);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetMatchingFonts(DWRITE_FONT_WEIGHT, DWRITE_FONT_STRETCH,
                                               DWRITE_FONT_STYLE, IDWriteFontList **list) override
    {
        if (!list) {
            return E_POINTER;
        }

        AddRef();
        *list = this;
        return S_OK;
    }
};

struct DwCustomFontCollection final : IDWriteFontCollection {
    struct FamilyGroup {
        WCHAR name[128];
        DwFontFile *files[16];
        UINT32 count;
    };

    volatile LONG ref_ = 1;
    FamilyGroup groups_[16];
    UINT32 group_count_ = 0;

    DwCustomFontCollection(DwFontFile *const *files, UINT32 cnt)
    {
        memset(groups_, 0, sizeof groups_);
        UINT32 n = cnt < 16 ? cnt : 16;
        for (UINT32 i = 0; i < n; i++) {
            if (!files[i]) {
                continue;
            }

            WCHAR fam[128];
            extract_fontfile_metadata(files[i], 0, fam, 128, nullptr, nullptr);

            if (!fam[0]) {
                dw_wcscpy(fam, L"WebFont");
            }

            UINT32 gidx = 0xFFFFFFFFu;
            for (UINT32 g = 0; g < group_count_; g++) {
                if (ieq_w(groups_[g].name, fam)) {
                    gidx = g;
                    break;
                }
            }

            if (gidx == 0xFFFFFFFFu) {
                if (group_count_ >= 16) {
                    continue;
                }

                gidx = group_count_++;
                dw_wcsncpy(groups_[gidx].name, fam, 127);
                groups_[gidx].name[127] = 0;
                groups_[gidx].count = 0;
            }

            if (groups_[gidx].count < 16) {
                files[i]->AddRef();
                groups_[gidx].files[groups_[gidx].count++] = files[i];
            }
        }
    }
    ~DwCustomFontCollection()
    {
        for (UINT32 g = 0; g < group_count_; g++) {
            for (UINT32 i = 0; i < groups_[g].count; i++) {
                if (groups_[g].files[i]) {
                    groups_[g].files[i]->Release();
                }
            }
        }
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override
    {
        if (!ppv) {
            return E_POINTER;
        }

        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, __uuidof(IDWriteFontCollection))) {
            *ppv = static_cast<IDWriteFontCollection *>(this);
            AddRef();
            return S_OK;
        }

        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG r = (ULONG)InterlockedDecrement(&ref_);
        if (!r) {
            delete this;
        }

        return r;
    }
    UINT32 STDMETHODCALLTYPE GetFontFamilyCount() override { return group_count_; }
    HRESULT STDMETHODCALLTYPE GetFontFamily(UINT32 idx, IDWriteFontFamily **fam) override
    {
        if (!fam || idx >= group_count_) {
            return E_INVALIDARG;
        }

        *fam =
            new DwCustomFontFamily(groups_[idx].files, groups_[idx].count, groups_[idx].name, this);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE FindFamilyName(const WCHAR *name, UINT32 *idx, BOOL *exists) override
    {
        if (!idx || !exists) {
            return E_POINTER;
        }

        if (name && name[0]) {
            for (UINT32 g = 0; g < group_count_; g++) {
                if (ieq_w(groups_[g].name, name)) {
                    *idx = g;
                    *exists = TRUE;
                    return S_OK;
                }
            }
        }

        if (group_count_ == 1) {
            *idx = 0;
            *exists = TRUE;
            return S_OK;
        }

        *idx = 0xFFFFFFFFu;
        *exists = FALSE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetFontFromFontFace(IDWriteFontFace *ff, IDWriteFont **font) override
    {
        if (!font || !group_count_) {
            return E_INVALIDARG;
        }

        if (ff) {
            DwFontFace *dff = static_cast<DwFontFace *>(ff);
            for (UINT32 g = 0; g < group_count_; g++) {
                for (UINT32 i = 0; i < groups_[g].count; i++) {
                    if (groups_[g].files[i] == dff->file_ ||
                        (dff->lf_ && groups_[g].files[i] &&
                         groups_[g].files[i]->data_ == dff->lf_->data)) {
                        DwCustomFontFamily *fam = new DwCustomFontFamily(
                            groups_[g].files, groups_[g].count, groups_[g].name, this);
                        *font = new DwCustomFont(groups_[g].files[i], fam);
                        fam->Release();
                        return S_OK;
                    }
                }
            }
        }

        DwCustomFontFamily *fam =
            new DwCustomFontFamily(groups_[0].files, groups_[0].count, groups_[0].name, this);
        *font = new DwCustomFont(groups_[0].files[0], fam);
        fam->Release();
        return S_OK;
    }
};

DwCustomFont::DwCustomFont(DwFontFile *ff, DwCustomFontFamily *fam) : file_(ff), fam_(fam)
{
    if (file_) {
        file_->AddRef();
    }

    if (fam_) {
        fam_->AddRef();
    }

    face_ = new DwFontFace(file_, 0, DWRITE_FONT_SIMULATIONS_NONE);
}
DwCustomFont::~DwCustomFont()
{
    if (face_) {
        face_->Release();
    }

    if (file_) {
        file_->Release();
    }

    if (fam_) {
        fam_->Release();
    }
}
HRESULT STDMETHODCALLTYPE DwCustomFont::GetFontFamily(IDWriteFontFamily **fam)
{
    if (!fam) {
        return E_POINTER;
    }

    if (fam_) {
        fam_->AddRef();
        *fam = fam_;
        return S_OK;
    }

    return E_FAIL;
}
DwCustomFontFamily::DwCustomFontFamily(DwFontFile *const *files, UINT32 cnt, const WCHAR *fam_name,
                                       DwCustomFontCollection *col)
    : col_(col)
{
    count_ = cnt < 16 ? cnt : 16;
    family_name_[0] = 0;

    if (fam_name && fam_name[0]) {
        dw_wcsncpy(family_name_, fam_name, 127);
        family_name_[127] = 0;
    }

    for (UINT32 i = 0; i < count_; i++) {
        files_[i] = files[i];
        weights_[i] = DWRITE_FONT_WEIGHT_REGULAR;
        styles_[i] = DWRITE_FONT_STYLE_NORMAL;

        if (files_[i]) {
            files_[i]->AddRef();
            WCHAR parsed_fam[128];
            extract_fontfile_metadata(files_[i], 0, parsed_fam, 128, &weights_[i], &styles_[i]);

            if (!family_name_[0] && parsed_fam[0]) {
                dw_wcsncpy(family_name_, parsed_fam, 127);
                family_name_[127] = 0;
            }
        }
    }

    if (!family_name_[0]) {
        dw_wcscpy(family_name_, L"WebFont");
    }

    if (col_) {
        col_->AddRef();
    }
}
DwCustomFontFamily::~DwCustomFontFamily()
{
    for (UINT32 i = 0; i < count_; i++) {
        if (files_[i]) {
            files_[i]->Release();
        }
    }

    if (col_) {
        col_->Release();
    }
}
HRESULT STDMETHODCALLTYPE DwCustomFontFamily::GetFontCollection(IDWriteFontCollection **col)
{
    if (!col) {
        return E_POINTER;
    }

    if (col_) {
        col_->AddRef();
        *col = col_;
        return S_OK;
    }

    return E_FAIL;
}

/* ----------------------------------------------------- Font & FontFamily & FontCollection */
struct DwFontCollection;
struct DwFontFamily;

struct DwFont final : IDWriteFont {
    volatile LONG ref_ = 1;
    UINT32 fam_idx_;
    UINT32 font_idx_;

    DwFont(UINT32 fi, UINT32 idx) : fam_idx_(fi), font_idx_(idx) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override
    {
        if (!ppv) {
            return E_POINTER;
        }

        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, __uuidof(IDWriteFont))) {
            *ppv = static_cast<IDWriteFont *>(this);
            AddRef();
            return S_OK;
        }

        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG r = (ULONG)InterlockedDecrement(&ref_);
        if (!r) {
            delete this;
        }

        return r;
    }
    HRESULT STDMETHODCALLTYPE GetFontFamily(IDWriteFontFamily **fam) override;
    DWRITE_FONT_WEIGHT STDMETHODCALLTYPE GetWeight() override
    {
        ensure_fonts_loaded();
        return (font_idx_ < g_nfonts) ? g_fonts[font_idx_].weight : DWRITE_FONT_WEIGHT_REGULAR;
    }
    DWRITE_FONT_STRETCH STDMETHODCALLTYPE GetStretch() override
    {
        return DWRITE_FONT_STRETCH_NORMAL;
    }
    DWRITE_FONT_STYLE STDMETHODCALLTYPE GetStyle() override
    {
        ensure_fonts_loaded();
        return (font_idx_ < g_nfonts) ? g_fonts[font_idx_].style : DWRITE_FONT_STYLE_NORMAL;
    }
    BOOL STDMETHODCALLTYPE IsSymbolFont() override { return FALSE; }
    HRESULT STDMETHODCALLTYPE GetFaceNames(IDWriteLocalizedStrings **names) override
    {
        if (!names) {
            return E_POINTER;
        }

        DWRITE_FONT_WEIGHT w = GetWeight();
        DWRITE_FONT_STYLE st = GetStyle();
        const WCHAR *n = (w >= DWRITE_FONT_WEIGHT_BOLD && st != DWRITE_FONT_STYLE_NORMAL)
                             ? L"Bold Italic"
                         : (w >= DWRITE_FONT_WEIGHT_BOLD)   ? L"Bold"
                         : (st != DWRITE_FONT_STYLE_NORMAL) ? L"Italic"
                                                            : L"Regular";
        *names = new DwLocalizedStrings(n);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetInformationalStrings(DWRITE_INFORMATIONAL_STRING_ID,
                                                      IDWriteLocalizedStrings **s,
                                                      BOOL *exists) override
    {
        if (exists) {
            *exists = FALSE;
        }

        if (s) {
            *s = nullptr;
        }

        return S_OK;
    }
    DWRITE_FONT_SIMULATIONS STDMETHODCALLTYPE GetSimulations() override
    {
        return DWRITE_FONT_SIMULATIONS_NONE;
    }
    void STDMETHODCALLTYPE GetMetrics(DWRITE_FONT_METRICS *m) override
    {
        if (m) {
            *m = get_loaded_font(font_idx_)->metrics;
        }
    }
    HRESULT STDMETHODCALLTYPE HasCharacter(UINT32 cp, BOOL *exists) override
    {
        const LoadedFont *lf = get_loaded_font(font_idx_);

        if (exists) {
            *exists = (lf && lf->loaded && lf->data && cp <= 0x10FFFFu)
                          ? (stbtt_FindGlyphIndex(&lf->stb, (int)cp) != 0)
                          : FALSE;
        }

        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateFontFace(IDWriteFontFace **ff) override
    {
        if (!ff) {
            return E_POINTER;
        }

        *ff = new DwFontFace(get_loaded_font(font_idx_), fam_idx_, DWRITE_FONT_SIMULATIONS_NONE);
        return S_OK;
    }
};

struct DwFontFamily final : IDWriteFontFamily {
    volatile LONG ref_ = 1;
    UINT32 fam_idx_;

    DwFontFamily(UINT32 fi)
    {
        ensure_fonts_loaded();
        fam_idx_ = (fi < g_nfamilies) ? fi : 0;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override
    {
        if (!ppv) {
            return E_POINTER;
        }

        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, __uuidof(IDWriteFontList)) ||
            IsEqualIID(riid, __uuidof(IDWriteFontFamily))) {
            *ppv = static_cast<IDWriteFontFamily *>(this);
            AddRef();
            return S_OK;
        }

        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG r = (ULONG)InterlockedDecrement(&ref_);
        if (!r) {
            delete this;
        }

        return r;
    }
    HRESULT STDMETHODCALLTYPE GetFontCollection(IDWriteFontCollection **col) override;
    UINT32 STDMETHODCALLTYPE GetFontCount() override { return g_families[fam_idx_].count; }
    HRESULT STDMETHODCALLTYPE GetFont(UINT32 idx, IDWriteFont **font) override
    {
        if (!font || idx >= g_families[fam_idx_].count) {
            return E_INVALIDARG;
        }

        *font = new DwFont(fam_idx_, g_families[fam_idx_].indices[idx]);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetFamilyNames(IDWriteLocalizedStrings **names) override
    {
        if (!names) {
            return E_POINTER;
        }

        *names = new DwLocalizedStrings(g_families[fam_idx_].name);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetFirstMatchingFont(DWRITE_FONT_WEIGHT w, DWRITE_FONT_STRETCH,
                                                   DWRITE_FONT_STYLE st,
                                                   IDWriteFont **font) override
    {
        if (!font) {
            return E_POINTER;
        }

        UINT32 best = pick_best_font_in_family(fam_idx_, w, st);
        *font = new DwFont(fam_idx_, best);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetMatchingFonts(DWRITE_FONT_WEIGHT, DWRITE_FONT_STRETCH,
                                               DWRITE_FONT_STYLE, IDWriteFontList **list) override
    {
        if (!list) {
            return E_POINTER;
        }

        AddRef();
        *list = this;
        return S_OK;
    }
};

struct DwFontCollection final : IDWriteFontCollection {
    volatile LONG ref_ = 1;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override
    {
        if (!ppv) {
            return E_POINTER;
        }

        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, __uuidof(IDWriteFontCollection))) {
            *ppv = static_cast<IDWriteFontCollection *>(this);
            AddRef();
            return S_OK;
        }

        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        return (ULONG)InterlockedDecrement(&ref_);
    } /* singleton */
    UINT32 STDMETHODCALLTYPE GetFontFamilyCount() override
    {
        ensure_fonts_loaded();
        return g_nfamilies;
    }
    HRESULT STDMETHODCALLTYPE GetFontFamily(UINT32 idx, IDWriteFontFamily **fam) override
    {
        ensure_fonts_loaded();

        if (!fam || idx >= g_nfamilies) {
            return E_INVALIDARG;
        }

        *fam = new DwFontFamily(idx);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE FindFamilyName(const WCHAR *name, UINT32 *idx, BOOL *exists) override
    {
        if (!idx || !exists) {
            return E_POINTER;
        }

        ensure_fonts_loaded();

        if (name && name[0]) {
            /* 1. Exact case-insensitive match against registered families & aliases */
            UINT32 exact = find_exact_family_idx(name);
            if (exact != 0xFFFFFFFFu) {
                *idx = exact;
                *exists = TRUE;
                return S_OK;
            }

            /* 2. Substring family hints */
            const WCHAR *hint_target = nullptr;

            if (dw_wcsistr(name, L"Emoji")) {
                hint_target = L"Noto Emoji";
            } else if (dw_wcsistr(name, L"Symbol")) {
                hint_target = L"DejaVu Sans";
            } else if (dw_wcsistr(name, L"Mono") || dw_wcsistr(name, L"Courier") ||
                       dw_wcsistr(name, L"Code")) {
                hint_target = L"Liberation Mono";
            } else if ((!dw_wcsistr(name, L"sans-serif") && !dw_wcsistr(name, L"sans serif") &&
                        dw_wcsistr(name, L"Serif")) ||
                       dw_wcsistr(name, L"Georgia")) {
                hint_target = L"Liberation Serif";
            } else if (dw_wcsistr(name, L"CJK") || dw_wcsistr(name, L"Gothic") ||
                       dw_wcsistr(name, L"YaHei") || dw_wcsistr(name, L"Mincho") ||
                       dw_wcsistr(name, L"SimSun") || dw_wcsistr(name, L"Meiryo") ||
                       dw_wcsistr(name, L"Malgun")) {
                hint_target = L"Unifont";
            }

            if (hint_target) {
                UINT32 hi = find_exact_family_idx(hint_target);
                if (hi != 0xFFFFFFFFu) {
                    *idx = hi;
                    *exists = TRUE;
                    return S_OK;
                }
            }
        }

        /* 3. Genuinely unknown name (e.g. @font-face webfont like "codicon"): report not found */
        *idx = 0xFFFFFFFFu;
        *exists = FALSE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetFontFromFontFace(IDWriteFontFace *ff, IDWriteFont **font) override
    {
        if (!ff || !font) {
            return E_POINTER;
        }

        ensure_fonts_loaded();

        DwFontFace *dff = static_cast<DwFontFace *>(ff);
        if (dff->lf_) {
            for (UINT32 i = 0; i < g_nfonts; i++) {
                if (&g_fonts[i] == dff->lf_) {
                    UINT32 fi = (dff->family_idx_ < g_nfamilies) ? dff->family_idx_ : 0;
                    *font = new DwFont(fi, i);
                    return S_OK;
                }
            }
        }

        *font = new DwFont(0, 0);
        return S_OK;
    }
};

static DwFontCollection g_sys_collection;

HRESULT STDMETHODCALLTYPE DwFont::GetFontFamily(IDWriteFontFamily **fam)
{
    if (!fam) {
        return E_POINTER;
    }

    *fam = new DwFontFamily(fam_idx_);
    return S_OK;
}
HRESULT STDMETHODCALLTYPE DwFontFamily::GetFontCollection(IDWriteFontCollection **col)
{
    if (!col) {
        return E_POINTER;
    }

    g_sys_collection.AddRef();
    *col = &g_sys_collection;
    return S_OK;
}

/* ----------------------------------------------------- RenderingParams, GdiInterop, Fallback,
 * GlyphRunAnalysis */
struct DwRenderingParams final : IDWriteRenderingParams3 {
    volatile LONG ref_ = 1;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override
    {
        if (!ppv) {
            return E_POINTER;
        }

        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, __uuidof(IDWriteRenderingParams)) ||
            IsEqualIID(riid, __uuidof(IDWriteRenderingParams1)) ||
            IsEqualIID(riid, __uuidof(IDWriteRenderingParams2)) ||
            IsEqualIID(riid, __uuidof(IDWriteRenderingParams3))) {
            *ppv = static_cast<IDWriteRenderingParams3 *>(this);
            AddRef();
            return S_OK;
        }

        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override { return (ULONG)InterlockedDecrement(&ref_); }
    FLOAT STDMETHODCALLTYPE GetGamma() override { return 1.8f; }
    FLOAT STDMETHODCALLTYPE GetEnhancedContrast() override { return 0.5f; }
    FLOAT STDMETHODCALLTYPE GetClearTypeLevel() override { return 0.5f; }
    DWRITE_PIXEL_GEOMETRY STDMETHODCALLTYPE GetPixelGeometry() override
    {
        return DWRITE_PIXEL_GEOMETRY_RGB;
    }
    DWRITE_RENDERING_MODE STDMETHODCALLTYPE GetRenderingMode() override
    {
        return DWRITE_RENDERING_MODE_NATURAL;
    }
    FLOAT STDMETHODCALLTYPE GetGrayscaleEnhancedContrast() override { return 1.0f; }
    DWRITE_GRID_FIT_MODE STDMETHODCALLTYPE GetGridFitMode() override
    {
        return DWRITE_GRID_FIT_MODE_ENABLED;
    }
    DWRITE_RENDERING_MODE1 STDMETHODCALLTYPE GetRenderingMode1() override
    {
        return DWRITE_RENDERING_MODE1_NATURAL;
    }
};
static DwRenderingParams g_render_params;

struct DwGdiInterop final : IDWriteGdiInterop {
    volatile LONG ref_ = 1;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override
    {
        if (!ppv) {
            return E_POINTER;
        }

        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, __uuidof(IDWriteGdiInterop))) {
            *ppv = static_cast<IDWriteGdiInterop *>(this);
            AddRef();
            return S_OK;
        }

        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override { return (ULONG)InterlockedDecrement(&ref_); }
    HRESULT STDMETHODCALLTYPE CreateFontFromLOGFONT(const LOGFONTW *lf, IDWriteFont **font) override
    {
        if (!font) {
            return E_POINTER;
        }

        ensure_fonts_loaded();
        UINT32 fam = 0;
        BOOL ex = FALSE;

        if (lf) {
            g_sys_collection.FindFamilyName(lf->lfFaceName, &fam, &ex);
        }

        if (!ex || fam >= g_nfamilies) {
            fam = 0;
        }

        DwFontFamily ff(fam);
        DWRITE_FONT_WEIGHT w = (lf && lf->lfWeight >= DWRITE_FONT_WEIGHT_SEMI_BOLD)
                                   ? DWRITE_FONT_WEIGHT_BOLD
                                   : DWRITE_FONT_WEIGHT_REGULAR;
        DWRITE_FONT_STYLE st =
            (lf && lf->lfItalic) ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL;
        return ff.GetFirstMatchingFont(w, DWRITE_FONT_STRETCH_NORMAL, st, font);
    }
    HRESULT STDMETHODCALLTYPE ConvertFontToLOGFONT(IDWriteFont *font, LOGFONTW *lf,
                                                   BOOL *isSys) override
    {
        if (!lf) {
            return E_POINTER;
        }

        memset(lf, 0, sizeof *lf);
        lf->lfWeight = font ? (LONG)font->GetWeight() : FW_NORMAL;
        lf->lfItalic = (font && font->GetStyle() != DWRITE_FONT_STYLE_NORMAL) ? 1 : 0;
        dw_wcscpy(lf->lfFaceName, L"Segoe UI");

        if (font) {
            IDWriteFontFamily *ff = nullptr;
            if (SUCCEEDED(font->GetFontFamily(&ff)) && ff) {
                IDWriteLocalizedStrings *names = nullptr;
                if (SUCCEEDED(ff->GetFamilyNames(&names)) && names) {
                    WCHAR tmp[LF_FACESIZE];

                    if (SUCCEEDED(names->GetString(0, tmp, LF_FACESIZE)) && tmp[0]) {
                        dw_wcsncpy(lf->lfFaceName, tmp, LF_FACESIZE - 1);
                    }

                    names->Release();
                }

                ff->Release();
            }
        }

        if (isSys) {
            *isSys = TRUE;
        }

        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ConvertFontFaceToLOGFONT(IDWriteFontFace *, LOGFONTW *lf) override
    {
        return ConvertFontToLOGFONT(nullptr, lf, nullptr);
    }
    HRESULT STDMETHODCALLTYPE CreateFontFaceFromHdc(HDC, IDWriteFontFace **ff) override
    {
        if (!ff) {
            return E_POINTER;
        }

        *ff = new DwFontFace(get_loaded_font(0), 0, DWRITE_FONT_SIMULATIONS_NONE);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateBitmapRenderTarget(HDC, UINT32, UINT32,
                                                       IDWriteBitmapRenderTarget **rt) override
    {
        if (rt) {
            *rt = nullptr;
        }

        return E_NOTIMPL;
    }
};
static DwGdiInterop g_gdi_interop;

struct Utf16SourceReader {
    IDWriteTextAnalysisSource *src;
    UINT32 start_pos;
    UINT32 max_len;
    const WCHAR *chunk;
    UINT32 chunk_pos;
    UINT32 chunk_len;

    void init(IDWriteTextAnalysisSource *s, UINT32 pos, UINT32 len)
    {
        src = s;
        start_pos = pos;
        max_len = len;
        chunk = nullptr;
        chunk_pos = 0;
        chunk_len = 0;
    }
    bool get_unit(UINT32 rel_off, WCHAR *out)
    {
        if (rel_off >= max_len) {
            return false;
        }

        UINT32 abs_pos = start_pos + rel_off;
        if (!chunk || abs_pos < chunk_pos || abs_pos >= chunk_pos + chunk_len) {
            const WCHAR *txt = nullptr;

            UINT32 len = 0;
            if (FAILED(src->GetTextAtPosition(abs_pos, &txt, &len)) || !txt || len == 0) {
                return false;
            }

            chunk = txt;
            chunk_pos = abs_pos;
            chunk_len = len;
        }

        *out = chunk[abs_pos - chunk_pos];
        return true;
    }
    UINT32 decode_at(UINT32 rel_off, UINT32 *out_cp)
    {
        WCHAR c0 = 0;
        if (!get_unit(rel_off, &c0)) {
            return 0;
        }

        if (c0 >= HIGH_SURROGATE_START && c0 <= HIGH_SURROGATE_END) {
            WCHAR c1 = 0;
            if (get_unit(rel_off + 1, &c1) && c1 >= LOW_SURROGATE_START &&
                c1 <= LOW_SURROGATE_END) {
                *out_cp = 0x10000u + (((UINT32)(c0 - HIGH_SURROGATE_START)) << 10) +
                          (UINT32)(c1 - LOW_SURROGATE_START);
                return 2;
            }
        }

        *out_cp = (UINT32)c0;
        return 1;
    }
};

struct FallbackCandidate {
    IDWriteFont *custom_font;
    UINT32 fam_idx;
    UINT32 font_idx;
};

static bool is_monospace_family_hint(const WCHAR *name)
{
    if (!name || !name[0]) {
        return false;
    }

    return dw_wcsistr(name, L"Mono") || dw_wcsistr(name, L"Consolas") ||
           dw_wcsistr(name, L"Courier") || dw_wcsistr(name, L"Cascadia") ||
           dw_wcsistr(name, L"Code") || dw_wcsistr(name, L"JetBrains") ||
           dw_wcsistr(name, L"Fira") || dw_wcsistr(name, L"Menlo") || dw_wcsistr(name, L"Monaco") ||
           dw_wcsistr(name, L"Fixed");
}

static bool cand_has_cp(const FallbackCandidate &c, UINT32 cp)
{
    if (c.custom_font) {
        BOOL ex = FALSE;
        return SUCCEEDED(c.custom_font->HasCharacter(cp, &ex)) && ex;
    }

    return font_has_cp(c.font_idx, cp);
}

static void add_sys_candidate(FallbackCandidate *cands, UINT32 *ncand, UINT32 cap, bool *used_sys,
                              UINT32 fam_idx, UINT32 font_idx)
{
    if (*ncand >= cap || font_idx >= g_nfonts) {
        return;
    }

    if (used_sys[font_idx]) {
        return;
    }

    if (InterlockedCompareExchange(&g_fonts[font_idx].load_state, 0, 0) == 2 &&
        !g_fonts[font_idx].loaded) {
        return;
    }

    used_sys[font_idx] = true;
    cands[*ncand].custom_font = nullptr;
    cands[*ncand].fam_idx = (fam_idx < g_nfamilies) ? fam_idx : 0;
    cands[*ncand].font_idx = font_idx;
    (*ncand)++;
}

struct DwFontFallback final : IDWriteFontFallback {
    volatile LONG ref_ = 1;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override
    {
        if (!ppv) {
            return E_POINTER;
        }

        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, __uuidof(IDWriteFontFallback))) {
            *ppv = static_cast<IDWriteFontFallback *>(this);
            AddRef();
            return S_OK;
        }

        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override { return (ULONG)InterlockedDecrement(&ref_); }
    HRESULT STDMETHODCALLTYPE MapCharacters(IDWriteTextAnalysisSource *analysisSource,
                                            UINT32 textPosition, UINT32 textLen,
                                            IDWriteFontCollection *baseFontCollection,
                                            const WCHAR *baseFamilyName, DWRITE_FONT_WEIGHT w,
                                            DWRITE_FONT_STYLE st, DWRITE_FONT_STRETCH stretch,
                                            UINT32 *mappedLen, IDWriteFont **mappedFont,
                                            FLOAT *scale) override
    {
        if (mappedLen) {
            *mappedLen = 0;
        }

        if (mappedFont) {
            *mappedFont = nullptr;
        }

        if (scale) {
            *scale = 1.0f;
        }

        if (textLen == 0) {
            return S_OK;
        }

        if (!analysisSource) {
            return E_INVALIDARG;
        }

        ensure_fonts_loaded();

        if ((int)w <= 0) {
            w = DWRITE_FONT_WEIGHT_REGULAR;
        }

        Utf16SourceReader reader;
        reader.init(analysisSource, textPosition, textLen);

        UINT32 first_cp = 0;

        UINT32 first_step = reader.decode_at(0, &first_cp);
        if (first_step == 0) {
            if (mappedLen) {
                *mappedLen = textLen;
            }

            return S_OK;
        }

        FallbackCandidate cands[MAX_SYSTEM_FONTS + 4];
        bool used_sys[MAX_SYSTEM_FONTS];
        memset(used_sys, 0, sizeof used_sys);
        UINT32 ncand = 0;
        const UINT32 cap = MAX_SYSTEM_FONTS + 4;

        /* 1. Try baseFamilyName in baseFontCollection (if custom) and g_sys_collection */
        if (baseFamilyName && baseFamilyName[0]) {
            if (baseFontCollection && baseFontCollection != &g_sys_collection) {
                UINT32 cfi = 0;

                BOOL cex = FALSE;
                if (SUCCEEDED(baseFontCollection->FindFamilyName(baseFamilyName, &cfi, &cex)) &&
                    cex) {
                    IDWriteFontFamily *cff = nullptr;
                    if (SUCCEEDED(baseFontCollection->GetFontFamily(cfi, &cff)) && cff) {
                        IDWriteFont *cf = nullptr;
                        if (SUCCEEDED(cff->GetFirstMatchingFont(w, stretch, st, &cf)) && cf) {
                            cands[ncand].custom_font = cf;
                            cands[ncand].fam_idx = 0;
                            cands[ncand].font_idx = 0;
                            ncand++;
                        }

                        cff->Release();
                    }
                }
            }

            UINT32 sfi = 0;

            BOOL sex = FALSE;
            if (SUCCEEDED(g_sys_collection.FindFamilyName(baseFamilyName, &sfi, &sex)) && sex &&
                sfi < g_nfamilies) {
                UINT32 best_idx = pick_best_font_in_family(sfi, w, st);
                add_sys_candidate(cands, &ncand, cap, used_sys, sfi, best_idx);
            }
        }

        /* 2. If baseFamilyName looks monospace, prioritize DejaVu Sans Mono */
        UINT32 fam_djv_mono = find_exact_family_idx(L"DejaVu Sans Mono");

        if (is_monospace_family_hint(baseFamilyName)) {
            add_sys_candidate(cands, &ncand, cap, used_sys, fam_djv_mono, FONT_IDX_DEJAVU_MONO);
        }

        /* 3. Ordered system Unicode fallback chain */
        UINT32 fam_lib_sans = find_exact_family_idx(L"Liberation Sans");
        UINT32 ls_idx =
            pick_best_font_in_family(fam_lib_sans < g_nfamilies ? fam_lib_sans : 0, w, st);
        add_sys_candidate(cands, &ncand, cap, used_sys, fam_lib_sans, ls_idx);

        UINT32 fam_djv_sans = find_exact_family_idx(L"DejaVu Sans");
        add_sys_candidate(cands, &ncand, cap, used_sys, fam_djv_sans, FONT_IDX_DEJAVU_SANS);
        add_sys_candidate(cands, &ncand, cap, used_sys, fam_djv_mono, FONT_IDX_DEJAVU_MONO);

        UINT32 fam_sym2 = find_exact_family_idx(L"Noto Sans Symbols 2");
        add_sys_candidate(cands, &ncand, cap, used_sys, fam_sym2, FONT_IDX_NOTO_SYMBOLS2);

        UINT32 fam_emoji = find_exact_family_idx(L"Noto Emoji");
        add_sys_candidate(cands, &ncand, cap, used_sys, fam_emoji, FONT_IDX_NOTO_EMOJI);

        for (UINT32 i = BUILTIN_FONT_COUNT; i < g_nfonts; i++) {
            UINT32 dfi = find_exact_family_idx(g_fonts[i].family_name);
            add_sys_candidate(cands, &ncand, cap, used_sys, dfi, i);
        }

        UINT32 fam_uni = find_exact_family_idx(L"Unifont");
        add_sys_candidate(cands, &ncand, cap, used_sys, fam_uni, FONT_IDX_UNIFONT);

        /* Find first candidate covering first_cp */
        int matched = -1;
        for (UINT32 c = 0; c < ncand; c++) {
            if (cand_has_cp(cands[c], first_cp)) {
                matched = (int)c;
                break;
            }
        }

        /* Keep control whitespace / joiners / variation selectors on first loadable candidate if
         * unmapped */
        if (matched < 0 && ncand > 0 &&
            (first_cp == '\t' || first_cp == '\r' || first_cp == '\n' || first_cp == 0x200Du ||
             first_cp == 0xFE0Eu || first_cp == 0xFE0Fu)) {
            for (UINT32 c = 0; c < ncand; c++) {
                if (cands[c].custom_font || ensure_font_ready(cands[c].font_idx)) {
                    matched = (int)c;
                    break;
                }
            }
        }

        UINT32 mapped = first_step;

        if (matched >= 0) {
            while (mapped < textLen) {
                UINT32 cp = 0;

                UINT32 step = reader.decode_at(mapped, &cp);
                if (step == 0) {
                    break;
                }

                /* Transparent joiners / variation selectors / control whitespace stay in current
                 * run */
                if (cp == 0x200Du || cp == 0xFE0Eu || cp == 0xFE0Fu || cp == '\t' || cp == '\r' ||
                    cp == '\n') {
                    mapped += step;
                    continue;
                }

                if (cp == ' ') {
                    if (cand_has_cp(cands[matched], cp)) {
                        mapped += step;
                        continue;
                    }

                    break;
                }

                bool higher_has = false;
                for (UINT32 h = 0; h < (UINT32)matched; h++) {
                    if (cand_has_cp(cands[h], cp)) {
                        higher_has = true;
                        break;
                    }
                }

                if (higher_has) {
                    break;
                }

                if (!cand_has_cp(cands[matched], cp)) {
                    break;
                }

                mapped += step;
            }

            if (mappedLen) {
                *mappedLen = mapped;
            }

            if (mappedFont) {
                if (cands[matched].custom_font) {
                    cands[matched].custom_font->AddRef();
                    *mappedFont = cands[matched].custom_font;
                } else {
                    *mappedFont = new DwFont(cands[matched].fam_idx, cands[matched].font_idx);
                }
            }
        } else {
            while (mapped < textLen) {
                UINT32 cp = 0;

                UINT32 step = reader.decode_at(mapped, &cp);
                if (step == 0) {
                    break;
                }

                if (cp == '\t' || cp == '\r' || cp == '\n' || cp == 0x200Du || cp == 0xFE0Eu ||
                    cp == 0xFE0Fu) {
                    break;
                }

                bool any_has = false;
                for (UINT32 c = 0; c < ncand; c++) {
                    if (cand_has_cp(cands[c], cp)) {
                        any_has = true;
                        break;
                    }
                }

                if (any_has) {
                    break;
                }

                mapped += step;
            }

            if (mappedLen) {
                *mappedLen = mapped;
            }

            if (mappedFont) {
                *mappedFont = nullptr;
            }
        }

        for (UINT32 c = 0; c < ncand; c++) {
            if (cands[c].custom_font) {
                cands[c].custom_font->Release();
            }
        }
        return S_OK;
    }
};
static DwFontFallback g_font_fallback;

struct DwGlyphRunAnalysis final : IDWriteGlyphRunAnalysis {
    volatile LONG ref_ = 1;
    DwFontFace *face_ = nullptr;
    const LoadedFont *lf_ = nullptr;
    UINT16 gid_ = 0;
    bool valid_gid_ = false;
    float scale_ = 1.0f;
    float shift_x_ = 0.0f, shift_y_ = 0.0f;
    RECT bounds_ = {0, 0, 0, 0};

    DwGlyphRunAnalysis(const DWRITE_GLYPH_RUN *run, FLOAT ppdip, const DWRITE_MATRIX *m, FLOAT ox,
                       FLOAT oy)
    {
        lf_ = get_loaded_font(0);

        if (run && run->fontFace) {
            /* Safe cast since all IDWriteFontFace objects come from this DLL. */
            DwFontFace *dff = static_cast<DwFontFace *>(run->fontFace);
            face_ = dff;
            face_->AddRef();

            if (dff->lf_) {
                lf_ = dff->lf_;
            }
        }

        float em = run ? run->fontEmSize : 12.0f;
        float sx = m ? dw_fabsf(m->m11) : 1.0f;
        float sy = m ? dw_fabsf(m->m22) : 1.0f;
        float s = (sx > sy ? sx : sy) * (ppdip > 0.0f ? ppdip : 1.0f);
        shift_x_ = ox + (m ? m->dx : 0.0f);
        shift_y_ = oy + (m ? m->dy : 0.0f);

        if (lf_ && lf_->loaded && lf_->data) {
            scale_ = stbtt_ScaleForMappingEmToPixels(&lf_->stb, em * s);

            if (run && run->glyphCount > 0 && run->glyphIndices) {
                gid_ = run->glyphIndices[0];
                if (gid_ < lf_->num_glyphs) {
                    valid_gid_ = true;
                    int ix0 = 0, iy0 = 0, ix1 = 0, iy1 = 0;
                    stbtt_GetGlyphBitmapBoxSubpixel(&lf_->stb, gid_, scale_, scale_, shift_x_,
                                                    shift_y_, &ix0, &iy0, &ix1, &iy1);
                    bounds_.left = ix0;
                    bounds_.top = iy0;
                    bounds_.right = ix1;
                    bounds_.bottom = iy1;
                }
            }
        }
    }
    ~DwGlyphRunAnalysis()
    {
        if (face_) {
            face_->Release();
        }
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override
    {
        if (!ppv) {
            return E_POINTER;
        }

        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, __uuidof(IDWriteGlyphRunAnalysis))) {
            *ppv = static_cast<IDWriteGlyphRunAnalysis *>(this);
            AddRef();
            return S_OK;
        }

        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG r = (ULONG)InterlockedDecrement(&ref_);
        if (!r) {
            delete this;
        }

        return r;
    }
    HRESULT STDMETHODCALLTYPE GetAlphaTextureBounds(DWRITE_TEXTURE_TYPE, RECT *bounds) override
    {
        if (!bounds) {
            return E_POINTER;
        }

        *bounds = bounds_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateAlphaTexture(DWRITE_TEXTURE_TYPE type, const RECT *bounds,
                                                 BYTE *alphaValues, UINT32 bufSize) override
    {
        if (!bounds || !alphaValues) {
            return E_POINTER;
        }

        int64_t w64 = (int64_t)bounds->right - (int64_t)bounds->left;

        int64_t h64 = (int64_t)bounds->bottom - (int64_t)bounds->top;
        if (w64 <= 0 || h64 <= 0) {
            return S_OK;
        }

        if (w64 > INT_MAX || h64 > INT_MAX) {
            return E_NOT_SUFFICIENT_BUFFER;
        }

        int w = (int)w64;
        int h = (int)h64;
        int bpp = (type == DWRITE_TEXTURE_CLEARTYPE_3x1) ? 3 : 1;

        uint64_t need = (uint64_t)w * (uint64_t)h * (uint64_t)bpp;
        if (need > bufSize) {
            return E_NOT_SUFFICIENT_BUFFER;
        }

        size_t npix = (size_t)w * (size_t)h;
        bool can_raster = (lf_ && lf_->loaded && lf_->data && valid_gid_ && gid_ < lf_->num_glyphs);

        if (bpp == 1) {
            memset(alphaValues, 0, npix);

            if (can_raster) {
                stbtt_MakeGlyphBitmapSubpixel(&lf_->stb, alphaValues, w, h, w, scale_, scale_,
                                              shift_x_, shift_y_, gid_);
            }
        } else {
            if (!can_raster) {
                memset(alphaValues, 0, npix * 3);
                return S_OK;
            }

            uint8_t *tmp = (uint8_t *)dw_calloc(npix, 1);
            if (!tmp) {
                return E_OUTOFMEMORY;
            }

            stbtt_MakeGlyphBitmapSubpixel(&lf_->stb, tmp, w, h, w, scale_, scale_, shift_x_,
                                          shift_y_, gid_);
            for (size_t i = 0; i < npix; i++) {
                alphaValues[i * 3 + 0] = tmp[i];
                alphaValues[i * 3 + 1] = tmp[i];
                alphaValues[i * 3 + 2] = tmp[i];
            }
            dw_free(tmp);
        }

        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetAlphaBlendParams(IDWriteRenderingParams *, FLOAT *gamma, FLOAT *ec,
                                                  FLOAT *ct) override
    {
        if (gamma) {
            *gamma = 1.8f;
        }

        if (ec) {
            *ec = 0.5f;
        }

        if (ct) {
            *ct = 0.5f;
        }

        return S_OK;
    }
};

/* ----------------------------------------------------- IDWriteFactory3 */
struct DwFactory final : IDWriteFactory3 {
    volatile LONG ref_ = 1;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override
    {
        if (!ppv) {
            return E_POINTER;
        }

        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, __uuidof(IDWriteFactory)) ||
            IsEqualIID(riid, __uuidof(IDWriteFactory1)) ||
            IsEqualIID(riid, __uuidof(IDWriteFactory2)) ||
            IsEqualIID(riid, __uuidof(IDWriteFactory3))) {
            *ppv = static_cast<IDWriteFactory3 *>(this);
            AddRef();
            return S_OK;
        }

        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override { return (ULONG)InterlockedDecrement(&ref_); }

    HRESULT STDMETHODCALLTYPE GetSystemFontCollection(IDWriteFontCollection **col, BOOL) override
    {
        if (!col) {
            return E_POINTER;
        }

        ensure_fonts_loaded();
        g_sys_collection.AddRef();
        *col = &g_sys_collection;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateCustomFontCollection(IDWriteFontCollectionLoader *loader,
                                                         const void *key, UINT32 keySz,
                                                         IDWriteFontCollection **col) override
    {
        if (!col) {
            return E_POINTER;
        }

        if (loader) {
            IDWriteFontFileEnumerator *fe = nullptr;
            if (SUCCEEDED(loader->CreateEnumeratorFromKey(this, key, keySz, &fe)) && fe) {
                DwFontFile *files[16];
                UINT32 cnt = 0;
                BOOL has = FALSE;
                while (cnt < 16 && SUCCEEDED(fe->MoveNext(&has)) && has) {
                    IDWriteFontFile *ff = nullptr;
                    if (SUCCEEDED(fe->GetCurrentFontFile(&ff)) && ff) {
                        files[cnt++] = static_cast<DwFontFile *>(ff);
                    }
                }
                fe->Release();

                if (cnt > 0) {
                    *col = new DwCustomFontCollection(files, cnt);
                    for (UINT32 i = 0; i < cnt; i++) {
                        files[i]->Release();
                    }
                    return S_OK;
                }
            }
        }

        return GetSystemFontCollection(col, FALSE);
    }
    HRESULT STDMETHODCALLTYPE RegisterFontCollectionLoader(IDWriteFontCollectionLoader *) override
    {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE UnregisterFontCollectionLoader(IDWriteFontCollectionLoader *) override
    {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateFontFileReference(const WCHAR *path, const FILETIME *,
                                                      IDWriteFontFile **ff) override
    {
        if (!path || !ff) {
            return E_POINTER;
        }

        uint8_t *buf = nullptr;
        size_t sz = 0;

        bool mapped = false;
        if (!load_ttf_file(path, &buf, &sz, &mapped)) {
            return E_FAIL;
        }

        *ff = new DwFontFile(path, buf, sz, mapped);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateCustomFontFileReference(const void *key, UINT32 keySz,
                                                            IDWriteFontFileLoader *loader,
                                                            IDWriteFontFile **ff) override
    {
        if (!ff || !loader) {
            return E_POINTER;
        }

        *ff = new DwFontFile(key, keySz, loader);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateFontFace(DWRITE_FONT_FACE_TYPE, UINT32 numFiles,
                                             IDWriteFontFile *const *files, UINT32 faceIndex,
                                             DWRITE_FONT_SIMULATIONS sims,
                                             IDWriteFontFace **ff) override
    {
        if (!ff || !numFiles || !files || !files[0]) {
            return E_POINTER;
        }

        *ff = new DwFontFace(static_cast<DwFontFile *>(files[0]), faceIndex, sims);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateRenderingParams(IDWriteRenderingParams **rp) override
    {
        if (!rp) {
            return E_POINTER;
        }

        g_render_params.AddRef();
        *rp = &g_render_params;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateMonitorRenderingParams(HMONITOR,
                                                           IDWriteRenderingParams **rp) override
    {
        return CreateRenderingParams(rp);
    }
    HRESULT STDMETHODCALLTYPE CreateCustomRenderingParams(FLOAT, FLOAT, FLOAT,
                                                          DWRITE_PIXEL_GEOMETRY,
                                                          DWRITE_RENDERING_MODE,
                                                          IDWriteRenderingParams **rp) override
    {
        return CreateRenderingParams(rp);
    }
    HRESULT STDMETHODCALLTYPE RegisterFontFileLoader(IDWriteFontFileLoader *) override
    {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE UnregisterFontFileLoader(IDWriteFontFileLoader *) override
    {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateTextFormat(const WCHAR *, IDWriteFontCollection *,
                                               DWRITE_FONT_WEIGHT, DWRITE_FONT_STYLE,
                                               DWRITE_FONT_STRETCH, FLOAT, const WCHAR *,
                                               IDWriteTextFormat **out) override
    {
        if (out) {
            *out = nullptr;
        }

        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE CreateTypography(IDWriteTypography **out) override
    {
        if (out) {
            *out = nullptr;
        }

        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetGdiInterop(IDWriteGdiInterop **gi) override
    {
        if (!gi) {
            return E_POINTER;
        }

        g_gdi_interop.AddRef();
        *gi = &g_gdi_interop;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateTextLayout(const WCHAR *, UINT32, IDWriteTextFormat *, FLOAT,
                                               FLOAT, IDWriteTextLayout **out) override
    {
        if (out) {
            *out = nullptr;
        }

        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE CreateGdiCompatibleTextLayout(const WCHAR *, UINT32,
                                                            IDWriteTextFormat *, FLOAT, FLOAT,
                                                            FLOAT, const DWRITE_MATRIX *, BOOL,
                                                            IDWriteTextLayout **out) override
    {
        if (out) {
            *out = nullptr;
        }

        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE CreateEllipsisTrimmingSign(IDWriteTextFormat *,
                                                         IDWriteInlineObject **out) override
    {
        if (out) {
            *out = nullptr;
        }

        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE CreateTextAnalyzer(IDWriteTextAnalyzer **out) override
    {
        if (out) {
            *out = nullptr;
        }

        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE CreateNumberSubstitution(DWRITE_NUMBER_SUBSTITUTION_METHOD,
                                                       const WCHAR *, BOOL,
                                                       IDWriteNumberSubstitution **out) override
    {
        if (out) {
            *out = nullptr;
        }

        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE CreateGlyphRunAnalysis(const DWRITE_GLYPH_RUN *run, FLOAT ppdip,
                                                     const DWRITE_MATRIX *m, DWRITE_RENDERING_MODE,
                                                     DWRITE_MEASURING_MODE, FLOAT ox, FLOAT oy,
                                                     IDWriteGlyphRunAnalysis **out) override
    {
        if (!out) {
            return E_POINTER;
        }

        *out = new DwGlyphRunAnalysis(run, ppdip, m, ox, oy);
        return S_OK;
    }
    /* IDWriteFactory1 */
    HRESULT STDMETHODCALLTYPE GetEudcFontCollection(IDWriteFontCollection **col, BOOL) override
    {
        return GetSystemFontCollection(col, FALSE);
    }
    HRESULT STDMETHODCALLTYPE CreateCustomRenderingParams(FLOAT, FLOAT, FLOAT, FLOAT,
                                                          DWRITE_PIXEL_GEOMETRY,
                                                          DWRITE_RENDERING_MODE,
                                                          IDWriteRenderingParams1 **rp) override
    {
        if (!rp) {
            return E_POINTER;
        }

        g_render_params.AddRef();
        *rp = &g_render_params;
        return S_OK;
    }
    /* IDWriteFactory2 */
    HRESULT STDMETHODCALLTYPE GetSystemFontFallback(IDWriteFontFallback **fb) override
    {
        if (!fb) {
            return E_POINTER;
        }

        g_font_fallback.AddRef();
        *fb = &g_font_fallback;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateFontFallbackBuilder(IDWriteFontFallbackBuilder **out) override
    {
        if (out) {
            *out = nullptr;
        }

        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE TranslateColorGlyphRun(FLOAT, FLOAT, const DWRITE_GLYPH_RUN *,
                                                     const DWRITE_GLYPH_RUN_DESCRIPTION *,
                                                     DWRITE_MEASURING_MODE, const DWRITE_MATRIX *,
                                                     UINT32,
                                                     IDWriteColorGlyphRunEnumerator **out) override
    {
        if (out) {
            *out = nullptr;
        }

        return DWRITE_E_NOCOLOR;
    }
    HRESULT STDMETHODCALLTYPE CreateCustomRenderingParams(FLOAT, FLOAT, FLOAT, FLOAT,
                                                          DWRITE_PIXEL_GEOMETRY,
                                                          DWRITE_RENDERING_MODE,
                                                          DWRITE_GRID_FIT_MODE,
                                                          IDWriteRenderingParams2 **rp) override
    {
        if (!rp) {
            return E_POINTER;
        }

        g_render_params.AddRef();
        *rp = &g_render_params;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateGlyphRunAnalysis(const DWRITE_GLYPH_RUN *run,
                                                     const DWRITE_MATRIX *m, DWRITE_RENDERING_MODE,
                                                     DWRITE_MEASURING_MODE, DWRITE_GRID_FIT_MODE,
                                                     DWRITE_TEXT_ANTIALIAS_MODE, FLOAT ox, FLOAT oy,
                                                     IDWriteGlyphRunAnalysis **out) override
    {
        if (!out) {
            return E_POINTER;
        }

        *out = new DwGlyphRunAnalysis(run, 1.0f, m, ox, oy);
        return S_OK;
    }
    /* IDWriteFactory3 */
    HRESULT STDMETHODCALLTYPE CreateGlyphRunAnalysis(const DWRITE_GLYPH_RUN *run,
                                                     const DWRITE_MATRIX *m, DWRITE_RENDERING_MODE1,
                                                     DWRITE_MEASURING_MODE, DWRITE_GRID_FIT_MODE,
                                                     DWRITE_TEXT_ANTIALIAS_MODE, FLOAT ox, FLOAT oy,
                                                     IDWriteGlyphRunAnalysis **out) override
    {
        if (!out) {
            return E_POINTER;
        }

        *out = new DwGlyphRunAnalysis(run, 1.0f, m, ox, oy);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateCustomRenderingParams(FLOAT, FLOAT, FLOAT, FLOAT,
                                                          DWRITE_PIXEL_GEOMETRY,
                                                          DWRITE_RENDERING_MODE1,
                                                          DWRITE_GRID_FIT_MODE,
                                                          IDWriteRenderingParams3 **rp) override
    {
        if (!rp) {
            return E_POINTER;
        }

        g_render_params.AddRef();
        *rp = &g_render_params;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateFontFaceReference(IDWriteFontFile *ff, UINT32 faceIdx,
                                                      DWRITE_FONT_SIMULATIONS sims,
                                                      IDWriteFontFaceReference **out) override
    {
        if (!out || !ff) {
            return E_POINTER;
        }

        *out = new DwFontFaceReference(static_cast<DwFontFile *>(ff), faceIdx, sims);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateFontFaceReference(const WCHAR *path, const FILETIME *ft,
                                                      UINT32 faceIdx, DWRITE_FONT_SIMULATIONS sims,
                                                      IDWriteFontFaceReference **out) override
    {
        if (!out || !path) {
            return E_POINTER;
        }

        IDWriteFontFile *ff = nullptr;

        HRESULT hr = CreateFontFileReference(path, ft, &ff);
        if (FAILED(hr) || !ff) {
            *out = nullptr;
            return hr;
        }

        *out = new DwFontFaceReference(static_cast<DwFontFile *>(ff), faceIdx, sims);
        ff->Release();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetSystemFontSet(IDWriteFontSet **out) override
    {
        if (out) {
            *out = nullptr;
        }

        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE CreateFontSetBuilder(IDWriteFontSetBuilder **out) override
    {
        if (out) {
            *out = nullptr;
        }

        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE CreateFontCollectionFromFontSet(IDWriteFontSet *,
                                                              IDWriteFontCollection1 **out) override
    {
        if (out) {
            *out = nullptr;
        }

        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetSystemFontCollection(BOOL, IDWriteFontCollection1 **out,
                                                      BOOL) override
    {
        if (out) {
            *out = nullptr;
        }

        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetFontDownloadQueue(IDWriteFontDownloadQueue **out) override
    {
        if (out) {
            *out = nullptr;
        }

        return E_NOTIMPL;
    }
};

static DwFactory g_factory;

extern "C" HRESULT DECLSPEC_NOTHROW WINAPI DWriteCreateFactory(DWRITE_FACTORY_TYPE, REFIID iid,
                                                               IUnknown **factory)
{
    if (!factory) {
        return E_POINTER;
    }

    return g_factory.QueryInterface(iid, (void **)factory);
}

/* Run any compiler-emitted C++ static initializers (.CRT$XCA..XCZ) on attach. */
typedef void(__cdecl *dw_init_fn)(void);
#pragma section(".CRT$XCA", long, read)
#pragma section(".CRT$XCZ", long, read)
__declspec(allocate(".CRT$XCA")) static dw_init_fn g_xc_a[] = {nullptr};
__declspec(allocate(".CRT$XCZ")) static dw_init_fn g_xc_z[] = {nullptr};
#pragma comment(linker, "/merge:.CRT=.rdata")

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        for (dw_init_fn *p = g_xc_a; p < g_xc_z; p++) {
            if (*p) {
                (*p)();
            }
        }
    }

    return TRUE;
}

/* ucrt_str.c -- Strings, wide strings, ctype/wctype/MBCS,
 * numeric parsing (strtol..strtoull, strtod/strtof/wcstod/wcstof),
 * integer formatting (_itoa.._ui64tow_s), and strerror/_wcserror_s
 * for PetraOS ucrtbase.dll.
 */
#include "ucrt_int.h"
#include <emmintrin.h>

/* --------------------------------------------------- Internal errno helpers */

static __forceinline void ucrt_set_errno_val(int e) { *ucrt_errno_ptr() = e; }

static __forceinline errno_t ucrt_inv_param(errno_t e)
{
    *ucrt_errno_ptr() = e;
    ucrt_invalid_param_noinfo();
    return e;
}

/* --------------------------------------------------- 1. ctype table & helpers */

/* Exact Windows UCRT/MSVCRT C-locale classification table.
 * &g_ucrt_pctype_table[128] corresponds to character code 0 so indices
 * -128..255 (including EOF == -1 and signed/unsigned char) are valid.
 * Note: U_CT_BLANK (0x40) is set only on ' ' (0x20), NOT '\t' (0x09),
 * matching MSVC C-locale _pctype so isprint('\t') is 0.
 */
#define CT_C  U_CT_CONTROL
#define CT_CS (U_CT_CONTROL | U_CT_SPACE)
#define CT_SB (U_CT_SPACE | U_CT_BLANK)
#define CT_P  U_CT_PUNCT
#define CT_DH (U_CT_DIGIT | U_CT_HEX)
#define CT_UH (U_CT_UPPER | U_CT_HEX)
#define CT_U  U_CT_UPPER
#define CT_LH (U_CT_LOWER | U_CT_HEX)
#define CT_L  U_CT_LOWER

const uint16_t g_ucrt_pctype_table[384] = {
    /* -128 .. -1 */
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,

    /* 0x00 .. 0x0F */
    CT_C, CT_C, CT_C, CT_C, CT_C, CT_C, CT_C, CT_C, CT_C, CT_CS, CT_CS, CT_CS, CT_CS, CT_CS, CT_C,
    CT_C,
    /* 0x10 .. 0x1F */
    CT_C, CT_C, CT_C, CT_C, CT_C, CT_C, CT_C, CT_C, CT_C, CT_C, CT_C, CT_C, CT_C, CT_C, CT_C, CT_C,
    /* 0x20 .. 0x2F: ' ' ! " # $ % & ' ( ) * + , - . / */
    CT_SB, CT_P, CT_P, CT_P, CT_P, CT_P, CT_P, CT_P, CT_P, CT_P, CT_P, CT_P, CT_P, CT_P, CT_P, CT_P,
    /* 0x30 .. 0x3F: '0'..'9' : ; < = > ? */
    CT_DH, CT_DH, CT_DH, CT_DH, CT_DH, CT_DH, CT_DH, CT_DH, CT_DH, CT_DH, CT_P, CT_P, CT_P, CT_P,
    CT_P, CT_P,
    /* 0x40 .. 0x4F: @ A..F G..O */
    CT_P, CT_UH, CT_UH, CT_UH, CT_UH, CT_UH, CT_UH, CT_U, CT_U, CT_U, CT_U, CT_U, CT_U, CT_U, CT_U,
    CT_U,
    /* 0x50 .. 0x5F: P..Z [ \ ] ^ _ */
    CT_U, CT_U, CT_U, CT_U, CT_U, CT_U, CT_U, CT_U, CT_U, CT_U, CT_U, CT_P, CT_P, CT_P, CT_P, CT_P,
    /* 0x60 .. 0x6F: ` a..f g..o */
    CT_P, CT_LH, CT_LH, CT_LH, CT_LH, CT_LH, CT_LH, CT_L, CT_L, CT_L, CT_L, CT_L, CT_L, CT_L, CT_L,
    CT_L,
    /* 0x70 .. 0x7F: p..z { | } ~ DEL */
    CT_L, CT_L, CT_L, CT_L, CT_L, CT_L, CT_L, CT_L, CT_L, CT_L, CT_L, CT_P, CT_P, CT_P, CT_P, CT_C,

    /* 0x80 .. 0xFF */
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};

#undef CT_C
#undef CT_CS
#undef CT_SB
#undef CT_P
#undef CT_DH
#undef CT_UH
#undef CT_U
#undef CT_LH
#undef CT_L

const uint16_t *__cdecl ucrt_pctype_func(void) { return &g_ucrt_pctype_table[128]; }

static __forceinline uint16_t ucrt_ctype_lookup(int c)
{
    if (c >= -128 && c <= 255) {
        return g_ucrt_pctype_table[128 + c];
    }

    return 0;
}

int __cdecl ucrt_isctype(int c, int desc) { return (int)(ucrt_ctype_lookup(c) & (uint16_t)desc); }

int __cdecl ucrt_isalpha(int c) { return (int)(ucrt_ctype_lookup(c) & U_CT_ALPHA); }

int __cdecl ucrt_isdigit(int c) { return (int)(ucrt_ctype_lookup(c) & U_CT_DIGIT); }

int __cdecl ucrt_isalnum(int c) { return (int)(ucrt_ctype_lookup(c) & (U_CT_ALPHA | U_CT_DIGIT)); }

int __cdecl ucrt_isspace(int c) { return (int)(ucrt_ctype_lookup(c) & U_CT_SPACE); }

int __cdecl ucrt_islower(int c) { return (int)(ucrt_ctype_lookup(c) & U_CT_LOWER); }

int __cdecl ucrt_isupper(int c) { return (int)(ucrt_ctype_lookup(c) & U_CT_UPPER); }

int __cdecl ucrt_isxdigit(int c) { return (int)(ucrt_ctype_lookup(c) & U_CT_HEX); }

int __cdecl ucrt_isprint(int c)
{
    return (int)(ucrt_ctype_lookup(c) & (U_CT_BLANK | U_CT_PUNCT | U_CT_ALPHA | U_CT_DIGIT));
}

int __cdecl ucrt_ispunct(int c) { return (int)(ucrt_ctype_lookup(c) & U_CT_PUNCT); }

int __cdecl ucrt_iscntrl(int c) { return (int)(ucrt_ctype_lookup(c) & U_CT_CONTROL); }

int __cdecl ucrt_isgraph(int c)
{
    return (int)(ucrt_ctype_lookup(c) & (U_CT_PUNCT | U_CT_ALPHA | U_CT_DIGIT));
}

int __cdecl ucrt_isleadbyte(int c)
{
    (void)c;
    return 0;
}

int __cdecl ucrt_tolower(int c)
{
    if (c >= 'A' && c <= 'Z') {
        return c + ('a' - 'A');
    }

    return c;
}

int __cdecl ucrt_toupper(int c)
{
    if (c >= 'a' && c <= 'z') {
        return c - ('a' - 'A');
    }

    return c;
}

ucrt_wint_t __cdecl ucrt_towlower(ucrt_wint_t c)
{
    if (c >= (ucrt_wint_t)L'A' && c <= (ucrt_wint_t)L'Z') {
        return (ucrt_wint_t)(c + (L'a' - L'A'));
    }

    return c;
}

ucrt_wint_t __cdecl ucrt_towupper(ucrt_wint_t c)
{
    if (c >= (ucrt_wint_t)L'a' && c <= (ucrt_wint_t)L'z') {
        return (ucrt_wint_t)(c - (L'a' - L'A'));
    }

    return c;
}

int __cdecl ucrt_iswctype(ucrt_wint_t c, ucrt_wctype_t desc)
{
    if (c < 256u) {
        return (int)(g_ucrt_pctype_table[128u + c] & desc);
    }

    return 0;
}

ucrt_wctype_t __cdecl ucrt_wctype(const char *property)
{
    if (!property) {
        return 0;
    }

    if (ucrt_strcmp(property, "alnum") == 0) {
        return U_CT_ALPHA | U_CT_DIGIT;
    }

    if (ucrt_strcmp(property, "alpha") == 0) {
        return U_CT_ALPHA;
    }

    if (ucrt_strcmp(property, "blank") == 0) {
        return U_CT_BLANK;
    }

    if (ucrt_strcmp(property, "cntrl") == 0) {
        return U_CT_CONTROL;
    }

    if (ucrt_strcmp(property, "digit") == 0) {
        return U_CT_DIGIT;
    }

    if (ucrt_strcmp(property, "graph") == 0) {
        return U_CT_PUNCT | U_CT_ALPHA | U_CT_DIGIT;
    }

    if (ucrt_strcmp(property, "lower") == 0) {
        return U_CT_LOWER;
    }

    if (ucrt_strcmp(property, "print") == 0) {
        return U_CT_BLANK | U_CT_PUNCT | U_CT_ALPHA | U_CT_DIGIT;
    }

    if (ucrt_strcmp(property, "punct") == 0) {
        return U_CT_PUNCT;
    }

    if (ucrt_strcmp(property, "space") == 0) {
        return U_CT_SPACE;
    }

    if (ucrt_strcmp(property, "upper") == 0) {
        return U_CT_UPPER;
    }

    if (ucrt_strcmp(property, "xdigit") == 0) {
        return U_CT_HEX;
    }

    return 0;
}

int __cdecl ucrt_iswalpha(ucrt_wint_t c) { return ucrt_iswctype(c, U_CT_ALPHA); }

int __cdecl ucrt_iswdigit(ucrt_wint_t c) { return ucrt_iswctype(c, U_CT_DIGIT); }

int __cdecl ucrt_iswalnum(ucrt_wint_t c) { return ucrt_iswctype(c, U_CT_ALPHA | U_CT_DIGIT); }

int __cdecl ucrt_iswspace(ucrt_wint_t c) { return ucrt_iswctype(c, U_CT_SPACE); }

int __cdecl ucrt_iswlower(ucrt_wint_t c) { return ucrt_iswctype(c, U_CT_LOWER); }

int __cdecl ucrt_iswupper(ucrt_wint_t c) { return ucrt_iswctype(c, U_CT_UPPER); }

int __cdecl ucrt_iswxdigit(ucrt_wint_t c) { return ucrt_iswctype(c, U_CT_HEX); }

int __cdecl ucrt_iswprint(ucrt_wint_t c)
{
    return ucrt_iswctype(c, U_CT_BLANK | U_CT_PUNCT | U_CT_ALPHA | U_CT_DIGIT);
}

int __cdecl ucrt_iswpunct(ucrt_wint_t c) { return ucrt_iswctype(c, U_CT_PUNCT); }

int __cdecl ucrt_iswcntrl(ucrt_wint_t c) { return ucrt_iswctype(c, U_CT_CONTROL); }

int __cdecl ucrt_iswgraph(ucrt_wint_t c)
{
    return ucrt_iswctype(c, U_CT_PUNCT | U_CT_ALPHA | U_CT_DIGIT);
}

/* --------------------------------------------------- 2. Memory extras */

errno_t __cdecl ucrt_memcpy_s(void *dst, size_t dstsz, const void *src, size_t count)
{
    if (count == 0) {
        return 0;
    }

    if (!dst) {
        return ucrt_inv_param(U_EINVAL);
    }

    if (!src) {
        ucrt_mzero(dst, dstsz);
        return ucrt_inv_param(U_EINVAL);
    }

    if (dstsz < count) {
        ucrt_mzero(dst, dstsz);
        return ucrt_inv_param(U_ERANGE);
    }

    ucrt_mcopy(dst, src, count);
    return 0;
}

errno_t __cdecl ucrt_memmove_s(void *dst, size_t dstsz, const void *src, size_t count)
{
    if (count == 0) {
        return 0;
    }

    if (!dst || !src) {
        return ucrt_inv_param(U_EINVAL);
    }

    if (dstsz < count) {
        return ucrt_inv_param(U_ERANGE);
    }

    memmove(dst, src, count);
    return 0;
}

int __cdecl ucrt_memicmp(const void *a, const void *b, size_t n)
{
    const unsigned char *pa = (const unsigned char *)a;
    const unsigned char *pb = (const unsigned char *)b;
    while (n--) {
        int ca = ucrt_tolower(*pa++);

        int cb = ucrt_tolower(*pb++);
        if (ca != cb) {
            return ca - cb;
        }
    }
    return 0;
}

/* --------------------------------------------------- 3. Narrow strings */

size_t __cdecl ucrt_strlen(const char *s)
{
    uintptr_t addr = (uintptr_t)s;
    uintptr_t mis = addr & 15u;
    const unsigned char *p = (const unsigned char *)(addr - mis);
    __m128i vz = _mm_setzero_si128();

    unsigned int m =
        ((unsigned int)_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_load_si128((const __m128i *)p), vz))) >>
        mis;
    if (m) {
        unsigned long idx;
        _BitScanForward(&idx, m);
        return (size_t)idx;
    }

    p += 16;
    for (;;) {
        m = (unsigned int)_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_load_si128((const __m128i *)p), vz));
        if (m) {
            unsigned long idx;
            _BitScanForward(&idx, m);
            return (size_t)(p - (const unsigned char *)s) + (size_t)idx;
        }

        p += 16;
    }
}

size_t __cdecl ucrt_strnlen(const char *s, size_t maxlen)
{
    if (maxlen == 0) {
        return 0;
    }

    uintptr_t addr = (uintptr_t)s;
    uintptr_t mis = addr & 15u;
    const unsigned char *p = (const unsigned char *)(addr - mis);
    __m128i vz = _mm_setzero_si128();

    unsigned int m =
        ((unsigned int)_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_load_si128((const __m128i *)p), vz))) >>
        mis;
    size_t first_avail = 16u - (size_t)mis;

    if (m) {
        unsigned long idx;
        _BitScanForward(&idx, m);
        return ((size_t)idx < maxlen) ? (size_t)idx : maxlen;
    }

    if (maxlen <= first_avail) {
        return maxlen;
    }

    size_t checked = first_avail;
    p += 16;
    while (checked < maxlen) {
        m = (unsigned int)_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_load_si128((const __m128i *)p), vz));
        if (m) {
            unsigned long idx;
            _BitScanForward(&idx, m);
            size_t rem = maxlen - checked;
            return ((size_t)idx < rem) ? (checked + (size_t)idx) : maxlen;
        }

        if (maxlen - checked <= 16u) {
            return maxlen;
        }

        checked += 16u;
        p += 16;
    }
    return maxlen;
}

size_t __cdecl ucrt_strncnt(const char *s, size_t count) { return ucrt_strnlen(s, count); }

int __cdecl ucrt_strcmp(const char *a, const char *b)
{
    const unsigned char *pa = (const unsigned char *)a;
    const unsigned char *pb = (const unsigned char *)b;
    while (*pa && *pa == *pb) {
        pa++;
        pb++;
    }
    return (int)*pa - (int)*pb;
}

int __cdecl ucrt_strncmp(const char *a, const char *b, size_t n)
{
    const unsigned char *pa = (const unsigned char *)a;
    const unsigned char *pb = (const unsigned char *)b;
    while (n > 0) {
        if (*pa != *pb || *pa == '\0') {
            return (int)*pa - (int)*pb;
        }

        pa++;
        pb++;
        n--;
    }
    return 0;
}

int __cdecl ucrt_stricmp(const char *a, const char *b)
{
    const unsigned char *pa = (const unsigned char *)a;
    const unsigned char *pb = (const unsigned char *)b;
    for (;;) {
        int ca = ucrt_tolower(*pa++);

        int cb = ucrt_tolower(*pb++);
        if (ca != cb || ca == 0) {
            return ca - cb;
        }
    }
}

int __cdecl ucrt_strnicmp(const char *a, const char *b, size_t n)
{
    const unsigned char *pa = (const unsigned char *)a;
    const unsigned char *pb = (const unsigned char *)b;
    while (n > 0) {
        int ca = ucrt_tolower(*pa++);

        int cb = ucrt_tolower(*pb++);
        if (ca != cb || ca == 0) {
            return ca - cb;
        }

        n--;
    }
    return 0;
}

char *__cdecl ucrt_strcpy(char *dst, const char *src)
{
    char *p = dst;
    while ((*p++ = *src++) != '\0')
        ;
    return dst;
}

char *__cdecl ucrt_strncpy(char *dst, const char *src, size_t n)
{
    char *p = dst;
    while (n > 0 && *src != '\0') {
        *p++ = *src++;
        n--;
    }
    while (n > 0) {
        *p++ = '\0';
        n--;
    }
    return dst;
}

errno_t __cdecl ucrt_strcpy_s(char *dst, size_t dstsz, const char *src)
{
    size_t i;

    if (!dst || dstsz == 0) {
        return ucrt_inv_param(U_EINVAL);
    }

    if (!src) {
        dst[0] = '\0';
        return ucrt_inv_param(U_EINVAL);
    }

    for (i = 0; i < dstsz; i++) {
        dst[i] = src[i];

        if (src[i] == '\0') {
            return 0;
        }
    }
    dst[0] = '\0';
    return ucrt_inv_param(U_ERANGE);
}

errno_t __cdecl ucrt_strncpy_s(char *dst, size_t dstsz, const char *src, size_t count)
{
    size_t i;

    if (count == 0 && dst == NULL && dstsz == 0) {
        return 0;
    }

    if (!dst || dstsz == 0) {
        return ucrt_inv_param(U_EINVAL);
    }

    if (count == 0) {
        dst[0] = '\0';
        return 0;
    }

    if (!src) {
        dst[0] = '\0';
        return ucrt_inv_param(U_EINVAL);
    }

    if (count == (size_t)-1) {
        for (i = 0; i + 1 < dstsz && src[i] != '\0'; i++) {
            dst[i] = src[i];
        }
        dst[i] = '\0';

        if (src[i] != '\0') {
            return U_STRUNCATE;
        }

        return 0;
    }

    for (i = 0; i < count && i + 1 < dstsz && src[i] != '\0'; i++) {
        dst[i] = src[i];
    }

    if (i == count || src[i] == '\0') {
        dst[i] = '\0';
        return 0;
    }

    dst[0] = '\0';
    return ucrt_inv_param(U_ERANGE);
}

char *__cdecl ucrt_strcat(char *dst, const char *src)
{
    char *p = dst;
    while (*p) {
        p++;
    }
    while ((*p++ = *src++) != '\0')
        ;
    return dst;
}

errno_t __cdecl ucrt_strcat_s(char *dst, size_t dstsz, const char *src)
{
    size_t i = 0;

    if (!dst || dstsz == 0) {
        return ucrt_inv_param(U_EINVAL);
    }

    if (!src) {
        dst[0] = '\0';
        return ucrt_inv_param(U_EINVAL);
    }

    while (i < dstsz && dst[i] != '\0') {
        i++;
    }

    if (i == dstsz) {
        dst[0] = '\0';
        return ucrt_inv_param(U_EINVAL);
    }

    while (i < dstsz) {
        dst[i] = *src;

        if (*src == '\0') {
            return 0;
        }

        src++;
        i++;
    }
    dst[0] = '\0';
    return ucrt_inv_param(U_ERANGE);
}

char *__cdecl ucrt_strncat(char *dst, const char *src, size_t n)
{
    char *p = dst;
    while (*p) {
        p++;
    }
    while (n > 0 && *src != '\0') {
        *p++ = *src++;
        n--;
    }
    *p = '\0';
    return dst;
}

size_t __cdecl ucrt_strspn(const char *s, const char *accept)
{
    const char *p = s;
    while (*p) {
        const char *a = accept;
        int found = 0;
        while (*a) {
            if (*a == *p) {
                found = 1;
                break;
            }

            a++;
        }

        if (!found) {
            break;
        }

        p++;
    }
    return (size_t)(p - s);
}

size_t __cdecl ucrt_strcspn(const char *s, const char *reject)
{
    const char *p = s;
    while (*p) {
        const char *r = reject;
        while (*r) {
            if (*r == *p) {
                return (size_t)(p - s);
            }

            r++;
        }
        p++;
    }
    return (size_t)(p - s);
}

char *__cdecl ucrt_strpbrk(const char *s, const char *accept)
{
    while (*s) {
        const char *a = accept;
        while (*a) {
            if (*a == *s) {
                return (char *)s;
            }

            a++;
        }
        s++;
    }
    return NULL;
}

static char *ucrt_strtok_core(char *str, const char *delim, char **ctx)
{
    char *p = str ? str : *ctx;
    char *tok;

    if (!p) {
        return NULL;
    }

    p += ucrt_strspn(p, delim);

    if (*p == '\0') {
        *ctx = p;
        return NULL;
    }

    tok = p;
    p += ucrt_strcspn(p, delim);

    if (*p != '\0') {
        *p++ = '\0';
    }

    *ctx = p;
    return tok;
}

char *__cdecl ucrt_strtok_s(char *str, const char *delim, char **ctx)
{
    if (!delim || !ctx || (!str && !*ctx)) {
        ucrt_inv_param(U_EINVAL);
        return NULL;
    }

    return ucrt_strtok_core(str, delim, ctx);
}

char *__cdecl ucrt_strtok(char *str, const char *delim)
{
    UCRT_PTD *ptd = ucrt_get_ptd();

    if (!delim) {
        return NULL;
    }

    return ucrt_strtok_core(str, delim, &ptd->strtok_ctx);
}

int __cdecl ucrt_strcoll(const char *a, const char *b) { return ucrt_strcmp(a, b); }

int __cdecl ucrt_stricoll(const char *a, const char *b) { return ucrt_stricmp(a, b); }

int __cdecl ucrt_strncoll(const char *a, const char *b, size_t n) { return ucrt_strncmp(a, b, n); }

int __cdecl ucrt_strnicoll(const char *a, const char *b, size_t n)
{
    return ucrt_strnicmp(a, b, n);
}

int __cdecl ucrt_strcoll_l(const char *a, const char *b, UCRT_LOCALE_T *loc)
{
    (void)loc;
    return ucrt_strcmp(a, b);
}

size_t __cdecl ucrt_strxfrm(char *dst, const char *src, size_t n)
{
    size_t len = ucrt_strlen(src);

    if (dst && n > 0) {
        size_t cp = (len < n) ? len : (n - 1);
        if (cp > 0) {
            ucrt_mcopy(dst, src, cp);
        }

        dst[cp] = '\0';
    }

    return len;
}

static const char *ucrt_err_message(int errnum)
{
    if (errnum >= 0 && errnum < g_ucrt_sys_nerr && g_ucrt_sys_errlist[errnum]) {
        return g_ucrt_sys_errlist[errnum];
    }

    return "Unknown error";
}

char *__cdecl ucrt_strerror(int errnum)
{
    UCRT_PTD *ptd = ucrt_get_ptd();
    const char *msg = ucrt_err_message(errnum);
    size_t i = 0;
    while (i + 1 < sizeof(ptd->strerror_buf) && msg[i] != '\0') {
        ptd->strerror_buf[i] = msg[i];
        i++;
    }
    ptd->strerror_buf[i] = '\0';
    return ptd->strerror_buf;
}

errno_t __cdecl ucrt_strerror_s(char *buf, size_t bufsz, int errnum)
{
    const char *msg;
    size_t i = 0;

    if (!buf || bufsz == 0) {
        return ucrt_inv_param(U_EINVAL);
    }

    msg = ucrt_err_message(errnum);
    while (i + 1 < bufsz && msg[i] != '\0') {
        buf[i] = msg[i];
        i++;
    }
    buf[i] = '\0';
    return 0;
}

char *__cdecl ucrt_strlwr(char *s)
{
    char *p;

    if (!s) {
        ucrt_inv_param(U_EINVAL);
        return NULL;
    }

    for (p = s; *p; p++) {
        *p = (char)ucrt_tolower((unsigned char)*p);
    }
    return s;
}

errno_t __cdecl ucrt_strlwr_s(char *s, size_t sz)
{
    size_t i;

    if (!s || sz == 0) {
        return ucrt_inv_param(U_EINVAL);
    }

    if (ucrt_strnlen(s, sz) >= sz) {
        s[0] = '\0';
        return ucrt_inv_param(U_EINVAL);
    }

    for (i = 0; s[i] != '\0'; i++) {
        s[i] = (char)ucrt_tolower((unsigned char)s[i]);
    }
    return 0;
}

char *__cdecl ucrt_strupr(char *s)
{
    char *p;

    if (!s) {
        ucrt_inv_param(U_EINVAL);
        return NULL;
    }

    for (p = s; *p; p++) {
        *p = (char)ucrt_toupper((unsigned char)*p);
    }
    return s;
}

char *__cdecl ucrt_strdup(const char *s)
{
    size_t n;
    char *p;

    if (!s) {
        return NULL;
    }

    n = ucrt_strlen(s) + 1;

    p = (char *)ucrt_malloc(n);
    if (p) {
        ucrt_mcopy(p, s, n);
    }

    return p;
}

/* --------------------------------------------------- 4. Wide strings */

size_t __cdecl ucrt_wcslen(const wchar_t *s)
{
    const wchar_t *p = s;
    while (*p) {
        p++;
    }
    return (size_t)(p - s);
}

size_t __cdecl ucrt_wcsnlen(const wchar_t *s, size_t maxlen)
{
    size_t n = 0;
    while (n < maxlen && s[n] != L'\0') {
        n++;
    }
    return n;
}

int __cdecl ucrt_wcscmp(const wchar_t *a, const wchar_t *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (int)(uint16_t)*a - (int)(uint16_t)*b;
}

int __cdecl ucrt_wcsncmp(const wchar_t *a, const wchar_t *b, size_t n)
{
    while (n > 0) {
        if (*a != *b || *a == L'\0') {
            return (int)(uint16_t)*a - (int)(uint16_t)*b;
        }

        a++;
        b++;
        n--;
    }
    return 0;
}

int __cdecl ucrt_wcsicmp(const wchar_t *a, const wchar_t *b)
{
    for (;;) {
        ucrt_wint_t ca = ucrt_towlower((ucrt_wint_t)*a++);

        ucrt_wint_t cb = ucrt_towlower((ucrt_wint_t)*b++);
        if (ca != cb || ca == 0) {
            return (int)ca - (int)cb;
        }
    }
}

int __cdecl ucrt_wcsnicmp(const wchar_t *a, const wchar_t *b, size_t n)
{
    while (n > 0) {
        ucrt_wint_t ca = ucrt_towlower((ucrt_wint_t)*a++);

        ucrt_wint_t cb = ucrt_towlower((ucrt_wint_t)*b++);
        if (ca != cb || ca == 0) {
            return (int)ca - (int)cb;
        }

        n--;
    }
    return 0;
}

wchar_t *__cdecl ucrt_wcscpy(wchar_t *dst, const wchar_t *src)
{
    wchar_t *p = dst;
    while ((*p++ = *src++) != L'\0')
        ;
    return dst;
}

wchar_t *__cdecl ucrt_wcsncpy(wchar_t *dst, const wchar_t *src, size_t n)
{
    wchar_t *p = dst;
    while (n > 0 && *src != L'\0') {
        *p++ = *src++;
        n--;
    }
    while (n > 0) {
        *p++ = L'\0';
        n--;
    }
    return dst;
}

errno_t __cdecl ucrt_wcscpy_s(wchar_t *dst, size_t dstsz, const wchar_t *src)
{
    size_t i;

    if (!dst || dstsz == 0) {
        return ucrt_inv_param(U_EINVAL);
    }

    if (!src) {
        dst[0] = L'\0';
        return ucrt_inv_param(U_EINVAL);
    }

    for (i = 0; i < dstsz; i++) {
        dst[i] = src[i];

        if (src[i] == L'\0') {
            return 0;
        }
    }
    dst[0] = L'\0';
    return ucrt_inv_param(U_ERANGE);
}

errno_t __cdecl ucrt_wcsncpy_s(wchar_t *dst, size_t dstsz, const wchar_t *src, size_t count)
{
    size_t i;

    if (count == 0 && dst == NULL && dstsz == 0) {
        return 0;
    }

    if (!dst || dstsz == 0) {
        return ucrt_inv_param(U_EINVAL);
    }

    if (count == 0) {
        dst[0] = L'\0';
        return 0;
    }

    if (!src) {
        dst[0] = L'\0';
        return ucrt_inv_param(U_EINVAL);
    }

    if (count == (size_t)-1) {
        for (i = 0; i + 1 < dstsz && src[i] != L'\0'; i++) {
            dst[i] = src[i];
        }
        dst[i] = L'\0';

        if (src[i] != L'\0') {
            return U_STRUNCATE;
        }

        return 0;
    }

    for (i = 0; i < count && i + 1 < dstsz && src[i] != L'\0'; i++) {
        dst[i] = src[i];
    }

    if (i == count || src[i] == L'\0') {
        dst[i] = L'\0';
        return 0;
    }

    dst[0] = L'\0';
    return ucrt_inv_param(U_ERANGE);
}

wchar_t *__cdecl ucrt_wcscat(wchar_t *dst, const wchar_t *src)
{
    wchar_t *p = dst;
    while (*p) {
        p++;
    }
    while ((*p++ = *src++) != L'\0')
        ;
    return dst;
}

errno_t __cdecl ucrt_wcscat_s(wchar_t *dst, size_t dstsz, const wchar_t *src)
{
    size_t i = 0;

    if (!dst || dstsz == 0) {
        return ucrt_inv_param(U_EINVAL);
    }

    if (!src) {
        dst[0] = L'\0';
        return ucrt_inv_param(U_EINVAL);
    }

    while (i < dstsz && dst[i] != L'\0') {
        i++;
    }

    if (i == dstsz) {
        dst[0] = L'\0';
        return ucrt_inv_param(U_EINVAL);
    }

    while (i < dstsz) {
        dst[i] = *src;

        if (*src == L'\0') {
            return 0;
        }

        src++;
        i++;
    }
    dst[0] = L'\0';
    return ucrt_inv_param(U_ERANGE);
}

wchar_t *__cdecl ucrt_wcsncat(wchar_t *dst, const wchar_t *src, size_t n)
{
    wchar_t *p = dst;
    while (*p) {
        p++;
    }
    while (n > 0 && *src != L'\0') {
        *p++ = *src++;
        n--;
    }
    *p = L'\0';
    return dst;
}

errno_t __cdecl ucrt_wcsncat_s(wchar_t *dst, size_t dstsz, const wchar_t *src, size_t count)
{
    size_t i = 0;
    size_t copied = 0;

    if (count == 0 && dst == NULL && dstsz == 0) {
        return 0;
    }

    if (!dst || dstsz == 0) {
        return ucrt_inv_param(U_EINVAL);
    }

    if (count != 0 && !src) {
        dst[0] = L'\0';
        return ucrt_inv_param(U_EINVAL);
    }

    while (i < dstsz && dst[i] != L'\0') {
        i++;
    }

    if (i == dstsz) {
        dst[0] = L'\0';
        return ucrt_inv_param(U_EINVAL);
    }

    if (count == 0) {
        return 0;
    }

    if (count == (size_t)-1) {
        while (i + 1 < dstsz && src[copied] != L'\0') {
            dst[i++] = src[copied++];
        }
        dst[i] = L'\0';

        if (src[copied] != L'\0') {
            return U_STRUNCATE;
        }

        return 0;
    }

    while (copied < count && i + 1 < dstsz && src[copied] != L'\0') {
        dst[i++] = src[copied++];
    }

    if (copied == count || src[copied] == L'\0') {
        dst[i] = L'\0';
        return 0;
    }

    dst[0] = L'\0';
    return ucrt_inv_param(U_ERANGE);
}

size_t __cdecl ucrt_wcsspn(const wchar_t *s, const wchar_t *accept)
{
    const wchar_t *p = s;
    while (*p) {
        const wchar_t *a = accept;
        int found = 0;
        while (*a) {
            if (*a == *p) {
                found = 1;
                break;
            }

            a++;
        }

        if (!found) {
            break;
        }

        p++;
    }
    return (size_t)(p - s);
}

size_t __cdecl ucrt_wcscspn(const wchar_t *s, const wchar_t *reject)
{
    const wchar_t *p = s;
    while (*p) {
        const wchar_t *r = reject;
        while (*r) {
            if (*r == *p) {
                return (size_t)(p - s);
            }

            r++;
        }
        p++;
    }
    return (size_t)(p - s);
}

wchar_t *__cdecl ucrt_wcspbrk(const wchar_t *s, const wchar_t *accept)
{
    while (*s) {
        const wchar_t *a = accept;
        while (*a) {
            if (*a == *s) {
                return (wchar_t *)s;
            }

            a++;
        }
        s++;
    }
    return NULL;
}

static wchar_t *ucrt_wcstok_core(wchar_t *str, const wchar_t *delim, wchar_t **ctx)
{
    wchar_t *p = str ? str : *ctx;
    wchar_t *tok;

    if (!p) {
        return NULL;
    }

    p += ucrt_wcsspn(p, delim);

    if (*p == L'\0') {
        *ctx = p;
        return NULL;
    }

    tok = p;
    p += ucrt_wcscspn(p, delim);

    if (*p != L'\0') {
        *p++ = L'\0';
    }

    *ctx = p;
    return tok;
}

wchar_t *__cdecl ucrt_wcstok_s(wchar_t *str, const wchar_t *delim, wchar_t **ctx)
{
    if (!delim || !ctx || (!str && !*ctx)) {
        ucrt_inv_param(U_EINVAL);
        return NULL;
    }

    return ucrt_wcstok_core(str, delim, ctx);
}

wchar_t *__cdecl ucrt_wcstok(wchar_t *str, const wchar_t *delim, wchar_t **ctx)
{
    wchar_t **pctx = ctx ? ctx : &ucrt_get_ptd()->wcstok_ctx;

    if (!delim) {
        return NULL;
    }

    return ucrt_wcstok_core(str, delim, pctx);
}

int __cdecl ucrt_wcscoll(const wchar_t *a, const wchar_t *b) { return ucrt_wcscmp(a, b); }

int __cdecl ucrt_wcsicoll(const wchar_t *a, const wchar_t *b) { return ucrt_wcsicmp(a, b); }

int __cdecl ucrt_wcsncoll(const wchar_t *a, const wchar_t *b, size_t n)
{
    return ucrt_wcsncmp(a, b, n);
}

int __cdecl ucrt_wcsnicoll(const wchar_t *a, const wchar_t *b, size_t n)
{
    return ucrt_wcsnicmp(a, b, n);
}

int __cdecl ucrt_wcscoll_l(const wchar_t *a, const wchar_t *b, UCRT_LOCALE_T *loc)
{
    (void)loc;
    return ucrt_wcscmp(a, b);
}

size_t __cdecl ucrt_wcsxfrm(wchar_t *dst, const wchar_t *src, size_t n)
{
    size_t len = ucrt_wcslen(src);

    if (dst && n > 0) {
        size_t cp = (len < n) ? len : (n - 1);
        if (cp > 0) {
            ucrt_mcopy(dst, src, cp * sizeof(wchar_t));
        }

        dst[cp] = L'\0';
    }

    return len;
}

errno_t __cdecl ucrt_wcserror_s(wchar_t *buf, size_t bufsz, int errnum)
{
    const char *msg;
    size_t i = 0;

    if (!buf || bufsz == 0) {
        return ucrt_inv_param(U_EINVAL);
    }

    msg = ucrt_err_message(errnum);
    while (i + 1 < bufsz && msg[i] != '\0') {
        buf[i] = (wchar_t)(unsigned char)msg[i];
        i++;
    }
    buf[i] = L'\0';
    return 0;
}

errno_t __cdecl ucrt___wcserror_s(wchar_t *buf, size_t bufsz, const wchar_t *msg)
{
    const char *emsg;
    size_t pos = 0;
    size_t i;

    if (!buf || bufsz == 0) {
        return ucrt_inv_param(U_EINVAL);
    }

    emsg = ucrt_err_message(*ucrt_errno_ptr());

    if (msg && msg[0] != L'\0') {
        for (i = 0; msg[i] != L'\0' && pos + 1 < bufsz; i++) {
            buf[pos++] = msg[i];
        }

        if (pos + 1 < bufsz) {
            buf[pos++] = L':';
        }

        if (pos + 1 < bufsz) {
            buf[pos++] = L' ';
        }
    }

    for (i = 0; emsg[i] != '\0' && pos + 1 < bufsz; i++) {
        buf[pos++] = (wchar_t)(unsigned char)emsg[i];
    }
    buf[pos] = L'\0';
    return 0;
}

wchar_t *__cdecl ucrt_wcslwr(wchar_t *s)
{
    wchar_t *p;

    if (!s) {
        ucrt_inv_param(U_EINVAL);
        return NULL;
    }

    for (p = s; *p; p++) {
        *p = (wchar_t)ucrt_towlower((ucrt_wint_t)*p);
    }
    return s;
}

errno_t __cdecl ucrt_wcslwr_s(wchar_t *s, size_t sz)
{
    size_t i;

    if (!s || sz == 0) {
        return ucrt_inv_param(U_EINVAL);
    }

    if (ucrt_wcsnlen(s, sz) >= sz) {
        s[0] = L'\0';
        return ucrt_inv_param(U_EINVAL);
    }

    for (i = 0; s[i] != L'\0'; i++) {
        s[i] = (wchar_t)ucrt_towlower((ucrt_wint_t)s[i]);
    }
    return 0;
}

wchar_t *__cdecl ucrt_wcsupr(wchar_t *s)
{
    wchar_t *p;

    if (!s) {
        ucrt_inv_param(U_EINVAL);
        return NULL;
    }

    for (p = s; *p; p++) {
        *p = (wchar_t)ucrt_towupper((ucrt_wint_t)*p);
    }
    return s;
}

errno_t __cdecl ucrt_wcsupr_s(wchar_t *s, size_t sz)
{
    size_t i;

    if (!s || sz == 0) {
        return ucrt_inv_param(U_EINVAL);
    }

    if (ucrt_wcsnlen(s, sz) >= sz) {
        s[0] = L'\0';
        return ucrt_inv_param(U_EINVAL);
    }

    for (i = 0; s[i] != L'\0'; i++) {
        s[i] = (wchar_t)ucrt_towupper((ucrt_wint_t)s[i]);
    }
    return 0;
}

wchar_t *__cdecl ucrt_wcsdup(const wchar_t *s)
{
    size_t bytes;
    wchar_t *p;

    if (!s) {
        return NULL;
    }

    bytes = (ucrt_wcslen(s) + 1) * sizeof(wchar_t);

    p = (wchar_t *)ucrt_malloc(bytes);
    if (p) {
        ucrt_mcopy(p, s, bytes);
    }

    return p;
}

/* --------------------------------------------------- 5. MBCS & UTF-8/UTF-16 */

static int g_ucrt_mbcp = 0;

static __forceinline UINT ucrt_active_cp(void)
{
    return (g_ucrt_mbcp > 0) ? (UINT)g_ucrt_mbcp : CP_ACP;
}

int __cdecl ucrt_getmbcp(void) { return g_ucrt_mbcp; }

int __cdecl ucrt_setmbcp(int cp)
{
    if (cp == _MB_CP_SBCS || cp == _MB_CP_LOCALE) {
        g_ucrt_mbcp = 0;
        return 0;
    }

    if (cp == _MB_CP_ANSI) {
        g_ucrt_mbcp = (int)GetACP();
        return 0;
    }

    if (cp == _MB_CP_OEM) {
        g_ucrt_mbcp = (int)GetOEMCP();
        return 0;
    }

    if (cp > 0) {
        g_ucrt_mbcp = cp;
        return 0;
    }

    ucrt_set_errno_val(U_EINVAL);
    return -1;
}

int __cdecl ucrt_ismbblead(unsigned int c)
{
    (void)c;
    return 0;
}

int __cdecl ucrt_mbscmp(const unsigned char *s1, const unsigned char *s2)
{
    return ucrt_strcmp((const char *)s1, (const char *)s2);
}

unsigned char *__cdecl ucrt_mbsdec(const unsigned char *start, const unsigned char *current)
{
    if (!start || !current) {
        ucrt_inv_param(U_EINVAL);
        return NULL;
    }

    if (start >= current) {
        return NULL;
    }

    return (unsigned char *)(current - 1);
}

unsigned char *__cdecl ucrt_mbsinc(const unsigned char *current)
{
    if (!current) {
        return NULL;
    }

    return (unsigned char *)(current + 1);
}

ucrt_wint_t __cdecl ucrt_btowc(int c)
{
    if (c == UCRT_EOF || c < 0 || c > 255) {
        return UCRT_WEOF;
    }

    return (ucrt_wint_t)(unsigned char)c;
}

size_t __cdecl ucrt_mbstowcs(wchar_t *dst, const char *src, size_t maxc)
{
    UINT cp;
    int needed;

    if (!src) {
        ucrt_inv_param(U_EINVAL);
        return (size_t)-1;
    }

    if (src[0] == '\0') {
        if (dst && maxc > 0) {
            dst[0] = L'\0';
        }

        return 0;
    }

    cp = ucrt_active_cp();

    needed = MultiByteToWideChar(cp, 0, src, -1, NULL, 0);
    if (needed <= 0) {
        ucrt_set_errno_val(U_EILSEQ);
        return (size_t)-1;
    }

    if (!dst) {
        return (size_t)(needed - 1);
    }

    if (maxc == 0) {
        return 0;
    }

    if ((size_t)needed <= maxc) {
        int r = MultiByteToWideChar(cp, 0, src, -1, dst, needed);
        if (r <= 0) {
            ucrt_set_errno_val(U_EILSEQ);
            return (size_t)-1;
        }

        return (size_t)(r - 1);
    } else {
        wchar_t stack_buf[256];
        wchar_t *tmp = ((size_t)needed <= 256)
                           ? stack_buf
                           : (wchar_t *)ucrt_malloc((size_t)needed * sizeof(wchar_t));
        int r;

        if (!tmp) {
            ucrt_set_errno_val(U_ENOMEM);
            return (size_t)-1;
        }

        r = MultiByteToWideChar(cp, 0, src, -1, tmp, needed);
        if (r <= 0) {
            if (tmp != stack_buf) {
                ucrt_free(tmp);
            }

            ucrt_set_errno_val(U_EILSEQ);
            return (size_t)-1;
        }

        ucrt_mcopy(dst, tmp, maxc * sizeof(wchar_t));

        if (tmp != stack_buf) {
            ucrt_free(tmp);
        }

        return maxc;
    }
}

errno_t __cdecl ucrt_mbstowcs_s(size_t *pRetVal, wchar_t *dst, size_t dstsz, const char *src,
                                size_t maxcount)
{
    UINT cp;
    int needed;
    size_t full_len;
    size_t to_copy;
    int trunc;

    if (pRetVal) {
        *pRetVal = 0;
    }

    if ((!dst && dstsz > 0) || (dst && dstsz == 0) || !src) {
        if (dst && dstsz > 0) {
            dst[0] = L'\0';
        }

        return ucrt_inv_param(U_EINVAL);
    }

    cp = ucrt_active_cp();

    if (src[0] == '\0') {
        if (dst) {
            dst[0] = L'\0';
        }

        if (pRetVal) {
            *pRetVal = 1;
        }

        return 0;
    }

    needed = MultiByteToWideChar(cp, 0, src, -1, NULL, 0);
    if (needed <= 0) {
        if (dst) {
            dst[0] = L'\0';
        }

        ucrt_set_errno_val(U_EILSEQ);
        return U_EILSEQ;
    }

    full_len = (size_t)(needed - 1);

    if (!dst) {
        if (pRetVal) {
            *pRetVal = full_len + 1;
        }

        return 0;
    }

    dst[0] = L'\0';
    trunc = (maxcount == (size_t)-1);
    to_copy = trunc ? full_len : (full_len < maxcount ? full_len : maxcount);

    if (to_copy + 1 <= dstsz) {
        if (to_copy == full_len) {
            int r = MultiByteToWideChar(cp, 0, src, -1, dst, needed);
            if (r <= 0) {
                dst[0] = L'\0';
                ucrt_set_errno_val(U_EILSEQ);
                return U_EILSEQ;
            }
        } else {
            size_t r = ucrt_mbstowcs(dst, src, to_copy);
            if (r == (size_t)-1) {
                dst[0] = L'\0';
                return U_EILSEQ;
            }

            dst[to_copy] = L'\0';
        }

        if (pRetVal) {
            *pRetVal = to_copy + 1;
        }

        return 0;
    }

    if (trunc) {
        size_t copy_n = dstsz - 1;
        if (copy_n > 0) {
            size_t r = ucrt_mbstowcs(dst, src, copy_n);
            if (r == (size_t)-1) {
                dst[0] = L'\0';
                return U_EILSEQ;
            }
        }

        dst[copy_n] = L'\0';

        if (pRetVal) {
            *pRetVal = dstsz;
        }

        return U_STRUNCATE;
    }

    dst[0] = L'\0';
    return ucrt_inv_param(U_ERANGE);
}

size_t __cdecl ucrt_wcstombs(char *dst, const wchar_t *src, size_t maxc)
{
    UINT cp;
    int needed;

    if (!src) {
        ucrt_inv_param(U_EINVAL);
        return (size_t)-1;
    }

    if (src[0] == L'\0') {
        if (dst && maxc > 0) {
            dst[0] = '\0';
        }

        return 0;
    }

    cp = ucrt_active_cp();

    needed = WideCharToMultiByte(cp, 0, src, -1, NULL, 0, NULL, NULL);
    if (needed <= 0) {
        ucrt_set_errno_val(U_EILSEQ);
        return (size_t)-1;
    }

    if (!dst) {
        return (size_t)(needed - 1);
    }

    if (maxc == 0) {
        return 0;
    }

    if ((size_t)needed <= maxc) {
        int r = WideCharToMultiByte(cp, 0, src, -1, dst, needed, NULL, NULL);
        if (r <= 0) {
            ucrt_set_errno_val(U_EILSEQ);
            return (size_t)-1;
        }

        return (size_t)(r - 1);
    } else {
        char stack_buf[256];
        char *tmp = ((size_t)needed <= 256) ? stack_buf : (char *)ucrt_malloc((size_t)needed);
        int r;

        if (!tmp) {
            ucrt_set_errno_val(U_ENOMEM);
            return (size_t)-1;
        }

        r = WideCharToMultiByte(cp, 0, src, -1, tmp, needed, NULL, NULL);
        if (r <= 0) {
            if (tmp != stack_buf) {
                ucrt_free(tmp);
            }

            ucrt_set_errno_val(U_EILSEQ);
            return (size_t)-1;
        }

        ucrt_mcopy(dst, tmp, maxc);

        if (tmp != stack_buf) {
            ucrt_free(tmp);
        }

        return maxc;
    }
}

errno_t __cdecl ucrt_wcstombs_s(size_t *pRetVal, char *dst, size_t dstsz, const wchar_t *src,
                                size_t maxcount)
{
    UINT cp;
    int needed;
    size_t full_len;
    size_t to_copy;
    int trunc;

    if (pRetVal) {
        *pRetVal = 0;
    }

    if ((!dst && dstsz > 0) || (dst && dstsz == 0) || !src) {
        if (dst && dstsz > 0) {
            dst[0] = '\0';
        }

        return ucrt_inv_param(U_EINVAL);
    }

    cp = ucrt_active_cp();

    if (src[0] == L'\0') {
        if (dst) {
            dst[0] = '\0';
        }

        if (pRetVal) {
            *pRetVal = 1;
        }

        return 0;
    }

    needed = WideCharToMultiByte(cp, 0, src, -1, NULL, 0, NULL, NULL);
    if (needed <= 0) {
        if (dst) {
            dst[0] = '\0';
        }

        ucrt_set_errno_val(U_EILSEQ);
        return U_EILSEQ;
    }

    full_len = (size_t)(needed - 1);

    if (!dst) {
        if (pRetVal) {
            *pRetVal = full_len + 1;
        }

        return 0;
    }

    dst[0] = '\0';
    trunc = (maxcount == (size_t)-1);
    to_copy = trunc ? full_len : (full_len < maxcount ? full_len : maxcount);

    if (to_copy + 1 <= dstsz) {
        if (to_copy == full_len) {
            int r = WideCharToMultiByte(cp, 0, src, -1, dst, needed, NULL, NULL);
            if (r <= 0) {
                dst[0] = '\0';
                ucrt_set_errno_val(U_EILSEQ);
                return U_EILSEQ;
            }
        } else {
            size_t r = ucrt_wcstombs(dst, src, to_copy);
            if (r == (size_t)-1) {
                dst[0] = '\0';
                return U_EILSEQ;
            }

            dst[to_copy] = '\0';
        }

        if (pRetVal) {
            *pRetVal = to_copy + 1;
        }

        return 0;
    }

    if (trunc) {
        size_t copy_n = dstsz - 1;
        if (copy_n > 0) {
            size_t r = ucrt_wcstombs(dst, src, copy_n);
            if (r == (size_t)-1) {
                dst[0] = '\0';
                return U_EILSEQ;
            }
        }

        dst[copy_n] = '\0';

        if (pRetVal) {
            *pRetVal = dstsz;
        }

        return U_STRUNCATE;
    }

    dst[0] = '\0';
    return ucrt_inv_param(U_ERANGE);
}

static size_t ucrt_utf8_decode_one(wchar_t *pwc, const char *s, size_t n)
{
    unsigned char b0 = (unsigned char)s[0];
    if (b0 < 0x80u) {
        if (pwc) {
            *pwc = (wchar_t)b0;
        }

        return (b0 == 0) ? 0 : 1;
    }

    if ((b0 & 0xE0u) == 0xC0u) {
        uint32_t cp;

        if (n < 2) {
            return (size_t)-2;
        }

        if (((unsigned char)s[1] & 0xC0u) != 0x80u) {
            return (size_t)-1;
        }

        cp = ((uint32_t)(b0 & 0x1Fu) << 6) | (uint32_t)((unsigned char)s[1] & 0x3Fu);
        if (cp < 0x80u) {
            return (size_t)-1;
        }

        if (pwc) {
            *pwc = (wchar_t)cp;
        }

        return 2;
    }

    if ((b0 & 0xF0u) == 0xE0u) {
        uint32_t cp;

        if (n < 3) {
            return (size_t)-2;
        }

        if (((unsigned char)s[1] & 0xC0u) != 0x80u || ((unsigned char)s[2] & 0xC0u) != 0x80u) {
            return (size_t)-1;
        }

        cp = ((uint32_t)(b0 & 0x0Fu) << 12) | ((uint32_t)((unsigned char)s[1] & 0x3Fu) << 6) |
             (uint32_t)((unsigned char)s[2] & 0x3Fu);
        if (cp < 0x800u || (cp >= HIGH_SURROGATE_START && cp <= LOW_SURROGATE_END)) {
            return (size_t)-1;
        }

        if (pwc) {
            *pwc = (wchar_t)cp;
        }

        return 3;
    }

    return (size_t)-1;
}

int __cdecl ucrt_mbtowc(wchar_t *pwc, const char *s, size_t n)
{
    UINT cp;
    wchar_t wc = 0;

    if (!s) {
        return 0;
    }

    if (n == 0) {
        return 0;
    }

    if (*s == '\0') {
        if (pwc) {
            *pwc = L'\0';
        }

        return 0;
    }

    cp = ucrt_active_cp();
    if (cp == CP_UTF8) {
        size_t r = ucrt_utf8_decode_one(pwc, s, n);
        if (r == (size_t)-1 || r == (size_t)-2) {
            ucrt_set_errno_val(U_EILSEQ);
            return -1;
        }

        return (int)r;
    }

    if ((unsigned char)s[0] < 0x80u) {
        if (pwc) {
            *pwc = (wchar_t)(unsigned char)s[0];
        }

        return 1;
    }

    if (MultiByteToWideChar(cp, 0, s, 1, &wc, 1) == 1) {
        if (pwc) {
            *pwc = wc;
        }

        return 1;
    }

    if (n >= 2 && MultiByteToWideChar(cp, 0, s, 2, &wc, 1) == 1) {
        if (pwc) {
            *pwc = wc;
        }

        return 2;
    }

    ucrt_set_errno_val(U_EILSEQ);
    return -1;
}

int __cdecl ucrt_wctomb(char *s, wchar_t wc)
{
    UINT cp;
    int r;

    if (!s) {
        return 0;
    }

    if ((uint16_t)wc < 0x80u) {
        s[0] = (char)wc;
        return 1;
    }

    cp = ucrt_active_cp();

    r = WideCharToMultiByte(cp, 0, &wc, 1, s, 4, NULL, NULL);
    if (r <= 0) {
        ucrt_set_errno_val(U_EILSEQ);
        return -1;
    }

    return r;
}

size_t __cdecl ucrt_mbrtowc(wchar_t *pwc, const char *s, size_t n, ucrt_mbstate_t *ps)
{
    UINT cp;
    int r;

    if (ps) {
        *ps = 0;
    }

    if (!s) {
        return 0;
    }

    if (n == 0) {
        return (size_t)-2;
    }

    if (*s == '\0') {
        if (pwc) {
            *pwc = L'\0';
        }

        return 0;
    }

    cp = ucrt_active_cp();
    if (cp == CP_UTF8) {
        size_t ur = ucrt_utf8_decode_one(pwc, s, n);
        if (ur == (size_t)-1) {
            ucrt_set_errno_val(U_EILSEQ);
        }

        return ur;
    }

    r = ucrt_mbtowc(pwc, s, n);
    if (r < 0) {
        return (size_t)-1;
    }

    return (size_t)r;
}

size_t __cdecl ucrt_wcrtomb(char *s, wchar_t wc, ucrt_mbstate_t *ps)
{
    int r;

    if (ps) {
        *ps = 0;
    }

    if (!s) {
        return 1;
    }

    r = ucrt_wctomb(s, wc);
    if (r < 0) {
        return (size_t)-1;
    }

    return (size_t)r;
}

size_t __cdecl ucrt_mbsrtowcs(wchar_t *dst, const char **src, size_t len, ucrt_mbstate_t *ps)
{
    const char *p;
    size_t count = 0;

    if (!src || !*src) {
        ucrt_set_errno_val(U_EINVAL);
        return (size_t)-1;
    }

    if (ps) {
        *ps = 0;
    }

    p = *src;
    while (!dst || count < len) {
        wchar_t wc = 0;
        size_t max_bytes = 4;
        size_t rem = 0;
        size_t r;
        while (rem < max_bytes && p[rem] != '\0') {
            rem++;
        }

        if (rem < max_bytes) {
            rem++; /* include terminating NUL */
        }

        r = ucrt_mbrtowc(&wc, p, rem, ps);
        if (r == (size_t)-1 || r == (size_t)-2) {
            ucrt_set_errno_val(U_EILSEQ);

            if (dst) {
                *src = p;
            }

            return (size_t)-1;
        }

        if (r == 0) {
            if (dst) {
                dst[count] = L'\0';
                *src = NULL;
            }

            return count;
        }

        if (dst) {
            dst[count] = wc;
        }

        p += r;
        count++;
    }

    if (dst) {
        *src = p;
    }

    return count;
}

wchar_t *ucrt_a2w_alloc(const char *s)
{
    int n;
    wchar_t *w;

    if (!s) {
        return NULL;
    }

    n = MultiByteToWideChar(CP_ACP, 0, s, -1, NULL, 0);
    if (n > 0) {
        w = (wchar_t *)ucrt_malloc((size_t)n * sizeof(wchar_t));
        if (!w) {
            return NULL;
        }

        if (MultiByteToWideChar(CP_ACP, 0, s, -1, w, n) > 0) {
            return w;
        }

        ucrt_free(w);
    }

    {
        size_t len = ucrt_strlen(s);
        size_t i;

        w = (wchar_t *)ucrt_malloc((len + 1) * sizeof(wchar_t));
        if (!w) {
            return NULL;
        }

        for (i = 0; i <= len; i++) {
            w[i] = (wchar_t)(unsigned char)s[i];
        }
        return w;
    }
}

char *ucrt_w2a_alloc(const wchar_t *s)
{
    int n;
    char *a;

    if (!s) {
        return NULL;
    }

    n = WideCharToMultiByte(CP_ACP, 0, s, -1, NULL, 0, NULL, NULL);
    if (n > 0) {
        a = (char *)ucrt_malloc((size_t)n);
        if (!a) {
            return NULL;
        }

        if (WideCharToMultiByte(CP_ACP, 0, s, -1, a, n, NULL, NULL) > 0) {
            return a;
        }

        ucrt_free(a);
    }

    {
        size_t len = ucrt_wcslen(s);
        size_t i;

        a = (char *)ucrt_malloc(len + 1);
        if (!a) {
            return NULL;
        }

        for (i = 0; i <= len; i++) {
            a[i] = (s[i] < 0x80) ? (char)s[i] : '?';
        }
        return a;
    }
}

/* --------------------------------------------------- 6. Numeric conversions */

static __forceinline int ucrt_digit_val(unsigned int ch)
{
    if (ch >= '0' && ch <= '9') {
        return (int)(ch - '0');
    }

    if (ch >= 'a' && ch <= 'z') {
        return (int)(ch - 'a' + 10);
    }

    if (ch >= 'A' && ch <= 'Z') {
        return (int)(ch - 'A' + 10);
    }

    return -1;
}

static uint64_t ucrt_parse_uint_a(const char *s, char **endptr, int radix, int is_signed,
                                  uint64_t pos_limit, uint64_t neg_limit)
{
    const char *p;
    int neg = 0;
    int any = 0;
    int overflow = 0;
    uint64_t acc = 0;
    uint64_t cutoff;
    uint64_t cutlim;
    uint64_t limit;

    if (!s) {
        if (endptr) {
            *endptr = NULL;
        }

        ucrt_inv_param(U_EINVAL);
        return 0;
    }

    if (radix != 0 && (radix < 2 || radix > 36)) {
        if (endptr) {
            *endptr = (char *)s;
        }

        ucrt_set_errno_val(U_EINVAL);
        return 0;
    }

    p = s;
    while (ucrt_isspace((unsigned char)*p)) {
        p++;
    }

    if (*p == '-') {
        neg = 1;
        p++;
    } else if (*p == '+') {
        p++;
    }

    if (radix == 0) {
        if (p[0] == '0') {
            if ((p[1] == 'x' || p[1] == 'X') && ucrt_isxdigit((unsigned char)p[2])) {
                radix = 16;
                p += 2;
            } else {
                radix = 8;
            }
        } else {
            radix = 10;
        }
    } else if (radix == 16) {
        if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X') && ucrt_isxdigit((unsigned char)p[2])) {
            p += 2;
        }
    }

    limit = is_signed ? (neg ? neg_limit : pos_limit) : pos_limit;
    cutoff = limit / (uint64_t)radix;
    cutlim = limit % (uint64_t)radix;

    for (;;) {
        int d = ucrt_digit_val((unsigned char)*p);
        if (d < 0 || d >= radix) {
            break;
        }

        any = 1;

        if (!overflow) {
            if (acc > cutoff || (acc == cutoff && (uint64_t)d > cutlim)) {
                overflow = 1;
            } else {
                acc = acc * (uint64_t)radix + (uint64_t)d;
            }
        }

        p++;
    }

    if (!any) {
        if (endptr) {
            *endptr = (char *)s;
        }

        return 0;
    }

    if (endptr) {
        *endptr = (char *)p;
    }

    if (overflow) {
        ucrt_set_errno_val(U_ERANGE);

        if (is_signed) {
            return neg ? (0ULL - neg_limit) : pos_limit;
        }

        return pos_limit;
    }

    if (neg) {
        return 0ULL - acc;
    }

    return acc;
}

static uint64_t ucrt_parse_uint_w(const wchar_t *s, wchar_t **endptr, int radix, int is_signed,
                                  uint64_t pos_limit, uint64_t neg_limit)
{
    const wchar_t *p;
    int neg = 0;
    int any = 0;
    int overflow = 0;
    uint64_t acc = 0;
    uint64_t cutoff;
    uint64_t cutlim;
    uint64_t limit;

    if (!s) {
        if (endptr) {
            *endptr = NULL;
        }

        ucrt_inv_param(U_EINVAL);
        return 0;
    }

    if (radix != 0 && (radix < 2 || radix > 36)) {
        if (endptr) {
            *endptr = (wchar_t *)s;
        }

        ucrt_set_errno_val(U_EINVAL);
        return 0;
    }

    p = s;
    while (ucrt_iswspace((ucrt_wint_t)*p)) {
        p++;
    }

    if (*p == L'-') {
        neg = 1;
        p++;
    } else if (*p == L'+') {
        p++;
    }

    if (radix == 0) {
        if (p[0] == L'0') {
            if ((p[1] == L'x' || p[1] == L'X') && ucrt_iswxdigit((ucrt_wint_t)p[2])) {
                radix = 16;
                p += 2;
            } else {
                radix = 8;
            }
        } else {
            radix = 10;
        }
    } else if (radix == 16) {
        if (p[0] == L'0' && (p[1] == L'x' || p[1] == L'X') && ucrt_iswxdigit((ucrt_wint_t)p[2])) {
            p += 2;
        }
    }

    limit = is_signed ? (neg ? neg_limit : pos_limit) : pos_limit;
    cutoff = limit / (uint64_t)radix;
    cutlim = limit % (uint64_t)radix;

    for (;;) {
        int d = ucrt_digit_val((unsigned int)*p);
        if (d < 0 || d >= radix) {
            break;
        }

        any = 1;

        if (!overflow) {
            if (acc > cutoff || (acc == cutoff && (uint64_t)d > cutlim)) {
                overflow = 1;
            } else {
                acc = acc * (uint64_t)radix + (uint64_t)d;
            }
        }

        p++;
    }

    if (!any) {
        if (endptr) {
            *endptr = (wchar_t *)s;
        }

        return 0;
    }

    if (endptr) {
        *endptr = (wchar_t *)p;
    }

    if (overflow) {
        ucrt_set_errno_val(U_ERANGE);

        if (is_signed) {
            return neg ? (0ULL - neg_limit) : pos_limit;
        }

        return pos_limit;
    }

    if (neg) {
        return 0ULL - acc;
    }

    return acc;
}

long __cdecl ucrt_strtol(const char *s, char **endptr, int radix)
{
    uint64_t v = ucrt_parse_uint_a(s, endptr, radix, 1, LONG_MAX, 0x80000000ULL);
    return (long)(int32_t)v;
}

unsigned long __cdecl ucrt_strtoul(const char *s, char **endptr, int radix)
{
    uint64_t v = ucrt_parse_uint_a(s, endptr, radix, 0, ULONG_MAX, 0ULL);
    return (unsigned long)(uint32_t)v;
}

long long __cdecl ucrt_strtoll(const char *s, char **endptr, int radix)
{
    uint64_t v = ucrt_parse_uint_a(s, endptr, radix, 1, LLONG_MAX, 0x8000000000000000ULL);
    return (long long)v;
}

unsigned long long __cdecl ucrt_strtoull(const char *s, char **endptr, int radix)
{
    return (unsigned long long)ucrt_parse_uint_a(s, endptr, radix, 0, 0xFFFFFFFFFFFFFFFFULL, 0ULL);
}

int64_t __cdecl ucrt_strtoi64(const char *s, char **endptr, int radix)
{
    return (int64_t)ucrt_strtoll(s, endptr, radix);
}

uint64_t __cdecl ucrt_strtoui64(const char *s, char **endptr, int radix)
{
    return (uint64_t)ucrt_strtoull(s, endptr, radix);
}

long __cdecl ucrt_wcstol(const wchar_t *s, wchar_t **endptr, int radix)
{
    uint64_t v = ucrt_parse_uint_w(s, endptr, radix, 1, LONG_MAX, 0x80000000ULL);
    return (long)(int32_t)v;
}

unsigned long __cdecl ucrt_wcstoul(const wchar_t *s, wchar_t **endptr, int radix)
{
    uint64_t v = ucrt_parse_uint_w(s, endptr, radix, 0, ULONG_MAX, 0ULL);
    return (unsigned long)(uint32_t)v;
}

long long __cdecl ucrt_wcstoll(const wchar_t *s, wchar_t **endptr, int radix)
{
    uint64_t v = ucrt_parse_uint_w(s, endptr, radix, 1, LLONG_MAX, 0x8000000000000000ULL);
    return (long long)v;
}

unsigned long long __cdecl ucrt_wcstoull(const wchar_t *s, wchar_t **endptr, int radix)
{
    return (unsigned long long)ucrt_parse_uint_w(s, endptr, radix, 0, 0xFFFFFFFFFFFFFFFFULL, 0ULL);
}

int64_t __cdecl ucrt_wcstoi64(const wchar_t *s, wchar_t **endptr, int radix)
{
    return (int64_t)ucrt_wcstoll(s, endptr, radix);
}

uint64_t __cdecl ucrt_wcstoui64(const wchar_t *s, wchar_t **endptr, int radix)
{
    return (uint64_t)ucrt_wcstoull(s, endptr, radix);
}

int __cdecl ucrt_atoi(const char *s) { return (int)ucrt_strtol(s, NULL, 10); }

long __cdecl ucrt_atol(const char *s) { return ucrt_strtol(s, NULL, 10); }

long long __cdecl ucrt_atoll(const char *s) { return ucrt_strtoll(s, NULL, 10); }

double __cdecl ucrt_atof(const char *s) { return ucrt_strtod(s, NULL); }

int __cdecl ucrt_wtoi(const wchar_t *s) { return (int)ucrt_wcstol(s, NULL, 10); }

int64_t __cdecl ucrt_wtoi64(const wchar_t *s) { return ucrt_wcstoi64(s, NULL, 10); }

long __cdecl ucrt_wtol(const wchar_t *s) { return ucrt_wcstol(s, NULL, 10); }

/* --------------------------------------------------- Floating-point parsing */

typedef struct {
    uint64_t hi;
    uint64_t lo;
    int exp2;
} ucrt_fp128_t;

static __forceinline double ucrt_bits_to_f64(uint64_t u)
{
    union {
        uint64_t u;
        double d;
    } v;
    v.u = u;
    return v.d;
}

static __forceinline float ucrt_bits_to_f32(uint32_t u)
{
    union {
        uint32_t u;
        float f;
    } v;
    v.u = u;
    return v.f;
}

static ucrt_fp128_t ucrt_fp128_from_u64(uint64_t mant, int exp2_bias)
{
    ucrt_fp128_t r;
    unsigned long idx = 0;
    _BitScanReverse64(&idx, mant);
    r.hi = mant << (63u - idx);
    r.lo = 0;
    r.exp2 = (int)idx + 1 + exp2_bias;
    return r;
}

static ucrt_fp128_t ucrt_fp128_mul(ucrt_fp128_t a, ucrt_fp128_t b)
{
    ucrt_fp128_t r;
    uint64_t hh_hi, hh_lo;
    uint64_t hl_hi, hl_lo;
    uint64_t lh_hi, lh_lo;
    uint64_t ll_hi;
    uint64_t mid, lo, hi;
    uint64_t c1 = 0, c2 = 0;

    hh_lo = _umul128(a.hi, b.hi, &hh_hi);
    hl_lo = _umul128(a.hi, b.lo, &hl_hi);
    lh_lo = _umul128(a.lo, b.hi, &lh_hi);
    (void)_umul128(a.lo, b.lo, &ll_hi);

    mid = hl_lo;
    mid += lh_lo;

    if (mid < lh_lo) {
        c1++;
    }

    mid += ll_hi;

    if (mid < ll_hi) {
        c1++;
    }

    lo = hh_lo;
    lo += hl_hi;

    if (lo < hl_hi) {
        c2++;
    }

    lo += lh_hi;

    if (lo < lh_hi) {
        c2++;
    }

    lo += c1;

    if (lo < c1) {
        c2++;
    }

    hi = hh_hi + c2;
    r.exp2 = a.exp2 + b.exp2;

    if ((hi & (1ULL << 63)) == 0) {
        hi = (hi << 1) | (lo >> 63);
        lo = (lo << 1) | (mid >> 63);
        mid <<= 1;
        r.exp2--;
    }

    if (mid & (1ULL << 63)) {
        lo++;

        if (lo == 0) {
            hi++;

            if (hi == 0) {
                hi = 1ULL << 63;
                r.exp2++;
            }
        }
    }

    r.hi = hi;
    r.lo = lo;
    return r;
}

static ucrt_fp128_t ucrt_fp128_pow10(int exp10)
{
    ucrt_fp128_t res;
    ucrt_fp128_t base;
    unsigned int p;

    res.hi = 1ULL << 63;
    res.lo = 0;
    res.exp2 = 1;

    if (exp10 == 0) {
        return res;
    }

    if (exp10 > 0) {
        base.hi = 0xA000000000000000ULL;
        base.lo = 0;
        base.exp2 = 4;
        p = (unsigned int)exp10;
    } else {
        base.hi = 0xCCCCCCCCCCCCCCCCULL;
        base.lo = 0xCCCCCCCCCCCCCCCDULL;
        base.exp2 = -3;
        p = (unsigned int)(-exp10);
    }

    while (p > 0) {
        if (p & 1u) {
            res = ucrt_fp128_mul(res, base);
        }

        p >>= 1;

        if (p > 0) {
            base = ucrt_fp128_mul(base, base);
        }
    }
    return res;
}

static double ucrt_fp128_to_f64(ucrt_fp128_t v, int neg, int extra_sticky, int *out_range)
{
    uint64_t sign = neg ? (1ULL << 63) : 0ULL;
    int e = v.exp2 - 1;

    if (e >= -1022) {
        uint64_t sig = v.hi >> 11;
        int rb = (int)((v.hi >> 10) & 1ULL);

        int st = ((v.hi & 0x3FFULL) != 0) || (v.lo != 0) || (extra_sticky != 0);
        if (rb && (st || (sig & 1ULL))) {
            sig++;

            if (sig == (1ULL << 53)) {
                sig >>= 1;
                e++;
            }
        }

        if (e > 1023) {
            *out_range = 1;
            return ucrt_bits_to_f64(sign | (0x7FFULL << 52));
        }

        return ucrt_bits_to_f64(sign | ((uint64_t)(e + 1023) << 52) |
                                (sig & ((1ULL << 52) - 1ULL)));
    } else {
        int shift = 11 + (-1022 - e);
        if (shift > 64) {
            *out_range = 1;
            return ucrt_bits_to_f64(sign);
        } else if (shift == 64) {
            int rb = (int)(v.hi >> 63);
            int st = ((v.hi & ~(1ULL << 63)) != 0) || (v.lo != 0) || (extra_sticky != 0);
            uint64_t sig = (rb && st) ? 1ULL : 0ULL;
            *out_range = 1;
            return ucrt_bits_to_f64(sign | sig);
        } else {
            uint64_t sig = v.hi >> shift;
            int rb = (int)((v.hi >> (shift - 1)) & 1ULL);
            uint64_t mask = (1ULL << (shift - 1)) - 1ULL;

            int st = ((v.hi & mask) != 0) || (v.lo != 0) || (extra_sticky != 0);
            if (rb && (st || (sig & 1ULL))) {
                sig++;
            }

            if (sig == (1ULL << 52)) {
                return ucrt_bits_to_f64(sign | (1ULL << 52));
            }

            *out_range = 1;
            return ucrt_bits_to_f64(sign | sig);
        }
    }
}

static float ucrt_fp128_to_f32(ucrt_fp128_t v, int neg, int extra_sticky, int *out_range)
{
    uint32_t sign = neg ? (1u << 31) : 0u;
    int e = v.exp2 - 1;

    if (e >= -126) {
        uint64_t sig = v.hi >> 40;
        int rb = (int)((v.hi >> 39) & 1ULL);

        int st = ((v.hi & ((1ULL << 39) - 1ULL)) != 0) || (v.lo != 0) || (extra_sticky != 0);
        if (rb && (st || (sig & 1ULL))) {
            sig++;

            if (sig == (1ULL << 24)) {
                sig >>= 1;
                e++;
            }
        }

        if (e > 127) {
            *out_range = 1;
            return ucrt_bits_to_f32(sign | (0xFFu << 23));
        }

        return ucrt_bits_to_f32(sign | ((uint32_t)(e + 127) << 23) | ((uint32_t)sig & 0x7FFFFFu));
    } else {
        int shift = 40 + (-126 - e);
        if (shift > 64) {
            *out_range = 1;
            return ucrt_bits_to_f32(sign);
        } else if (shift == 64) {
            int rb = (int)(v.hi >> 63);
            int st = ((v.hi & ~(1ULL << 63)) != 0) || (v.lo != 0) || (extra_sticky != 0);
            uint32_t sig = (rb && st) ? 1u : 0u;
            *out_range = 1;
            return ucrt_bits_to_f32(sign | sig);
        } else {
            uint64_t sig = v.hi >> shift;
            int rb = (int)((v.hi >> (shift - 1)) & 1ULL);
            uint64_t mask = (1ULL << (shift - 1)) - 1ULL;

            int st = ((v.hi & mask) != 0) || (v.lo != 0) || (extra_sticky != 0);
            if (rb && (st || (sig & 1ULL))) {
                sig++;
            }

            if (sig == (1ULL << 23)) {
                return ucrt_bits_to_f32(sign | (1u << 23));
            }

            *out_range = 1;
            return ucrt_bits_to_f32(sign | (uint32_t)sig);
        }
    }
}

/* Exact IEEE-754 double powers of 10 from 10^0 to 10^22 */
static const double g_ucrt_pow10_exact[23] = {1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,
                                              1e8,  1e9,  1e10, 1e11, 1e12, 1e13, 1e14, 1e15,
                                              1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};

typedef enum {
    UCRT_FP_NONE = 0,
    UCRT_FP_ZERO,
    UCRT_FP_INF,
    UCRT_FP_NAN,
    UCRT_FP_DEC,
    UCRT_FP_HEX
} ucrt_fp_kind_t;

typedef struct {
    ucrt_fp_kind_t kind;
    int neg;
    uint64_t mant;
    int ndigits;
    int exp; /* base-10 for DEC, base-2 for HEX */
    int sticky;
} ucrt_fp_parsed_t;

static int ucrt_match_ci_a(const char *p, const char *lit)
{
    while (*lit) {
        if (ucrt_tolower((unsigned char)*p) != *lit) {
            return 0;
        }

        p++;
        lit++;
    }
    return 1;
}

static int ucrt_match_ci_w(const wchar_t *p, const char *lit)
{
    while (*lit) {
        if (ucrt_towlower((ucrt_wint_t)*p) != (ucrt_wint_t)(unsigned char)*lit) {
            return 0;
        }

        p++;
        lit++;
    }
    return 1;
}

static const char *ucrt_parse_fp_a(const char *s, ucrt_fp_parsed_t *out)
{
    const char *p = s;
    int any_digit = 0;

    ucrt_mzero(out, sizeof(*out));
    while (ucrt_isspace((unsigned char)*p)) {
        p++;
    }

    if (*p == '-') {
        out->neg = 1;
        p++;
    } else if (*p == '+') {
        p++;
    }

    /* INF / INFINITY */
    if (ucrt_match_ci_a(p, "inf")) {
        p += 3;

        if (ucrt_match_ci_a(p, "inity")) {
            p += 5;
        }

        out->kind = UCRT_FP_INF;
        return p;
    }

    /* NAN / NAN(...) */
    if (ucrt_match_ci_a(p, "nan")) {
        p += 3;

        if (*p == '(') {
            const char *q = p + 1;
            while (ucrt_isalnum((unsigned char)*q) || *q == '_') {
                q++;
            }

            if (*q == ')') {
                p = q + 1;
            }
        }

        out->kind = UCRT_FP_NAN;
        return p;
    }

    /* Hexadecimal floating-point: 0x... */
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X') &&
        (ucrt_isxdigit((unsigned char)p[2]) ||
         (p[2] == '.' && ucrt_isxdigit((unsigned char)p[3])))) {
        int exp2 = 0;
        int seen_dot = 0;
        p += 2;
        for (;;) {
            if (*p == '.' && !seen_dot) {
                seen_dot = 1;
                p++;
                continue;
            }

            if (!ucrt_isxdigit((unsigned char)*p)) {
                break;
            }

            {
                int d = ucrt_digit_val((unsigned char)*p);
                any_digit = 1;

                if (out->mant == 0 && d == 0) {
                    if (seen_dot && exp2 > -1000000) {
                        exp2 -= 4;
                    }
                } else if ((out->mant & 0xF000000000000000ULL) == 0) {
                    out->mant = (out->mant << 4) | (uint64_t)d;

                    if (seen_dot) {
                        exp2 -= 4;
                    }
                } else {
                    if (d != 0) {
                        out->sticky = 1;
                    }

                    if (!seen_dot) {
                        exp2 += 4;
                    }
                }
            }
            p++;
        }

        if (*p == 'p' || *p == 'P') {
            const char *ep = p + 1;
            int eneg = 0;

            if (*ep == '-') {
                eneg = 1;
                ep++;
            } else if (*ep == '+') {
                ep++;
            }

            if (ucrt_isdigit((unsigned char)*ep)) {
                int ev = 0;
                while (ucrt_isdigit((unsigned char)*ep)) {
                    if (ev < 1000000) {
                        ev = ev * 10 + (*ep - '0');
                    }

                    ep++;
                }
                exp2 += eneg ? -ev : ev;
                p = ep;
            }
        }

        if (out->mant == 0) {
            out->kind = UCRT_FP_ZERO;
        } else {
            out->kind = UCRT_FP_HEX;
            out->exp = exp2;
        }

        return p;
    }

    /* Decimal floating-point */
    {
        int exp10 = 0;
        int seen_dot = 0;
        for (;;) {
            if (*p == '.' && !seen_dot) {
                seen_dot = 1;
                p++;
                continue;
            }

            if (!ucrt_isdigit((unsigned char)*p)) {
                break;
            }

            {
                int d = *p - '0';
                any_digit = 1;

                if (out->mant == 0 && d == 0) {
                    if (seen_dot && exp10 > -1000000) {
                        exp10--;
                    }
                } else if (out->ndigits < 19) {
                    out->mant = out->mant * 10ULL + (uint64_t)d;
                    out->ndigits++;

                    if (seen_dot) {
                        exp10--;
                    }
                } else {
                    if (d != 0) {
                        out->sticky = 1;
                    }

                    if (!seen_dot) {
                        exp10++;
                    }
                }
            }
            p++;
        }

        if (!any_digit) {
            out->kind = UCRT_FP_NONE;
            return s;
        }

        if (*p == 'e' || *p == 'E') {
            const char *ep = p + 1;
            int eneg = 0;

            if (*ep == '-') {
                eneg = 1;
                ep++;
            } else if (*ep == '+') {
                ep++;
            }

            if (ucrt_isdigit((unsigned char)*ep)) {
                int ev = 0;
                while (ucrt_isdigit((unsigned char)*ep)) {
                    if (ev < 1000000) {
                        ev = ev * 10 + (*ep - '0');
                    }

                    ep++;
                }
                exp10 += eneg ? -ev : ev;
                p = ep;
            }
        }

        if (out->mant == 0) {
            out->kind = UCRT_FP_ZERO;
        } else {
            out->kind = UCRT_FP_DEC;
            out->exp = exp10;
        }

        return p;
    }
}

static const wchar_t *ucrt_parse_fp_w(const wchar_t *s, ucrt_fp_parsed_t *out)
{
    const wchar_t *p = s;
    int any_digit = 0;

    ucrt_mzero(out, sizeof(*out));
    while (ucrt_iswspace((ucrt_wint_t)*p)) {
        p++;
    }

    if (*p == L'-') {
        out->neg = 1;
        p++;
    } else if (*p == L'+') {
        p++;
    }

    if (ucrt_match_ci_w(p, "inf")) {
        p += 3;

        if (ucrt_match_ci_w(p, "inity")) {
            p += 5;
        }

        out->kind = UCRT_FP_INF;
        return p;
    }

    if (ucrt_match_ci_w(p, "nan")) {
        p += 3;

        if (*p == L'(') {
            const wchar_t *q = p + 1;
            while (ucrt_iswalnum((ucrt_wint_t)*q) || *q == L'_') {
                q++;
            }

            if (*q == L')') {
                p = q + 1;
            }
        }

        out->kind = UCRT_FP_NAN;
        return p;
    }

    if (p[0] == L'0' && (p[1] == L'x' || p[1] == L'X') &&
        (ucrt_iswxdigit((ucrt_wint_t)p[2]) ||
         (p[2] == L'.' && ucrt_iswxdigit((ucrt_wint_t)p[3])))) {
        int exp2 = 0;
        int seen_dot = 0;
        p += 2;
        for (;;) {
            if (*p == L'.' && !seen_dot) {
                seen_dot = 1;
                p++;
                continue;
            }

            if (!ucrt_iswxdigit((ucrt_wint_t)*p)) {
                break;
            }

            {
                int d = ucrt_digit_val((unsigned int)*p);
                any_digit = 1;

                if (out->mant == 0 && d == 0) {
                    if (seen_dot && exp2 > -1000000) {
                        exp2 -= 4;
                    }
                } else if ((out->mant & 0xF000000000000000ULL) == 0) {
                    out->mant = (out->mant << 4) | (uint64_t)d;

                    if (seen_dot) {
                        exp2 -= 4;
                    }
                } else {
                    if (d != 0) {
                        out->sticky = 1;
                    }

                    if (!seen_dot) {
                        exp2 += 4;
                    }
                }
            }
            p++;
        }

        if (*p == L'p' || *p == L'P') {
            const wchar_t *ep = p + 1;
            int eneg = 0;

            if (*ep == L'-') {
                eneg = 1;
                ep++;
            } else if (*ep == L'+') {
                ep++;
            }

            if (ucrt_iswdigit((ucrt_wint_t)*ep)) {
                int ev = 0;
                while (ucrt_iswdigit((ucrt_wint_t)*ep)) {
                    if (ev < 1000000) {
                        ev = ev * 10 + (int)(*ep - L'0');
                    }

                    ep++;
                }
                exp2 += eneg ? -ev : ev;
                p = ep;
            }
        }

        if (out->mant == 0) {
            out->kind = UCRT_FP_ZERO;
        } else {
            out->kind = UCRT_FP_HEX;
            out->exp = exp2;
        }

        return p;
    }

    {
        int exp10 = 0;
        int seen_dot = 0;
        for (;;) {
            if (*p == L'.' && !seen_dot) {
                seen_dot = 1;
                p++;
                continue;
            }

            if (!ucrt_iswdigit((ucrt_wint_t)*p)) {
                break;
            }

            {
                int d = (int)(*p - L'0');
                any_digit = 1;

                if (out->mant == 0 && d == 0) {
                    if (seen_dot && exp10 > -1000000) {
                        exp10--;
                    }
                } else if (out->ndigits < 19) {
                    out->mant = out->mant * 10ULL + (uint64_t)d;
                    out->ndigits++;

                    if (seen_dot) {
                        exp10--;
                    }
                } else {
                    if (d != 0) {
                        out->sticky = 1;
                    }

                    if (!seen_dot) {
                        exp10++;
                    }
                }
            }
            p++;
        }

        if (!any_digit) {
            out->kind = UCRT_FP_NONE;
            return s;
        }

        if (*p == L'e' || *p == L'E') {
            const wchar_t *ep = p + 1;
            int eneg = 0;

            if (*ep == L'-') {
                eneg = 1;
                ep++;
            } else if (*ep == L'+') {
                ep++;
            }

            if (ucrt_iswdigit((ucrt_wint_t)*ep)) {
                int ev = 0;
                while (ucrt_iswdigit((ucrt_wint_t)*ep)) {
                    if (ev < 1000000) {
                        ev = ev * 10 + (int)(*ep - L'0');
                    }

                    ep++;
                }
                exp10 += eneg ? -ev : ev;
                p = ep;
            }
        }

        if (out->mant == 0) {
            out->kind = UCRT_FP_ZERO;
        } else {
            out->kind = UCRT_FP_DEC;
            out->exp = exp10;
        }

        return p;
    }
}

static double ucrt_eval_f64(const ucrt_fp_parsed_t *fp)
{
    uint64_t sign = fp->neg ? (1ULL << 63) : 0ULL;
    int range = 0;
    double res;

    switch (fp->kind) {
    case UCRT_FP_NONE: return 0.0;
    case UCRT_FP_ZERO: return ucrt_bits_to_f64(sign);
    case UCRT_FP_INF: return ucrt_bits_to_f64(sign | (0x7FFULL << 52));
    case UCRT_FP_NAN: return ucrt_bits_to_f64(sign | 0x7FF8000000000000ULL);
    case UCRT_FP_HEX: {
        ucrt_fp128_t v;

        if (fp->exp > 2000) {
            ucrt_set_errno_val(U_ERANGE);
            return ucrt_bits_to_f64(sign | (0x7FFULL << 52));
        }

        if (fp->exp < -2000) {
            ucrt_set_errno_val(U_ERANGE);
            return ucrt_bits_to_f64(sign);
        }

        v = ucrt_fp128_from_u64(fp->mant, fp->exp);
        res = ucrt_fp128_to_f64(v, fp->neg, fp->sticky, &range);

        if (range) {
            ucrt_set_errno_val(U_ERANGE);
        }

        return res;
    }
    case UCRT_FP_DEC: {
        int mag = fp->exp + fp->ndigits - 1;
        if (mag > DBL_MAX_10_EXP + 1) {
            ucrt_set_errno_val(U_ERANGE);
            return ucrt_bits_to_f64(sign | (0x7FFULL << 52));
        }

        if (mag < -326) {
            ucrt_set_errno_val(U_ERANGE);
            return ucrt_bits_to_f64(sign);
        }

        /* Fast exact IEEE-754 path when both mantissa and 10^|exp| are exact */
        if (!fp->sticky && fp->mant <= (1ULL << 53) && fp->exp >= -22 && fp->exp <= 22) {
            double d = (double)fp->mant;

            if (fp->exp > 0) {
                d *= g_ucrt_pow10_exact[fp->exp];
            } else if (fp->exp < 0) {
                d /= g_ucrt_pow10_exact[-fp->exp];
            }

            return fp->neg ? -d : d;
        }

        {
            ucrt_fp128_t vm = ucrt_fp128_from_u64(fp->mant, 0);
            ucrt_fp128_t vp = ucrt_fp128_pow10(fp->exp);
            ucrt_fp128_t v = ucrt_fp128_mul(vm, vp);
            res = ucrt_fp128_to_f64(v, fp->neg, fp->sticky, &range);

            if (range) {
                ucrt_set_errno_val(U_ERANGE);
            }

            return res;
        }
    }
    default: return 0.0;
    }
}

static float ucrt_eval_f32(const ucrt_fp_parsed_t *fp)
{
    uint32_t sign = fp->neg ? (1u << 31) : 0u;
    int range = 0;
    float res;

    switch (fp->kind) {
    case UCRT_FP_NONE: return 0.0f;
    case UCRT_FP_ZERO: return ucrt_bits_to_f32(sign);
    case UCRT_FP_INF: return ucrt_bits_to_f32(sign | (0xFFu << 23));
    case UCRT_FP_NAN: return ucrt_bits_to_f32(sign | 0x7FC00000u);
    case UCRT_FP_HEX: {
        ucrt_fp128_t v;

        if (fp->exp > 500) {
            ucrt_set_errno_val(U_ERANGE);
            return ucrt_bits_to_f32(sign | (0xFFu << 23));
        }

        if (fp->exp < -500) {
            ucrt_set_errno_val(U_ERANGE);
            return ucrt_bits_to_f32(sign);
        }

        v = ucrt_fp128_from_u64(fp->mant, fp->exp);
        res = ucrt_fp128_to_f32(v, fp->neg, fp->sticky, &range);

        if (range) {
            ucrt_set_errno_val(U_ERANGE);
        }

        return res;
    }
    case UCRT_FP_DEC: {
        int mag = fp->exp + fp->ndigits - 1;
        if (mag > FLT_MAX_10_EXP + 1) {
            ucrt_set_errno_val(U_ERANGE);
            return ucrt_bits_to_f32(sign | (0xFFu << 23));
        }

        if (mag < -47) {
            ucrt_set_errno_val(U_ERANGE);
            return ucrt_bits_to_f32(sign);
        }

        {
            ucrt_fp128_t vm = ucrt_fp128_from_u64(fp->mant, 0);
            ucrt_fp128_t vp = ucrt_fp128_pow10(fp->exp);
            ucrt_fp128_t v = ucrt_fp128_mul(vm, vp);
            res = ucrt_fp128_to_f32(v, fp->neg, fp->sticky, &range);

            if (range) {
                ucrt_set_errno_val(U_ERANGE);
            }

            return res;
        }
    }
    default: return 0.0f;
    }
}

double __cdecl ucrt_strtod(const char *s, char **endptr)
{
    ucrt_fp_parsed_t fp;
    const char *end;

    if (!s) {
        if (endptr) {
            *endptr = NULL;
        }

        ucrt_inv_param(U_EINVAL);
        return 0.0;
    }

    end = ucrt_parse_fp_a(s, &fp);

    if (endptr) {
        *endptr = (char *)end;
    }

    return ucrt_eval_f64(&fp);
}

float __cdecl ucrt_strtof(const char *s, char **endptr)
{
    ucrt_fp_parsed_t fp;
    const char *end;

    if (!s) {
        if (endptr) {
            *endptr = NULL;
        }

        ucrt_inv_param(U_EINVAL);
        return 0.0f;
    }

    end = ucrt_parse_fp_a(s, &fp);

    if (endptr) {
        *endptr = (char *)end;
    }

    return ucrt_eval_f32(&fp);
}

double __cdecl ucrt_wcstod(const wchar_t *s, wchar_t **endptr)
{
    ucrt_fp_parsed_t fp;
    const wchar_t *end;

    if (!s) {
        if (endptr) {
            *endptr = NULL;
        }

        ucrt_inv_param(U_EINVAL);
        return 0.0;
    }

    end = ucrt_parse_fp_w(s, &fp);

    if (endptr) {
        *endptr = (wchar_t *)end;
    }

    return ucrt_eval_f64(&fp);
}

float __cdecl ucrt_wcstof(const wchar_t *s, wchar_t **endptr)
{
    ucrt_fp_parsed_t fp;
    const wchar_t *end;

    if (!s) {
        if (endptr) {
            *endptr = NULL;
        }

        ucrt_inv_param(U_EINVAL);
        return 0.0f;
    }

    end = ucrt_parse_fp_w(s, &fp);

    if (endptr) {
        *endptr = (wchar_t *)end;
    }

    return ucrt_eval_f32(&fp);
}

/* --------------------------------------------------- Integer formatting */

static const char g_ucrt_digits[36] = "0123456789abcdefghijklmnopqrstuvwxyz";

static errno_t ucrt_fmt_u64_a(uint64_t val, int neg, char *buf, size_t bufsz, int radix)
{
    char tmp[66];
    size_t len = 0;
    size_t pos = 0;
    size_t i;

    if (!buf || bufsz == 0) {
        return ucrt_inv_param(U_EINVAL);
    }

    if (radix < 2 || radix > 36) {
        buf[0] = '\0';
        return ucrt_inv_param(U_EINVAL);
    }

    do {
        tmp[len++] = g_ucrt_digits[val % (uint64_t)radix];
        val /= (uint64_t)radix;
    } while (val != 0);

    if ((size_t)(neg ? 1 : 0) + len + 1 > bufsz) {
        buf[0] = '\0';
        return ucrt_inv_param(U_ERANGE);
    }

    if (neg) {
        buf[pos++] = '-';
    }

    for (i = 0; i < len; i++) {
        buf[pos++] = tmp[len - 1 - i];
    }
    buf[pos] = '\0';
    return 0;
}

static errno_t ucrt_fmt_u64_w(uint64_t val, int neg, wchar_t *buf, size_t bufsz, int radix)
{
    wchar_t tmp[66];
    size_t len = 0;
    size_t pos = 0;
    size_t i;

    if (!buf || bufsz == 0) {
        return ucrt_inv_param(U_EINVAL);
    }

    if (radix < 2 || radix > 36) {
        buf[0] = L'\0';
        return ucrt_inv_param(U_EINVAL);
    }

    do {
        tmp[len++] = (wchar_t)(unsigned char)g_ucrt_digits[val % (uint64_t)radix];
        val /= (uint64_t)radix;
    } while (val != 0);

    if ((size_t)(neg ? 1 : 0) + len + 1 > bufsz) {
        buf[0] = L'\0';
        return ucrt_inv_param(U_ERANGE);
    }

    if (neg) {
        buf[pos++] = L'-';
    }

    for (i = 0; i < len; i++) {
        buf[pos++] = tmp[len - 1 - i];
    }
    buf[pos] = L'\0';
    return 0;
}

errno_t __cdecl ucrt_itoa_s(int val, char *buf, size_t bufsz, int radix)
{
    if (radix == 10 && val < 0) {
        return ucrt_fmt_u64_a((uint64_t)(-(int64_t)val), 1, buf, bufsz, radix);
    }

    return ucrt_fmt_u64_a((uint64_t)(uint32_t)val, 0, buf, bufsz, radix);
}

char *__cdecl ucrt_itoa(int val, char *buf, int radix)
{
    if (radix == 10 && val < 0) {
        ucrt_fmt_u64_a((uint64_t)(-(int64_t)val), 1, buf, 66, radix);
    } else {
        ucrt_fmt_u64_a((uint64_t)(uint32_t)val, 0, buf, 66, radix);
    }

    return buf;
}

errno_t __cdecl ucrt_ltoa_s(long val, char *buf, size_t bufsz, int radix)
{
    if (radix == 10 && val < 0) {
        return ucrt_fmt_u64_a((uint64_t)(-(int64_t)val), 1, buf, bufsz, radix);
    }

    return ucrt_fmt_u64_a((uint64_t)(uint32_t)val, 0, buf, bufsz, radix);
}

char *__cdecl ucrt_ltoa(long val, char *buf, int radix)
{
    if (radix == 10 && val < 0) {
        ucrt_fmt_u64_a((uint64_t)(-(int64_t)val), 1, buf, 66, radix);
    } else {
        ucrt_fmt_u64_a((uint64_t)(uint32_t)val, 0, buf, 66, radix);
    }

    return buf;
}

errno_t __cdecl ucrt_ultoa_s(unsigned long val, char *buf, size_t bufsz, int radix)
{
    return ucrt_fmt_u64_a((uint64_t)(uint32_t)val, 0, buf, bufsz, radix);
}

char *__cdecl ucrt_ultoa(unsigned long val, char *buf, int radix)
{
    ucrt_fmt_u64_a((uint64_t)(uint32_t)val, 0, buf, 66, radix);
    return buf;
}

errno_t __cdecl ucrt_i64toa_s(int64_t val, char *buf, size_t bufsz, int radix)
{
    if (radix == 10 && val < 0) {
        return ucrt_fmt_u64_a(0ULL - (uint64_t)val, 1, buf, bufsz, radix);
    }

    return ucrt_fmt_u64_a((uint64_t)val, 0, buf, bufsz, radix);
}

char *__cdecl ucrt_i64toa(int64_t val, char *buf, int radix)
{
    if (radix == 10 && val < 0) {
        ucrt_fmt_u64_a(0ULL - (uint64_t)val, 1, buf, 66, radix);
    } else {
        ucrt_fmt_u64_a((uint64_t)val, 0, buf, 66, radix);
    }

    return buf;
}

errno_t __cdecl ucrt_ui64toa_s(uint64_t val, char *buf, size_t bufsz, int radix)
{
    return ucrt_fmt_u64_a(val, 0, buf, bufsz, radix);
}

char *__cdecl ucrt_ui64toa(uint64_t val, char *buf, int radix)
{
    ucrt_fmt_u64_a(val, 0, buf, 66, radix);
    return buf;
}

errno_t __cdecl ucrt_itow_s(int val, wchar_t *buf, size_t bufsz, int radix)
{
    if (radix == 10 && val < 0) {
        return ucrt_fmt_u64_w((uint64_t)(-(int64_t)val), 1, buf, bufsz, radix);
    }

    return ucrt_fmt_u64_w((uint64_t)(uint32_t)val, 0, buf, bufsz, radix);
}

errno_t __cdecl ucrt_ultow_s(unsigned long val, wchar_t *buf, size_t bufsz, int radix)
{
    return ucrt_fmt_u64_w((uint64_t)(uint32_t)val, 0, buf, bufsz, radix);
}

wchar_t *__cdecl ucrt_ultow(unsigned long val, wchar_t *buf, int radix)
{
    ucrt_fmt_u64_w((uint64_t)(uint32_t)val, 0, buf, 66, radix);
    return buf;
}

errno_t __cdecl ucrt_ui64tow_s(uint64_t val, wchar_t *buf, size_t bufsz, int radix)
{
    return ucrt_fmt_u64_w(val, 0, buf, bufsz, radix);
}

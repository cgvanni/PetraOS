/* nls32.c -- kernel32 code pages, locale/NLS, string classification, and
 * FILETIME / time zone functions needed by the MSVC C/C++ runtime.
 *
 * Implements a C / en-US (Latin-1 / CP1252 / UTF-8) locale with UTC+0 time
 * zone. Every user pointer is validated via w32_uok() before access.
 */
#include "pe.h"

#define ERROR_INVALID_FLAGS 1004

#define CT_CTYPE1 1
#define CT_CTYPE2 2
#define CT_CTYPE3 4

#define C1_UPPER   0x0001u
#define C1_LOWER   0x0002u
#define C1_DIGIT   0x0004u
#define C1_SPACE   0x0008u
#define C1_PUNCT   0x0010u
#define C1_CNTRL   0x0020u
#define C1_BLANK   0x0040u
#define C1_XDIGIT  0x0080u
#define C1_ALPHA   0x0100u
#define C1_DEFINED 0x0200u

#define LCMAP_LOWERCASE 0x00000100u
#define LCMAP_UPPERCASE 0x00000200u
#define LCMAP_SORTKEY   0x00000400u

#define LOCALE_RETURN_NUMBER 0x20000000u

#define MAX_NLS_STR 0x100000u

static u64 fail(u32 e)
{
    w32_set_err(e);
    return 0;
}

/* ----------------------------------------------------------- code pages */

u64 GetACP(u64 *a)
{
    (void)a;
    return 1252;
}
u64 GetOEMCP(u64 *a)
{
    (void)a;
    return 437;
}
u64 AreFileApisANSI(u64 *a)
{
    (void)a;
    return 1;
}

u64 IsValidCodePage(u64 *a)
{
    u32 cp = (u32)a[0];
    return cp == 437 || cp == 850 || cp == 1252 || cp == 20127 || cp == 28591 || cp == CP_UTF8;
}

/* CPINFO: u32 MaxCharSize, u8 DefaultChar[2], u8 LeadByte[12] = 20 bytes. */
u64 GetCPInfo(u64 *a)
{
    u32 cp = (u32)a[0];
    u8 info[20];

    if (cp == CP_ACP) {
        cp = 1252;
    } else if (cp == CP_OEMCP) {
        cp = 437;
    }

    if (!w32_uok(a[1], sizeof info, 1)) {
        return fail(ERROR_NOACCESS);
    }

    memset(info, 0, sizeof info);
    *(u32 *)info = (cp == CP_UTF8) ? 4u : 1u;
    info[4] = '?';
    memcpy((void *)a[1], info, sizeof info);
    return 1;
}

/* CPINFOEXW: 24-byte header + WCHAR CodePageName[260] = 544 bytes. */
u64 GetCPInfoExW(u64 *a)
{
    u32 cp = (u32)a[0];
    const char *name;
    u8 info[544];

    if (cp == CP_ACP || cp == CP_THREAD_ACP) {
        cp = 1252;
    } else if (cp == CP_OEMCP) {
        cp = 437;
    }

    if (!a[2] || !w32_uok(a[2], sizeof info, 1)) {
        return fail(ERROR_NOACCESS);
    }

    memset(info, 0, sizeof info);
    *(u32 *)(info + 0) = (cp == CP_UTF8) ? 4u : 1u;
    info[4] = '?';
    *(u16 *)(info + 18) = '?';
    *(u32 *)(info + 20) = cp;

    if (cp == CP_UTF8) {
        name = "65001 (UTF-8)";
    } else if (cp == 437) {
        name = "437   (OEM - United States)";
    } else {
        name = "1252  (ANSI - Latin I)";
    }

    for (usize i = 0; name[i] && i < MAX_PATH - 1; i++) {
        *(u16 *)(info + 24 + i * 2) = (u8)name[i];
    }
    memcpy((void *)a[2], info, sizeof info);
    return 1;
}

/* ----------------------------------------------------- character types */

static u16 ctype1_of(u16 c)
{
    if (c < 0x20 || c == 0x7F) {
        u16 f = C1_CNTRL | C1_DEFINED;

        if (c == '\t') {
            f |= C1_SPACE | C1_BLANK;
        } else if (c == '\n' || c == '\v' || c == '\f' || c == '\r') {
            f |= C1_SPACE;
        }

        return f;
    }

    if (c == ' ') {
        return C1_SPACE | C1_BLANK | C1_DEFINED;
    }

    if (c >= '0' && c <= '9') {
        return C1_DIGIT | C1_XDIGIT | C1_DEFINED;
    }

    if (c >= 'A' && c <= 'Z') {
        return (u16)(C1_UPPER | C1_ALPHA | C1_DEFINED | (c <= 'F' ? C1_XDIGIT : 0));
    }

    if (c >= 'a' && c <= 'z') {
        return (u16)(C1_LOWER | C1_ALPHA | C1_DEFINED | (c <= 'f' ? C1_XDIGIT : 0));
    }

    if (c < 0x7F) {
        return C1_PUNCT | C1_DEFINED;
    }

    if (c >= 0xC0 && c <= 0xD6) {
        return C1_UPPER | C1_ALPHA | C1_DEFINED;
    }

    if (c >= 0xD8 && c <= 0xDE) {
        return C1_UPPER | C1_ALPHA | C1_DEFINED;
    }

    if (c >= 0xDF && c <= 0xF6) {
        return C1_LOWER | C1_ALPHA | C1_DEFINED;
    }

    if (c >= 0xF8 && c <= 0xFF) {
        return C1_LOWER | C1_ALPHA | C1_DEFINED;
    }

    if (c == 0xA0) {
        return C1_SPACE | C1_BLANK | C1_DEFINED;
    }

    return c < 0x100 ? (u16)(C1_PUNCT | C1_DEFINED) : C1_DEFINED;
}

static u16 to_lower_w(u16 c)
{
    if (c >= 'A' && c <= 'Z') {
        return (u16)(c + 32);
    }

    if ((c >= 0xC0 && c <= 0xD6) || (c >= 0xD8 && c <= 0xDE)) {
        return (u16)(c + 32);
    }

    return c;
}

static u16 to_upper_w(u16 c)
{
    if (c >= 'a' && c <= 'z') {
        return (u16)(c - 32);
    }

    if ((c >= 0xE0 && c <= 0xF6) || (c >= 0xF8 && c <= 0xFE)) {
        return (u16)(c - 32);
    }

    return c;
}

static i64 wstr_len_n(u64 p, i32 cch, int incl_nul)
{
    if (!p) {
        return -1;
    }

    if (cch >= 0) {
        if ((u32)cch > MAX_NLS_STR) {
            return -1;
        }

        return w32_uok(p, (u64)(u32)cch * 2, 0) ? (i64)(u32)cch : -1;
    }

    for (u64 i = 0; i < MAX_NLS_STR; i++) {
        if (!w32_uok(p + i * 2, 2, 0)) {
            return -1;
        }

        if (!*(const u16 *)(p + i * 2)) {
            return (i64)(i + (incl_nul ? 1 : 0));
        }
    }
    return -1;
}

static i64 astr_len_n(u64 p, i32 cb, int incl_nul)
{
    if (!p) {
        return -1;
    }

    if (cb >= 0) {
        if ((u32)cb > MAX_NLS_STR) {
            return -1;
        }

        return w32_uok(p, (u64)(u32)cb, 0) ? (i64)(u32)cb : -1;
    }

    for (u64 i = 0; i < MAX_NLS_STR; i++) {
        if (!w32_uok(p + i, 1, 0)) {
            return -1;
        }

        if (!*(const u8 *)(p + i)) {
            return (i64)(i + (incl_nul ? 1 : 0));
        }
    }
    return -1;
}

/* GetStringTypeW(dwInfoType, lpSrcStr, cchSrc, lpCharType) */
u64 GetStringTypeW(u64 *a)
{
    u32 type = (u32)a[0];
    u64 src = a[1], dst = a[3];

    i64 n = wstr_len_n(src, (i32)a[2], 1);
    if (n < 0) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (!w32_uok(dst, (u64)n * 2, 1)) {
        return fail(ERROR_NOACCESS);
    }

    for (i64 i = 0; i < n; i++) {
        u16 c = ((const u16 *)src)[i], r = 0;

        if (type == CT_CTYPE1) {
            r = ctype1_of(c);
        } else if (type == CT_CTYPE2) {
            r = (c >= '0' && c <= '9')    ? C2_EUROPENUMBER
                : (c == ' ' || c == '\t') ? C2_WHITESPACE
                                          : C2_LEFTTORIGHT;
        } else if (type == CT_CTYPE3) {
            r = (ctype1_of(c) & C1_ALPHA) ? C3_ALPHA : 0;
        } else {
            return fail(ERROR_INVALID_FLAGS);
        }

        ((u16 *)dst)[i] = r;
    }
    return 1;
}

/* GetStringTypeExW(lcid, dwInfoType, lpSrcStr, cchSrc, lpCharType) */
u64 GetStringTypeExW(u64 *a)
{
    u64 b[4] = {a[1], a[2], a[3], a[4]};
    return GetStringTypeW(b);
}

/* GetStringTypeA(lcid, dwInfoType, lpSrcStr, cchSrc, lpCharType) */
u64 GetStringTypeA(u64 *a)
{
    u32 type = (u32)a[1];
    u64 src = a[2], dst = a[4];

    i64 n = astr_len_n(src, (i32)a[3], 1);
    if (n < 0) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (!w32_uok(dst, (u64)n * 2, 1)) {
        return fail(ERROR_NOACCESS);
    }

    for (i64 i = 0; i < n; i++) {
        u16 c = ((const u8 *)src)[i], r = 0;

        if (type == CT_CTYPE1) {
            r = ctype1_of(c);
        } else if (type == CT_CTYPE2) {
            r = (c >= '0' && c <= '9')    ? C2_EUROPENUMBER
                : (c == ' ' || c == '\t') ? C2_WHITESPACE
                                          : C2_LEFTTORIGHT;
        } else if (type == CT_CTYPE3) {
            r = (ctype1_of(c) & C1_ALPHA) ? C3_ALPHA : 0;
        } else {
            return fail(ERROR_INVALID_FLAGS);
        }

        ((u16 *)dst)[i] = r;
    }
    return 1;
}

/* GetStringTypeExA(lcid, dwInfoType, lpSrcStr, cchSrc, lpCharType) */
u64 GetStringTypeExA(u64 *a) { return GetStringTypeA(a); }

/* -------------------------------------------- CompareString / LCMapString */

/* CompareStringW(lcid, flags, s1, c1, s2, c2) & CompareStringEx(locale, flags, s1, c1, s2, c2, ...)
 */
static u64 cmp_str_w(u32 flags, u64 s1, i32 c1, u64 s2, i32 c2)
{
    int ci = (flags & NORM_IGNORECASE) != 0;

    i64 n1 = wstr_len_n(s1, c1, 0), n2 = wstr_len_n(s2, c2, 0);
    if (n1 < 0 || n2 < 0) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    i64 m = n1 < n2 ? n1 : n2;
    for (i64 i = 0; i < m; i++) {
        u16 a = ((const u16 *)s1)[i], b = ((const u16 *)s2)[i];

        if (ci) {
            a = to_lower_w(a);
            b = to_lower_w(b);
        }

        if (a != b) {
            return a < b ? CSTR_LESS_THAN : CSTR_GREATER_THAN;
        }
    }
    return n1 < n2 ? CSTR_LESS_THAN : n1 > n2 ? CSTR_GREATER_THAN : CSTR_EQUAL;
}

u64 CompareStringW(u64 *a) { return cmp_str_w((u32)a[1], a[2], (i32)a[3], a[4], (i32)a[5]); }
u64 CompareStringEx(u64 *a) { return cmp_str_w((u32)a[1], a[2], (i32)a[3], a[4], (i32)a[5]); }

/* CompareStringOrdinal(lpString1, cchCount1, lpString2, cchCount2, bIgnoreCase) */
u64 CompareStringOrdinal(u64 *a)
{
    return cmp_str_w((u32)a[4] ? NORM_IGNORECASE : 0u, a[0], (i32)a[1], a[2], (i32)a[3]);
}

/* FindStringOrdinal(dwFlags, lpStringSource, cchSource, lpStringValue, cchValue, bIgnoreCase) */
u64 FindStringOrdinal(u64 *a)
{
    u32 flags = (u32)a[0];
    int ci = ((u32)a[5] != 0);
    i64 ns = wstr_len_n(a[1], (i32)a[2], 0);

    i64 nv = wstr_len_n(a[3], (i32)a[4], 0);
    if (ns < 0 || nv < 0) {
        w32_set_err(ERROR_INVALID_PARAMETER);
        return (u64)(u32)-1;
    }

    if (nv == 0) {
        w32_set_err(0);

        if (flags & FIND_ENDSWITH) {
            return (u64)(u32)ns;
        }

        if (flags & FIND_FROMEND) {
            return (u64)(u32)ns;
        }

        return 0;
    }

    if (nv > ns) {
        w32_set_err(0);
        return (u64)(u32)-1;
    }

    const u16 *s = (const u16 *)a[1], *v = (const u16 *)a[3];
    i64 start = 0, end = ns - nv, step = 1;

    if (flags & FIND_STARTSWITH) {
        end = 0;
    } else if (flags & FIND_ENDSWITH) {
        start = ns - nv;
    } else if (flags & FIND_FROMEND) {
        start = ns - nv;
        end = 0;
        step = -1;
    }

    for (i64 pos = start;; pos += step) {
        i64 j = 0;
        for (; j < nv; j++) {
            u16 c1 = s[pos + j], c2 = v[j];

            if (ci) {
                c1 = to_lower_w(c1);
                c2 = to_lower_w(c2);
            }

            if (c1 != c2) {
                break;
            }
        }

        if (j == nv) {
            w32_set_err(0);
            return (u64)(u32)pos;
        }

        if (pos == end) {
            break;
        }
    }
    w32_set_err(0);
    return (u64)(u32)-1;
}

u64 CompareStringA(u64 *a)
{
    int ci = ((u32)a[1] & NORM_IGNORECASE) != 0;

    i64 n1 = astr_len_n(a[2], (i32)a[3], 0), n2 = astr_len_n(a[4], (i32)a[5], 0);
    if (n1 < 0 || n2 < 0) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    i64 m = n1 < n2 ? n1 : n2;
    for (i64 i = 0; i < m; i++) {
        u16 x = ((const u8 *)a[2])[i], y = ((const u8 *)a[4])[i];

        if (ci) {
            x = to_lower_w(x);
            y = to_lower_w(y);
        }

        if (x != y) {
            return x < y ? CSTR_LESS_THAN : CSTR_GREATER_THAN;
        }
    }
    return n1 < n2 ? CSTR_LESS_THAN : n1 > n2 ? CSTR_GREATER_THAN : CSTR_EQUAL;
}

/* LCMapStringW(lcid, flags, src, cchSrc, dst, cchDst) & LCMapStringEx(...) */
static u64 lcmap_w(u32 flags, u64 src, i32 cch_src, u64 dst, i32 cch_dst)
{
    if (cch_dst < 0) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (flags & LCMAP_SORTKEY) {
        i64 n = wstr_len_n(src, cch_src, 0);
        if (n < 0) {
            return fail(ERROR_INVALID_PARAMETER);
        }

        u64 need = (u64)n + 1;

        if (!cch_dst) {
            return need;
        }

        if ((u64)(u32)cch_dst < need) {
            return fail(ERROR_INSUFFICIENT_BUFFER);
        }

        if (!w32_uok(dst, need, 1)) {
            return fail(ERROR_NOACCESS);
        }

        int ci = (flags & NORM_IGNORECASE) != 0;
        for (i64 i = 0; i < n; i++) {
            u16 c = ((const u16 *)src)[i];

            if (ci) {
                c = to_lower_w(c);
            }

            ((u8 *)dst)[i] = c < 0x100 ? (u8)(c ? c : 1) : (u8)0xFF;
        }
        ((u8 *)dst)[n] = 0;
        return need;
    }

    i64 n = wstr_len_n(src, cch_src, 1);
    if (n < 0) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (!cch_dst) {
        return (u64)n;
    }

    if ((u64)(u32)cch_dst < (u64)n) {
        return fail(ERROR_INSUFFICIENT_BUFFER);
    }

    if (!w32_uok(dst, (u64)n * 2, 1)) {
        return fail(ERROR_NOACCESS);
    }

    for (i64 i = 0; i < n; i++) {
        u16 c = ((const u16 *)src)[i];

        if (flags & LCMAP_LOWERCASE) {
            c = to_lower_w(c);
        } else if (flags & LCMAP_UPPERCASE) {
            c = to_upper_w(c);
        }

        ((u16 *)dst)[i] = c;
    }
    return (u64)n;
}

u64 LCMapStringW(u64 *a) { return lcmap_w((u32)a[1], a[2], (i32)a[3], a[4], (i32)a[5]); }
u64 LCMapStringEx(u64 *a) { return lcmap_w((u32)a[1], a[2], (i32)a[3], a[4], (i32)a[5]); }

u64 LCMapStringA(u64 *a)
{
    u32 flags = (u32)a[1];

    i32 cch_dst = (i32)a[5];
    if (cch_dst < 0) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    i64 n = astr_len_n(a[2], (i32)a[3], !(flags & LCMAP_SORTKEY));
    if (n < 0) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u64 need = (u64)n + ((flags & LCMAP_SORTKEY) ? 1 : 0);

    if (!cch_dst) {
        return need;
    }

    if ((u64)(u32)cch_dst < need) {
        return fail(ERROR_INSUFFICIENT_BUFFER);
    }

    if (!w32_uok(a[4], need, 1)) {
        return fail(ERROR_NOACCESS);
    }

    for (i64 i = 0; i < n; i++) {
        u16 c = ((const u8 *)a[2])[i];

        if (flags & (LCMAP_LOWERCASE | NORM_IGNORECASE)) {
            c = to_lower_w(c);
        } else if (flags & LCMAP_UPPERCASE) {
            c = to_upper_w(c);
        }

        ((u8 *)a[4])[i] = (u8)c;
    }

    if (flags & LCMAP_SORTKEY) {
        ((u8 *)a[4])[n] = 0;
    }

    return need;
}

/* ----------------------------------------------------------- locales */

static const char *locale_str(u32 type, u32 *num_out)
{
    static const char *const days[7] = {"Monday", "Tuesday",  "Wednesday", "Thursday",
                                        "Friday", "Saturday", "Sunday"};
    static const char *const sdays[7] = {"Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"};
    static const char *const months[12] = {"January",   "February", "March",    "April",
                                           "May",       "June",     "July",     "August",
                                           "September", "October",  "November", "December"};
    static const char *const smonths[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                            "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    *num_out = 0;

    if (type >= LOCALE_SDAYNAME1 && type <= LOCALE_SDAYNAME7) {
        return days[type - LOCALE_SDAYNAME1];
    }

    if (type >= LOCALE_SABBREVDAYNAME1 && type <= LOCALE_SABBREVDAYNAME7) {
        return sdays[type - LOCALE_SABBREVDAYNAME1];
    }

    if (type >= LOCALE_SMONTHNAME1 && type <= LOCALE_SMONTHNAME12) {
        return months[type - LOCALE_SMONTHNAME1];
    }

    if (type >= LOCALE_SABBREVMONTHNAME1 && type <= LOCALE_SABBREVMONTHNAME12) {
        return smonths[type - LOCALE_SABBREVMONTHNAME1];
    }

    switch (type) {
    case LOCALE_ILANGUAGE: *num_out = 0x0409; return "0409";
    case LOCALE_SLANGUAGE: return "English (United States)";
    case LOCALE_SABBREVLANGNAME: return "ENU";
    case LOCALE_SCOUNTRY: return "United States";
    case LOCALE_SABBREVCTRYNAME: return "USA";
    case LOCALE_IDEFAULTCODEPAGE: *num_out = 437; return "437";
    case LOCALE_SDECIMAL: return ".";
    case LOCALE_STHOUSAND: return ",";
    case LOCALE_SGROUPING: return "3;0";
    case LOCALE_IDIGITS: *num_out = 2; return "2";
    case LOCALE_ILZERO: *num_out = 1; return "1";
    case LOCALE_SCURRENCY: return "$";
    case LOCALE_SINTLSYMBOL: return "USD";
    case LOCALE_SMONDECIMALSEP: return ".";
    case LOCALE_SMONTHOUSANDSEP: return ",";
    case LOCALE_SMONGROUPING: return "3;0";
    case LOCALE_ICURRDIGITS: *num_out = 2; return "2";
    case LOCALE_ICURRENCY: *num_out = 0; return "0";
    case LOCALE_INEGCURR: *num_out = 0; return "0";
    case LOCALE_SDATE: return "/";
    case LOCALE_STIME: return ":";
    case LOCALE_SSHORTDATE: return "M/d/yyyy";
    case LOCALE_SLONGDATE: return "dddd, MMMM d, yyyy";
    case LOCALE_ITIME: *num_out = 0; return "0";
    case LOCALE_S1159: return "AM";
    case LOCALE_S2359: return "PM";
    case LOCALE_SPOSITIVESIGN: return "";
    case LOCALE_SNEGATIVESIGN: return "-";
    case LOCALE_IPOSSIGNPOSN: *num_out = 3; return "3";
    case LOCALE_INEGSIGNPOSN: *num_out = 0; return "0";
    case LOCALE_IPOSSYMPRECEDES: *num_out = 1; return "1";
    case LOCALE_IPOSSEPBYSPACE: *num_out = 0; return "0";
    case LOCALE_INEGSYMPRECEDES: *num_out = 1; return "1";
    case LOCALE_INEGSEPBYSPACE: *num_out = 0; return "0";
    case LOCALE_SISO639LANGNAME: return "en";
    case LOCALE_SISO3166CTRYNAME: return "US";
    case LOCALE_SNAME: return "en-US";
    case LOCALE_SENGLANGUAGE: return "English";
    case LOCALE_SENGCOUNTRY: return "United States";
    case LOCALE_STIMEFORMAT: return "h:mm:ss tt";
    case LOCALE_IDEFAULTANSICODEPAGE: *num_out = 1252; return "1252";
    case 0x1005: return "en-US"; /* LOCALE_SENGLISHLANGUAGENAME */
    }
    return "";
}

static u64 get_locale_info(u32 lctype, u64 dst, i32 cch, int wide)
{
    u32 num = 0;
    const char *s = locale_str(lctype & 0xFFFFu, &num);

    if (cch < 0) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (lctype & LOCALE_RETURN_NUMBER) {
        u64 need = wide ? 2 : 4; /* sizeof(DWORD) in chars */

        if (!cch) {
            return need;
        }

        if ((u64)(u32)cch < need) {
            return fail(ERROR_INSUFFICIENT_BUFFER);
        }

        if (!w32_uok(dst, 4, 1)) {
            return fail(ERROR_NOACCESS);
        }

        *(u32 *)dst = num;
        return need;
    }

    u64 len = kstrlen(s) + 1;

    if (!cch) {
        return len;
    }

    if ((u64)(u32)cch < len) {
        return fail(ERROR_INSUFFICIENT_BUFFER);
    }

    if (!w32_uok(dst, len << wide, 1)) {
        return fail(ERROR_NOACCESS);
    }

    for (u64 i = 0; i < len; i++) {
        if (wide) {
            ((u16 *)dst)[i] = (u8)s[i];
        } else {
            ((char *)dst)[i] = s[i];
        }
    }
    return len;
}

u64 GetLocaleInfoW(u64 *a) { return get_locale_info((u32)a[1], a[2], (i32)a[3], 1); }
u64 GetLocaleInfoEx(u64 *a) { return get_locale_info((u32)a[1], a[2], (i32)a[3], 1); }
u64 GetLocaleInfoA(u64 *a) { return get_locale_info((u32)a[1], a[2], (i32)a[3], 0); }

u64 GetUserDefaultLCID(u64 *a)
{
    (void)a;
    return 0x0409;
}
u64 GetSystemDefaultLCID(u64 *a)
{
    (void)a;
    return 0x0409;
}

u64 GetUserDefaultLocaleName(u64 *a)
{
    static const char s[] = "en-US";
    u64 len = sizeof s;

    i32 cch = (i32)a[1];
    if (cch <= 0 || (u64)(u32)cch < len) {
        return fail(ERROR_INSUFFICIENT_BUFFER);
    }

    if (!w32_uok(a[0], len * 2, 1)) {
        return fail(ERROR_NOACCESS);
    }

    for (u64 i = 0; i < len; i++) {
        ((u16 *)a[0])[i] = (u8)s[i];
    }
    return len;
}

u64 IsValidLocale(u64 *a)
{
    u32 lcid = (u32)a[0] & 0xFFFFu;
    return lcid == 0x0409 || lcid == 0x0009 || lcid == LOCALE_INVARIANT || lcid == 0x0400 ||
           lcid == 0x0800;
}

u64 IsValidLocaleName(u64 *a)
{
    char buf[64];

    if (!a[0]) {
        return 1;
    }

    if (w32_ucopy(a[0], 1, buf, sizeof buf) < 0) {
        return 0;
    }

    return !buf[0] || !kstricmp(buf, "en-US") || !kstricmp(buf, "en") || !kstricmp(buf, "C");
}

u64 EnumSystemLocalesW(u64 *a)
{
    if (!a[0]) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    user_call(a[0], INFO_LOCALE_LCID, 0, 0, 0);
    return 1;
}

u64 EnumSystemLocalesA(u64 *a)
{
    u64 lcid_a = INFO_LCID_A;

    if (!a[0]) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (w32_uok(lcid_a, 10, 1)) {
        memcpy((void *)lcid_a, "00000409", 9);
    }

    user_call(a[0], lcid_a, 0, 0, 0);
    return 1;
}

u64 EnumSystemLocalesEx(u64 *a)
{
    if (!a[0]) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    user_call(a[0], INFO_LOCALE_NAME, 0, a[2], 0);
    return 1;
}

/* ----------------------------------------------------- FILETIME & TZ */

/* Days since 1601-01-01 for civil date (y, m 1..12, d 1..31).
   Howard Hinnant's civil-to-days shifted from 1970-01-01 to 1601-01-01
   (difference = 134774 days). */
static i64 days_from_1601(i64 y, u32 m, u32 d)
{
    if (m <= 2) {
        y--;
    }

    i64 era = (y >= 0 ? y : y - 399) / 400;
    u32 yoe = (u32)(y - era * 400);
    u32 doy = (153 * (m + (m > 2 ? (u32)-3 : 9)) + 2) / 5 + d - 1;
    u32 doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (i64)doe - 719468 + 134774;
}

static void date_from_1601(i64 z, u32 *y, u32 *m, u32 *d, u32 *wd)
{
    /* 1601-01-01 was Monday (weekday 1 in Windows SYSTEMTIME, where 0=Sunday). */
    i64 w = (z + 1) % 7;
    if (w < 0) {
        w += 7;
    }

    *wd = (u32)w;
    z += 719468 - 134774;
    i64 era = (z >= 0 ? z : z - 146096) / 146097;
    u32 doe = (u32)(z - era * 146097);
    u32 yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    i64 yr = (i64)yoe + era * 400;
    u32 doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    u32 mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;

    *m = mp + (mp < 10 ? 3 : (u32)-9);
    if (*m <= 2) {
        yr++;
    }

    *y = (u32)yr;
}

u64 FileTimeToSystemTime(u64 *a)
{
    u32 y, mo, d, wd;

    if (!w32_uok(a[0], 8, 0) || !w32_uok(a[1], 16, 1)) {
        return fail(ERROR_NOACCESS);
    }

    u64 ft = *(const u64 *)a[0];
    u64 ms = (ft / 10000ull) % 1000ull;
    u64 secs = ft / 10000000ull;
    u64 sod = secs % 86400ull;
    date_from_1601((i64)(secs / 86400ull), &y, &mo, &d, &wd);
    u16 st[8] = {(u16)y,          (u16)mo, (u16)wd, (u16)d, (u16)(sod / 3600), (u16)(sod / 60 % 60),
                 (u16)(sod % 60), (u16)ms};
    memcpy((void *)a[1], st, sizeof st);
    return 1;
}

u64 SystemTimeToFileTime(u64 *a)
{
    if (!w32_uok(a[0], 16, 0) || !w32_uok(a[1], 8, 1)) {
        return fail(ERROR_NOACCESS);
    }

    const u16 *st = (const u16 *)a[0];
    if (st[0] < 1601 || st[1] < 1 || st[1] > 12 || st[3] < 1 || st[3] > 31 || st[4] > 23 ||
        st[5] > 59 || st[6] > 59 || st[7] > 999) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    i64 days = days_from_1601(st[0], st[1], st[3]);
    u64 secs = (u64)days * 86400ull + (u64)st[4] * 3600ull + (u64)st[5] * 60ull + (u64)st[6];
    *(u64 *)a[1] = secs * 10000000ull + (u64)st[7] * 10000ull;
    return 1;
}

u64 FileTimeToLocalFileTime(u64 *a)
{
    if (!w32_uok(a[0], 8, 0) || !w32_uok(a[1], 8, 1)) {
        return fail(ERROR_NOACCESS);
    }

    *(u64 *)a[1] = *(const u64 *)a[0];
    return 1;
}

u64 LocalFileTimeToFileTime(u64 *a) { return FileTimeToLocalFileTime(a); }

u64 CompareFileTime(u64 *a)
{
    if (!a[0] || !a[1] || !w32_uok(a[0], 8, 0) || !w32_uok(a[1], 8, 0)) {
        return 0;
    }

    u64 t1 = *(const u64 *)a[0], t2 = *(const u64 *)a[1];
    if (t1 < t2) {
        return (u64)(i64)-1;
    }

    if (t1 > t2) {
        return 1;
    }

    return 0;
}

/* DOS FAT date: bits 15..9 year-1980, 8..5 month (1..12), 4..0 day (1..31).
   DOS FAT time: bits 15..11 hour (0..23), 10..5 minute (0..59), 4..0 sec/2 (0..29). */
u64 DosDateTimeToFileTime(u64 *a)
{
    u16 d = (u16)a[0], t = (u16)a[1];
    u32 y = ((d >> 9) & 0x7Fu) + 1980u;
    u32 mo = (d >> 5) & 0x0Fu;
    u32 day = d & 0x1Fu;
    u32 hr = (t >> 11) & 0x1Fu;
    u32 min = (t >> 5) & 0x3Fu;
    u32 sec = (t & 0x1Fu) * 2u;

    if (!a[2] || !w32_uok(a[2], 8, 1)) {
        return fail(ERROR_NOACCESS);
    }

    if (mo < 1 || mo > 12 || day < 1 || day > 31 || hr > 23 || min > 59 || sec > 59) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    i64 days = days_from_1601(y, mo, day);
    u64 secs = (u64)days * 86400ull + (u64)hr * 3600ull + (u64)min * 60ull + (u64)sec;
    *(u64 *)a[2] = secs * 10000000ull;
    return 1;
}

u64 FileTimeToDosDateTime(u64 *a)
{
    u32 y, mo, day, wd;

    if (!a[0] || !a[1] || !a[2] || !w32_uok(a[0], 8, 0) || !w32_uok(a[1], 2, 1) ||
        !w32_uok(a[2], 2, 1)) {
        return fail(ERROR_NOACCESS);
    }

    u64 ft = *(const u64 *)a[0];
    u64 secs = ft / 10000000ull;
    u64 sod = secs % 86400ull;
    date_from_1601((i64)(secs / 86400ull), &y, &mo, &day, &wd);

    if (y < 1980 || y > 2107) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u32 hr = (u32)(sod / 3600ull);
    u32 min = (u32)((sod / 60ull) % 60ull);
    u32 sec = (u32)(sod % 60ull);
    *(u16 *)a[1] = (u16)(((y - 1980u) << 9) | (mo << 5) | day);
    *(u16 *)a[2] = (u16)((hr << 11) | (min << 5) | (sec >> 1));
    return 1;
}

/* TIME_ZONE_INFORMATION: 172 bytes (Bias=0, StandardName="UTC", DaylightName="UTC"). */
static void fill_utc_tz(u8 tz[sizeof(WinTimeZoneInfo)])
{
    memset(tz, 0, sizeof(WinTimeZoneInfo));
    *(u16 *)(tz + 4) = 'U';
    *(u16 *)(tz + 6) = 'T';
    *(u16 *)(tz + 8) = 'C';
    *(u16 *)(tz + 88) = 'U';
    *(u16 *)(tz + 90) = 'T';
    *(u16 *)(tz + 92) = 'C';
}

u64 GetTimeZoneInformation(u64 *a)
{
    u8 tz[sizeof(WinTimeZoneInfo)];

    if (!w32_uok(a[0], sizeof tz, 1)) {
        return TIME_ZONE_ID_INVALID;
    }

    fill_utc_tz(tz);
    memcpy((void *)a[0], tz, sizeof tz);
    return TIME_ZONE_ID_STANDARD;
}

/* GetTimeZoneInformationForYear(wYear, pdtzi, ptzi) */
u64 GetTimeZoneInformationForYear(u64 *a)
{
    u8 tz[sizeof(WinTimeZoneInfo)];

    if (!w32_uok(a[2], sizeof tz, 1)) {
        return fail(ERROR_NOACCESS);
    }

    fill_utc_tz(tz);
    memcpy((void *)a[2], tz, sizeof tz);
    return 1;
}

/* DYNAMIC_TIME_ZONE_INFORMATION: 432 bytes (TIME_ZONE_INFORMATION + TimeZoneKeyName[128] +
 * DynamicDaylightTimeDisabled). */
u64 GetDynamicTimeZoneInformation(u64 *a)
{
    u8 dtz[sizeof(WinDynamicTimeZoneInfo)];

    if (!w32_uok(a[0], sizeof dtz, 1)) {
        return TIME_ZONE_ID_INVALID;
    }

    memset(dtz, 0, sizeof dtz);
    fill_utc_tz(dtz);
    *(u16 *)(dtz + 172) = 'U';
    *(u16 *)(dtz + 174) = 'T';
    *(u16 *)(dtz + 176) = 'C';
    dtz[WIN_OFF(WinDynamicTimeZoneInfo, dynamic_dst_disabled)] = 1;
    memcpy((void *)a[0], dtz, sizeof dtz);
    return TIME_ZONE_ID_STANDARD;
}

u64 LocaleNameToLCID(u64 *a)
{
    char buf[64];

    if (!a[0]) {
        return 0x0409;
    }

    if (w32_ucopy(a[0], 1, buf, sizeof buf) < 0) {
        return 0;
    }

    if (!buf[0]) {
        return LOCALE_INVARIANT;
    }

    return 0x0409; /* en-US */
}

u64 LCIDToLocaleName(u64 *a) /* (Locale, lpName, cchName, dwFlags) */
{
    static const u16 en_us[6] = {'e', 'n', '-', 'U', 'S', 0};

    u32 cch = (u32)a[2];
    if (!cch) {
        return 6;
    }

    if (cch < 6) {
        w32_set_err(ERROR_INSUFFICIENT_BUFFER);
        return 0;
    }

    if (!a[1] || !w32_uok(a[1], 12, 1)) {
        return fail(ERROR_NOACCESS);
    }

    memcpy((void *)a[1], en_us, sizeof en_us);
    return 6;
}

u64 SystemTimeToTzSpecificLocalTime(u64 *a) /* (lpTz, lpUtc, lpLocal) */
{
    if (!w32_uok(a[1], 16, 0) || !w32_uok(a[2], 16, 1)) {
        return fail(ERROR_NOACCESS);
    }

    memcpy((void *)a[2], (const void *)a[1], 16);
    return 1;
}

static u64 fmt_datetime(u64 *a, int wide, int is_time)
{
    u16 st[8];

    if (a[2]) {
        if (!w32_uok(a[2], 16, 0)) {
            return fail(ERROR_NOACCESS);
        }

        memcpy(st, (const void *)a[2], 16);
    } else {
        u32 y, mo, d, wd;
        u64 secs = wall_unix_us() / 1000000ull;
        u64 sod = secs % 86400ull;
        date_from_1601((i64)(secs / 86400ull) + 134774, &y, &mo, &d, &wd);
        st[0] = (u16)y;
        st[1] = (u16)mo;
        st[2] = (u16)wd;
        st[3] = (u16)d;
        st[4] = (u16)(sod / 3600);
        st[5] = (u16)(sod / 60 % 60);
        st[6] = (u16)(sod % 60);
        st[7] = 0;
    }

    char out[32];

    if (is_time) {
        ksnprintf(out, sizeof out, "%02u:%02u:%02u", st[4], st[5], st[6]);
    } else {
        ksnprintf(out, sizeof out, "%04u-%02u-%02u", st[0], st[1], st[3]);
    }

    u32 len = (u32)kstrlen(out) + 1;

    i32 cap = (i32)a[5];
    if (!cap) {
        return len;
    }

    if (cap < (i32)len) {
        return fail(ERROR_INSUFFICIENT_BUFFER);
    }

    if (!w32_uok(a[4], (u64)len << wide, 1)) {
        return fail(ERROR_NOACCESS);
    }

    for (u32 i = 0; i < len; i++) {
        if (wide) {
            ((u16 *)a[4])[i] = (u8)out[i];
        } else {
            ((char *)a[4])[i] = out[i];
        }
    }
    return len;
}
u64 GetDateFormatA(u64 *a) { return fmt_datetime(a, 0, 0); }
u64 GetDateFormatW(u64 *a) { return fmt_datetime(a, 1, 0); }
u64 GetTimeFormatA(u64 *a) { return fmt_datetime(a, 0, 1); }
u64 GetTimeFormatW(u64 *a) { return fmt_datetime(a, 1, 1); }

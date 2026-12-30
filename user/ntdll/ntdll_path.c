/* ntdll_path.c -- helpers of shlwapi.dll, kernel32.dll (PathCch), user32.dll (rectangles) and
 * usp10.dll that only compute on the caller's memory.
 *
 * They run in ring 3: an error in one of them ends one program, not the machine, and a call
 * needs no system call. pe.c looks up here the names that these DLLs do not have in the kernel's
 * table (pe_ntdll_fallback). The headers of these DLLs are not included, so that the functions
 * are not declared as imports.
 *
 * The A and W variants share one implementation: text is read and written with ch() and put().
 * A pointer that is neither NULL nor valid causes an access violation, as in Windows.
 */
#include "ntdll_int.h"

#define S_OK_              0L
#define S_FALSE_           1L
#define E_INVALIDARG_      ((LONG)0x80070057L)
#define E_OUTOFMEMORY_     ((LONG)0x8007000EL)
#define E_BUFFER_TOO_SMALL ((LONG)0x8007007AL) /* STRSAFE_E_INSUFFICIENT_BUFFER */
#define MAX_TEXT           0x7FFFFFFELL

static __forceinline WCHAR ch(const void *s, INT64 i, int wide)
{
    return wide ? ((const WCHAR *)s)[i] : ((const BYTE *)s)[i];
}

static __forceinline void put(void *s, INT64 i, int wide, WCHAR c)
{
    if (wide) {
        ((WCHAR *)s)[i] = c;
    } else {
        ((BYTE *)s)[i] = (BYTE)c;
    }
}

static __forceinline void *at(const void *s, INT64 i, int wide) { return (BYTE *)s + (i << wide); }

/* Length in characters, -1 if the text does not end within max characters. */
static INT64 text_len(const void *s, int wide, INT64 max)
{
    for (INT64 i = 0; i <= max; i++) {
        if (!ch(s, i, wide)) {
            return i;
        }
    }
    return -1;
}

static int is_letter(WCHAR c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }

static WCHAR lower(WCHAR c) { return c >= 'A' && c <= 'Z' ? (WCHAR)(c + 32) : c; }

static void move_text(WCHAR *dst, const WCHAR *src, SIZE_T n) /* dst is before src */
{
    for (SIZE_T i = 0; i < n; i++) {
        dst[i] = src[i];
    }
}

/* ------------------------------------------- shlwapi.dll: paths */

static void *find_file_name(const void *path, int wide)
{
    INT64 n, best = 0;

    if (!path) {
        return NULL;
    }

    n = text_len(path, wide, MAX_TEXT);
    for (INT64 i = 0; i < n; i++) {
        WCHAR c = ch(path, i, wide);
        if ((c == '\\' || c == '/' || c == ':') && i + 1 < n) {
            best = i + 1;
        }
    }
    return at(path, best, wide);
}

LPSTR WINAPI PathFindFileNameA(LPCSTR path) { return find_file_name(path, 0); }

LPWSTR WINAPI PathFindFileNameW(LPCWSTR path) { return find_file_name(path, 1); }

static void *find_extension(const void *path, int wide)
{
    INT64 n, dot = -1;

    if (!path) {
        return NULL;
    }

    n = text_len(path, wide, MAX_TEXT);
    for (INT64 i = 0; i < n; i++) {
        WCHAR c = ch(path, i, wide);
        if (c == '\\' || c == '/' || c == ' ') {
            dot = -1;
        } else if (c == '.') {
            dot = i;
        }
    }
    return at(path, dot >= 0 ? dot : n, wide);
}

LPSTR WINAPI PathFindExtensionA(LPCSTR path) { return find_extension(path, 0); }

LPWSTR WINAPI PathFindExtensionW(LPCWSTR path) { return find_extension(path, 1); }

static BOOL remove_file_spec(void *path, int wide)
{
    INT64 n, end;

    if (!path) {
        return FALSE;
    }

    n = text_len(path, wide, MAX_PATH);
    if (n <= 0) {
        return FALSE;
    }

    for (end = n; end > 0; end--) {
        WCHAR c = ch(path, end - 1, wide);
        if (c == '\\' || c == '/') {
            break;
        }
    }

    if (end == n) {
        return FALSE;
    }

    if (end > 1 && !(end == 3 && ch(path, 1, wide) == ':')) {
        end--;
    }

    put(path, end, wide, 0);
    return TRUE;
}

BOOL WINAPI PathRemoveFileSpecA(LPSTR path) { return remove_file_spec(path, 0); }

BOOL WINAPI PathRemoveFileSpecW(LPWSTR path) { return remove_file_spec(path, 1); }

/* src without ".", ".." and double backslashes. out has MAX_PATH characters. */
static void canonical(const WCHAR *src, WCHAR *out)
{
    SIZE_T oi = 0, root = 0;

    if (src[0] && src[1] == ':') {
        out[oi++] = src[0];
        out[oi++] = ':';
        src += 2;

        if (*src == '\\' || *src == '/') {
            out[oi++] = '\\';
            src++;
        }

        root = oi;
    } else if (src[0] == '\\' || src[0] == '/') {
        out[oi++] = '\\';
        src++;
        root = oi;
    }

    while (*src && oi + 1 < MAX_PATH) {
        const WCHAR *seg;
        SIZE_T len;
        while (*src == '\\' || *src == '/') {
            src++;
        }

        if (!*src) {
            break;
        }

        seg = src;
        while (*src && *src != '\\' && *src != '/') {
            src++;
        }

        len = (SIZE_T)(src - seg);
        if (len == 1 && seg[0] == '.') {
            continue;
        }

        if (len == 2 && seg[0] == '.' && seg[1] == '.') {
            if (oi > root) {
                if (out[oi - 1] == '\\') {
                    oi--;
                }

                while (oi > root && out[oi - 1] != '\\') {
                    oi--;
                }
            }

            continue;
        }

        if (oi > root && out[oi - 1] != '\\' && oi + 1 < MAX_PATH) {
            out[oi++] = '\\';
        }

        for (SIZE_T k = 0; k < len && oi + 1 < MAX_PATH; k++) {
            out[oi++] = seg[k];
        }
    }

    if (!oi) {
        out[oi++] = '\\';
    }

    out[oi] = 0;
}

/* Copies a path of fewer than MAX_PATH characters; NULL is an empty path. */
static int path_in(const void *src, int wide, WCHAR *dst)
{
    INT64 n = src ? text_len(src, wide, MAX_PATH - 1) : 0;
    if (n < 0) {
        return 0;
    }

    for (INT64 i = 0; i < n; i++) {
        dst[i] = ch(src, i, wide);
    }
    dst[n] = 0;
    return 1;
}

static void path_out(void *dst, int wide, const WCHAR *src)
{
    INT64 i = 0;
    do {
        put(dst, i, wide, src[i]);
    } while (src[i++]);
}

static BOOL canonicalize(void *dst, const void *path, int wide)
{
    WCHAR src[MAX_PATH], out[MAX_PATH];

    if (!dst || !path || !path_in(path, wide, src)) {
        return FALSE;
    }

    canonical(src, out);
    path_out(dst, wide, out);
    return TRUE;
}

BOOL WINAPI PathCanonicalizeA(LPSTR dst, LPCSTR path) { return canonicalize(dst, path, 0); }

BOOL WINAPI PathCanonicalizeW(LPWSTR dst, LPCWSTR path) { return canonicalize(dst, path, 1); }

static void *combine(void *dst, const void *dir, const void *file, int wide)
{
    WCHAR raw[MAX_PATH * 2], name[MAX_PATH], out[MAX_PATH];
    SIZE_T n = 0;

    if (!dst || !path_in(dir, wide, raw) || !path_in(file, wide, name)) {
        return NULL;
    }

    if (!(name[0] &&
          (name[1] == ':' || name[0] == '\\' || name[0] == '/'))) { /* file is relative */
        while (raw[n]) {
            n++;
        }

        if (n && name[0] && raw[n - 1] != '\\' && raw[n - 1] != '/') {
            raw[n++] = '\\';
        }
    }

    if (name[0]) {
        for (SIZE_T i = 0;; i++) {
            raw[n + i] = name[i];

            if (!name[i]) {
                break;
            }
        }
    }

    canonical(raw, out);
    path_out(dst, wide, out);
    return dst;
}

LPSTR WINAPI PathCombineA(LPSTR dst, LPCSTR dir, LPCSTR file) { return combine(dst, dir, file, 0); }

LPWSTR WINAPI PathCombineW(LPWSTR dst, LPCWSTR dir, LPCWSTR file)
{
    return combine(dst, dir, file, 1);
}

BOOL WINAPI PathAppendA(LPSTR path, LPCSTR more) { return combine(path, path, more, 0) != NULL; }

BOOL WINAPI PathAppendW(LPWSTR path, LPCWSTR more) { return combine(path, path, more, 1) != NULL; }

static BOOL is_relative(const void *path, int wide)
{
    WCHAR c;

    if (!path || !(c = ch(path, 0, wide))) {
        return TRUE;
    }

    if (c == '\\' || c == '/') {
        return FALSE;
    }

    return !(is_letter(c) && ch(path, 1, wide) == ':');
}

BOOL WINAPI PathIsRelativeA(LPCSTR path) { return is_relative(path, 0); }

BOOL WINAPI PathIsRelativeW(LPCWSTR path) { return is_relative(path, 1); }

BOOL WINAPI PathIsFileSpecW(LPCWSTR path)
{
    if (!path) {
        return FALSE;
    }

    for (; *path; path++) {
        if (*path == '\\' || *path == '/' || *path == ':') {
            return FALSE;
        }
    }
    return TRUE;
}

static void *remove_backslash(void *path, int wide)
{
    INT64 n;

    if (!path) {
        return NULL;
    }

    n = text_len(path, wide, MAX_PATH);
    if (n <= 0) {
        return path;
    }

    if (ch(path, n - 1, wide) == '\\' && n != 1 && !(n == 3 && ch(path, 1, wide) == ':')) {
        put(path, --n, wide, 0);
    }

    return at(path, n, wide);
}

LPSTR WINAPI PathRemoveBackslashA(LPSTR path) { return remove_backslash(path, 0); }

LPWSTR WINAPI PathRemoveBackslashW(LPWSTR path) { return remove_backslash(path, 1); }

static void *add_backslash(void *path, int wide)
{
    INT64 n;

    if (!path) {
        return NULL;
    }

    n = text_len(path, wide, MAX_PATH);
    if (n < 0 || n + 2 > MAX_PATH) {
        return NULL;
    }

    if (n > 0 && ch(path, n - 1, wide) != '\\') {
        put(path, n++, wide, '\\');
        put(path, n, wide, 0);
    }

    return at(path, n, wide);
}

LPSTR WINAPI PathAddBackslashA(LPSTR path) { return add_backslash(path, 0); }

LPWSTR WINAPI PathAddBackslashW(LPWSTR path) { return add_backslash(path, 1); }

static int drive_number(const void *path, int wide)
{
    WCHAR c;

    if (!path || !(c = lower(ch(path, 0, wide))) || ch(path, 1, wide) != ':') {
        return -1;
    }

    return c >= 'a' && c <= 'z' ? c - 'a' : -1;
}

int WINAPI PathGetDriveNumberA(LPCSTR path) { return drive_number(path, 0); }

int WINAPI PathGetDriveNumberW(LPCWSTR path) { return drive_number(path, 1); }

/* ------------------------------------------- shlwapi.dll: strings */

static int in_set(WCHAR c, const void *set, INT64 n, int wide)
{
    for (INT64 i = 0; i < n; i++) {
        if (ch(set, i, wide) == c) {
            return 1;
        }
    }
    return 0;
}

static BOOL trim(void *s, const void *set, int wide)
{
    INT64 len, nset, start = 0, end;

    if (!s || !set) {
        return FALSE;
    }

    len = text_len(s, wide, MAX_TEXT);

    nset = text_len(set, wide, 256);
    if (len <= 0 || nset <= 0) {
        return FALSE;
    }

    end = len;
    while (start < end && in_set(ch(s, start, wide), set, nset, wide)) {
        start++;
    }
    while (end > start && in_set(ch(s, end - 1, wide), set, nset, wide)) {
        end--;
    }

    if (start == 0 && end == len) {
        return FALSE;
    }

    for (INT64 i = start; start && i < end; i++) {
        put(s, i - start, wide, ch(s, i, wide));
    }
    put(s, end - start, wide, 0);
    return TRUE;
}

BOOL WINAPI StrTrimA(LPSTR s, LPCSTR set) { return trim(s, set, 0); }

BOOL WINAPI StrTrimW(LPWSTR s, LPCWSTR set) { return trim(s, set, 1); }

static void *find_text(const void *s, const void *what, int wide, int ignore_case)
{
    INT64 n1, n2;

    if (!s || !what) {
        return NULL;
    }

    n1 = text_len(s, wide, MAX_TEXT);

    n2 = text_len(what, wide, MAX_TEXT);
    if (n1 < 0 || n2 <= 0) {
        return NULL;
    }

    for (INT64 i = 0; i <= n1 - n2; i++) {
        INT64 j = 0;
        for (; j < n2; j++) {
            WCHAR c1 = ch(s, i + j, wide), c2 = ch(what, j, wide);
            if (ignore_case ? lower(c1) != lower(c2) : c1 != c2) {
                break;
            }
        }

        if (j == n2) {
            return at(s, i, wide);
        }
    }
    return NULL;
}

LPSTR WINAPI StrStrA(LPCSTR s, LPCSTR what) { return find_text(s, what, 0, 0); }

LPWSTR WINAPI StrStrW(LPCWSTR s, LPCWSTR what) { return find_text(s, what, 1, 0); }

LPSTR WINAPI StrStrIA(LPCSTR s, LPCSTR what) { return find_text(s, what, 0, 1); }

LPWSTR WINAPI StrStrIW(LPCWSTR s, LPCWSTR what) { return find_text(s, what, 1, 1); }

static int compare_start(const void *s1, const void *s2, int n, int wide)
{
    if (!s1 || !s2) {
        return 0;
    }

    for (int i = 0; i < n; i++) {
        WCHAR c1 = lower(ch(s1, i, wide)), c2 = lower(ch(s2, i, wide));
        if (c1 != c2) {
            return c1 < c2 ? -1 : 1;
        }

        if (!c1) {
            break;
        }
    }
    return 0;
}

int WINAPI StrCmpNIA(LPCSTR s1, LPCSTR s2, int n) { return compare_start(s1, s2, n, 0); }

int WINAPI StrCmpNIW(LPCWSTR s1, LPCWSTR s2, int n) { return compare_start(s1, s2, n, 1); }

static void *find_char(const void *s, WCHAR want, int wide)
{
    WCHAR c;

    if (!s) {
        return NULL;
    }

    for (INT64 i = 0; (c = ch(s, i, wide)) != 0; i++) {
        if (c == want) {
            return at(s, i, wide);
        }
    }
    return NULL;
}

LPSTR WINAPI StrChrA(LPCSTR s, WORD c) { return find_char(s, (BYTE)c, 0); }

LPWSTR WINAPI StrChrW(LPCWSTR s, WCHAR c) { return find_char(s, c, 1); }

/* Compares without case, numbers by their value: "a2" is before "a10". */
int WINAPI StrCmpLogicalW(LPCWSTR s1, LPCWSTR s2)
{
#define DIGIT(c) ((c) >= '0' && (c) <= '9')
    if (!s1 || !s2) {
        return s1 ? 1 : s2 ? -1 : 0;
    }

    while (*s1 && *s2) {
        WCHAR c1 = lower(*s1), c2 = lower(*s2);
        if (DIGIT(c1) && DIGIT(c2)) {
            LPCWSTR z1 = s1, z2 = s2, d1, d2;
            while (*s1 == '0') {
                s1++;
            }
            while (*s2 == '0') {
                s2++;
            }
            d1 = s1;
            d2 = s2;
            while (DIGIT(*s1)) {
                s1++;
            }
            while (DIGIT(*s2)) {
                s2++;
            }

            if (s1 - d1 != s2 - d2) {
                return s1 - d1 < s2 - d2 ? -1 : 1;
            }

            for (INT64 k = 0; k < s1 - d1; k++) {
                if (d1[k] != d2[k]) {
                    return d1[k] < d2[k] ? -1 : 1;
                }
            }

            if (d1 - z1 != d2 - z2) {
                return d1 - z1 > d2 - z2 ? -1 : 1; /* more zeros first */
            }

            continue;
        }

        if (c1 != c2) {
            return c1 < c2 ? -1 : 1;
        }

        s1++;
        s2++;
    }
    return *s1 ? 1 : *s2 ? -1 : 0;
#undef DIGIT
}

/* ------------------------------------------- kernel32.dll: PathCch */
#define PATHCCH_BUF     4096 /* longest path, with its end */
#define PATHCCH_MAX_CCH 32768u

typedef struct PathWork { /* too large for the stack of a small thread */
    WCHAR a[PATHCCH_BUF], b[PATHCCH_BUF], joined[PATHCCH_BUF], out[PATHCCH_BUF];
} PathWork;

static int path_args_ok(const void *path, SIZE_T cch)
{
    return path && cch && cch <= PATHCCH_MAX_CCH;
}

/* The end of a "name" that starts at s[i], with the backslash after it. */
static SIZE_T after_name(const WCHAR *s, SIZE_T len, SIZE_T i)
{
    while (i < len && s[i] != '\\') {
        i++;
    }
    return i < len ? i + 1 : i;
}

static int has_unc_prefix(const WCHAR *s, SIZE_T len) /* \\?\UNC\ */
{
    return len >= 8 && lower(s[4]) == 'u' && lower(s[5]) == 'n' && lower(s[6]) == 'c' &&
           s[7] == '\\';
}

static int has_long_prefix(const WCHAR *s, SIZE_T len) /* \\?\ */
{
    return len >= 4 && s[0] == '\\' && s[1] == '\\' && s[2] == '?' && s[3] == '\\';
}

/* Length of the root, 0 for a relative path. */
static SIZE_T root_len(const WCHAR *s, SIZE_T len)
{
    if (has_long_prefix(s, len)) {
        if (has_unc_prefix(s, len)) {
            return after_name(s, len, after_name(s, len, 8));
        }

        if (len >= 6 && is_letter(s[4]) && s[5] == ':') {
            return len > 6 && s[6] == '\\' ? 7 : 6;
        }

        return after_name(s, len, 4);
    }

    if (len >= 2 && s[0] == '\\' && s[1] == '\\') {
        SIZE_T server = after_name(s, len, 2);
        return s[server - 1] == '\\' && server > 2 ? after_name(s, len, server) : server;
    }

    if (len >= 2 && is_letter(s[0]) && s[1] == ':') {
        return len >= 3 && s[2] == '\\' ? 3 : 2;
    }

    return len && s[0] == '\\' ? 1 : 0;
}

LONG WINAPI PathCchSkipRoot(PCWSTR path, PCWSTR *end)
{
    INT64 len;
    SIZE_T root;

    if (!end) {
        return E_INVALIDARG_;
    }

    *end = NULL;

    if (!path || (len = text_len(path, 1, PATHCCH_MAX_CCH)) <= 0) {
        return E_INVALIDARG_;
    }

    if (!(root = root_len(path, (SIZE_T)len))) {
        return E_INVALIDARG_;
    }

    *end = path + root;
    return S_OK_;
}

static LONG pathcch_canonical(const WCHAR *src, SIZE_T len, WCHAR *out, SIZE_T cap, SIZE_T *out_len)
{
    SIZE_T root = root_len(src, len), oi = root, pos = root;
    if (root + 1 > cap) {
        return E_BUFFER_TOO_SMALL;
    }

    memcpy(out, src, root * 2);
    while (pos < len) {
        SIZE_T seg, n, bs = 0;
        while (pos < len && src[pos] == '\\') {
            pos++;
        }

        if (pos >= len) {
            break;
        }

        seg = pos;
        while (pos < len && src[pos] != '\\') {
            pos++;
        }

        n = pos - seg;
        if (n == 1 && src[seg] == '.') {
            continue;
        }

        if (n == 2 && src[seg] == '.' && src[seg + 1] == '.') {
            if (oi > root) {
                SIZE_T ps = oi;
                while (ps > root && out[ps - 1] != '\\') {
                    ps--;
                }

                if (oi - ps == 2 && out[ps] == '.' && out[ps + 1] == '.') {
                    if (oi + 3 + 1 > cap) {
                        return E_BUFFER_TOO_SMALL;
                    }

                    out[oi++] = '\\';
                    out[oi++] = '.';
                    out[oi++] = '.';
                } else {
                    oi = ps > root && out[ps - 1] == '\\' ? ps - 1 : ps;
                }
            } else if (!root) {
                if (oi + 2 + 1 > cap) {
                    return E_BUFFER_TOO_SMALL;
                }

                out[oi++] = '.';
                out[oi++] = '.';
            }

            continue;
        }

        if (oi > root) {
            bs = out[oi - 1] != '\\';
        } else if (root && out[root - 1] != '\\' && !(root == 2 && out[1] == ':')) {
            bs = 1;
        }

        if (oi + bs + n + 1 > cap) {
            return E_BUFFER_TOO_SMALL;
        }

        if (bs) {
            out[oi++] = '\\';
        }

        memcpy(out + oi, src + seg, n * 2);
        oi += n;
    }

    if (len > root && src[len - 1] == '\\' && oi > root && out[oi - 1] != '\\') {
        if (oi + 2 > cap) {
            return E_BUFFER_TOO_SMALL;
        }

        out[oi++] = '\\';
    }

    out[oi] = 0;
    *out_len = oi;
    return S_OK_;
}

static LONG pathcch_result(PathWork *w, PWSTR dst, SIZE_T cch, const WCHAR *src, SIZE_T len,
                           ULONG flags)
{
    SIZE_T n = 0, cap = cch < PATHCCH_BUF ? cch : PATHCCH_BUF;

    LONG hr = pathcch_canonical(src, len, w->out, cap, &n);
    if (hr) {
        return hr;
    }

    if ((flags & 0x20u) && n && w->out[n - 1] != '\\') { /* PATHCCH_ENSURE_TRAILING_SLASH */
        if (n + 2 > cap) {
            return E_BUFFER_TOO_SMALL;
        }

        w->out[n++] = '\\';
        w->out[n] = 0;
    }

    memcpy(dst, w->out, (n + 1) * 2);
    return S_OK_;
}

/* Copies a path into a buffer of PATHCCH_BUF characters. Its length, -1 if it does not fit. */
static INT64 pathcch_in(PCWSTR src, WCHAR *dst)
{
    INT64 n = src ? text_len(src, 1, PATHCCH_BUF - 1) : 0;
    if (n > 0) {
        memcpy(dst, src, (SIZE_T)n * 2);
    }

    if (n >= 0) {
        dst[n] = 0;
    }

    return n;
}

static LONG pathcch_combine(PathWork *w, PWSTR dst, SIZE_T cch, PCWSTR path, PCWSTR more,
                            ULONG flags)
{
    INT64 la = pathcch_in(path, w->a), lb = pathcch_in(more, w->b);
    SIZE_T base, bs = 0, root;
    *dst = 0; /* after both were read: dst may be path */

    if (la < 0 || lb < 0) {
        return E_BUFFER_TOO_SMALL;
    }

    if (!la && !lb) {
        return S_OK_;
    }

    if (!lb) {
        return pathcch_result(w, dst, cch, w->a, (SIZE_T)la, flags);
    }

    root = root_len(w->b, (SIZE_T)lb);

    base = (SIZE_T)la;
    if (root == 1) { /* "\dir": on the drive of path */
        base = root_len(w->a, (SIZE_T)la);
        if (base && w->a[base - 1] == '\\') {
            base--;
        } else if (!base) {
            la = 0;
        }
    } else if (la) {
        bs = w->a[la - 1] != '\\';
    }

    if (!la || root > 1) {
        return pathcch_result(w, dst, cch, w->b, (SIZE_T)lb, flags);
    }

    if (base + bs + (SIZE_T)lb >= PATHCCH_BUF) {
        return E_BUFFER_TOO_SMALL;
    }

    memcpy(w->joined, w->a, base * 2);

    if (bs) {
        w->joined[base] = '\\';
    }

    memcpy(w->joined + base + bs, w->b, ((SIZE_T)lb + 1) * 2);
    return pathcch_result(w, dst, cch, w->joined, base + bs + (SIZE_T)lb, flags);
}

LONG WINAPI PathCchCombineEx(PWSTR dst, SIZE_T cch, PCWSTR path, PCWSTR more, ULONG flags)
{
    PathWork *w;
    LONG hr;

    if (!path_args_ok(dst, cch)) {
        return E_INVALIDARG_;
    }

    if (!(w = HeapAlloc(GetProcessHeap(), 0, sizeof *w))) {
        return E_OUTOFMEMORY_;
    }

    hr = pathcch_combine(w, dst, cch, path, more, flags);
    HeapFree(GetProcessHeap(), 0, w);
    return hr;
}

LONG WINAPI PathCchCombine(PWSTR dst, SIZE_T cch, PCWSTR path, PCWSTR more)
{
    return PathCchCombineEx(dst, cch, path, more, 0);
}

LONG WINAPI PathCchCanonicalizeEx(PWSTR dst, SIZE_T cch, PCWSTR path, ULONG flags)
{
    PathWork *w;
    INT64 n;
    LONG hr;

    if (!path_args_ok(dst, cch)) {
        return E_INVALIDARG_;
    }

    *dst = 0;

    if (!path) {
        return E_INVALIDARG_;
    }

    if (!(w = HeapAlloc(GetProcessHeap(), 0, sizeof *w))) {
        return E_OUTOFMEMORY_;
    }

    n = pathcch_in(path, w->a);
    hr = n < 0 ? E_BUFFER_TOO_SMALL : pathcch_result(w, dst, cch, w->a, (SIZE_T)n, flags);
    HeapFree(GetProcessHeap(), 0, w);
    return hr;
}

LONG WINAPI PathCchCanonicalize(PWSTR dst, SIZE_T cch, PCWSTR path)
{
    return PathCchCanonicalizeEx(dst, cch, path, 0);
}

LONG WINAPI PathCchAppendEx(PWSTR path, SIZE_T cch, PCWSTR more, ULONG flags)
{
    if (more && more[0] == '\\' && more[1] != '\\') {
        more++;
    }

    return PathCchCombineEx(path, cch, path, more, flags);
}

LONG WINAPI PathCchAppend(PWSTR path, SIZE_T cch, PCWSTR more)
{
    return PathCchAppendEx(path, cch, more, 0);
}

LONG WINAPI PathCchRemoveFileSpec(PWSTR path, SIZE_T cch)
{
    INT64 len;
    SIZE_T root, end;

    if (!path_args_ok(path, cch) || (len = text_len(path, 1, (INT64)cch - 1)) < 0) {
        return E_INVALIDARG_;
    }

    root = root_len(path, (SIZE_T)len);

    end = (SIZE_T)len;
    if (end <= root) {
        return S_FALSE_;
    }

    if (path[end - 1] == '\\') {
        end--;
    }

    while (end > root && path[end - 1] != '\\') {
        end--;
    }

    if (end > root) {
        end--;
    }

    path[end] = 0;
    return S_OK_;
}

LONG WINAPI PathCchRemoveBackslashEx(PWSTR path, SIZE_T cch, PWSTR *end, SIZE_T *remaining)
{
    INT64 n;
    LONG hr = S_FALSE_;

    if (!path_args_ok(path, cch) || (n = text_len(path, 1, (INT64)cch - 1)) < 0) {
        return E_INVALIDARG_;
    }

    if (n && path[n - 1] == '\\' && (SIZE_T)n > root_len(path, (SIZE_T)n)) {
        path[--n] = 0;
        hr = S_OK_;
    }

    if (end) {
        *end = path + n;
    }

    if (remaining) {
        *remaining = cch - (SIZE_T)n;
    }

    return hr;
}

LONG WINAPI PathCchRemoveBackslash(PWSTR path, SIZE_T cch)
{
    return PathCchRemoveBackslashEx(path, cch, NULL, NULL);
}

LONG WINAPI PathCchAddBackslashEx(PWSTR path, SIZE_T cch, PWSTR *end, SIZE_T *remaining)
{
    INT64 n;
    LONG hr = S_FALSE_;

    if (!path_args_ok(path, cch) || (n = text_len(path, 1, (INT64)cch - 1)) < 0) {
        return E_INVALIDARG_;
    }

    if (n && path[n - 1] != '\\') {
        if ((SIZE_T)n + 2 > cch) {
            return E_BUFFER_TOO_SMALL;
        }

        path[n++] = '\\';
        path[n] = 0;
        hr = S_OK_;
    }

    if (end) {
        *end = path + n;
    }

    if (remaining) {
        *remaining = cch - (SIZE_T)n;
    }

    return hr;
}

LONG WINAPI PathCchAddBackslash(PWSTR path, SIZE_T cch)
{
    return PathCchAddBackslashEx(path, cch, NULL, NULL);
}

BOOL WINAPI PathCchIsRoot(PCWSTR path)
{
    INT64 len;

    if (!path || (len = text_len(path, 1, PATHCCH_MAX_CCH)) <= 0) {
        return FALSE;
    }

    if (len == 2 && is_letter(path[0]) && path[1] == ':') {
        return FALSE;
    }

    return root_len(path, (SIZE_T)len) == (SIZE_T)len;
}

LONG WINAPI PathCchStripPrefix(PWSTR path, SIZE_T cch)
{
    INT64 len;

    if (!path_args_ok(path, cch) || (len = text_len(path, 1, (INT64)cch - 1)) < 0) {
        return E_INVALIDARG_;
    }

    if (!has_long_prefix(path, (SIZE_T)len)) {
        return S_FALSE_;
    }

    if (has_unc_prefix(path, (SIZE_T)len)) {
        move_text(path + 2, path + 8, (SIZE_T)len - 8 + 1);
        return S_OK_;
    }

    if (len < 6 || !is_letter(path[4]) || path[5] != ':') {
        return S_FALSE_;
    }

    move_text(path, path + 4, (SIZE_T)len - 4 + 1);
    return S_OK_;
}

/* ------------------------------------------- user32.dll: rectangles */

static int no_access(void)
{
    nt_set_last_error(ERROR_NOACCESS);
    return 0;
}

static int rect_is_empty(const RECT *r) { return r->left >= r->right || r->top >= r->bottom; }

BOOL WINAPI SetRect(LPRECT r, int left, int top, int right, int bottom)
{
    if (!r) {
        return FALSE;
    }

    r->left = left;
    r->top = top;
    r->right = right;
    r->bottom = bottom;
    return TRUE;
}

BOOL WINAPI SetRectEmpty(LPRECT r) { return SetRect(r, 0, 0, 0, 0); }

BOOL WINAPI CopyRect(LPRECT dst, const RECT *src)
{
    if (!dst || !src) {
        return no_access();
    }

    *dst = *src;
    return TRUE;
}

BOOL WINAPI EqualRect(const RECT *a, const RECT *b)
{
    return a && b && a->left == b->left && a->top == b->top && a->right == b->right &&
           a->bottom == b->bottom;
}

BOOL WINAPI InflateRect(LPRECT r, int dx, int dy)
{
    return r ? SetRect(r, r->left - dx, r->top - dy, r->right + dx, r->bottom + dy) : FALSE;
}

BOOL WINAPI PtInRect(const RECT *r, POINT p)
{
    return r && p.x >= r->left && p.x < r->right && p.y >= r->top && p.y < r->bottom;
}

BOOL WINAPI IntersectRect(LPRECT dst, const RECT *a, const RECT *b)
{
    RECT r;

    if (!dst || !a || !b) {
        return no_access();
    }

    r.left = a->left > b->left ? a->left : b->left;
    r.top = a->top > b->top ? a->top : b->top;
    r.right = a->right < b->right ? a->right : b->right;
    r.bottom = a->bottom < b->bottom ? a->bottom : b->bottom;

    if (rect_is_empty(a) || rect_is_empty(b) || rect_is_empty(&r)) {
        SetRectEmpty(dst);
        return FALSE;
    }

    *dst = r;
    return TRUE;
}

BOOL WINAPI IsRectEmpty(const RECT *r) { return !r || rect_is_empty(r) ? TRUE : FALSE; }

BOOL WINAPI OffsetRect(LPRECT r, int dx, int dy)
{
    if (!r) {
        return FALSE;
    }

    r->left += dx;
    r->top += dy;
    r->right += dx;
    r->bottom += dy;
    return TRUE;
}

BOOL WINAPI UnionRect(LPRECT dst, const RECT *a, const RECT *b)
{
    if (!dst || !a || !b) {
        return no_access();
    }

    int ea = rect_is_empty(a), eb = rect_is_empty(b);
    if (ea && eb) {
        SetRectEmpty(dst);
        return FALSE;
    }

    if (ea) {
        *dst = *b;
        return TRUE;
    }

    if (eb) {
        *dst = *a;
        return TRUE;
    }

    dst->left = a->left < b->left ? a->left : b->left;
    dst->top = a->top < b->top ? a->top : b->top;
    dst->right = a->right > b->right ? a->right : b->right;
    dst->bottom = a->bottom > b->bottom ? a->bottom : b->bottom;
    return TRUE;
}

/* ------------------------------------------- usp10.dll: one glyph per character, left to right */

typedef struct _PETRA_SCRIPT_ITEM {
    int iCharPos;
    DWORD a; /* SCRIPT_ANALYSIS (4 bytes) */
} PETRA_SCRIPT_ITEM;

#define SCRIPT_LOGATTR_SOFT_BREAK  0x01
#define SCRIPT_LOGATTR_WHITE_SPACE 0x02
#define SCRIPT_LOGATTR_CHAR_STOP   0x04
#define SCRIPT_LOGATTR_WORD_STOP   0x08

LONG WINAPI ScriptItemize(const WCHAR *text, int n, int max_items, const void *control,
                          const void *state, void *items, int *count)
{
    (void)text;
    (void)control;
    (void)state;

    if (n <= 0 || max_items < 2 || !items || !count) {
        return E_INVALIDARG_;
    }

    memset(items, 0, 2 * sizeof(PETRA_SCRIPT_ITEM));
    ((PETRA_SCRIPT_ITEM *)items)[1].iCharPos = n; /* the item after the last */
    *count = 1;
    return S_OK_;
}

LONG WINAPI ScriptShape(HDC dc, void *cache, const WCHAR *text, int n, int max_glyphs,
                        void *analysis, WORD *glyphs, WORD *clusters, WORD *visattr, int *count)
{
    (void)dc;
    (void)cache;
    (void)analysis;

    if (n < 0 || !text || !glyphs || !clusters || !visattr || !count) {
        return E_INVALIDARG_;
    }

    if (n > max_glyphs) {
        return E_FAIL;
    }

    for (int i = 0; i < n; i++) {
        glyphs[i] = text[i];
        clusters[i] = (WORD)i;
        visattr[i] = 0x0010; /* uJustification = SCRIPT_JUSTIFY_CHARACTER */
    }
    *count = n;
    return S_OK_;
}

LONG WINAPI ScriptGetCMap(HDC dc, void *cache, const WCHAR *text, int n, DWORD flags, WORD *glyphs)
{
    (void)dc;
    (void)cache;
    (void)flags;

    if (n < 0 || !text || !glyphs) {
        return E_INVALIDARG_;
    }

    for (int i = 0; i < n; i++) {
        glyphs[i] = text[i];
    }
    return S_OK_;
}

LONG WINAPI ScriptBreak(const WCHAR *text, int n, const void *analysis, BYTE *attr)
{
    (void)analysis;

    if (n <= 0 || !text || !attr) {
        return E_INVALIDARG_;
    }

    for (int i = 0; i < n; i++) {
        WCHAR c = text[i];
        BYTE fl = SCRIPT_LOGATTR_CHAR_STOP;

        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            fl |= SCRIPT_LOGATTR_WHITE_SPACE;
        }

        if (!i || text[i - 1] == ' ' || text[i - 1] == '\t') {
            fl |= SCRIPT_LOGATTR_SOFT_BREAK | SCRIPT_LOGATTR_WORD_STOP;
        }

        attr[i] = fl;
    }
    return S_OK_;
}

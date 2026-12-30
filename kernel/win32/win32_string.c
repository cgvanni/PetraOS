/* win32_string.c -- kernel32.dll strings and user32.dll wsprintf.
 */
#include "win32_int.h"

/* ------------------------------------------------------------ strings */

u64 lstrlenA(u64 *a)
{
    i64 n;

    if (!a[0]) {
        return 0;
    }

    n = ulen(a[0], 0, MAX_STR);
    return n < 0 ? fail(ERROR_NOACCESS) : (u64)n;
}

u64 lstrcpyA(u64 *a)
{
    i64 n = ulen(a[1], 0, MAX_STR);
    if (n < 0 || !uok(a[0], (u64)n + 1, 1)) {
        return fail(ERROR_NOACCESS);
    }

    memmove((void *)a[0], (const void *)a[1], (usize)n + 1);
    return a[0];
}

u64 lstrcpynA(u64 *a)
{
    i32 maxc = (i32)a[2];
    if (maxc <= 0) {
        return a[0];
    }

    if (!a[0] || !a[1]) {
        return fail(ERROR_NOACCESS);
    }

    u8 *dst = (u8 *)a[0];
    const u8 *src = (const u8 *)a[1];
    u64 lim = (u64)maxc - 1;
    u64 i = 0;
    for (; i < lim; i++) {
        u64 sa = a[1] + i, da = a[0] + i;
        if ((i == 0 || ((sa & (PAGE_SIZE - 1)) == 0)) && !uok(sa, 1, 0)) {
            return fail(ERROR_NOACCESS);
        }

        if ((i == 0 || ((da & (PAGE_SIZE - 1)) == 0)) && !uok(da, 1, 1)) {
            return fail(ERROR_NOACCESS);
        }

        u8 c = src[i];
        if (!c) {
            break;
        }

        dst[i] = c;
    }

    if (!uok(a[0] + i, 1, 1)) {
        return fail(ERROR_NOACCESS);
    }

    dst[i] = 0;
    return a[0];
}

u64 lstrcpynW(u64 *a)
{
    i32 maxc = (i32)a[2];
    if (maxc <= 0) {
        return a[0];
    }

    if (!a[0] || !a[1]) {
        return fail(ERROR_NOACCESS);
    }

    u16 *dst = (u16 *)a[0];
    const u16 *src = (const u16 *)a[1];
    u64 lim = (u64)maxc - 1;
    u64 i = 0;
    for (; i < lim; i++) {
        u64 sa = a[1] + i * 2, da = a[0] + i * 2;

        u64 sp = sa & (PAGE_SIZE - 1), dp = da & (PAGE_SIZE - 1);
        if ((i == 0 || sp == 0 || sp == PAGE_SIZE - 1) && !uok(sa, 2, 0)) {
            return fail(ERROR_NOACCESS);
        }

        if ((i == 0 || dp == 0 || dp == PAGE_SIZE - 1) && !uok(da, 2, 1)) {
            return fail(ERROR_NOACCESS);
        }

        u16 c = src[i];
        if (!c) {
            break;
        }

        dst[i] = c;
    }

    if (!uok(a[0] + i * 2, 2, 1)) {
        return fail(ERROR_NOACCESS);
    }

    dst[i] = 0;
    return a[0];
}

static u64 str_compare(u64 *a, int ci)
{
    const u8 *s = (const u8 *)a[0], *t = (const u8 *)a[1];
    if (!s || !t) {
        return (u64)(i64)(s ? 1 : t ? -1 : 0);
    }

    if (ulen(a[0], 0, MAX_STR) < 0 || ulen(a[1], 0, MAX_STR) < 0) {
        return fail(ERROR_NOACCESS);
    }

    for (;; s++, t++) {
        int c1 = *s, c2 = *t;
        if (ci && c1 >= 'A' && c1 <= 'Z') {
            c1 += 32;
        }

        if (ci && c2 >= 'A' && c2 <= 'Z') {
            c2 += 32;
        }

        if (c1 != c2) {
            return (u64)(i64)(c1 < c2 ? -1 : 1);
        }

        if (!c1) {
            return 0;
        }
    }
}

u64 lstrcmpA(u64 *a) { return str_compare(a, 0); }

u64 lstrcmpiA(u64 *a) { return str_compare(a, 1); }

u64 lstrlenW(u64 *a)
{
    if (!a[0]) {
        return 0;
    }

    i64 n = ulen(a[0], 1, MAX_STR);
    return n < 0 ? fail(ERROR_NOACCESS) : (u64)n;
}

u64 lstrcpyW(u64 *a)
{
    i64 n = ulen(a[1], 1, MAX_STR);
    if (n < 0 || !uok(a[0], ((u64)n + 1) * 2, 1)) {
        return fail(ERROR_NOACCESS);
    }

    memmove((void *)a[0], (const void *)a[1], ((usize)n + 1) * 2);
    return a[0];
}

u64 lstrcatA(u64 *a)
{
    i64 n1 = ulen(a[0], 0, MAX_STR), n2 = ulen(a[1], 0, MAX_STR);
    if (n1 < 0 || n2 < 0 || !uok(a[0], (u64)n1 + (u64)n2 + 1, 1)) {
        return fail(ERROR_NOACCESS);
    }

    memmove((u8 *)a[0] + n1, (const void *)a[1], (usize)n2 + 1);
    return a[0];
}

u64 lstrcatW(u64 *a)
{
    i64 n1 = ulen(a[0], 1, MAX_STR), n2 = ulen(a[1], 1, MAX_STR);
    if (n1 < 0 || n2 < 0 || !uok(a[0], ((u64)n1 + (u64)n2 + 1) * 2, 1)) {
        return fail(ERROR_NOACCESS);
    }

    memmove((u16 *)a[0] + n1, (const void *)a[1], ((usize)n2 + 1) * 2);
    return a[0];
}

static u64 str_compare_w(u64 *a, int ci)
{
    const u16 *s = (const u16 *)a[0], *t = (const u16 *)a[1];
    if (!s || !t) {
        return (u64)(i64)(s ? 1 : t ? -1 : 0);
    }

    if (ulen(a[0], 1, MAX_STR) < 0 || ulen(a[1], 1, MAX_STR) < 0) {
        return fail(ERROR_NOACCESS);
    }

    for (;; s++, t++) {
        int c1 = *s, c2 = *t;
        if (ci && c1 >= 'A' && c1 <= 'Z') {
            c1 += 32;
        }

        if (ci && c2 >= 'A' && c2 <= 'Z') {
            c2 += 32;
        }

        if (c1 != c2) {
            return (u64)(i64)(c1 < c2 ? -1 : 1);
        }

        if (!c1) {
            return 0;
        }
    }
}

u64 lstrcmpW(u64 *a) { return str_compare_w(a, 0); }

u64 lstrcmpiW(u64 *a) { return str_compare_w(a, 1); }

/* FormatMessageA/W(dwFlags, lpSource, dwMessageId, dwLangId, lpBuffer, nSize, Args) */
static u64 format_message(u64 *a, int wide)
{
    u32 flags = (u32)a[0], msgid = (u32)a[2], nsize = (u32)a[5];
    u64 buf_arg = a[4];
    char msg[128];
    ksnprintf(msg, sizeof msg, "Win32 error %u (0x%X)", msgid, msgid);
    u32 len = (u32)kstrlen(msg);

    if (flags & FORMAT_MESSAGE_ALLOCATE_BUFFER) {
        if (!uok(buf_arg, 8, 1)) {
            return fail(ERROR_NOACCESS);
        }

        u64 need = ((u64)len + 1) << wide;

        u64 p = heap_alloc(need < nsize ? nsize : need, HEAP_ZERO_MEMORY);
        if (!p) {
            return 0;
        }

        uwrite_chars(p, msg, (u64)len + 1, wide);
        *(u64 *)buf_arg = p;
        return len;
    }

    if (!nsize) {
        return fail(ERROR_INSUFFICIENT_BUFFER);
    }

    i64 c = copy_out_trunc(buf_arg, nsize, msg, wide);
    return c < 0 ? fail(ERROR_NOACCESS) : (u64)c;
}

u64 FormatMessageA(u64 *a) { return format_message(a, 0); }

u64 FormatMessageW(u64 *a) { return format_message(a, 1); }

u64 SetThreadErrorMode(u64 *a)
{
    if (a[1]) {
        if (!uok(a[1], 4, 1)) {
            return fail(ERROR_NOACCESS);
        }

        *(u32 *)a[1] = 0;
    }

    return 1;
}

u64 SetThreadStackGuarantee(u64 *a)
{
    if (a[0] && !uok(a[0], 4, 1)) {
        return fail(ERROR_NOACCESS);
    }

    return 1;
}

u64 GetProcessTimes(u64 *a)
{
    u64 h = a[0];
    Process *p = NULL;
    int valid_handle = 0;

    if (h == H_PROCESS) {
        p = g_proc;
        valid_handle = (p != NULL);
    } else {
        u32 pid = sync_get_proc_id(h);
        if (pid) {
            valid_handle = 1;
            p = proc_by_pid(pid);
        }
    }

    if (!valid_handle) {
        return fail(ERROR_INVALID_HANDLE);
    }

    u64 ut = p ? proc_cpu_ticks(p) * (10000000ull / HZ) : 0; /* 100ns units */
    for (int i = 1; i <= 4; i++) {
        if (!a[i]) {
            continue;
        }

        if (!uok(a[i], 8, 1)) {
            return fail(ERROR_NOACCESS);
        }

        *(u64 *)a[i] = (i == 4) ? ut : 0;
    }
    return 1;
}

u64 GetProcessIoCounters(u64 *a) /* (hProcess, IO_COUNTERS *48B) */
{
    (void)a;

    if (!uok(a[1], sizeof(WinIoCounters), 1)) {
        return fail(ERROR_NOACCESS);
    }

    memset((void *)a[1], 0, sizeof(WinIoCounters));
    return 1;
}

/* K32GetPerformanceInfo(PERFORMANCE_INFORMATION *104B, cb) */
u64 K32GetPerformanceInfo(u64 *a)
{
    if ((u32)a[1] < (u32)sizeof(WinPerformanceInfo)) {
        return fail(ERROR_INSUFFICIENT_BUFFER);
    }

    if (!uok(a[0], sizeof(WinPerformanceInfo), 1)) {
        return fail(ERROR_NOACCESS);
    }

    u64 tot = mm_total_pages(), avail = mm_free_pages();
    u8 pi[sizeof(WinPerformanceInfo)];
    memset(pi, 0, sizeof pi);
    *(u32 *)(pi + 0) = (u32)sizeof(WinPerformanceInfo);
    *(u64 *)(pi + 8) = tot - avail;  /* CommitTotal */
    *(u64 *)(pi + 16) = tot;         /* CommitLimit */
    *(u64 *)(pi + 24) = tot - avail; /* CommitPeak */
    *(u64 *)(pi + 32) = tot;         /* PhysicalTotal */
    *(u64 *)(pi + 40) = avail;       /* PhysicalAvailable */
    *(u64 *)(pi + 72) = PAGE_SIZE;   /* PageSize */
    *(u32 *)(pi + 80) = 16;          /* HandleCount */
    *(u32 *)(pi + 84) = 1;           /* ProcessCount */
    *(u32 *)(pi + 88) = (u32)(g_proc->nthreads > 0 ? g_proc->nthreads : 1);
    memcpy((void *)a[0], pi, sizeof pi);
    return 1;
}

u64 ReadProcessMemory(u64 *a) /* (hProc, base, buf, sz, &read) */
{
    u64 h = a[0], src = a[1], dst = a[2], sz = a[3], pn = a[4];
    if (h != H_PROCESS && sync_get_proc_id(h) != g_proc->pid) {
        return fail(ERROR_ACCESS_DENIED);
    }

    if (pn && !uok(pn, 8, 1)) {
        return fail(ERROR_NOACCESS);
    }

    if (!uok(src, sz, 0) || !uok(dst, sz, 1)) {
        return fail(ERROR_NOACCESS);
    }

    if (sz) {
        memcpy((void *)dst, (const void *)src, (usize)sz);
    }

    if (pn) {
        *(u64 *)pn = sz;
    }

    return 1;
}

u64 VirtualQueryEx(u64 *a) /* (hProc, addr, mbi, len) */
{
    if (a[0] != H_PROCESS && sync_get_proc_id(a[0]) != g_proc->pid) {
        return fail(ERROR_ACCESS_DENIED);
    }

    u64 b[3] = {a[1], a[2], a[3]};
    return VirtualQuery(b);
}

/* GetLogicalProcessorInformation(buf, &retLen):
   24B per entry on WoW64 x86, 32B per entry on x64.
   Emits RelationProcessorCore (0) per CPU + 1 RelationNumaNode (1) + 1 RelationProcessorPackage
   (3). */
u64 GetLogicalProcessorInformation(u64 *a)
{
    if (!uok(a[1], 4, 1)) {
        return fail(ERROR_NOACCESS);
    }

    u32 nc = (u32)cpu_count();
    if (!nc) {
        nc = 1;
    }

    if (IS_WOW64 && nc > 32) {
        nc = 32;
    }

    u32 esz = IS_WOW64 ? 24u : (u32)sizeof(WinSysLogicalProcInfo);
    u32 need = (nc + 2u) * esz, have = *(const u32 *)a[1];
    *(u32 *)a[1] = need;

    if (!a[0] || have < need) {
        return fail(ERROR_INSUFFICIENT_BUFFER);
    }

    if (!uok(a[0], need, 1)) {
        return fail(ERROR_NOACCESS);
    }

    memset((void *)a[0], 0, need);
    u64 all_mask = IS_WOW64 ? (nc >= 32 ? 0xFFFFFFFFull : (1ull << nc) - 1)
                            : (nc >= 64 ? ~0ull : (1ull << nc) - 1);
    for (u32 i = 0; i < nc; i++) {
        u8 *e = (u8 *)a[0] + (usize)i * esz;

        if (IS_WOW64) {
            *(u32 *)(e + 0) = 1u << i;
            *(u32 *)(e + 4) = RelationProcessorCore;
        } else {
            *(u64 *)(e + 0) = 1ull << (i < 64 ? i : 63);
            *(u32 *)(e + 8) = RelationProcessorCore;
        }
    }
    /* RelationNumaNode: NodeNumber = 0 */
    {
        u8 *e = (u8 *)a[0] + (usize)nc * esz;

        if (IS_WOW64) {
            *(u32 *)(e + 0) = (u32)all_mask;
            *(u32 *)(e + 4) = RelationNumaNode;
        } else {
            *(u64 *)(e + 0) = all_mask;
            *(u32 *)(e + 8) = RelationNumaNode;
        }
    }
    /* RelationProcessorPackage */
    {
        u8 *e = (u8 *)a[0] + (usize)(nc + 1u) * esz;

        if (IS_WOW64) {
            *(u32 *)(e + 0) = (u32)all_mask;
            *(u32 *)(e + 4) = RelationProcessorPackage;
        } else {
            *(u64 *)(e + 0) = all_mask;
            *(u32 *)(e + 8) = RelationProcessorPackage;
        }
    }
    return 1;
}

/* GetLogicalProcessorInformationEx(rel, buf, &retLen) */
u64 GetLogicalProcessorInformationEx(u64 *a)
{
    u32 rel = (u32)a[0];

    if (!uok(a[2], 4, 1)) {
        return fail(ERROR_NOACCESS);
    }

    u32 nc = (u32)cpu_count();
    if (!nc) {
        nc = 1;
    }

    if (IS_WOW64 && nc > 32) {
        nc = 32;
    }

    u32 have = *(const u32 *)a[2];
    u32 core_sz = IS_WOW64 ? 44u : 48u;
    u32 grp_sz = IS_WOW64 ? 76u : (u32)sizeof(WinSysLogicalProcInfoEx);
    u64 all_mask = IS_WOW64 ? (nc >= 32 ? 0xFFFFFFFFull : (1ull << nc) - 1)
                            : (nc >= 64 ? ~0ull : (1ull << nc) - 1);

    if (rel == RelationProcessorCore || rel == RelationAll) {
        u32 need = nc * core_sz + (rel == RelationAll ? (2u * core_sz + grp_sz) : 0u);
        *(u32 *)a[2] = need;

        if (!a[1] || have < need) {
            return fail(ERROR_INSUFFICIENT_BUFFER);
        }

        if (!uok(a[1], need, 1)) {
            return fail(ERROR_NOACCESS);
        }

        memset((void *)a[1], 0, need);
        u8 *p = (u8 *)a[1];
        for (u32 i = 0; i < nc; i++) {
            *(u32 *)(p + 0) = RelationProcessorCore;
            *(u32 *)(p + 4) = core_sz;
            *(u16 *)(p + 30) = 1; /* GroupCount */

            if (IS_WOW64) {
                *(u32 *)(p + 32) = 1u << i;
            } else {
                *(u64 *)(p + 32) = 1ull << (i < 64 ? i : 63);
            }

            p += core_sz;
        }

        if (rel == RelationAll) {
            *(u32 *)(p + 0) = RelationNumaNode;
            *(u32 *)(p + 4) = core_sz;

            if (IS_WOW64) {
                *(u32 *)(p + 32) = (u32)all_mask;
            } else {
                *(u64 *)(p + 32) = all_mask;
            }

            p += core_sz;
            *(u32 *)(p + 0) = RelationProcessorPackage;
            *(u32 *)(p + 4) = core_sz;
            *(u16 *)(p + 30) = 1;

            if (IS_WOW64) {
                *(u32 *)(p + 32) = (u32)all_mask;
            } else {
                *(u64 *)(p + 32) = all_mask;
            }

            p += core_sz;
            *(u32 *)(p + 0) = RelationGroup;
            *(u32 *)(p + 4) = grp_sz;
            *(u16 *)(p + 8) = 1;
            *(u16 *)(p + 10) = 1;
            p[32] = (u8)(nc > 64 ? 64 : nc);
            p[33] = (u8)(nc > 64 ? 64 : nc);

            if (IS_WOW64) {
                *(u32 *)(p + 72) = (u32)all_mask;
            } else {
                *(u64 *)(p + 72) = all_mask;
            }
        }

        return 1;
    }

    if (rel == RelationNumaNode || rel == RelationProcessorPackage) {
        u32 need = core_sz;
        *(u32 *)a[2] = need;

        if (!a[1] || have < need) {
            return fail(ERROR_INSUFFICIENT_BUFFER);
        }

        if (!uok(a[1], need, 1)) {
            return fail(ERROR_NOACCESS);
        }

        u8 *p = (u8 *)a[1];
        memset(p, 0, need);
        *(u32 *)(p + 0) = rel;
        *(u32 *)(p + 4) = core_sz;

        if (rel == RelationProcessorPackage) {
            *(u16 *)(p + 30) = 1;
        }

        if (IS_WOW64) {
            *(u32 *)(p + 32) = (u32)all_mask;
        } else {
            *(u64 *)(p + 32) = all_mask;
        }

        return 1;
    }

    if (rel == RelationGroup) {
        u32 need = grp_sz;
        *(u32 *)a[2] = need;

        if (!a[1] || have < need) {
            return fail(ERROR_INSUFFICIENT_BUFFER);
        }

        if (!uok(a[1], need, 1)) {
            return fail(ERROR_NOACCESS);
        }

        u8 g[sizeof(WinSysLogicalProcInfoEx)];
        memset(g, 0, sizeof g);
        *(u32 *)(g + 0) = RelationGroup;
        *(u32 *)(g + 4) = grp_sz;
        *(u16 *)(g + 8) = 1;             /* MaximumGroupCount */
        *(u16 *)(g + 10) = 1;            /* ActiveGroupCount */
        g[32] = (u8)(nc > 64 ? 64 : nc); /* MaximumProcessorCount */
        g[33] = (u8)(nc > 64 ? 64 : nc); /* ActiveProcessorCount */

        if (IS_WOW64) {
            *(u32 *)(g + 72) = (u32)all_mask;
        } else {
            *(u64 *)(g + 72) = all_mask;
        }

        memcpy((void *)a[1], g, grp_sz);
        return 1;
    }

    *(u32 *)a[2] = 0;
    return 1;
}

/* ----------------------------------------------------------- wsprintf */
/* The user format is copied into the kernel and interpreted here, one
   conversion at a time: %s arguments are user pointers and are copied with
   validation, numbers are formatted by ksnprintf from a kernel value. */

#define WSP_CAP 1024 /* output limit incl. NUL, as Windows */
static char s_out[WSP_CAP];
static u32 s_len;

static void out_c(char c)
{
    if (s_len < WSP_CAP - 1) {
        s_out[s_len++] = c;
    }
}

static void out_rep(char c, u64 n)
{
    while (n-- && s_len < WSP_CAP - 1) {
        s_out[s_len++] = c;
    }
}

/* Arguments: a kernel copy of the 10 register/stack slots (wsprintfA), or a
   user va_list (k == NULL) whose 8-byte slots are validated one by one. */
typedef struct FmtArgs {
    const u64 *k;
    u64 uva;
    u32 next;
} FmtArgs;

static int fmt_arg(FmtArgs *fa, u64 *v)
{
    u32 i = fa->next++;

    if (fa->k) {
        *v = i < 10 ? fa->k[i] : 0; /* only 12 arguments reach the kernel */
        return 1;
    }

    if (!uok(fa->uva + 8ull * i, 8, 0)) {
        return 0;
    }

    *v = *(const u64 *)(fa->uva + 8ull * i);
    return 1;
}

/* Format into s_out. Returns the length, or -1 on a bad user pointer. */
static i64 wsp_format(u64 fmt, FmtArgs *fa)
{
    static char f[WSP_CAP], str[WSP_CAP];

    if (ucopy(fmt, 0, f, sizeof f) < 0) {
        return -1;
    }

    s_len = 0;
    for (const char *p = f; *p;) {
        int left = 0, zero = 0, alt = 0, size = 0; /* size: 1 h, 2 l/w, 3 64-bit */
        u32 width = 0, prec = WSP_CAP;
        u64 v;
        char t;

        if (*p != '%') {
            out_c(*p++);
            continue;
        }

        for (p++;; p++) {
            if (*p == '-') {
                left = 1;
            } else if (*p == '0') {
                zero = 1;
            } else if (*p == '#') {
                alt = 1;
            } else {
                break;
            }
        }
        for (; *p >= '0' && *p <= '9'; p++) {
            if (width < WSP_CAP) {
                width = width * 10 + (u32)(*p - '0');
            }
        }

        if (*p == '.') {
            for (prec = 0, p++; *p >= '0' && *p <= '9'; p++) {
                if (prec < WSP_CAP) {
                    prec = prec * 10 + (u32)(*p - '0');
                }
            }
        }

        if (*p == 'h') {
            size = 1;
            p++;
        } else if (*p == 'l' || *p == 'w') {
            size = 2;

            if (*++p == 'l') {
                size = 3;
                p++;
            }
        } else if (p[0] == 'I' && p[1] == '6' && p[2] == '4') {
            size = 3;
            p += 3;
        }

        if (!(t = *p)) {
            break;
        }

        p++;
        switch (t) {
        case '%': out_c('%'); break;
        case 'c':
        case 'C': { /* %C, %lc: wide char in wsprintfA */
            int wide = t == 'C' ? size != 1 : size == 2;
            char ch;

            if (!fmt_arg(fa, &v)) {
                return -1;
            }

            ch = wide && (u16)v > 0xFF ? '?' : (char)v;

            if (!left && width > 1) {
                out_rep(' ', width - 1);
            }

            out_c(ch);

            if (left && width > 1) {
                out_rep(' ', width - 1);
            }

            break;
        }
        case 's':
        case 'S': { /* %S, %ls, %ws: wide string */
            int wide = t == 'S' ? size != 1 : size == 2;
            u64 lim = prec < WSP_CAP - 1 ? prec : WSP_CAP - 1;
            i64 n;

            if (!fmt_arg(fa, &v)) {
                return -1;
            }

            if (!v) {
                n = (i64)kstrlcpy(str, "(null)", sizeof str);
            } else if ((n = ucopy(v, wide, str, lim + 1)) == -1) {
                return -1;
            }

            if (n < 0 || (u64)n > lim) {
                n = (i64)lim;
            }

            if (!left && width > n) {
                out_rep(' ', width - (u64)n);
            }

            for (i64 i = 0; i < n; i++) {
                out_c(str[i]);
            }

            if (left && width > n) {
                out_rep(' ', width - (u64)n);
            }

            break;
        }
        case 'd':
        case 'i':
        case 'u':
        case 'x':
        case 'X':
        case 'p': {
            char spec[24], *q = spec;
            int is64 = size == 3 || t == 'p';

            if (!fmt_arg(fa, &v)) {
                return -1;
            }

            if (size == 1) {
                v = (t == 'd' || t == 'i') ? (u32)(i32)(i16)v : (u16)v;
            } else if (!is64) {
                v = (u32)v; /* 'l' is 32-bit in Win64 */
            }

            if (t == 'p') {
                t = 'X';
                left = 0;
                zero = 1;
                width = 16;
            }

            if (alt && v && (t == 'x' || t == 'X')) {
                out_c('0');
                out_c(t);
                width = width > 2 ? width - 2 : 0;
            }

            *q++ = '%';

            if (left) {
                *q++ = '-';
            }

            if (zero) {
                *q++ = '0';
            }

            if (width) {
                ksnprintf(q, 8, "%u", width);
                q += kstrlen(q);
            }

            if (is64) {
                *q++ = 'l';
                *q++ = 'l';
            }

            *q++ = t;
            *q = 0;
            ksnprintf(s_out + s_len, WSP_CAP - s_len, spec, v);
            s_len += (u32)kstrlen(s_out + s_len);
            break;
        }
        default: /* unknown: the character itself */ out_c(t);
        }
    }
    s_out[s_len] = 0;
    return s_len;
}

static u64 wsp_finish(u64 dst, i64 n)
{
    if (n < 0 || !uput(dst, s_out, (u64)n + 1)) {
        return fail(ERROR_NOACCESS);
    }

    return (u64)n;
}

u64 wsprintfA(u64 *a) /* (buf, fmt, ...) */
{
    FmtArgs fa = {a + 2, 0, 0};
    return wsp_finish(a[0], wsp_format(a[1], &fa));
}

u64 wvsprintfA(u64 *a) /* (buf, fmt, va_list) */
{
    FmtArgs fa = {NULL, a[2], 0};
    return wsp_finish(a[0], wsp_format(a[1], &fa));
}

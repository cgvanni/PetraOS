/* win32_iocp.c -- kernel32.dll: I/O completion ports, thread pool objects,
 *                 and auxiliary Win32 / crypt32 / shlwapi helpers.
 *
 * Known gaps:
 *   - CertVerifyTimeValidity compares NotBefore/NotAfter against the supplied
 *     FILETIME or current UTC wall clock, without parsing X.509 certificate
 *     chains or revocation lists.
 *   - `IocpPkt` does not store an NTSTATUS field (preexisting limitation shared
 *     with async pipes): cancelled overlapped locks/pipes dequeue as TRUE from
 *     `GetQueuedCompletionStatus`, with `STATUS_CANCELLED` in `OVERLAPPED.Internal`.
 *   - GetPrivateProfileStringW/WritePrivateProfileStringW cap INI files at
 *     64 KB (both on-disk and after UTF-8 conversion, refusing larger files
 *     with ERROR_NOT_ENOUGH_MEMORY rather than truncating), section/key names
 *     at 511 UTF-8 bytes (ASCII case-folding only), and written values at
 *     16 KB UTF-8, while preserving UTF-8 and UTF-16LE BOM encoding;
 *     UTF-16BE BOM files are refused, and GetPrivateProfileStringA,
 *     WritePrivateProfileStringA, and GetPrivateProfileIntW are not exported.
 *   - DPAPI helpers (CryptProtectData/CryptUnprotectData) pass blobs through
 *     without per-user key encryption.
 */
#include "win32_int.h"
#include "gpudev.h"

#define ERROR_ABANDONED_WAIT_0     735

/* --------------------------------------------------- IOCP */
#define MAX_IOCP          128
#define MAX_IOCP_PER_PROC 32
#define IOCP_RING         256
typedef char iocp_handles_fit[(H_IOCP0 >= H_MAP_END && H_IOCP0 + 4ull * MAX_IOCP <= H_IOCP_END) ? 1 : -1];

typedef struct IocpPkt {
    u32 bytes;
    u64 key;
    u64 overlapped;
} IocpPkt;

typedef struct Iocp {
    int            used;
    int            closing;
    u32            gen;
    struct Process *owner;
    u32            head, tail, count;
    IocpPkt        ring[IOCP_RING];
} Iocp;

static Iocp s_iocp[MAX_IOCP];

void iocp_proc_exit(struct Process *p)
{
    for (int i = 0; i < MAX_IOCP; i++)
        if (s_iocp[i].used && s_iocp[i].owner == p) {
            s_iocp[i].closing = 1;
            s_iocp[i].used = 0;
            sched_wake(&s_iocp[i]);
        }
}

static Iocp *iocp_lookup_proc(struct Process *p, u64 h)
{
    if (!p || h < H_IOCP0 || ((h - H_IOCP0) & 3)) return NULL;
    u64 idx = (h - H_IOCP0) / 4;
    if (idx >= MAX_IOCP || !s_iocp[idx].used || s_iocp[idx].owner != p) return NULL;
    return &s_iocp[idx];
}

static Iocp *iocp_lookup(u64 h) { return iocp_lookup_proc(g_proc, h); }

int iocp_post_proc(struct Process *p, u64 port, u32 bytes, u64 key, u64 ov)
{
    Iocp *q = iocp_lookup_proc(p, port);
    if (!q || q->closing) return 0;
    if (q->count >= IOCP_RING) {
        kprintf("iocp: ring full (IOCP_RING=%d)\n", IOCP_RING);
        return 0;
    }
    q->ring[q->tail].bytes = bytes;
    q->ring[q->tail].key = key;
    q->ring[q->tail].overlapped = ov;
    q->tail = (q->tail + 1) % IOCP_RING;
    q->count++;
    sched_wake(q);
    return 1;
}

int iocp_post(u64 port, u32 bytes, u64 key, u64 ov)
{
    return iocp_post_proc(g_proc, port, bytes, key, ov);
}

int iocp_close(u64 h)
{
    Iocp *q = iocp_lookup(h);
    if (!q) return 0;
    q->closing = 1;
    q->used = 0;
    sched_wake(q);
    return 1;
}

u64 CreateIoCompletionPort(u64 *a)       /* (FileHandle, ExistingPort, Key, ConcThreads) */
{
    u64 port = 0;
    if (a[1]) {
        Iocp *q = iocp_lookup(a[1]);
        if (!q || q->closing) return fail(ERROR_INVALID_HANDLE);
        port = a[1];
    } else {
        int owned = 0;
        for (int i = 0; i < MAX_IOCP; i++)
            if (s_iocp[i].used && s_iocp[i].owner == g_proc) owned++;
        if (owned >= MAX_IOCP_PER_PROC) {
            kprintf("iocp: per-process limit reached (%d)\n", MAX_IOCP_PER_PROC);
            return fail(ERROR_NOT_ENOUGH_MEMORY);
        }
        for (int i = 0; i < MAX_IOCP; i++) {
            if (!s_iocp[i].used) {
                u32 gen = s_iocp[i].gen + 1u;
                if (!gen) gen = 1u;
                memset(&s_iocp[i], 0, sizeof s_iocp[i]);
                s_iocp[i].used = 1;
                s_iocp[i].gen = gen;
                s_iocp[i].owner = g_proc;
                port = H_IOCP0 + (u64)i * 4;
                break;
            }
        }
        if (!port) {
            kprintf("iocp: table full (MAX_IOCP=%d)\n", MAX_IOCP);
            return fail(ERROR_NOT_ENOUGH_MEMORY);
        }
    }
    if (a[0] != INVALID_HANDLE_VAL && a[0] != 0)
        file32_pipe_set_iocp(a[0], port, a[2]);
    return port;
}

u64 PostQueuedCompletionStatus(u64 *a)   /* (Port, dwBytes, Key, lpOverlapped) */
{
    Iocp *q = iocp_lookup(a[0]);
    if (!q || q->closing) return fail(ERROR_INVALID_HANDLE);
    if (q->count >= IOCP_RING) {
        kprintf("iocp: ring full (IOCP_RING=%d)\n", IOCP_RING);
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }
    q->ring[q->tail].bytes = (u32)a[1];
    q->ring[q->tail].key = a[2];
    q->ring[q->tail].overlapped = a[3];
    q->tail = (q->tail + 1) % IOCP_RING;
    q->count++;
    sched_wake(q);
    return 1;
}

u64 GetQueuedCompletionStatus(u64 *a)    /* (Port, &bytes, &key, &ov, dwMs) */
{
    Iocp *q = iocp_lookup(a[0]);
    u32 ms = (u32)a[4];
    if (!q || q->closing) return fail(ERROR_INVALID_HANDLE);
    if (!uok(a[1], 4, 1) || !uok(a[2], 8, 1) || !uok(a[3], 8, 1)) return fail(ERROR_NOACCESS);
    u32 gen = q->gen;
    u64 end = (ms == INFINITE) ? (~0ull >> 1) : (g_ticks + ((u64)ms * HZ + 999) / 1000);
    while (q->used && q->owner == g_proc && q->gen == gen && !q->closing && q->count == 0) {
        if (ms == 0 || (ms != INFINITE && g_ticks >= end)) {
            if (uok(a[3], 8, 1)) *(u64 *)a[3] = 0;
            return fail(WAIT_TIMEOUT);
        }
        sched_block(q, ms == INFINITE ? 0 : end - g_ticks);
        proc_check_kill();
    }
    if (!q->used || q->owner != g_proc || q->gen != gen || q->closing) {
        if (uok(a[3], 8, 1)) *(u64 *)a[3] = 0;
        return fail(ERROR_ABANDONED_WAIT_0);
    }
    if (!uok(a[1], 4, 1) || !uok(a[2], 8, 1) || !uok(a[3], 8, 1)) return fail(ERROR_NOACCESS);
    IocpPkt pkt = q->ring[q->head];
    q->head = (q->head + 1) % IOCP_RING;
    q->count--;
    *(u32 *)a[1] = pkt.bytes;
    *(u64 *)a[2] = pkt.key;
    *(u64 *)a[3] = pkt.overlapped;
    return 1;
}

/* OVERLAPPED_ENTRY: 32 bytes on x64 (+0 key, +8 ov, +16 internal, +24 bytes). */
u64 GetQueuedCompletionStatusEx(u64 *a)  /* (Port, entries, ulCount, &ulRemoved, dwMs, fAlertable) */
{
    Iocp *q = iocp_lookup(a[0]);
    u32 cap = (u32)a[2], ms = (u32)a[4];
    if (!q || q->closing) return fail(ERROR_INVALID_HANDLE);
    if (!cap || !uok(a[3], 4, 1) || !uok(a[1], (u64)cap * sizeof(WinOverlappedEntry), 1)) return fail(ERROR_INVALID_PARAMETER);
    u32 gen = q->gen;
    u64 end = (ms == INFINITE) ? (~0ull >> 1) : (g_ticks + ((u64)ms * HZ + 999) / 1000);
    while (q->used && q->owner == g_proc && q->gen == gen && !q->closing && q->count == 0) {
        if (ms == 0 || (ms != INFINITE && g_ticks >= end)) {
            if (uok(a[3], 4, 1)) *(u32 *)a[3] = 0;
            return fail(WAIT_TIMEOUT);
        }
        sched_block(q, ms == INFINITE ? 0 : end - g_ticks);
        proc_check_kill();
    }
    if (!q->used || q->owner != g_proc || q->gen != gen || q->closing) {
        if (uok(a[3], 4, 1)) *(u32 *)a[3] = 0;
        return fail(ERROR_ABANDONED_WAIT_0);
    }
    u32 n = q->count < cap ? q->count : cap;
    if (!uok(a[1], (u64)n * sizeof(WinOverlappedEntry), 1) || !uok(a[3], 4, 1)) return fail(ERROR_NOACCESS);
    for (u32 i = 0; i < n; i++) {
        IocpPkt pkt = q->ring[q->head];
        q->head = (q->head + 1) % IOCP_RING;
        q->count--;
        u8 *e = (u8 *)(a[1] + (u64)i * sizeof(WinOverlappedEntry));
        *(u64 *)(e + 0)  = pkt.key;
        *(u64 *)(e + 8)  = pkt.overlapped;
        *(u64 *)(e + 16) = 0;
        *(u32 *)(e + 24) = pkt.bytes;
        *(u32 *)(e + 28) = 0;
    }
    *(u32 *)a[3] = n;
    return 1;
}

/* Shared ChaCha20 CSPRNG helper for ProcessPrng, BCryptGenRandom, CryptGenRandom,
   SystemFunction036 (RtlGenRandom), and CoCreateGuid. */
#define PRNG_PIECE (256ull << 10)

int prng_fill(u64 dst, u64 len)
{
    if (!len) return 1;
    if (!dst || !uok(dst, len, 1)) return 0;
    while (len) {
        /* A large request gives up the CPU between pieces. Another thread may
           have freed the buffer meanwhile, so each piece is checked again. */
        u64 n = len < PRNG_PIECE ? len : PRNG_PIECE;
        if (!uok(dst, n, 1)) return 0;
        csprng_bytes((void *)dst, n);
        dst += n;
        len -= n;
        if (len && this_cpu()->need_resched) sched_yield();
    }
    return 1;
}

u64 CryptGenRandom(u64 *a) { return prng_fill(a[2], (u32)a[1]) ? 1 : fail(ERROR_NOACCESS); }

u64 GetSystemDirectoryA(u64 *a)  { return copy_out_str(a[0], (u32)a[1], "C:\\Windows\\System32", 0, 0); }

u64 GetSystemDirectoryW(u64 *a)  { return copy_out_str(a[0], (u32)a[1], "C:\\Windows\\System32", 1, 0); }

u64 GetSystemWow64DirectoryA(u64 *a) { return copy_out_str(a[0], (u32)a[1], "C:\\Windows\\SysWOW64", 0, 0); }

u64 GetSystemWow64DirectoryW(u64 *a) { return copy_out_str(a[0], (u32)a[1], "C:\\Windows\\SysWOW64", 1, 0); }

u64 GetWindowsDirectoryA(u64 *a) { return copy_out_str(a[0], (u32)a[1], "C:\\Windows", 0, 0); }

u64 GetWindowsDirectoryW(u64 *a) { return copy_out_str(a[0], (u32)a[1], "C:\\Windows", 1, 0); }

u64 IsWow64Process(u64 *a)
{
    if (!uok(a[1], 4, 1)) return fail(ERROR_NOACCESS);
    if (a[0] == H_PROCESS || (u32)a[0] == (u32)H_PROCESS) {
        *(u32 *)a[1] = IS_WOW64 ? 1u : 0u;
        return 1;
    }
    *(u32 *)a[1] = 0;
    return 1;
}

u64 GetConsoleWindow(u64 *a)         { (void)a; return 0; }

/* x86-64 keeps the instruction cache up to date. */
u64 FlushInstructionCache(u64 *a)    { (void)a; return 1; }

u64 GetLargePageMinimum(u64 *a)      { (void)a; return 2u << 20; }

u64 SetProcessAffinityMask(u64 *a) { (void)a; return fail(ERROR_CALL_NOT_IMPLEMENTED); }

u64 CreateJobObjectW(u64 *a)         { (void)a; return 0x61000ull; }

/* Jobs have no effect: the limits are not applied, and processes of a job do not end together.
   cargo.exe creates one for its compilers. */
u64 AssignProcessToJobObject(u64 *a) { (void)a; return 1; }

u64 SetInformationJobObject(u64 *a)  { (void)a; return 1; }

u64 HeapQueryInformation(u64 *a)     { (void)a; return fail(ERROR_CALL_NOT_IMPLEMENTED); }

u64 HeapWalk(u64 *a)                 { (void)a; return fail(ERROR_NO_MORE_ITEMS); }

u64 K32EnumProcessModulesEx(u64 *a)  /* (hProc, lphModule, cb, lpcbNeeded, dwFilter) */
{
    if (!uok(a[3], 4, 1)) return fail(ERROR_NOACCESS);
    u32 need = g_nmods * 8u, cb = (u32)a[2];
    *(u32 *)a[3] = need;
    if (a[1] && cb) {
        u32 n = cb / 8u;
        if (n > g_nmods) n = g_nmods;
        if (!uok(a[1], (u64)n * 8ull, 1)) return fail(ERROR_NOACCESS);
        for (u32 i = 0; i < n; i++) ((u64 *)a[1])[i] = g_mods[i].base;
    }
    return 1;
}

static u64 expand_env_strings(u64 *a, int wide) /* (src, dst, cch) */
{
    char src[512], out[512];
    if (ucopy(a[0], wide, src, sizeof src) < 0) return fail(ERROR_NOACCESS);
    usize oi = 0;
    for (usize i = 0; src[i] && oi + 1 < sizeof out; ) {
        if (src[i] == '%') {
            usize j = i + 1;
            while (src[j] && src[j] != '%') j++;
            if (src[j] == '%' && j > i + 1 && j - i - 1 < 128) {
                char key[128];
                memcpy(key, src + i + 1, j - i - 1);
                key[j - i - 1] = 0;
                const char *val = NULL;
                if (env_find(key, &val) && val) {
                    while (*val && oi + 1 < sizeof out) out[oi++] = *val++;
                    i = j + 1;
                    continue;
                }
            }
        }
        out[oi++] = src[i++];
    }
    out[oi] = 0;
    return copy_out_str(a[1], (u32)a[2], out, wide, 1);
}

u64 ExpandEnvironmentStringsA(u64 *a) { return expand_env_strings(a, 0); }

u64 ExpandEnvironmentStringsW(u64 *a) { return expand_env_strings(a, 1); }

/* bcryptprimitives.dll!ProcessPrng(pbData, cbData) */
u64 ProcessPrng(u64 *a) { return prng_fill(a[0], a[1]) ? 1 : fail(ERROR_NOACCESS); }

/* bcrypt.dll / bcryptprimitives.dll: BCryptGenRandom(hAlg, pbBuffer, cbBuffer, dwFlags) -> NTSTATUS */
u64 BCryptGenRandom(u64 *a)
{
    return prng_fill(a[1], (u32)a[2]) ? 0 : STATUS_INVALID_PARAMETER;
}

/* shell32.dll!CommandLineToArgvW(lpCmdLine, pNumArgs) */
u64 CommandLineToArgvW(u64 *a)
{
    if (!a[0] || !uok(a[1], 4, 1)) return fail(ERROR_INVALID_PARAMETER);
    i64 clen = ulen(a[0], 1, CMDLINE_MAX);
    if (clen < 0) return fail(ERROR_NOACCESS);
    const u16 *s = (const u16 *)a[0];
    u32 nargs = 0;
    for (i64 i = 0; i < clen; ) {
        while (i < clen && (s[i] == ' ' || s[i] == '\t')) i++;
        if (i >= clen) break;
        nargs++;
        int q = 0;
        while (i < clen && (q || (s[i] != ' ' && s[i] != '\t'))) {
            if (s[i] == '"') q = !q;
            i++;
        }
    }
    if (!nargs) nargs = 1;
    u32 ptr_sz = IS_WOW64 ? 4u : 8u;
    u64 buf_sz = (u64)(nargs + 1) * (u64)ptr_sz + ((u64)clen + 2) * 2ull;
    u64 mem = heap_alloc(buf_sz, HEAP_ZERO_MEMORY);
    if (!mem) return 0;
    u16 *out  = (u16 *)(mem + (u64)(nargs + 1) * (u64)ptr_sz);
    u32 idx = 0;
    for (i64 i = 0; i < clen && idx < nargs; ) {
        while (i < clen && (s[i] == ' ' || s[i] == '\t')) i++;
        if (i >= clen) break;
        if (IS_WOW64) ((u32 *)mem)[idx++] = (u32)(u64)out;
        else          ((u64 *)mem)[idx++] = (u64)out;
        int q = 0;
        while (i < clen && (q || (s[i] != ' ' && s[i] != '\t'))) {
            if (s[i] == '"') { q = !q; i++; continue; }
            *out++ = s[i++];
        }
        *out++ = 0;
    }
    if (!idx) {
        if (IS_WOW64) ((u32 *)mem)[0] = (u32)(u64)out;
        else          ((u64 *)mem)[0] = (u64)out;
        *out = 0;
        idx = 1;
    }
    if (IS_WOW64) ((u32 *)mem)[idx] = 0;
    else          ((u64 *)mem)[idx] = 0;
    *(u32 *)a[1] = idx;
    return mem;
}

u64 DragQueryFileW(u64 *a) { (void)a; return 0; }

u64 DragFinish(u64 *a)     { (void)a; return 0; }

u64 stub_cr_none(u64 *a)   { (void)a; return CR_NO_SUCH_DEVNODE; }

u64 CM_Get_Device_ID_List_SizeW(u64 *a)
{
    if (a[0] && uok(a[0], 4, 1)) *(u32 *)a[0] = 2;
    return CR_SUCCESS;                          /* empty double-NUL list */
}

u64 CM_Get_Device_ID_ListW(u64 *a)
{
    if (a[1] && (u32)a[2] >= 2 && uok(a[1], 4, 1)) *(u32 *)a[1] = 0;
    return CR_SUCCESS;
}

/* Brave / Chromium kernel32 helpers */
u64 QueryInformationJobObject(u64 *a)
{
    /* (hJob, infoClass, lpBuf, cbBuf, lpReturnLength) */
    u32 cb = (u32)a[3];
    if (a[2] && cb) {
        if (!uok(a[2], cb, 1)) return fail(ERROR_NOACCESS);
        memset((void *)a[2], 0, cb);
    }
    if (a[4]) {
        if (!uok(a[4], 4, 1)) return fail(ERROR_NOACCESS);
        *(u32 *)a[4] = cb;
    }
    return 1;
}

u64 TerminateJobObject(u64 *a) { (void)a; return 1; }

u64 K32GetModuleInformation(u64 *a)
{
    /* (hProcess, hModule, lpmodinfo, cb): MODULEINFO is 24 bytes (base, size, entry). */
    if ((u32)a[3] < (u32)sizeof(WinModuleInfo)) return fail(ERROR_INSUFFICIENT_BUFFER);
    if (!uok(a[2], sizeof(WinModuleInfo), 1)) return fail(ERROR_NOACCESS);
    const Module *m = a[1] ? pe_mod_by_base(a[1]) : (g_nmods ? &g_mods[0] : NULL);
    if (!m) return fail(ERROR_INVALID_HANDLE);
    u64 *mi = (u64 *)a[2];
    mi[0] = m->base;
    mi[1] = (u64)m->size;
    mi[2] = m->entry;
    return 1;
}

u64 K32GetMappedFileNameW(u64 *a)
{
    /* (hProcess, lpv, lpFilename, nSize) */
    u64 addr = a[1];
    u32 cap = (u32)a[3];
    if (!cap || !a[2]) return fail(ERROR_INVALID_PARAMETER);
    if (!uok(a[2], (u64)cap * 2ull, 1)) return fail(ERROR_NOACCESS);
    for (u32 i = 0; i < g_nmods; i++) {
        if (addr >= g_mods[i].base && addr < g_mods[i].base + g_mods[i].size) {
            const char *p = g_mods[i].path[0] ? g_mods[i].path : g_mods[i].name;
            return copy_out_str(a[2], cap, p, 1, 0);
        }
    }
    return fail(ERROR_FILE_NOT_FOUND);
}

u64 K32QueryWorkingSetEx(u64 *a)
{
    /* (hProcess, pv, cb): array of PSAPI_WORKING_SET_EX_INFORMATION { PVOID VirtualAddress; ULONG_PTR Flags; } */
    u32 cb = (u32)a[2];
    u32 n = cb / (u32)sizeof(WinWorkingSetExInfo);
    if (!a[1] || !n) return fail(ERROR_INVALID_PARAMETER);
    if (!uok(a[1], (u64)n * sizeof(WinWorkingSetExInfo), 1)) return fail(ERROR_NOACCESS);
    u64 *ent = (u64 *)a[1];
    for (u32 i = 0; i < n; i++) {
        u64 va = ent[i * 2] & ~(u64)(PAGE_SIZE - 1);
        u64 fl = vm_query(va);
        u64 out = 0;
        if (fl & PTE_P) {
            u64 prot = (fl & PTE_NX) ? ((fl & PTE_W) ? 4ull : 1ull) : ((fl & PTE_W) ? 6ull : 2ull);
            out = 1ull | (1ull << 1) | (prot << 5); /* Valid=1, ShareCount=1, Win32Protection */
        }
        ent[i * 2 + 1] = out;
    }
    return 1;
}

u64 DiscardVirtualMemory(u64 *a)
{
    /* Returns ERROR_SUCCESS (0) as an advisory no-op when address is valid user VA. */
    if (!a[0] || !a[1]) return ERROR_INVALID_PARAMETER;
    return 0;
}

u64 PrefetchVirtualMemory(u64 *a) { (void)a; return 1; }

u64 GetProcessHandleCount(u64 *a)
{
    if (!uok(a[1], 4, 1)) return fail(ERROR_NOACCESS);
    *(u32 *)a[1] = 16;
    return 1;
}

u64 SetProcessMitigationPolicy(u64 *a) { (void)a; return 1; }

u64 GetThreadPriorityBoost(u64 *a)
{
    if (!uok(a[1], 4, 1)) return fail(ERROR_NOACCESS);
    *(u32 *)a[1] = 0;
    return 1;
}

u64 SetThreadPriorityBoost(u64 *a) { (void)a; return 1; }

u64 SetThreadInformation(u64 *a) { (void)a; return 1; }

u64 QueryThreadCycleTime(u64 *a)
{
    if (!uok(a[1], 8, 1)) return fail(ERROR_NOACCESS);
    *(u64 *)a[1] = __rdtsc();
    return 1;
}

u64 Wow64GetThreadContext(u64 *a) { (void)a; return fail(ERROR_NOT_SUPPORTED); }

u64 GetProductInfo(u64 *a)
{
    /* (osMajor, osMinor, spMajor, spMinor, pdwReturnedProductType) */
    if (!uok(a[4], 4, 1)) return fail(ERROR_NOACCESS);
    *(u32 *)a[4] = PRODUCT_PROFESSIONAL;
    return 1;
}

u64 SetDefaultDllDirectories(u64 *a)
{
    if (!(u32)a[0]) return fail(ERROR_INVALID_PARAMETER);
    return 1;
}

u64 GetConsoleDisplayMode(u64 *a)
{
    if (!uok(a[0], 4, 1)) return fail(ERROR_NOACCESS);
    *(u32 *)a[0] = 0;
    return 1;
}

u64 GetFirmwareType(u64 *a)
{
    if (!uok(a[0], 4, 1)) return fail(ERROR_NOACCESS);
    *(u32 *)a[0] = FirmwareTypeUefi;
    return 1;
}

u64 GetSystemPowerStatus(u64 *a)
{
    /* SYSTEM_POWER_STATUS: 12 bytes */
    if (!uok(a[0], 12, 1)) return fail(ERROR_NOACCESS);
    u8 *p = (u8 *)a[0];
    p[0] = AC_LINE_ONLINE;                      /* ACLineStatus = online */
    p[1] = BATTERY_FLAG_NO_BATTERY;             /* BatteryFlag = no system battery */
    p[2] = BATTERY_PERCENTAGE_UNKNOWN;          /* BatteryLifePercent = unknown */
    p[3] = 0;                                   /* SystemStatusFlag = 0 */
    *(u32 *)(p + 4) = BATTERY_LIFE_UNKNOWN;
    *(u32 *)(p + 8) = BATTERY_LIFE_UNKNOWN;
    return 1;
}

u64 ProcessIdToSessionId(u64 *a)
{
    if (!uok(a[1], 4, 1)) return fail(ERROR_NOACCESS);
    *(u32 *)a[1] = 1;
    return 1;
}

u64 QueryProcessCycleTime(u64 *a)
{
    if (!uok(a[1], 8, 1)) return fail(ERROR_NOACCESS);
    *(u64 *)a[1] = __rdtsc();
    return 1;
}

u64 GetProcessInformation(u64 *a)
{
    u32 sz = (u32)a[3];
    if (a[2] && sz) {
        if (!uok(a[2], sz, 1)) return fail(ERROR_NOACCESS);
        memset((void *)a[2], 0, sz);
    }
    return 1;
}

u64 SetProcessInformation(u64 *a) { (void)a; return 1; }

u64 GetNamedPipeClientProcessId(u64 *a)
{
    if (!a[1] || !uok(a[1], 4, 1)) return fail(ERROR_NOACCESS);
    u32 pid = 0;
    u32 err = file32_pipe_get_peer_pid(a[0], 1, &pid);
    if (err) return fail(err);
    *(u32 *)a[1] = pid;
    return 1;
}

u64 GetNamedPipeServerProcessId(u64 *a)
{
    if (!a[1] || !uok(a[1], 4, 1)) return fail(ERROR_NOACCESS);
    u32 pid = 0;
    u32 err = file32_pipe_get_peer_pid(a[0], 0, &pid);
    if (err) return fail(err);
    *(u32 *)a[1] = pid;
    return 1;
}

u64 GetPackagePathByFullName(u64 *a)
{
    (void)a;
    return APPMODEL_ERROR_NO_PACKAGE;
}

u64 GetPackagesByPackageFamily(u64 *a)
{
    if (a[1] && uok(a[1], 4, 1)) *(u32 *)a[1] = 0;
    if (a[3] && uok(a[3], 4, 1)) *(u32 *)a[3] = 0;
    return ERROR_SUCCESS;
}

#define INI_PAGES     16u
#define INI_MAX_BYTES (INI_PAGES * PAGE_SIZE)

static KMutex s_ini_mu;

static int ini_utf8_put(char *dst, usize *pos, usize cap, u32 cp)
{
    if (cp < 0x80u) {
        if (*pos + 1 >= cap) return 0;
        dst[(*pos)++] = (char)cp;
    } else if (cp < 0x800u) {
        if (*pos + 2 >= cap) return 0;
        dst[(*pos)++] = (char)(0xC0u | (cp >> 6));
        dst[(*pos)++] = (char)(0x80u | (cp & 0x3Fu));
    } else if (cp < 0x10000u) {
        if (*pos + 3 >= cap) return 0;
        dst[(*pos)++] = (char)(0xE0u | (cp >> 12));
        dst[(*pos)++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        dst[(*pos)++] = (char)(0x80u | (cp & 0x3Fu));
    } else {
        if (*pos + 4 >= cap) return 0;
        dst[(*pos)++] = (char)(0xF0u | (cp >> 18));
        dst[(*pos)++] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
        dst[(*pos)++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        dst[(*pos)++] = (char)(0x80u | (cp & 0x3Fu));
    }
    return 1;
}

/* Copy a ring-3 UTF-16 string to UTF-8. Returns byte count, -1 on bad ptr, -2 on overflow. */
static i64 ini_ucopy_utf8(u64 p, char *dst, usize cap)
{
    usize pos = 0;
    for (u64 i = 0; i < MAX_STR; i++) {
        u64 a = p + i * 2ull;
        if ((i == 0 || ((a + 1ull) & (PAGE_SIZE - 1)) < 2) && !uok(a, 2, 0)) return -1;
        u32 c = *(const u16 *)a;
        if (!c) {
            dst[pos] = 0;
            return (i64)pos;
        }
        if (c >= HIGH_SURROGATE_START && c <= HIGH_SURROGATE_END) {
            u64 a2 = p + (i + 1) * 2ull;
            if ((((a2 + 1ull) & (PAGE_SIZE - 1)) < 2) && !uok(a2, 2, 0)) return -1;
            u32 c2 = *(const u16 *)a2;
            if (c2 >= LOW_SURROGATE_START && c2 <= LOW_SURROGATE_END) {
                c = 0x10000u + (((c - HIGH_SURROGATE_START) << 10) | (c2 - LOW_SURROGATE_START));
                i++;
            }
        }
        if (!ini_utf8_put(dst, &pos, cap, c)) {
            dst[pos] = 0;
            return -2;
        }
    }
    return -1;
}

/* Decode UTF-8 slice [src, src+len) into UTF-16 out[0..cap), returning code units written. */
static u32 ini_utf8_to_u16(const char *src, usize len, u16 *out, u32 max_units, int *trunc_out)
{
    u32 pos = 0;
    if (trunc_out) *trunc_out = 0;
    for (usize i = 0; i < len;) {
        u32 cp;
        u8 b0 = (u8)src[i++];
        if (b0 < 0x80u) {
            cp = b0;
        } else if ((b0 & 0xE0u) == 0xC0u && i < len && ((u8)src[i] & 0xC0u) == 0x80u) {
            cp = ((u32)(b0 & 0x1Fu) << 6) | ((u8)src[i++] & 0x3Fu);
        } else if ((b0 & 0xF0u) == 0xE0u && i + 1 < len &&
                   ((u8)src[i] & 0xC0u) == 0x80u && ((u8)src[i + 1] & 0xC0u) == 0x80u) {
            cp = ((u32)(b0 & 0x0Fu) << 12) | ((u32)((u8)src[i] & 0x3Fu) << 6) | ((u8)src[i + 1] & 0x3Fu);
            i += 2;
        } else if ((b0 & 0xF8u) == 0xF0u && i + 2 < len &&
                   ((u8)src[i] & 0xC0u) == 0x80u && ((u8)src[i + 1] & 0xC0u) == 0x80u &&
                   ((u8)src[i + 2] & 0xC0u) == 0x80u) {
            cp = ((u32)(b0 & 0x07u) << 18) | ((u32)((u8)src[i] & 0x3Fu) << 12) |
                 ((u32)((u8)src[i + 1] & 0x3Fu) << 6) | ((u8)src[i + 2] & 0x3Fu);
            i += 3;
        } else {
            cp = b0;
        }
        if (cp > 0xFFFFu) {
            if (pos + 2u > max_units) { if (trunc_out) *trunc_out = 1; break; }
            cp -= 0x10000u;
            out[pos++] = (u16)(HIGH_SURROGATE_START + (cp >> 10));
            out[pos++] = (u16)(LOW_SURROGATE_START + (cp & 0x3FFu));
        } else {
            if (pos + 1u > max_units) { if (trunc_out) *trunc_out = 1; break; }
            out[pos++] = (u16)cp;
        }
    }
    return pos;
}

static int ini_resolve_path(u64 pfile, char out[VFS_PATH], int *is_win_dir)
{
    if (is_win_dir) *is_win_dir = 0;
    if (!pfile) {
        if (is_win_dir) *is_win_dir = 1;
        return vfs_full("C:\\Windows\\win.ini", out);
    }
    char raw[MAX_PATH];
    if (ucopy(pfile, 1, raw, sizeof raw) <= 0) return 0;
    int has_sep = 0;
    for (const char *p = raw; *p; p++) {
        if (*p == '\\' || *p == '/' || *p == ':') { has_sep = 1; break; }
    }
    if (!has_sep) {
        if (is_win_dir) *is_win_dir = 1;
        char tmp[MAX_PATH];
        ksnprintf(tmp, sizeof tmp, "C:\\Windows\\%s", raw);
        return vfs_full(tmp, out);
    }
    return vfs_full(raw, out);
}

#define INI_ENC_PLAIN    0
#define INI_ENC_UTF8_BOM 1
#define INI_ENC_UTF16LE  2

/* Read an INI file into UTF-8 buf[0..cap), refusing files > INI_MAX_BYTES - 1
   so callers never silently truncate oversized files. Sets *enc_out to preserve
   UTF-8 or UTF-16LE BOM on rewrite. */
static int ini_read_text(const char *full, char *buf, usize cap, usize *len_out, int *enc_out)
{
    *len_out = 0;
    if (enc_out) *enc_out = INI_ENC_PLAIN;
    buf[0] = 0;
    FsStat st;
    int se = vfs_stat(full, &st);
    if (se != FS_OK) return se;
    if (st.attr & FS_ATTR_DIR) return FS_EISDIR;
    if (st.size >= cap) return FS_ENOMEM;
    i64 got = vfs_read_file(full, buf, cap - 1);
    if (got < 0) return (int)got;
    usize n = (usize)got;
    if (n >= 3 && (u8)buf[0] == 0xEF && (u8)buf[1] == 0xBB && (u8)buf[2] == 0xBF) {
        if (enc_out) *enc_out = INI_ENC_UTF8_BOM;
        memmove(buf, buf + 3, n - 3);
        n -= 3;
    } else if (n >= 2 && (u8)buf[0] == 0xFF && (u8)buf[1] == 0xFE) {
        if (enc_out) *enc_out = INI_ENC_UTF16LE;
        char *tmp = (char *)pages_alloc(INI_PAGES, 0);
        if (!tmp) return FS_ENOMEM;
        usize chars = (n - 2) / 2;
        usize out_pos = 0;
        int ok = 1;
        for (usize i = 0; i < chars; i++) {
            u32 c = (u16)((u8)buf[2 + i * 2] | ((u16)(u8)buf[3 + i * 2] << 8));
            if (c >= HIGH_SURROGATE_START && c <= HIGH_SURROGATE_END && i + 1 < chars) {
                u32 c2 = (u16)((u8)buf[2 + (i + 1) * 2] | ((u16)(u8)buf[3 + (i + 1) * 2] << 8));
                if (c2 >= LOW_SURROGATE_START && c2 <= LOW_SURROGATE_END) {
                    c = 0x10000u + (((c - HIGH_SURROGATE_START) << 10) | (c2 - LOW_SURROGATE_START));
                    i++;
                }
            }
            if (!ini_utf8_put(tmp, &out_pos, cap, c)) { ok = 0; break; }
        }
        if (!ok) {
            pages_free(tmp, INI_PAGES);
            return FS_ENOMEM;
        }
        memcpy(buf, tmp, out_pos);
        pages_free(tmp, INI_PAGES);
        n = out_pos;
    } else if (n >= 2 && (u8)buf[0] == 0xFE && (u8)buf[1] == 0xFF) {
        /* UTF-16BE BOM not supported for lossless rewrite. */
        return FS_EINVAL;
    }
    buf[n] = 0;
    *len_out = n;
    return 0;
}

static void ini_trim(const char *s, usize n, const char **out_s, usize *out_n)
{
    while (n && (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')) { s++; n--; }
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) n--;
    *out_s = s;
    *out_n = n;
}

static int ini_ieq(const char *a, usize alen, const char *b, usize blen)
{
    if (alen != blen) return 0;
    for (usize i = 0; i < alen; i++) {
        char ca = (a[i] >= 'a' && a[i] <= 'z') ? (char)(a[i] - 32) : a[i];
        char cb = (b[i] >= 'a' && b[i] <= 'z') ? (char)(b[i] - 32) : b[i];
        if (ca != cb) return 0;
    }
    return 1;
}

static int ini_parse_section(const char *line, usize len, const char **name, usize *nlen)
{
    const char *s;
    usize n;
    ini_trim(line, len, &s, &n);
    if (n < 2 || s[0] != '[') return 0;
    const char *rb = NULL;
    for (usize i = 1; i < n; i++) {
        if (s[i] == ']') { rb = s + i; break; }
    }
    if (!rb) return 0;
    ini_trim(s + 1, (usize)(rb - (s + 1)), name, nlen);
    return 1;
}

static int ini_parse_kv(const char *line, usize len,
                        const char **k, usize *klen, const char **v, usize *vlen)
{
    const char *s;
    usize n;
    ini_trim(line, len, &s, &n);
    if (!n || s[0] == ';' || s[0] == '[') return 0;
    const char *eq = NULL;
    for (usize i = 0; i < n; i++) {
        if (s[i] == '=') { eq = s + i; break; }
    }
    if (!eq) return 0;
    ini_trim(s, (usize)(eq - s), k, klen);
    ini_trim(eq + 1, (usize)((s + n) - (eq + 1)), v, vlen);
    return *klen > 0;
}

static int ini_buf_append(char *dst, usize *pos, usize cap, const char *src, usize n)
{
    if (*pos + n > cap) return 0;
    memcpy(dst + *pos, src, n);
    *pos += n;
    return 1;
}

u64 GetPrivateProfileStringW(u64 *a)
{
    /* (lpAppName, lpKeyName, lpDefault, lpReturnedString, nSize, lpFileName) */
    u32 cap = (u32)a[4];
    if (!cap || !a[3]) return 0;
    if (!uok(a[3], (u64)cap * 2ull, 1)) return fail(ERROR_NOACCESS);

    char app[512], key[512], full[VFS_PATH];
    app[0] = key[0] = 0;
    if (a[0]) {
        i64 r = ini_ucopy_utf8(a[0], app, sizeof app);
        if (r < 0) return fail(r == -2 ? ERROR_NOT_ENOUGH_MEMORY : ERROR_NOACCESS);
    }
    if (a[1]) {
        i64 r = ini_ucopy_utf8(a[1], key, sizeof key);
        if (r < 0) return fail(r == -2 ? ERROR_NOT_ENOUGH_MEMORY : ERROR_NOACCESS);
    }

    char *buf = (char *)pages_alloc(INI_PAGES, 0);
    if (!buf) return fail(ERROR_NOT_ENOUGH_MEMORY);
    usize flen = 0;
    int rerr = FS_ENOENT;
    if (ini_resolve_path(a[5], full, NULL)) {
        kmutex_lock(&s_ini_mu);
        rerr = ini_read_text(full, buf, INI_MAX_BYTES, &flen, NULL);
        kmutex_unlock(&s_ini_mu);
    }
    /* Re-validate user output buffer after blocking disk read. */
    if (!uok(a[3], (u64)cap * 2ull, 1)) {
        pages_free(buf, INI_PAGES);
        return fail(ERROR_NOACCESS);
    }
    int have_file = (rerr == 0);
    if (rerr != 0) {
        u32 e = (rerr == FS_ENOENT) ? ERROR_FILE_NOT_FOUND
              : (rerr == FS_ENOMEM) ? ERROR_NOT_ENOUGH_MEMORY
              : (rerr == FS_EINVAL) ? ERROR_NOT_SUPPORTED
              : (rerr == VFS_EROFS || rerr == FS_EISDIR) ? ERROR_ACCESS_DENIED
              : ERROR_IO_DEVICE;
        set_err(e);
    }

    u16 *out = (u16 *)a[3];
    if (!a[0] || !a[1]) {
        if (cap == 1) {
            out[0] = 0;
            pages_free(buf, INI_PAGES);
            return 0;
        }
        u32 pos = 0;
        int trunc = 0;
        int in_sec = 0;
        usize app_len = kstrlen(app);
        const char *p = buf, *end = buf + flen;
        while (have_file && p < end) {
            const char *nl = p;
            while (nl < end && *nl != '\n') nl++;
            usize llen = (usize)(nl - p);
            const char *sn, *kn, *vn;
            usize slen, klen, vlen;
            if (ini_parse_section(p, llen, &sn, &slen)) {
                if (!a[0]) {
                    if (slen > 0) {
                        if (pos >= cap - 1u) { trunc = 1; break; }
                        int t = 0;
                        u32 copy = ini_utf8_to_u16(sn, slen, out + pos, cap - 2u - pos, &t);
                        pos += copy;
                        if (t) { trunc = 1; break; }
                        out[pos++] = 0;
                    }
                } else {
                    in_sec = ini_ieq(sn, slen, app, app_len);
                }
            } else if (a[0] && in_sec && ini_parse_kv(p, llen, &kn, &klen, &vn, &vlen)) {
                if (pos >= cap - 1u) { trunc = 1; break; }
                int t = 0;
                u32 copy = ini_utf8_to_u16(kn, klen, out + pos, cap - 2u - pos, &t);
                pos += copy;
                if (t) { trunc = 1; break; }
                out[pos++] = 0;
            }
            p = (nl < end) ? nl + 1 : end;
        }
        if (trunc) {
            out[cap - 2u] = 0;
            out[cap - 1u] = 0;
            pages_free(buf, INI_PAGES);
            return cap - 2u;
        }
        out[pos] = 0;
        if (pos + 1u < cap) out[pos + 1u] = 0;
        pages_free(buf, INI_PAGES);
        return pos;
    }

    const char *found = NULL;
    usize found_len = 0;
    if (have_file) {
        int in_sec = 0;
        usize app_len = kstrlen(app), key_len = kstrlen(key);
        const char *p = buf, *end = buf + flen;
        while (p < end) {
            const char *nl = p;
            while (nl < end && *nl != '\n') nl++;
            usize llen = (usize)(nl - p);
            const char *sn, *kn, *vn;
            usize slen, klen, vlen;
            if (ini_parse_section(p, llen, &sn, &slen)) {
                in_sec = ini_ieq(sn, slen, app, app_len);
            } else if (in_sec && ini_parse_kv(p, llen, &kn, &klen, &vn, &vlen)) {
                if (ini_ieq(kn, klen, key, key_len)) {
                    if (vlen >= 2 && ((vn[0] == '"' && vn[vlen - 1] == '"') ||
                                      (vn[0] == '\'' && vn[vlen - 1] == '\''))) {
                        vn++;
                        vlen -= 2;
                    }
                    found = vn;
                    found_len = vlen;
                    break;
                }
            }
            p = (nl < end) ? nl + 1 : end;
        }
    }

    u32 copy = 0;
    if (found) {
        copy = ini_utf8_to_u16(found, found_len, out, cap - 1u, NULL);
    } else if (a[2]) {
        /* Copy lpDefault directly from user memory with trailing spaces trimmed (no fixed length cap). */
        i64 dlen = ulen(a[2], 1, MAX_STR);
        if (dlen < 0) {
            pages_free(buf, INI_PAGES);
            return fail(ERROR_NOACCESS);
        }
        const u16 *du = (const u16 *)a[2];
        while (dlen > 0 && du[dlen - 1] == (u16)' ') dlen--;
        copy = (u64)dlen < (u64)(cap - 1u) ? (u32)dlen : (cap - 1u);
        for (u32 i = 0; i < copy; i++) out[i] = du[i];
    }
    out[copy] = 0;
    pages_free(buf, INI_PAGES);
    return copy;
}

#define INI_VAL_PAGES 4u
#define INI_VAL_CAP   (INI_VAL_PAGES * PAGE_SIZE)

u64 WritePrivateProfileStringW(u64 *a)
{
    /* (lpAppName, lpKeyName, lpString, lpFileName) */
    if (!a[0] && !a[1] && !a[2]) return 1;      /* flush INI cache */
    if (!a[0]) return fail(ERROR_INVALID_PARAMETER);

    char app[512], key[512], full[VFS_PATH];
    int is_win_dir = 0;
    {
        i64 r = ini_ucopy_utf8(a[0], app, sizeof app);
        if (r < 0) return fail(r == -2 ? ERROR_NOT_ENOUGH_MEMORY : ERROR_NOACCESS);
    }
    key[0] = 0;
    if (a[1]) {
        i64 r = ini_ucopy_utf8(a[1], key, sizeof key);
        if (r < 0) return fail(r == -2 ? ERROR_NOT_ENOUGH_MEMORY : ERROR_NOACCESS);
    }
    if (!ini_resolve_path(a[3], full, &is_win_dir)) return fail(ERROR_INVALID_NAME);

    char *val = NULL;
    if (a[2]) {
        val = (char *)pages_alloc(INI_VAL_PAGES, 0);
        if (!val) return fail(ERROR_NOT_ENOUGH_MEMORY);
        i64 r = ini_ucopy_utf8(a[2], val, INI_VAL_CAP);
        if (r < 0) {
            pages_free(val, INI_VAL_PAGES);
            return fail(r == -2 ? ERROR_NOT_ENOUGH_MEMORY : ERROR_NOACCESS);
        }
    }

    char *in_buf = (char *)pages_alloc(INI_PAGES, 0);
    char *out_buf = (char *)pages_alloc(INI_PAGES, 0);
    if (!in_buf || !out_buf) {
        if (in_buf) pages_free(in_buf, INI_PAGES);
        if (out_buf) pages_free(out_buf, INI_PAGES);
        if (val) pages_free(val, INI_VAL_PAGES);
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    kmutex_lock(&s_ini_mu);
    usize flen = 0;
    int enc = INI_ENC_PLAIN;
    int rerr = ini_read_text(full, in_buf, INI_MAX_BYTES, &flen, &enc);
    if (rerr != 0 && rerr != FS_ENOENT) {
        kmutex_unlock(&s_ini_mu);
        pages_free(in_buf, INI_PAGES);
        pages_free(out_buf, INI_PAGES);
        if (val) pages_free(val, INI_VAL_PAGES);
        u32 err = (rerr == VFS_EROFS || rerr == FS_EISDIR) ? ERROR_ACCESS_DENIED
                : (rerr == FS_ENOMEM) ? ERROR_NOT_ENOUGH_MEMORY
                : (rerr == FS_EINVAL) ? ERROR_NOT_SUPPORTED
                : ERROR_IO_DEVICE;
        return fail(err);
    }
    if (rerr == FS_ENOENT && (!a[1] || !a[2])) {
        kmutex_unlock(&s_ini_mu);
        pages_free(in_buf, INI_PAGES);
        pages_free(out_buf, INI_PAGES);
        if (val) pages_free(val, INI_VAL_PAGES);
        return 1;
    }

    usize out_pos = 0;
    usize app_len = kstrlen(app), key_len = kstrlen(key), val_len = val ? kstrlen(val) : 0;
    int ok = 1, in_sec = 0, sec_seen = 0, key_done = 0;
    const char *p = in_buf, *end = in_buf + flen;
    while (ok && p < end) {
        const char *nl = p;
        while (nl < end && *nl != '\n') nl++;
        const char *next = (nl < end) ? nl + 1 : end;
        usize raw_len = (usize)(next - p);
        usize llen = (usize)(nl - p);
        const char *sn, *kn, *vn;
        usize slen, klen, vlen;

        if (ini_parse_section(p, llen, &sn, &slen)) {
            if (in_sec && a[1] && a[2] && !key_done) {
                if (out_pos > 0 && out_buf[out_pos - 1] != '\n')
                    ok = ini_buf_append(out_buf, &out_pos, INI_MAX_BYTES, "\r\n", 2);
                ok = ok && ini_buf_append(out_buf, &out_pos, INI_MAX_BYTES, key, key_len)
                        && ini_buf_append(out_buf, &out_pos, INI_MAX_BYTES, "=", 1)
                        && ini_buf_append(out_buf, &out_pos, INI_MAX_BYTES, val, val_len)
                        && ini_buf_append(out_buf, &out_pos, INI_MAX_BYTES, "\r\n", 2);
                key_done = 1;
            }
            in_sec = ini_ieq(sn, slen, app, app_len);
            if (in_sec) {
                sec_seen = 1;
                if (!a[1]) { p = next; continue; }
            }
            ok = ok && ini_buf_append(out_buf, &out_pos, INI_MAX_BYTES, p, raw_len);
        } else if (in_sec) {
            if (!a[1]) {
                /* Delete section body line. */
            } else if (ini_parse_kv(p, llen, &kn, &klen, &vn, &vlen) && ini_ieq(kn, klen, key, key_len)) {
                if (!key_done) {
                    if (a[2]) {
                        ok = ini_buf_append(out_buf, &out_pos, INI_MAX_BYTES, key, key_len)
                          && ini_buf_append(out_buf, &out_pos, INI_MAX_BYTES, "=", 1)
                          && ini_buf_append(out_buf, &out_pos, INI_MAX_BYTES, val, val_len)
                          && ini_buf_append(out_buf, &out_pos, INI_MAX_BYTES, "\r\n", 2);
                    }
                    key_done = 1;
                } else {
                    /* Preserve subsequent duplicate-key lines unchanged, matching Windows. */
                    ok = ini_buf_append(out_buf, &out_pos, INI_MAX_BYTES, p, raw_len);
                }
            } else {
                ok = ini_buf_append(out_buf, &out_pos, INI_MAX_BYTES, p, raw_len);
            }
        } else {
            ok = ini_buf_append(out_buf, &out_pos, INI_MAX_BYTES, p, raw_len);
        }
        p = next;
    }

    if (ok && a[1] && a[2] && !key_done) {
        if (out_pos > 0 && out_buf[out_pos - 1] != '\n')
            ok = ini_buf_append(out_buf, &out_pos, INI_MAX_BYTES, "\r\n", 2);
        if (!sec_seen) {
            ok = ok && ini_buf_append(out_buf, &out_pos, INI_MAX_BYTES, "[", 1)
                    && ini_buf_append(out_buf, &out_pos, INI_MAX_BYTES, app, app_len)
                    && ini_buf_append(out_buf, &out_pos, INI_MAX_BYTES, "]\r\n", 3);
        }
        ok = ok && ini_buf_append(out_buf, &out_pos, INI_MAX_BYTES, key, key_len)
                && ini_buf_append(out_buf, &out_pos, INI_MAX_BYTES, "=", 1)
                && ini_buf_append(out_buf, &out_pos, INI_MAX_BYTES, val, val_len)
                && ini_buf_append(out_buf, &out_pos, INI_MAX_BYTES, "\r\n", 2);
    }

    const void *write_ptr = out_buf;
    usize write_len = out_pos;
    if (ok && enc == INI_ENC_UTF16LE) {
        /* Re-encode UTF-8 back to UTF-16LE with BOM inside in_buf so original encoding is preserved,
           keeping total size < INI_MAX_BYTES so ini_read_text can always read back what we wrote. */
        u16 *w16 = (u16 *)in_buf;
        w16[0] = 0xFEFFu;
        int trunc = 0;
        u32 units = ini_utf8_to_u16(out_buf, out_pos, w16 + 1, (u32)((INI_MAX_BYTES - 2u) / 2u - 1u), &trunc);
        if (trunc) {
            ok = 0;
        } else {
            write_ptr = in_buf;
            write_len = (usize)(units + 1u) * 2u;
        }
    } else if (ok && enc == INI_ENC_UTF8_BOM) {
        if (out_pos + 3u >= INI_MAX_BYTES) {
            ok = 0;
        } else {
            in_buf[0] = (char)0xEF;
            in_buf[1] = (char)0xBB;
            in_buf[2] = (char)0xBF;
            memcpy(in_buf + 3, out_buf, out_pos);
            write_ptr = in_buf;
            write_len = out_pos + 3u;
        }
    } else if (ok && write_len >= INI_MAX_BYTES) {
        ok = 0;
    }

    if (ok && is_win_dir)
        vfs_mkdir("C:\\Windows");

    int werr = ok ? vfs_write_file(full, write_ptr, write_len) : FS_ENOMEM;
    kmutex_unlock(&s_ini_mu);
    pages_free(in_buf, INI_PAGES);
    pages_free(out_buf, INI_PAGES);
    if (val) pages_free(val, INI_VAL_PAGES);
    if (werr != FS_OK) {
        u32 err = (werr == VFS_EROFS || werr == FS_EISDIR || werr == FS_EBUSY) ? ERROR_ACCESS_DENIED
                : (werr == FS_ENOENT || werr == FS_ENOTDIR) ? ERROR_PATH_NOT_FOUND
                : (werr == FS_ENOMEM) ? ERROR_NOT_ENOUGH_MEMORY
                : ERROR_IO_DEVICE;
        return fail(err);
    }
    return 1;
}

u64 K32GetModuleFileNameExA(u64 *a)
{
    const Module *m = a[1] ? pe_mod_by_base(a[1]) : (g_nmods ? &g_mods[0] : NULL);
    if (!m) return fail(ERROR_INVALID_HANDLE);
    const char *p = m->path[0] ? m->path : m->name;
    return copy_out_str(a[2], (u32)a[3], p, 0, 0);
}

u64 QueryFullProcessImageNameA(u64 *a)
{
    if (!a[3] || !uok(a[3], 4, 1)) return fail(ERROR_NOACCESS);
    u32 cap = *(u32 *)a[3];
    const char *p = (g_nmods && g_mods[0].path[0]) ? g_mods[0].path : "C:\\PetraOS\\system\\app.exe";
    u64 n = copy_out_str(a[2], cap, p, 0, 0);
    if (!n) return 0;
    *(u32 *)a[3] = (u32)n;
    return 1;
}

u64 QueryDosDeviceW(u64 *a)
{
    u32 cap = (u32)a[2];
    if (!a[1] || cap < 2) return fail(ERROR_INSUFFICIENT_BUFFER);
    if (!uok(a[1], (u64)cap * 2ull, 1)) return fail(ERROR_NOACCESS);
    const char *res = "\\Device\\HarddiskVolume1";
    usize len = kstrlen(res);
    if (len + 2 > cap) return fail(ERROR_INSUFFICIENT_BUFFER);
    u16 *out = (u16 *)a[1];
    for (usize i = 0; i < len; i++) out[i] = (u8)res[i];
    out[len] = 0;
    out[len + 1] = 0;
    return (u64)(len + 2);
}

u64 PowerCreateRequest(u64 *a) { (void)a; return 0x63000ull; }
u64 PowerSetRequest(u64 *a)    { (void)a; return 1; }
u64 PowerClearRequest(u64 *a)  { (void)a; return 1; }
u64 SetFileCompletionNotificationModes(u64 *a)
{
    file32_pipe_set_notify(a[0], (u32)a[1]);
    return 1;
}
u64 ReadDirectoryChangesW(u64 *a) { return file32_read_dir_changes(a); }

u64 ResolveLocaleName(u64 *a)
{
    /* (lpNameToResolve, lpLocaleName, cchLocaleName) */
    char loc[64];
    loc[0] = 0;
    if (a[0]) ucopy(a[0], 1, loc, sizeof loc);
    if (!loc[0]) kstrlcpy(loc, "en-US", sizeof loc);
    u32 cap = (u32)a[2];
    if (!cap) return (u64)(kstrlen(loc) + 1);
    return copy_out_str(a[1], cap, loc, 1, 1);
}

u64 GetDateFormatW(u64 *a);
u64 GetTimeFormatW(u64 *a);

u64 GetDateFormatEx(u64 *a)
{
    /* (locale, flags, lpDate, lpFormat, lpDateStr, cchDate, lpCalendar) -> forward to GetDateFormatW */
    u64 b[6] = { 0x0409, a[1], a[2], a[3], a[4], a[5] };
    return GetDateFormatW(b);
}

u64 GetTimeFormatEx(u64 *a)
{
    /* (locale, flags, lpTime, lpFormat, lpTimeStr, cchTime) -> forward to GetTimeFormatW */
    u64 b[6] = { 0x0409, a[1], a[2], a[3], a[4], a[5] };
    return GetTimeFormatW(b);
}

u64 GetNumberFormatEx(u64 *a)
{
    /* (locale, flags, lpValue, lpFormat, lpNumberStr, cchNumber) */
    char val[128];
    if (!a[2] || ucopy(a[2], 1, val, sizeof val) < 0) return fail(ERROR_INVALID_PARAMETER);
    u32 cap = (u32)a[5];
    if (!cap) return (u64)(kstrlen(val) + 1);
    return copy_out_str(a[4], cap, val, 1, 1);
}

u64 GetCurrencyFormatEx(u64 *a)
{
    /* (locale, flags, lpValue, lpFormat, lpCurrencyStr, cchCurrency) */
    u64 b[6] = { 0x0409, a[1], a[2], a[3], a[4], a[5] };
    return GetCurrencyFormatW(b);
}

/* DPAPI pass-through (CryptProtectData / CryptUnprotectData) backed by LocalAlloc-compatible heap_alloc. */
static u64 dpapi_copy_blob(u64 p_in, u64 p_out, u64 p_desc_out)
{
    /* DATA_BLOB on x64: { DWORD cbData; BYTE *pbData; } = 16 bytes */
    if (!p_in || !p_out || !uok(p_in, 16, 0) || !uok(p_out, 16, 1)) return fail(ERROR_INVALID_PARAMETER);
    u32 cb = *(const u32 *)p_in;
    u64 pb = *(const u64 *)(p_in + 8);
    if (cb > (16u << 20)) return fail(ERROR_NOT_ENOUGH_MEMORY);
    if (cb && (!pb || !uok(pb, cb, 0))) return fail(ERROR_NOACCESS);
    u64 dst = heap_alloc(cb ? cb : 1, HEAP_ZERO_MEMORY);
    if (!dst) return fail(ERROR_NOT_ENOUGH_MEMORY);
    if (cb) memcpy((void *)dst, (const void *)pb, cb);
    *(u32 *)p_out = cb;
    *(u64 *)(p_out + 8) = dst;
    if (p_desc_out && uok(p_desc_out, 8, 1)) *(u64 *)p_desc_out = 0;
    return 1;
}

u64 CryptProtectData(u64 *a)    { return dpapi_copy_blob(a[0], a[6], 0); }
u64 CryptUnprotectData(u64 *a)  { return dpapi_copy_blob(a[0], a[6], a[1]); }
u64 CryptProtectMemory(u64 *a)  { (void)a; return 1; }
u64 CryptUnprotectMemory(u64 *a){ (void)a; return 1; }
/* CertVerifyTimeValidity(pTimeToVerify, pCertInfo): -1 before NotBefore, +1 after NotAfter, 0 valid. */
u64 CertVerifyTimeValidity(u64 *a)
{
    if (!a[1] || !uok(a[1], sizeof(WinCertInfo), 0)) {
        set_err(ERROR_INVALID_PARAMETER);
        return (u64)(i64)-1;
    }
    u64 now;
    if (a[0]) {
        if (!uok(a[0], sizeof(WinFileTime), 0)) {
            set_err(ERROR_INVALID_PARAMETER);
            return (u64)(i64)-1;
        }
        const WinFileTime *ft = (const WinFileTime *)a[0];
        now = (u64)ft->low | ((u64)ft->high << 32);
    } else {
        now = win32_filetime_now();
    }
    const WinCertInfo *ci = (const WinCertInfo *)a[1];
    u64 not_before = (u64)ci->not_before.low | ((u64)ci->not_before.high << 32);
    u64 not_after  = (u64)ci->not_after.low  | ((u64)ci->not_after.high  << 32);
    if (now < not_before) return (u64)(i64)-1;
    if (now > not_after)  return 1;
    return 0;
}

u64 RasEnumConnectionsW(u64 *a)
{
    if (a[1] && uok(a[1], 4, 1)) *(u32 *)a[1] = 0;
    if (a[2] && uok(a[2], 4, 1)) *(u32 *)a[2] = 0;
    return ERROR_SUCCESS;
}

u64 stub_ras_err(u64 *a) { (void)a; return 600; } /* ERROR_INVALID_PORT_HANDLE */
u64 DWriteCreateFactory(u64 *a)
{
    if (a[2] && uok(a[2], 8, 1)) *(u64 *)a[2] = 0;
    return E_NOTIMPL;
}

/* ConvertStringSecurityDescriptorToSecurityDescriptorW(StringSD, Rev, &SecurityDescriptor, &SDSize) */
u64 ConvertStringSecurityDescriptorToSecurityDescriptorW(u64 *a)
{
    if (!a[2] || !uok(a[2], 8, 1)) return fail(ERROR_INVALID_PARAMETER);
    u64 sd = heap_alloc(sizeof(WinSecurityDescriptor), HEAP_ZERO_MEMORY);
    if (!sd) return fail(ERROR_NOT_ENOUGH_MEMORY);
    *(u8 *)(sd + 0) = SECURITY_DESCRIPTOR_REVISION;
    *(u16 *)(sd + 2) = SE_SELF_RELATIVE | SE_DACL_PRESENT;
    *(u64 *)a[2] = sd;
    if (a[3] && uok(a[3], 4, 1)) *(u32 *)a[3] = (u32)sizeof(WinSecurityDescriptor);
    return 1;
}

/* BuildSecurityDescriptorW(pOwner, pGroup, cAccess, pAccess, cAudit, pAudit, pOldSD, pSizeNewSD, ppNewSD)
   Returns DWORD Win32 error code (0 = ERROR_SUCCESS); caller frees *ppNewSD with LocalFree. */
u64 BuildSecurityDescriptorW(u64 *a)
{
    if (!a[7] || !a[8] || !uok(a[7], 4, 1) || !uok(a[8], 8, 1))
        return ERROR_INVALID_PARAMETER;
    u64 sd = heap_alloc(sizeof(WinSecurityDescriptor), HEAP_ZERO_MEMORY);
    if (!sd) return ERROR_NOT_ENOUGH_MEMORY;
    *(u8 *)(sd + 0) = SECURITY_DESCRIPTOR_REVISION;
    *(u16 *)(sd + 2) = SE_SELF_RELATIVE | SE_DACL_PRESENT;
    *(u32 *)a[7] = (u32)sizeof(WinSecurityDescriptor);
    *(u64 *)a[8] = sd;
    return ERROR_SUCCESS;
}

/* setupapi.dll: return an empty device info set cleanly (0 devices, ERROR_NO_MORE_ITEMS). */
u64 SetupDiGetClassDevsW(u64 *a)          { (void)a; set_err(0); return 0x64100ull; }
u64 SetupDiCreateDeviceInfoList(u64 *a)   { (void)a; set_err(0); return 0x64100ull; }
u64 SetupDiEnumDeviceInfo(u64 *a)         { (void)a; return fail(ERROR_NO_MORE_ITEMS); }
u64 SetupDiEnumDeviceInterfaces(u64 *a)   { (void)a; return fail(ERROR_NO_MORE_ITEMS); }

/* Brave / Chromium delay-load implementations */
u64 SendMessageW(u64 *a);
u64 GetDC(u64 *a);
u64 SetDIBitsToDevice(u64 *a);

u64 CompareObjectHandles(u64 *a) { return a[0] == a[1] ? 1 : 0; }

u64 QueryInterruptTimePrecise(u64 *a)
{
    if (a[0] && uok(a[0], 8, 1)) *(u64 *)a[0] = time_us() * 10ull;
    return 0;
}

u64 RegisterGPNotification(u64 *a)     { (void)a; return 1; }
u64 UnregisterGPNotification(u64 *a)   { (void)a; return 1; }
u64 EnterCriticalPolicySection(u64 *a) { (void)a; return 0x64000ull; }
u64 LeaveCriticalPolicySection(u64 *a) { (void)a; return 1; }

u64 GetProfileType(u64 *a)
{
    if (!a[0] || !uok(a[0], 4, 1)) return fail(ERROR_INVALID_PARAMETER);
    *(u32 *)a[0] = 0;
    return 1;
}

u64 NetGetJoinInformation(u64 *a)
{
    if (a[1] && uok(a[1], 8, 1)) *(u64 *)a[1] = 0;
    if (a[2] && uok(a[2], 4, 1)) *(u32 *)a[2] = NetSetupUnjoined;
    return 0;
}

u64 NetGetAadJoinInformation(u64 *a)
{
    if (a[1] && uok(a[1], 8, 1)) *(u64 *)a[1] = 0;
    return 0;
}

u64 PowerDeterminePlatformRoleEx(u64 *a) { (void)a; return PlatformRoleDesktop; }

u64 GetScaleFactorForMonitor(u64 *a)
{
    if (!a[1] || !uok(a[1], 4, 1)) return E_INVALIDARG;
    *(u32 *)a[1] = SCALE_100_PERCENT; /* DEVICE_SCALE_FACTOR = 100% */
    return 0;
}

u64 PathFindFileNameW(u64 *a)
{
    if (!a[0]) return 0;
    u64 cur = a[0], last = a[0];
    for (u32 i = 0; i < 4096; i++) {
        if (!uok(cur, 2, 0)) break;
        u16 c = *(const u16 *)cur;
        if (!c) break;
        if (c == '\\' || c == '/' || c == ':') {
            if (uok(cur + 2, 2, 0) && *(const u16 *)(cur + 2)) last = cur + 2;
        }
        cur += 2;
    }
    return last;
}

u64 PathFindExtensionW(u64 *a)
{
    if (!a[0]) return 0;
    u64 cur = a[0], dot = 0;
    for (u32 i = 0; i < 4096; i++) {
        if (!uok(cur, 2, 0)) break;
        u16 c = *(const u16 *)cur;
        if (!c) return dot ? dot : cur;
        if (c == '.') dot = cur;
        else if (c == '\\' || c == '/' || c == ':' || c == ' ') dot = 0;
        cur += 2;
    }
    return cur;
}

u64 PathRemoveExtensionW(u64 *a)
{
    u64 ext = PathFindExtensionW(a);
    if (ext && uok(ext, 2, 1)) *(u16 *)ext = 0;
    return 0;
}

u64 PathMatchSpecW(u64 *a)
{
    char str[512], spec[256];
    if (!a[0] || !a[1]) return 0;
    if (ucopy(a[0], 1, str, sizeof str) < 0 || ucopy(a[1], 1, spec, sizeof spec) < 0) return 0;
    char *p = spec;
    while (*p) {
        while (*p == ';' || *p == ' ') p++;
        if (!*p) break;
        char *q = p;
        while (*q && *q != ';') q++;
        char save = *q;
        *q = 0;
        if (vfs_match(p, str)) return 1;
        *q = save;
        p = save ? q + 1 : q;
    }
    return 0;
}

u64 BCryptOpenAlgorithmProvider(u64 *a)
{
    if (!a[0] || !uok(a[0], 8, 1)) return STATUS_INVALID_PARAMETER;
    *(u64 *)a[0] = 0x66001ull;
    return 0;
}

u64 BCryptCloseAlgorithmProvider(u64 *a) { (void)a; return 0; }

u64 StringFromCLSID(u64 *a)
{
    /* (REFCLSID rclsid, LPOLESTR *lplpsz) */
    if (!a[0] || !a[1] || !uok(a[0], 16, 0) || !uok(a[1], 8, 1)) return E_INVALIDARG;
    u64 mem = heap_alloc(40 * 2, HEAP_ZERO_MEMORY);
    if (!mem) return E_OUTOFMEMORY;
    u64 b[3] = { a[0], mem, 40 };
    StringFromGUID2(b);
    *(u64 *)a[1] = mem;
    return 0;
}

u64 SendMessageTimeoutW(u64 *a)
{
    /* (hwnd, msg, wp, lp, fuFlags, uTimeout, lpdwResult) */
    u64 r = SendMessageW(a);
    if (a[6] && uok(a[6], 8, 1)) *(u64 *)a[6] = r;
    return 1;
}

u64 EnumDisplaySettingsW(u64 *a)
{
    /* (lpszDeviceName, iModeNum, lpDevMode) */
    u32 mode = (u32)a[1];
    const GpuDisplayOps *disp = gpudev_display();
    u32 hz = disp->hz();
    if (mode != ENUM_CURRENT_SETTINGS && mode != ENUM_REGISTRY_SETTINGS) {
        u32 rates[16];
        int nr = disp->get_rates(rates, 16);
        if (nr <= 0 || mode >= (u32)nr) return 0;
        hz = rates[mode];
    }
    if (!a[2] || !uok(a[2], sizeof(WinDevModeW), 1)) return 0;
    u8 *dm = (u8 *)a[2];
    u16 sz = *(u16 *)(dm + 68);
    if (sz < (u16)sizeof(WinDevModeW)) sz = (u16)sizeof(WinDevModeW);
    memset(dm, 0, sizeof(WinDevModeW));
    *(u16 *)(dm + 68) = sz;                     /* dmSize */
    *(u32 *)(dm + 72) = DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY;
    *(u32 *)(dm + 168) = 32;                    /* dmBitsPerPel */
    *(u32 *)(dm + 172) = g_scr_w ? (u32)g_scr_w : (g_boot.fb_width ? g_boot.fb_width : 1360u);
    *(u32 *)(dm + 176) = g_scr_h ? (u32)g_scr_h : (g_boot.fb_height ? g_boot.fb_height : 768u);
    *(u32 *)(dm + 184) = hz;                    /* dmDisplayFrequency */
    return 1;
}

u64 GetWindowDC(u64 *a)          { return GetDC(a); }
u64 GetThreadDesktop(u64 *a)     { (void)a; return 0x65001ull; }
u64 OpenInputDesktop(u64 *a)     { (void)a; return 0x65001ull; }
u64 GetGuiResources(u64 *a)      { (void)a; return 16; }
u64 GetClipboardSequenceNumber(u64 *a) { (void)a; return 1; }
u64 stub_nt_notsup(u64 *a)       { (void)a; return STATUS_NOT_SUPPORTED; }
u64 stub_nte_notsup(u64 *a)      { (void)a; return NTE_NOT_SUPPORTED; }
u64 stub_esent_err(u64 *a)       { (void)a; return (u64)(i64)JET_errDiskIO; }

/* win32_iocp.c -- kernel32.dll: I/O completion ports, thread pool objects,
 *                 and auxiliary Win32 / crypt32 / shlwapi helpers.
 *
 * Known gaps:
 *   - CertVerifyTimeValidity compares NotBefore/NotAfter against the supplied
 *     FILETIME or current UTC wall clock, without parsing X.509 certificate
 *     chains or revocation lists.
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
    u64 end = (ms == 0xFFFFFFFFu) ? (~0ull >> 1) : (g_ticks + ((u64)ms * HZ + 999) / 1000);
    while (q->used && q->owner == g_proc && q->gen == gen && !q->closing && q->count == 0) {
        if (ms == 0 || (ms != 0xFFFFFFFFu && g_ticks >= end)) {
            if (uok(a[3], 8, 1)) *(u64 *)a[3] = 0;
            return fail(WAIT_TIMEOUT);
        }
        sched_block(q, ms == 0xFFFFFFFFu ? 0 : end - g_ticks);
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
    if (!cap || !uok(a[3], 4, 1) || !uok(a[1], (u64)cap * 32ull, 1)) return fail(ERROR_INVALID_PARAMETER);
    u32 gen = q->gen;
    u64 end = (ms == 0xFFFFFFFFu) ? (~0ull >> 1) : (g_ticks + ((u64)ms * HZ + 999) / 1000);
    while (q->used && q->owner == g_proc && q->gen == gen && !q->closing && q->count == 0) {
        if (ms == 0 || (ms != 0xFFFFFFFFu && g_ticks >= end)) {
            if (uok(a[3], 4, 1)) *(u32 *)a[3] = 0;
            return fail(WAIT_TIMEOUT);
        }
        sched_block(q, ms == 0xFFFFFFFFu ? 0 : end - g_ticks);
        proc_check_kill();
    }
    if (!q->used || q->owner != g_proc || q->gen != gen || q->closing) {
        if (uok(a[3], 4, 1)) *(u32 *)a[3] = 0;
        return fail(ERROR_ABANDONED_WAIT_0);
    }
    u32 n = q->count < cap ? q->count : cap;
    if (!uok(a[1], (u64)n * 32ull, 1) || !uok(a[3], 4, 1)) return fail(ERROR_NOACCESS);
    for (u32 i = 0; i < n; i++) {
        IocpPkt pkt = q->ring[q->head];
        q->head = (q->head + 1) % IOCP_RING;
        q->count--;
        u8 *e = (u8 *)(a[1] + (u64)i * 32ull);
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
    if (a[0] == H_PROCESS || (u32)a[0] == 0xFFFFFFFFu) {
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

u64 stub_cr_none(u64 *a)   { (void)a; return 13; } /* CR_NO_SUCH_DEVNODE */

u64 CM_Get_Device_ID_List_SizeW(u64 *a)
{
    if (a[0] && uok(a[0], 4, 1)) *(u32 *)a[0] = 2;
    return 0;                                   /* CR_SUCCESS (empty double-NUL list) */
}

u64 CM_Get_Device_ID_ListW(u64 *a)
{
    if (a[1] && (u32)a[2] >= 2 && uok(a[1], 4, 1)) *(u32 *)a[1] = 0;
    return 0;                                   /* CR_SUCCESS */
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
    if ((u32)a[3] < 24) return fail(ERROR_INSUFFICIENT_BUFFER);
    if (!uok(a[2], 24, 1)) return fail(ERROR_NOACCESS);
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
    u32 n = cb / 16u;
    if (!a[1] || !n) return fail(ERROR_INVALID_PARAMETER);
    if (!uok(a[1], (u64)n * 16ull, 1)) return fail(ERROR_NOACCESS);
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
    *(u32 *)a[0] = 2; /* FirmwareTypeUefi */
    return 1;
}

u64 GetSystemPowerStatus(u64 *a)
{
    /* SYSTEM_POWER_STATUS: 12 bytes */
    if (!uok(a[0], 12, 1)) return fail(ERROR_NOACCESS);
    u8 *p = (u8 *)a[0];
    p[0] = 1;    /* ACLineStatus = online */
    p[1] = 128;  /* BatteryFlag = no system battery */
    p[2] = 255;  /* BatteryLifePercent = unknown */
    p[3] = 0;    /* SystemStatusFlag = 0 */
    *(u32 *)(p + 4) = 0xFFFFFFFFu;
    *(u32 *)(p + 8) = 0xFFFFFFFFu;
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
    return 15700; /* APPMODEL_ERROR_NO_PACKAGE */
}

u64 GetPackagesByPackageFamily(u64 *a)
{
    if (a[1] && uok(a[1], 4, 1)) *(u32 *)a[1] = 0;
    if (a[3] && uok(a[3], 4, 1)) *(u32 *)a[3] = 0;
    return 0; /* ERROR_SUCCESS */
}

u64 GetPrivateProfileStringW(u64 *a)
{
    /* (app, key, lpDefault, lpReturnedString, nSize, lpFileName) */
    char def[256];
    def[0] = 0;
    if (a[2]) ucopy(a[2], 1, def, sizeof def);
    u32 cap = (u32)a[4];
    if (!cap || !a[3]) return 0;
    if (!uok(a[3], (u64)cap * 2ull, 1)) return 0;
    u64 n = copy_out_str(a[3], cap, def, 1, 0);
    return n > 0 ? n : 0;
}

u64 WritePrivateProfileStringW(u64 *a) { (void)a; return 1; }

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
    return 0; /* ERROR_SUCCESS */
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
    u64 sd = heap_alloc(40, HEAP_ZERO_MEMORY);
    if (!sd) return fail(ERROR_NOT_ENOUGH_MEMORY);
    *(u8 *)(sd + 0) = 1;        /* Revision = SECURITY_DESCRIPTOR_REVISION */
    *(u16 *)(sd + 2) = SE_SELF_RELATIVE | SE_DACL_PRESENT;
    *(u64 *)a[2] = sd;
    if (a[3] && uok(a[3], 4, 1)) *(u32 *)a[3] = 40;
    return 1;
}

/* BuildSecurityDescriptorW(pOwner, pGroup, cAccess, pAccess, cAudit, pAudit, pOldSD, pSizeNewSD, ppNewSD)
   Returns DWORD Win32 error code (0 = ERROR_SUCCESS); caller frees *ppNewSD with LocalFree. */
u64 BuildSecurityDescriptorW(u64 *a)
{
    if (!a[7] || !a[8] || !uok(a[7], 4, 1) || !uok(a[8], 8, 1))
        return ERROR_INVALID_PARAMETER;
    u64 sd = heap_alloc(40, HEAP_ZERO_MEMORY);
    if (!sd) return ERROR_NOT_ENOUGH_MEMORY;
    *(u8 *)(sd + 0) = 1;        /* Revision = SECURITY_DESCRIPTOR_REVISION */
    *(u16 *)(sd + 2) = SE_SELF_RELATIVE | SE_DACL_PRESENT;
    *(u32 *)a[7] = 40;
    *(u64 *)a[8] = sd;
    return 0;                   /* ERROR_SUCCESS */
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
    if (a[2] && uok(a[2], 4, 1)) *(u32 *)a[2] = 1; /* NetSetupUnjoined */
    return 0;
}

u64 NetGetAadJoinInformation(u64 *a)
{
    if (a[1] && uok(a[1], 8, 1)) *(u64 *)a[1] = 0;
    return 0;
}

u64 PowerDeterminePlatformRoleEx(u64 *a) { (void)a; return 1; } /* PlatformRoleDesktop */

u64 GetScaleFactorForMonitor(u64 *a)
{
    if (!a[1] || !uok(a[1], 4, 1)) return E_INVALIDARG;
    *(u32 *)a[1] = 100; /* DEVICE_SCALE_FACTOR = 100% */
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
    if (mode != 0xFFFFFFFFu && mode != 0xFFFFFFFEu) {
        u32 rates[16];
        int nr = disp->get_rates(rates, 16);
        if (nr <= 0 || mode >= (u32)nr) return 0;
        hz = rates[mode];
    }
    if (!a[2] || !uok(a[2], 220, 1)) return 0;
    u8 *dm = (u8 *)a[2];
    u16 sz = *(u16 *)(dm + 68);
    if (sz < 220) sz = 220;
    memset(dm, 0, 220);
    *(u16 *)(dm + 68) = sz;                     /* dmSize */
    *(u32 *)(dm + 72) = 0x005C0000u;            /* DM_BITSPERPEL|DM_PELSWIDTH|DM_PELSHEIGHT|DM_DISPLAYFREQUENCY */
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
u64 stub_esent_err(u64 *a)       { (void)a; return (u64)(i64)-1022; } /* JET_errDiskIO */

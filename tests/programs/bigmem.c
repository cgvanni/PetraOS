/* bigmem.c - large VirtualAlloc test: allocate, touch every 4 KB page,
   verify, free, and check that GlobalMemoryStatusEx accounts for it.

   Usage:   bigmem [megabytes]   default 75% of available physical memory,
                                 at most 64 GB (natively: pass e.g. 512)
   Output:  bigmem: <total> MB RAM, <avail> MB free
            bigmem: <n> MB allocated, written and verified in <t> ms
            bigmem: VirtualAlloc <a> ms, first write <w> ms, VirtualFree <f> ms (<g> ms per GB
   committed) bigmem: VirtualProtect of one page inside the region ok bigmem: decommit and recommit
   across a 2 MB boundary ok bigmem: more than 4 GB in use: ok      (only if n > 4096 and RAM > 4096
   MB) bigmem: memory returned after VirtualFree (<avail> MB free) bigmem: PASS          or bigmem:
   FAIL <reason> Checks: the allocation succeeds, is page aligned and reads as zero; the first and
   last u64 of every page hold a value derived from the page number (written in one pass, verified
   in a second); available memory drops while the pages are in use (checked from 16 MB up) and comes
   back (within SLACK_MB) after VirtualFree. From 6 MB up, inside the first whole 2 MB block of the
   region: every byte of that block reads as zero; VirtualProtect of one page reports the old
   protection and VirtualQuery reports the page and its neighbours with their own protection and
   RegionSize; VirtualFree MEM_DECOMMIT of 6 pages across the block's end makes them MEM_RESERVE
   without touching the pages around them, and committing them again gives
   pages that read as zero. VirtualQuery at the base reports the whole region
   as one RegionSize. */
#define TEST_NAME "bigmem"
#include "ptest.h"

#define MB       (1024ull * 1024)
#define SLACK_MB 16 /* other activity on a real OS */

static u64 tag(u64 page) { return (page + 1) * 0x9E3779B97F4A7C15ull ^ 0x0123456789ABCDEFull; }

static void query(const void *p, MEMORY_BASIC_INFORMATION *mi)
{
    if (VirtualQuery(p, mi, sizeof(*mi)) != sizeof(*mi)) {
        die("VirtualQuery(%X) error %u", (u64)(ULONG_PTR)p, GetLastError());
    }
}

/* VirtualQuery(p) must report this state, protection and RegionSize, and
   AllocationBase base. */
static void expect(const char *what, u64 p, u64 base, DWORD state, DWORD prot, u64 size)
{
    MEMORY_BASIC_INFORMATION mi;
    query((const void *)(ULONG_PTR)p, &mi);

    if ((u64)(ULONG_PTR)mi.BaseAddress != p || (u64)(ULONG_PTR)mi.AllocationBase != base ||
        mi.State != state || mi.Protect != prot || (u64)mi.RegionSize != size) {
        die("%s: VirtualQuery(%X) base %X alloc %X state %x protect %x size %X, expected alloc %X "
            "state %x protect %x size %X",
            what, p, (u64)(ULONG_PTR)mi.BaseAddress, (u64)(ULONG_PTR)mi.AllocationBase, mi.State,
            mi.Protect, (u64)mi.RegionSize, base, state, prot, size);
    }
}

static void check_zero(const char *what, u64 p, u64 bytes)
{
    const volatile u64 *q = (const volatile u64 *)(ULONG_PTR)p;
    for (u64 i = 0; i < bytes / 8; i++) {
        if (q[i]) {
            die("%s: byte %X of the range at %X is not zero", what, i * 8, p);
        }
    }
}

/* Protection and decommit inside a committed region of `bytes` at base,
   whose pages hold tag(p) / ~tag(p) (see entry). */
static void region_checks(u64 base, u64 bytes)
{
    const u64 PG = 4096, B2M = 2 * MB;
    u64 blk = (base + B2M - 1) & ~(B2M - 1), end = base + bytes, t, d, i;
    DWORD old = 0;
    volatile u64 *pg;

    if (blk + 2 * B2M > end) {
        return;
    }

    /* One page inside a block that may be mapped as one 2 MB page. */
    t = blk + 5 * PG;
    if (!VirtualProtect((void *)(ULONG_PTR)t, PG, PAGE_READONLY, &old)) {
        die("VirtualProtect error %u", GetLastError());
    }

    if (old != PAGE_READWRITE) {
        die("VirtualProtect: old protection %x, expected %x", old, PAGE_READWRITE);
    }

    expect("protect", t, base, MEM_COMMIT, PAGE_READONLY, PG);
    expect("protect", base, base, MEM_COMMIT, PAGE_READWRITE, t - base);
    expect("protect", t + PG, base, MEM_COMMIT, PAGE_READWRITE, end - t - PG);

    pg = (volatile u64 *)(ULONG_PTR)t;
    if (pg[0] != tag((t - base) / PG)) {
        die("protect: page at %X lost its contents", t);
    }

    if (!VirtualProtect((void *)(ULONG_PTR)t, PG, PAGE_READWRITE, &old) || old != PAGE_READONLY) {
        die("VirtualProtect back: error %u, old %x", GetLastError(), old);
    }

    expect("protect", base, base, MEM_COMMIT, PAGE_READWRITE, bytes);
    say("VirtualProtect of one page inside the region ok");

    /* 6 pages across the end of the block. */
    d = blk + B2M - 3 * PG;
    if (!VirtualFree((void *)(ULONG_PTR)d, 6 * PG, MEM_DECOMMIT)) {
        die("VirtualFree MEM_DECOMMIT error %u", GetLastError());
    }

    expect("decommit", d, base, MEM_RESERVE, 0, 6 * PG);
    expect("decommit", d - PG, base, MEM_COMMIT, PAGE_READWRITE, PG);
    expect("decommit", d + 6 * PG, base, MEM_COMMIT, PAGE_READWRITE, end - d - 6 * PG);
    for (i = 0; i < 2; i++) {
        u64 a = i ? d + 6 * PG : d - PG, n = (a - base) / PG;

        pg = (volatile u64 *)(ULONG_PTR)a;
        if (pg[0] != tag(n) || pg[511] != ~tag(n)) {
            die("decommit: page at %X next to the range lost its contents", a);
        }
    }

    if ((u64)(ULONG_PTR)VirtualAlloc((void *)(ULONG_PTR)d, 6 * PG, MEM_COMMIT, PAGE_READWRITE) !=
        d) {
        die("VirtualAlloc MEM_COMMIT at %X error %u", d, GetLastError());
    }

    check_zero("recommit", d, 6 * PG);
    expect("recommit", base, base, MEM_COMMIT, PAGE_READWRITE, bytes);
    for (i = 0; i < 6; i++) {
        u64 n = (d - base) / PG + i;
        pg = (volatile u64 *)(ULONG_PTR)(d + i * PG);
        pg[0] = tag(n);
        pg[511] = ~tag(n);
    }
    say("decommit and recommit across a 2 MB boundary ok");
}

static void status(MEMORYSTATUSEX *m)
{
    m->dwLength = sizeof(*m);

    if (!GlobalMemoryStatusEx(m)) {
        die("GlobalMemoryStatusEx error %u", GetLastError());
    }
}

typedef struct LatState {
    volatile LONG run;
    volatile LONG ready;
    volatile LONG wakes;
    volatile LONG vops;
    volatile LONG vfail;
    volatile u64 max_us;
} LatState;

static DWORD WINAPI lat_thread(LPVOID p)
{
    LatState *s = (LatState *)p;
    u64 prev = now_us();
    InterlockedExchange(&s->ready, 1);
    while (s->run) {
        Sleep(1);
        u64 now = now_us();
        u64 dt = now - prev;
        prev = now;
        InterlockedIncrement(&s->wakes);

        if (dt > s->max_us) {
            s->max_us = dt;
        }

        /* Exercise concurrent VirtualAlloc / VirtualProtect / VirtualQuery / VirtualFree
           in the same process while the main thread is inside a large VirtualAlloc. */
        void *q = VirtualAlloc(NULL, 65536, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (q) {
            DWORD old = 0;
            MEMORY_BASIC_INFORMATION mi;
            *(volatile u64 *)q = 0x5A5A5A5A12345678ull;

            if (!VirtualProtect(q, 4096, PAGE_READONLY, &old) || old != PAGE_READWRITE ||
                VirtualQuery(q, &mi, sizeof(mi)) != sizeof(mi) || mi.State != MEM_COMMIT ||
                mi.Protect != PAGE_READONLY || !VirtualFree(q, 0, MEM_RELEASE)) {
                InterlockedIncrement(&s->vfail);
            } else {
                InterlockedIncrement(&s->vops);
            }
        } else {
            InterlockedIncrement(&s->vfail);
        }
    }
    return 0;
}

/* Verify mixed commit inside a reserved region (one VirtualAlloc MEM_COMMIT
   covering both committed and uncommitted pages) and sorted VAD gap reuse. */
static void vad_checks(void)
{
    const u64 PG = 4096, B6M = 6 * MB, G64 = 65536;

    u64 rbase = (u64)(ULONG_PTR)VirtualAlloc(NULL, (SIZE_T)B6M, MEM_RESERVE, PAGE_READWRITE);
    if (!rbase) {
        die("vad: VirtualAlloc MEM_RESERVE 6 MB error %u", GetLastError());
    }

    expect("vad reserve", rbase, rbase, MEM_RESERVE, 0, B6M);

    if ((u64)(ULONG_PTR)VirtualAlloc((void *)(ULONG_PTR)rbase, 4 * PG, MEM_COMMIT, PAGE_READONLY) !=
        rbase) {
        die("vad: commit head error %u", GetLastError());
    }

    if ((u64)(ULONG_PTR)VirtualAlloc((void *)(ULONG_PTR)(rbase + 4 * MB), 4 * PG, MEM_COMMIT,
                                     PAGE_READONLY) != rbase + 4 * MB) {
        die("vad: commit tail error %u", GetLastError());
    }

    if ((u64)(ULONG_PTR)VirtualAlloc((void *)(ULONG_PTR)rbase, (SIZE_T)B6M, MEM_COMMIT,
                                     PAGE_READWRITE) != rbase) {
        die("vad: mixed commit 6 MB error %u", GetLastError());
    }

    expect("vad mixed commit", rbase, rbase, MEM_COMMIT, PAGE_READWRITE, B6M);
    check_zero("vad mixed commit", rbase + 2 * MB, 2 * MB);
    *(volatile u64 *)(ULONG_PTR)rbase = 0xCAFEBABE11223344ull;
    *(volatile u64 *)(ULONG_PTR)(rbase + 4 * MB) = 0xDEADBEEF55667788ull;

    if (!VirtualFree((void *)(ULONG_PTR)rbase, 0, MEM_RELEASE)) {
        die("vad: VirtualFree 6 MB error %u", GetLastError());
    }

    void *ptrs[128];
    for (int i = 0; i < 128; i++) {
        ptrs[i] = VirtualAlloc(NULL, (SIZE_T)G64, MEM_RESERVE, PAGE_READWRITE);
        if (!ptrs[i]) {
            die("vad: reserve slot %d error %u", i, GetLastError());
        }
    }
    for (int i = 1; i < 128; i += 2) {
        if (!VirtualFree(ptrs[i], 0, MEM_RELEASE)) {
            die("vad: release odd %d error %u", i, GetLastError());
        }

        ptrs[i] = NULL;
    }
    /* A freed slot between two kept slots must report MEM_FREE bounded by the next slot. */
    {
        u64 gap = (u64)(ULONG_PTR)ptrs[0] + G64;
        if (gap < (u64)(ULONG_PTR)ptrs[2]) {
            MEMORY_BASIC_INFORMATION mi;
            query((const void *)(ULONG_PTR)gap, &mi);

            if (mi.State != 0x10000u || (u64)mi.RegionSize != (u64)(ULONG_PTR)ptrs[2] - gap) {
                die("vad: free gap query state %x size %X, expected MEM_FREE size %X", mi.State,
                    (u64)mi.RegionSize, (u64)(ULONG_PTR)ptrs[2] - gap);
            }
        }
    }
    for (int i = 1; i < 128; i += 2) {
        ptrs[i] = VirtualAlloc(NULL, (SIZE_T)G64, MEM_RESERVE, PAGE_READWRITE);
        if (!ptrs[i]) {
            die("vad: reuse slot %d error %u", i, GetLastError());
        }
    }
    for (int i = 0; i < 128; i++) {
        if (!VirtualFree(ptrs[i], 0, MEM_RELEASE)) {
            die("vad: final release %d error %u", i, GetLastError());
        }
    }
    say("reserved-region commit and VAD gap checks ok");
}

void entry(void)
{
    MEMORYSTATUSEX m0, m1, m2;
    u64 bytes, pages, p, t0, t1, ta, tw, tf, mb, before, after;
    volatile u64 *base;
    int tries;
    LatState lat;
    HANDLE lth = NULL;

    status(&m0);
    say("%U MB RAM, %U MB free", (u64)(m0.ullTotalPhys / MB), (u64)(m0.ullAvailPhys / MB));

    if (m0.ullAvailPhys > m0.ullTotalPhys || m0.ullTotalPhys == 0) {
        die("GlobalMemoryStatusEx: avail > total or total 0");
    }

    mb = m0.ullAvailPhys / MB * 3 / 4;
    if (mb > 64 * 1024) {
        mb = 64 * 1024;
    }

    if (get_args() >= 1 && (!parse_num(g_argv[0], 1, &mb) || mb == 0)) {
        die("usage: bigmem [megabytes]");
    }

    bytes = mb * MB;
    pages = bytes / 4096;

    before = m0.ullAvailPhys;
    lat.run = 1;
    lat.ready = 0;
    lat.wakes = 0;
    lat.vops = 0;
    lat.vfail = 0;
    lat.max_us = 0;

    if (mb >= 64) {
        lth = CreateThread(NULL, 0, lat_thread, &lat, 0, NULL);
        if (lth) {
            while (!lat.ready) {
                Sleep(1);
            }
            Sleep(12);
            InterlockedExchange(&lat.wakes, 0);
            InterlockedExchange(&lat.vops, 0);
            lat.max_us = 0;
        }
    }

    t0 = now_us();
    base =
        (volatile u64 *)VirtualAlloc(NULL, (SIZE_T)bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    ta = now_us();

    if (lth) {
        InterlockedExchange(&lat.run, 0);
        WaitForSingleObject(lth, INFINITE);
        CloseHandle(lth);
    }

    if (!base) {
        die("VirtualAlloc of %U MB failed, error %u", mb, GetLastError());
    }

    if (mb >= 64) {
        say("wake latency during VirtualAlloc: %u wakes, max %U ms (%u concurrent VirtualAlloc "
            "ops)",
            (unsigned)lat.wakes, lat.max_us / 1000, (unsigned)lat.vops);

        if (lat.vfail) {
            die("concurrent VirtualAlloc/VirtualProtect/VirtualFree failed %u times",
                (unsigned)lat.vfail);
        }

        if (ta - t0 >= 80000 && lat.wakes < 4) {
            die("background thread stalled during VirtualAlloc (%u wakes in %U ms)",
                (unsigned)lat.wakes, (ta - t0) / 1000);
        }
    }

    if ((ULONG_PTR)base & 0xFFF) {
        die("VirtualAlloc returned an unaligned address %X", (u64)(ULONG_PTR)base);
    }

    if (bytes >= 6 * MB) {
        check_zero("VirtualAlloc", ((u64)(ULONG_PTR)base + 2 * MB - 1) & ~(2 * MB - 1), 2 * MB);
    }

    for (p = 0; p < pages; p++) {
        volatile u64 *pg = base + p * 512;
        if (pg[0] != 0 || pg[511] != 0) {
            die("page %U (address %X) not zero after VirtualAlloc", p, (u64)(ULONG_PTR)pg);
        }

        pg[0] = tag(p);
        pg[511] = ~tag(p);
    }
    tw = now_us();
    region_checks((u64)(ULONG_PTR)base, bytes);
    for (p = 0; p < pages; p++) {
        volatile u64 *pg = base + p * 512;
        if (pg[0] != tag(p) || pg[511] != ~tag(p)) {
            die("page %U (address %X): read %X / %X, expected %X / %X", p, (u64)(ULONG_PTR)pg,
                (u64)pg[0], (u64)pg[511], tag(p), ~tag(p));
        }
    }
    t1 = now_us();
    say("%U MB allocated, written and verified in %U ms (at %X)", mb, (t1 - t0) / 1000,
        (u64)(ULONG_PTR)base);

    status(&m1);

    if (mb >= 16 && m1.ullAvailPhys + bytes / 2 > before) {
        die("available memory only dropped from %U to %U MB with %U MB in use", before / MB,
            (u64)(m1.ullAvailPhys / MB), mb);
    }

    if (mb > 4096 && m0.ullTotalPhys > 4096 * MB) {
        say("more than 4 GB in use: ok");
    }

    tf = now_us();

    if (!VirtualFree((void *)base, 0, MEM_RELEASE)) {
        die("VirtualFree error %u", GetLastError());
    }

    tf = now_us() - tf;
    say("VirtualAlloc %U ms, first write %U ms, VirtualFree %U ms (%F ms per GB committed)",
        (ta - t0) / 1000, (tw - ta) / 1000, tf / 1000, (ta - t0) * 1024 / 10 / mb);
    /* a real OS may take a moment to put the pages back on its free list */
    for (tries = 0;; tries++) {
        status(&m2);

        after = m2.ullAvailPhys;
        if (after + SLACK_MB * MB >= before || tries >= 20) {
            break;
        }

        Sleep(100);
    }

    if (after + SLACK_MB * MB < before) {
        die("after VirtualFree only %U MB free, %U MB before the allocation", after / MB,
            before / MB);
    }

    say("memory returned after VirtualFree (%U MB free)", after / MB);
    vad_checks();
    pass();
}

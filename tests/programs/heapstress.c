/* heapstress.c - the process heap (HeapAlloc, HeapReAlloc, HeapSize, HeapFree)
   with many live blocks and from several threads.

   1. 5000 live blocks of 20 KB and 3000 of 16 KB (113 MB). A heap that takes
      one VirtualAlloc region per block or per 64 KB slab uses up the
      process's 4096 regions: HeapAlloc then fails, and so does every later
      VirtualAlloc of the program (pixel-world.exe aborted this way). After
      the allocations a VirtualAlloc of 64 KB must still succeed.
   2. Every block is 16-byte aligned, HeapSize returns the requested size, and
      each block keeps its own pattern while the others are written.
   3. HeapReAlloc moves one block through all size ranges (100 B, 100 KB,
      5 MB, 50 B) and keeps its contents; HEAP_ZERO_MEMORY zeroes the new tail.
   4. 64 rounds of HeapAlloc + HeapFree of 8 MB (HEAP_ZERO_MEMORY): the
      memory reads as zero and the rounds use no region for good.
   5. 4 threads allocate, check and free blocks of 2 B .. 64 KB, and free
      blocks allocated by the other threads.

   Output:  heapstress: <group> ok      (one line per group)
            heapstress: PASS            (exit 0)  or  heapstress: FAIL <why> (exit 1) */
#define TEST_NAME "heapstress"
#include "ptest.h"

#define NBIG   5000
#define NCLS   3000
#define NTHR   4
#define NSLOT  256
#define ROUNDS 6000

static HANDLE g_heap;
static u8 *g_blk[NBIG + NCLS];

static u64 blk_size(int i) { return i < NBIG ? 20480 : 16384; }

static void fill(u8 *p, u64 n, u32 seed)
{
    for (u64 k = 0; k < n; k += 64) {
        p[k] = (u8)(seed + k / 64);
    }
    p[n - 1] = (u8)~seed;
}

static int same(const u8 *p, u64 n, u32 seed)
{
    for (u64 k = 0; k < n; k += 64) {
        if (p[k] != (u8)(seed + k / 64)) {
            return 0;
        }
    }
    return p[n - 1] == (u8)~seed;
}

static void many_live_blocks(void)
{
    for (int i = 0; i < NBIG + NCLS; i++) {
        u64 n = blk_size(i);

        g_blk[i] = (u8 *)HeapAlloc(g_heap, 0, n);
        if (!g_blk[i]) {
            die("HeapAlloc of block %d (%u bytes) returns NULL, error %u", i, (u32)n,
                GetLastError());
        }

        if ((u64)g_blk[i] & 15) {
            die("block %d is not 16-byte aligned", i, 0);
        }

        fill(g_blk[i], n, (u32)i);
    }

    void *v = VirtualAlloc(NULL, 65536, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!v) {
        die("VirtualAlloc of 64 KB fails with %d heap blocks live, error %u", NBIG + NCLS,
            GetLastError());
    }

    if (!VirtualFree(v, 0, MEM_RELEASE)) {
        die("VirtualFree fails, error %u", GetLastError(), 0);
    }

    for (int i = 0; i < NBIG + NCLS; i++) {
        if (HeapSize(g_heap, 0, g_blk[i]) != blk_size(i)) {
            die("HeapSize of block %d is wrong", i, 0);
        }

        if (!same(g_blk[i], blk_size(i), (u32)i)) {
            die("block %d lost its contents", i, 0);
        }
    }
    for (int i = 0; i < NBIG + NCLS; i++) {
        if (!HeapFree(g_heap, 0, g_blk[i])) {
            die("HeapFree of block %d fails, error %u", i, GetLastError());
        }
    }
    say("%d live blocks of 16 KB and 20 KB, then VirtualAlloc ok", NBIG + NCLS);
}

static void realloc_ranges(void)
{
    static const u64 sizes[] = {100, 100 * 1024, 5 * 1024 * 1024, 50};
    u8 *p = (u8 *)HeapAlloc(g_heap, 0, sizes[0]);
    u64 have = sizes[0];

    if (!p) {
        die("HeapAlloc of 100 bytes fails", 0, 0);
    }

    for (u64 k = 0; k < have; k++) {
        p[k] = (u8)(k * 7 + 1);
    }
    for (int s = 1; s < 4; s++) {
        u64 n = sizes[s];

        u8 *q = (u8 *)HeapReAlloc(g_heap, HEAP_ZERO_MEMORY, p, n);
        if (!q) {
            die("HeapReAlloc to %u bytes fails, error %u", (u32)n, GetLastError());
        }

        if ((u64)q & 15) {
            die("HeapReAlloc to %u bytes is not 16-byte aligned", (u32)n, 0);
        }

        if (HeapSize(g_heap, 0, q) != n) {
            die("HeapSize after HeapReAlloc to %u bytes is wrong", (u32)n, 0);
        }

        u64 keep = have < n ? have : n;
        for (u64 k = 0; k < keep; k++) {
            if (q[k] != (u8)(k * 7 + 1)) {
                die("HeapReAlloc to %u bytes lost byte %u", (u32)n, (u32)k);
            }
        }
        for (u64 k = keep; k < n; k++) {
            if (q[k]) {
                die("HeapReAlloc(HEAP_ZERO_MEMORY) to %u bytes: byte %u is not 0", (u32)n, (u32)k);
            }
        }
        for (u64 k = keep; k < n; k++) {
            q[k] = (u8)(k * 7 + 1);
        }
        p = q;
        have = n;
    }

    if (!HeapFree(g_heap, 0, p)) {
        die("HeapFree after HeapReAlloc fails", 0, 0);
    }

    say("HeapReAlloc through 100 B, 100 KB, 5 MB, 50 B ok");
}

static void large_rounds(void)
{
    for (int r = 0; r < 64; r++) {
        u64 *p = (u64 *)HeapAlloc(g_heap, HEAP_ZERO_MEMORY, 8u << 20);
        if (!p) {
            die("HeapAlloc of 8 MB fails in round %d, error %u", r, GetLastError());
        }

        for (u64 k = 0; k < (8u << 20) / 8; k += 512) {
            if (p[k]) {
                die("HeapAlloc(HEAP_ZERO_MEMORY) of 8 MB: round %d is not zeroed", r, 0);
            }
        }
        p[(8u << 20) / 8 - 1] = r;
        p[0] = r;

        if (!HeapFree(g_heap, 0, p)) {
            die("HeapFree of 8 MB fails in round %d", r, 0);
        }
    }
    say("64 rounds of 8 MB HeapAlloc(HEAP_ZERO_MEMORY) + HeapFree ok");
}

/* Thread k owns slots [k*NSLOT, (k+1)*NSLOT) of g_slot; it also frees the
   blocks in the slots of thread (k+1) % NTHR that it takes over by swap. */
static u8 *volatile g_slot[NTHR * NSLOT];
static volatile LONG g_err;

static DWORD WINAPI worker(LPVOID arg)
{
    u32 k = (u32)(u64)arg, x = 0x9E3779B9u * (k + 1);
    for (int r = 0; r < ROUNDS && !g_err; r++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        u32 slot = (x % NSLOT) + ((x >> 20) & 1 ? (k + 1) % NTHR : k) * NSLOT;
        u64 n = 2 + (x >> 8) % ((x & 7) ? 2047 : 65535);

        u8 *p = (u8 *)HeapAlloc(g_heap, 0, n);
        if (!p || HeapSize(g_heap, 0, p) != n) {
            InterlockedExchange(&g_err, 1);
            break;
        }

        p[0] = (u8)n;
        p[n - 1] = (u8)(n >> 3);

        u8 *old = (u8 *)InterlockedExchangePointer((PVOID volatile *)&g_slot[slot], p);
        if (old) {
            u64 m = HeapSize(g_heap, 0, old);
            if (m == (u64)-1 || old[0] != (u8)m || old[m - 1] != (u8)(m >> 3) ||
                !HeapFree(g_heap, 0, old)) {
                InterlockedExchange(&g_err, 2);
                break;
            }
        }
    }
    return 0;
}

static void threads(void)
{
    HANDLE h[NTHR];
    for (int k = 0; k < NTHR; k++) {
        h[k] = CreateThread(NULL, 0, worker, (LPVOID)(u64)k, 0, NULL);
        if (!h[k]) {
            die("CreateThread fails, error %u", GetLastError(), 0);
        }
    }

    if (WaitForMultipleObjects(NTHR, h, TRUE, 300000) != WAIT_OBJECT_0) {
        die("threads do not finish in 300 s", 0, 0);
    }

    for (int k = 0; k < NTHR; k++) {
        CloseHandle(h[k]);
    }

    if (g_err == 1) {
        die("HeapAlloc in a thread fails or HeapSize is wrong", 0, 0);
    }

    if (g_err == 2) {
        die("a block freed by another thread lost its contents or HeapFree fails", 0, 0);
    }

    for (int i = 0; i < NTHR * NSLOT; i++) {
        if (g_slot[i] && !HeapFree(g_heap, 0, g_slot[i])) {
            die("HeapFree of slot %d fails", i, 0);
        }
    }
    say("%d threads x %d HeapAlloc/HeapFree, blocks freed across threads ok", NTHR, ROUNDS);
}

void entry(void)
{
    g_heap = GetProcessHeap();
    many_live_blocks();
    realloc_ranges();
    large_rounds();
    threads();
    pass();
}

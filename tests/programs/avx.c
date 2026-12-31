/* avx.c - checks that the OS preserves each thread's SSE/AVX register state
   (YMM registers, MXCSR, x87 control word, callee-saved GPRs and XMM6-15)
   across timer preemption, voluntary switches and migration between cores.

   Usage:   avx [seconds]           default 1.0 (wall clock, QueryPerformanceCounter)
   Output:  avx: cpu SSE2 AVX AVX2 FMA AVX512F     (the features CPUID reports)
            avx: os OSXSAVE XCR0=0x.. -> SSE AVX [AVX512] enabled
            avx: N threads, K checks, state preserved
            avx: PASS            or   avx: FAIL thread <t>: YMM value <v> corrupted ...
   Without usable AVX: "avx: SKIP (AVX not available)" and "avx: PASS".

   Each of 2 x processors (max 16) threads (at least 2) gets 15 YMM values
   and 6 u64 values unique to the thread and sets its own MXCSR rounding/
   FTZ/DAZ mode and x87 rounding mode, then loops.  spin_check() loads the
   values into registers and compares them, ITERS times without any call,
   against a copy in memory.  Verified with dumpbin /disasm (cl 19.x, /O1):
   YMM values 0..13 stay in ymm2..ymm15 across the loop back-edge, value 14
   is spilled to the stack by the compiler (the "spilled" variant), the u64
   values stay in general registers.  Between rounds the thread calls
   SwitchToThread() or Sleep(0) or just keeps spinning, with four XMM values
   held in callee-saved xmm6..xmm9 across those calls, and then checks MXCSR
   and the x87 control word.  No /arch:AVX: the AVX code is only reached
   after the CPUID/XGETBV test. */
#define TEST_NAME "avx"
#include "ptest.h"

#define MAXT  16
#define NREG  15   /* ymm registers kept live in spin_check */
#define ITERS 2000 /* check rounds per spin_check call      */

static __m256 g_pat[MAXT][NREG]; /* loaded into registers                 */
static __m256 g_ref[MAXT][NREG]; /* the same values, compared from memory */
static u64 g_gref[MAXT][6];      /* values for the general registers     */
static volatile LONG g_stop, g_err;
static char g_msg[160];
static volatile LONG64 g_checks;

static void werr(const char *f, int a, int b, unsigned c)
{
    if (InterlockedCompareExchange(&g_err, 1, 0) == 0) {
        sfmt(g_msg, sizeof(g_msg), f, a, b, c);
    }
}

/* x87 control word access: no intrinsic on x64, so two 3-byte routines in
   the code section:  fldcw [rcx] / fnstcw [rcx], ret. */
#pragma section(".text")
__declspec(allocate(".text")) static const u8 k_fldcw[] = {0xD9, 0x29, 0xC3};
__declspec(allocate(".text")) static const u8 k_fnstcw[] = {0xD9, 0x39, 0xC3};
typedef void (*CwFn)(unsigned short *);
static unsigned short get_cw(void)
{
    unsigned short w = 0;
    ((CwFn)(void *)k_fnstcw)(&w);
    return w;
}
static void set_cw(unsigned short w) { ((CwFn)(void *)k_fldcw)(&w); }

/* Load NREG registers from pat, then `iters` times compare each with ref.
   No calls inside: the values stay in ymm registers across the loop. The
   compiler barrier forces ref to be re-read every round (no hoisting).
   Returns 0, or 1 + the index of the first register that differs. */
static __declspec(noinline) int spin_check(const __m256 *pat, const __m256 *ref, const u64 *gref,
                                           int iters)
{
    u64 g0 = gref[0], g1 = gref[1], g2 = gref[2], g3 = gref[3], g4 = gref[4], g5 = gref[5];
    __m256 r0 = pat[0], r1 = pat[1], r2 = pat[2], r3 = pat[3], r4 = pat[4];
    __m256 r5 = pat[5], r6 = pat[6], r7 = pat[7], r8 = pat[8], r9 = pat[9];
    __m256 r10 = pat[10], r11 = pat[11], r12 = pat[12], r13 = pat[13], r14 = pat[14];
    __m256i d;
    int i, bad = 0;
#define CHK(j)                                            \
    d = _mm256_castps_si256(_mm256_xor_ps(r##j, ref[j])); \
    if (!_mm256_testz_si256(d, d)) {                      \
        bad = j + 1;                                      \
        break;                                            \
    }
    for (i = 0; i < iters; i++) {
        _ReadWriteBarrier();
        CHK(0)
        CHK(1)
        CHK(2)
        CHK(3)
        CHK(4)
        CHK(5)
        CHK(6) CHK(7) CHK(8) CHK(9) CHK(10) CHK(11) CHK(12) CHK(13)
            CHK(14) if ((g0 ^ gref[0]) | (g1 ^ gref[1]) | (g2 ^ gref[2]) | (g3 ^ gref[3]) |
                        (g4 ^ gref[4]) | (g5 ^ gref[5]))
        {
            bad = NREG + 1;
            break;
        }
    }
#undef CHK
    _mm256_zeroupper();
    return bad;
}

static u32 mix(u32 x)
{
    x ^= x >> 16;
    x *= 0x7FEB352Du;
    x ^= x >> 15;
    x *= 0x846CA68Bu;
    x ^= x >> 16;
    return x;
}

static DWORD WINAPI worker(void *p)
{
    int id = (int)(INT_PTR)p, j, n = 0, bad;
    unsigned mx = 0x1F80u | ((unsigned)(id & 3) << 13) | ((id & 4) ? 0x8040u : 0);
    unsigned short cw = (unsigned short)(0x27F | ((id & 3) << 10)), cw2;
    const u64 *gref = g_gref[id];
    __m128 x0, x1, x2, x3; /* held in xmm6..xmm9     */
    __m256 spill[2];
    __m128i e;
    LONG64 checks = 0;

    if ((_mm_getcsr() & ~0x3Fu) != 0x1F80u) {
        werr("thread %d: initial MXCSR %x, expected 1f80", id, (int)_mm_getcsr(), 0);
    }

    _mm_setcsr(mx);
    set_cw(cw);
    x0 = _mm_loadu_ps((float *)&g_ref[id][0]);
    x1 = _mm_loadu_ps((float *)&g_ref[id][1]);
    x2 = _mm_loadu_ps((float *)&g_ref[id][2]);
    x3 = _mm_loadu_ps((float *)&g_ref[id][3]);
    spill[0] = g_pat[id][4];
    spill[1] = g_pat[id][5];
    while (!g_stop && !g_err) {
        bad = spin_check(g_pat[id], g_ref[id], gref, ITERS);
        if (bad > NREG) {
            werr("thread %d: general register value corrupted (round %d)", id, n, 0);
            break;
        }

        if (bad) {
            werr("thread %d: YMM value %d corrupted (round %d)", id, bad - 1, n);
            break;
        }

        checks += ITERS * (NREG + 6);
        n++;

        if (n % 4 == 1) {
            SwitchToThread();
        } else if (n % 4 == 3) {
            Sleep(0);
        }

        /* state that must survive the calls above (and any preemption) */
#define XCHK(k)                                                                   \
    e = _mm_castps_si128(_mm_xor_ps(x##k, _mm_loadu_ps((float *)&g_ref[id][k]))); \
    if (_mm_movemask_epi8(_mm_cmpeq_epi8(e, _mm_setzero_si128())) != 0xFFFF) {    \
        werr("thread %d: xmm (callee-saved) %d corrupted (round %d)", id, k, n);  \
        break;                                                                    \
    }
        XCHK(0)
        XCHK(1)
        XCHK(2)
        XCHK(3)
#undef XCHK
        for (j = 0; j < 2; j++) {
            float *a = (float *)&spill[j], *b = (float *)&g_ref[id][4 + j];
            int w;
            for (w = 0; w < 8; w++) {
                if (((u32 *)a)[w] != ((u32 *)b)[w]) {
                    werr("thread %d: spilled ymm on the stack corrupted (round %d)", id, n, 0);
                    break;
                }
            }
        }

        if ((_mm_getcsr() & ~0x3Fu) != mx) {
            werr("thread %d: MXCSR %x, expected %x", id, (int)(_mm_getcsr() & ~0x3Fu), mx);
            break;
        }

        if ((cw2 = get_cw()) != cw) {
            werr("thread %d: x87 control word %x, expected %x", id, cw2, cw);
            break;
        }
    }
    InterlockedExchangeAdd64(&g_checks, checks);
    return 0;
}

void entry(void)
{
    CpuFeat c;
    SYSTEM_INFO si;
    HANDLE h[MAXT];
    u64 ms = 1000, t0;
    int n, i, j, w;
    DWORD r;
    unsigned short cw0;
    char feat[80];

    if (get_args() >= 1 && !parse_num(g_argv[0], 1000, &ms)) {
        die("usage: avx [seconds]");
    }

    cpu_features(&c);
    sfmt(feat, sizeof(feat), "%s%s%s%s%s", c.sse2 ? " SSE2" : "", c.avx ? " AVX" : "",
         c.avx2 ? " AVX2" : "", c.fma ? " FMA" : "", c.avx512f ? " AVX512F" : "");
    say("cpu%s", feat);
    say("os %sXCR0=0x%X ->%s%s%s enabled", c.osxsave ? "OSXSAVE " : "no OSXSAVE ", c.xcr0,
        (c.xcr0 & 2) ? " SSE" : "", c.avx_ok ? " AVX" : "", c.avx512_ok ? " AVX512" : "");

    if (!c.avx_ok) {
        say("SKIP (AVX not available)");
        pass();
    }

    GetSystemInfo(&si);

    n = (int)si.dwNumberOfProcessors * 2;
    if (n > MAXT) {
        n = MAXT;
    }

    if (n < 2) {
        n = 2;
    }

    for (i = 0; i < n; i++) {
        for (j = 0; j < NREG; j++) {
            for (w = 0; w < 8; w++) {
                ((u32 *)&g_pat[i][j])[w] = ((u32 *)&g_ref[i][j])[w] =
                    mix((u32)(i * 1000 + j * 10 + w + 1));
            }
        }
    }
    for (i = 0; i < n; i++) {
        for (j = 0; j < 6; j++) {
            g_gref[i][j] =
                (u64)mix((u32)(i * 1000 + 900 + j)) << 32 | mix((u32)(i * 1000 + 950 + j));
        }
    }
    cw0 = get_cw();
    t0 = now_us();
    for (i = 0; i < n; i++) {
        h[i] = CreateThread(NULL, 0, worker, (void *)(INT_PTR)i, 0, NULL);
        if (!h[i]) {
            die("CreateThread error %u", GetLastError());
        }
    }
    while (now_us() - t0 < ms * 1000 && !g_err) {
        Sleep(10);
    }
    g_stop = 1;

    r = WaitForMultipleObjects((DWORD)n, h, TRUE, 30000);
    if (r >= (DWORD)n) {
        die("threads did not stop (wait returned %x)", r);
    }

    for (i = 0; i < n; i++) {
        CloseHandle(h[i]);
    }

    if (g_err) {
        die("%s", g_msg);
    }

    if ((_mm_getcsr() & ~0x3Fu) != 0x1F80u) {
        die("main thread MXCSR changed to %x", _mm_getcsr());
    }

    if (get_cw() != cw0) {
        die("main thread x87 control word changed from %x to %x", cw0, get_cw());
    }

    if (g_checks == 0) {
        die("no checks ran");
    }

    say("%d threads, %U checks, state preserved", n, (u64)g_checks);
    pass();
}

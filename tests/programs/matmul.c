/* matmul.c - CPU-inference-shaped benchmark: single-precision C = A*B for
   n x n matrices, (1) plain scalar C on one thread, (2) AVX2+FMA intrinsics
   (8-wide, row-blocked i-k-j with broadcast of A[i][k]) on one thread,
   (3) the same kernel split by rows over a pool of worker threads that is
   created once and reused (one auto-reset "go" event and one "done" event
   per worker).  Each variant is repeated until >= 0.25 s have elapsed.

   Usage:   matmul [n] [threads]     default n = 192, threads = processors (max 64)
   Output:  matmul: n=<n>, <t> threads, AVX2+FMA <yes|no>
            matmul: scalar 1 thread  <x.xx> GFLOP/s
            matmul: avx2 1 thread  <x.xx> GFLOP/s
            matmul: avx2 N threads <x.xx> GFLOP/s  (speedup <s.ss>x over 1 thread)
            matmul: results agree ok
            matmul: PASS          or   matmul: FAIL <reason>
   Checks: scalar and FMA results agree element-wise within a relative
   tolerance; the multi-threaded result is bit-identical to the single-
   threaded one.  Without AVX2/FMA only the scalar kernel runs (1 and N
   threads).  No /arch:AVX2: the AVX code is only reached after CPUID/XGETBV. */
#define TEST_NAME "matmul"
#include "ptest.h"

int _fltused = 1;

#define MAXT   64
#define MIN_US 250000

static int n, ld; /* size, row stride (n rounded up to 8) */
static float *A, *B, *C1, *C2, *C3;
static int use_avx;

/* ---- kernels: rows [r0, r1) of C = A*B ---- */
static void mm_scalar(float *C, int r0, int r1)
{
    int i, j, k;
    for (i = r0; i < r1; i++) {
        for (j = 0; j < n; j++) {
            float s = 0.0f;
            for (k = 0; k < n; k++) {
                s += A[i * ld + k] * B[k * ld + j];
            }
            C[i * ld + j] = s;
        }
    }
}

static void mm_avx(float *C, int r0, int r1)
{
    int i, j, k;
    for (i = r0; i < r1; i++) {
        const float *a = A + i * ld;
        float *c = C + i * ld;
        for (j = 0; j + 32 <= ld; j += 32) { /* 4 accumulators = 32 columns */
            __m256 s0 = _mm256_setzero_ps(), s1 = s0, s2 = s0, s3 = s0;
            const float *b = B + j;
            for (k = 0; k < n; k++, b += ld) {
                __m256 x = _mm256_broadcast_ss(a + k);
                s0 = _mm256_fmadd_ps(x, _mm256_loadu_ps(b), s0);
                s1 = _mm256_fmadd_ps(x, _mm256_loadu_ps(b + 8), s1);
                s2 = _mm256_fmadd_ps(x, _mm256_loadu_ps(b + 16), s2);
                s3 = _mm256_fmadd_ps(x, _mm256_loadu_ps(b + 24), s3);
            }
            _mm256_storeu_ps(c + j, s0);
            _mm256_storeu_ps(c + j + 8, s1);
            _mm256_storeu_ps(c + j + 16, s2);
            _mm256_storeu_ps(c + j + 24, s3);
        }
        for (; j < ld; j += 8) { /* remaining 8-column groups */
            __m256 s0 = _mm256_setzero_ps();
            const float *b = B + j;
            for (k = 0; k < n; k++, b += ld) {
                s0 = _mm256_fmadd_ps(_mm256_broadcast_ss(a + k), _mm256_loadu_ps(b), s0);
            }
            _mm256_storeu_ps(c + j, s0);
        }
    }
    _mm256_zeroupper();
}

static void mm(float *C, int r0, int r1)
{
    if (use_avx) {
        mm_avx(C, r0, r1);
    } else {
        mm_scalar(C, r0, r1);
    }
}

/* ---- worker pool ---- */
static int T;
static HANDLE th[MAXT], go[MAXT], done[MAXT];
static volatile LONG quit;

static DWORD WINAPI worker(void *p)
{
    int id = (int)(INT_PTR)p;
    for (;;) {
        DWORD r = WaitForSingleObject(go[id], 60000);

        if (quit) {
            return 0;
        }

        if (r == WAIT_TIMEOUT) {
            continue; /* idle while other variants run */
        }

        if (r != WAIT_OBJECT_0) {
            return 1;
        }

        mm(C3, n * id / T, n * (id + 1) / T);
        SetEvent(done[id]);
    }
}

static void mm_parallel(void)
{
    int i;
    DWORD r;
    for (i = 0; i < T; i++) {
        SetEvent(go[i]);
    }

    r = WaitForMultipleObjects((DWORD)T, done, TRUE, 60000);
    if (r >= (DWORD)T) {
        die("workers did not finish (wait returned %x)", r);
    }
}

/* Run one variant until MIN_US elapsed; returns GFLOP/s * 100. */
static u64 bench(int which, float *C)
{
    u64 t0 = now_us(), t, reps = 0;
    double flops = 2.0 * n * n * n;
    do {
        if (which == 2) {
            mm_parallel();
        } else {
            mm(C, 0, n);
        }

        reps++;
        t = now_us() - t0;
    } while (t < MIN_US);
    return (u64)(i64)(flops * (double)reps / ((double)t * 10.0));
}

static float *falloc(void)
{
    float *p = (float *)VirtualAlloc(NULL, (SIZE_T)n * ld * sizeof(float), MEM_COMMIT | MEM_RESERVE,
                                     PAGE_READWRITE);
    if (!p) {
        die("VirtualAlloc of a %d x %d matrix failed", n, ld);
    }

    return p; /* zeroed: padding columns stay 0 */
}

static float absf(float x) { return x < 0 ? -x : x; }

static void compare_tol(const float *X, const float *Y, const char *what)
{
    int i, j;
    for (i = 0; i < n; i++) {
        for (j = 0; j < n; j++) {
            float x = X[i * ld + j], y = Y[i * ld + j];
            if (!(absf(x - y) <= 1e-4f * (absf(x) + 1.0f))) {
                die("%s differ at [%d][%d]: %d vs %d (x 1e-6)", what, i, j, (int)(x * 1e6f),
                    (int)(y * 1e6f));
            }
        }
    }
}

static void compare_exact(const float *X, const float *Y, const char *what)
{
    int i, j;
    for (i = 0; i < n; i++) {
        for (j = 0; j < ld; j++) {
            if (((const u32 *)X)[i * ld + j] != ((const u32 *)Y)[i * ld + j]) {
                die("%s not bit-identical at [%d][%d]", what, i, j);
            }
        }
    }
}

void entry(void)
{
    SYSTEM_INFO si;
    CpuFeat c;
    int argc = get_args(), i, j;
    u64 v, g1, gs, gm;
    u32 h = 12345;

    GetSystemInfo(&si);
    cpu_features(&c);
    use_avx = c.avx2fma_ok;
    n = 192;
    T = (int)si.dwNumberOfProcessors;

    if (argc >= 1) {
        if (!parse_num(g_argv[0], 1, &v) || v < 1 || v > 4096) {
            die("usage: matmul [n 1..4096] [threads 1..64]");
        }

        n = (int)v;
    }

    if (argc >= 2) {
        if (!parse_num(g_argv[1], 1, &v) || v < 1 || v > MAXT) {
            die("usage: matmul [n 1..4096] [threads 1..64]");
        }

        T = (int)v;
    }

    if (T > MAXT) {
        T = MAXT;
    }

    if (T > n) {
        T = n;
    }

    ld = (n + 7) & ~7;
    say("n=%d, %d threads, AVX2+FMA %s", n, T, use_avx ? "yes" : "no");

    A = falloc();
    B = falloc();
    C1 = falloc();
    C2 = falloc();
    C3 = falloc();
    for (i = 0; i < n; i++) {
        for (j = 0; j < n; j++) {
            h = h * 1103515245u + 12345u;
            A[i * ld + j] = (float)((int)(h >> 16 & 1023) - 512) / 1000.0f;
            h = h * 1103515245u + 12345u;
            B[i * ld + j] = (float)((int)(h >> 16 & 1023) - 512) / 1000.0f;
        }
    }

    for (i = 0; i < T; i++) {
        go[i] = CreateEventA(NULL, FALSE, FALSE, NULL);

        done[i] = CreateEventA(NULL, FALSE, FALSE, NULL);
        if (!go[i] || !done[i]) {
            die("CreateEventA error %u", GetLastError());
        }

        th[i] = CreateThread(NULL, 0, worker, (void *)(INT_PTR)i, 0, NULL);
        if (!th[i]) {
            die("CreateThread error %u", GetLastError());
        }
    }

    use_avx = 0;
    gs = bench(0, C1);
    say("scalar 1 thread  %F GFLOP/s", gs);

    use_avx = c.avx2fma_ok;
    if (use_avx) {
        g1 = bench(1, C2);
        say("avx2 1 thread  %F GFLOP/s", g1);
        compare_tol(C1, C2, "scalar and AVX2 results");
    } else {
        say("SKIP avx2 (AVX2/FMA not available), scalar kernel for the threaded run");
        g1 = gs;
        for (i = 0; i < n * ld; i++) {
            C2[i] = C1[i];
        }
    }

    gm = bench(2, C3);
    say("%s %d threads %F GFLOP/s  (speedup %Fx over 1 thread)", use_avx ? "avx2" : "scalar", T, gm,
        g1 ? gm * 100 / g1 : 0);
    compare_exact(C2, C3, "multi-threaded and single-threaded results");

    quit = 1;
    for (i = 0; i < T; i++) {
        SetEvent(go[i]);
    }

    if (WaitForMultipleObjects((DWORD)T, th, TRUE, 60000) >= (DWORD)T) {
        die("workers did not exit");
    }

    for (i = 0; i < T; i++) {
        CloseHandle(th[i]);
        CloseHandle(go[i]);
        CloseHandle(done[i]);
    }
    say("results agree ok");
    pass();
}

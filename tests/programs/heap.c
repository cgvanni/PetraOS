/* heap.c - HeapAlloc/HeapReAlloc/HeapSize/HeapFree + VirtualAlloc/Protect/Free: sieve of primes <
 * 10000. */
#include "mini.h"

#define LIMIT 10000
#define FIRST 5000

static void fail(const char *what)
{
    outf("heap: FAIL %s (error %lu)\r\n", what, GetLastError());
    ExitProcess(1);
}

/* memset/memcpy/memmove of mini.h against byte loops (volatile, so the compiler
   cannot turn them into calls of the functions under test): every length in
   k_len at every alignment, and overlapping memmove ranges in both directions.
   The whole buffer is compared after each call, so a write outside the range
   is found too. Returns the number of cases, 0 after a mismatch. */
#define MBUF 640
static unsigned char g_got[MBUF], g_want[MBUF], g_src[MBUF];

static void pattern(unsigned char *p, unsigned seed)
{
    volatile unsigned char *v = p;
    unsigned i;
    for (i = 0; i < MBUF; i++) {
        v[i] = (unsigned char)(i * 13 + seed);
    }
}

static int same(void)
{
    unsigned i;
    for (i = 0; i < MBUF; i++) {
        if (g_got[i] != g_want[i]) {
            return 0;
        }
    }
    return 1;
}

static DWORD memtest(void)
{
    static const unsigned k_len[] = {0,  1,  2,  3,  7,   8,   9,   15,  16,  17,  31, 32,
                                     33, 63, 64, 65, 127, 128, 129, 255, 256, 257, 511};
    static const int k_delta[] = {-33, -17, -9, -8, -7, -1, 1, 7, 8, 9, 17, 33};
    volatile unsigned char *w = g_want;
    unsigned char tmp[MBUF];
    DWORD cases = 0;
    unsigned li, d, s, k, n;
    for (li = 0; li < sizeof k_len / sizeof k_len[0]; li++) {
        n = k_len[li];
        for (d = 0; d < 8; d++) {
            pattern(g_got, 1);
            pattern(g_want, 1);
            for (k = 0; k < n; k++) {
                w[d + k] = 0xA5;
            }

            if (memset(g_got + d, 0xA5, n) != g_got + d || !same()) {
                return 0;
            }

            cases++;
            for (s = 0; s < 8; s++) {
                pattern(g_src, 7);
                pattern(g_got, 1);
                pattern(g_want, 1);
                for (k = 0; k < n; k++) {
                    w[d + k] = g_src[s + k];
                }

                if (memcpy(g_got + d, g_src + s, n) != g_got + d || !same()) {
                    return 0;
                }

                cases++;
            }
        }
        for (s = 40; s < 42; s++) {
            for (k = 0; k < sizeof k_delta / sizeof k_delta[0]; k++) {
                unsigned dst = (unsigned)((int)s + k_delta[k]), i;
                volatile unsigned char *t = tmp;
                pattern(g_got, 3);
                pattern(g_want, 3);
                for (i = 0; i < n; i++) {
                    t[i] = g_want[s + i];
                }
                for (i = 0; i < n; i++) {
                    w[dst + i] = t[i];
                }

                if (memmove(g_got + dst, g_got + s, n) != g_got + dst || !same()) {
                    return 0;
                }

                cases++;
            }
        }
    }
    return cases;
}

static DWORD sieve(unsigned char *p)
{
    DWORD i, j, count = 0;
    for (i = 0; i < LIMIT; i++) {
        p[i] = 1;
    }
    p[0] = p[1] = 0;
    for (i = 2; i * i < LIMIT; i++) {
        if (p[i]) {
            for (j = i * i; j < LIMIT; j += i) {
                p[j] = 0;
            }
        }
    }
    for (i = 0; i < LIMIT; i++) {
        count += p[i];
    }
    return count;
}

void entry(void)
{
    HANDLE heap = GetProcessHeap();
    unsigned char *p, *q;
    DWORD *v, i, n, count, bytes, oldprot, t0, t1;
    DWORD sum = 0;
    char line[128];

    p = (unsigned char *)HeapAlloc(heap, 0, FIRST);
    if (!p) {
        fail("HeapAlloc");
    }

    for (i = 0; i < FIRST; i++) {
        p[i] = (unsigned char)(i * 7);
    }

    q = (unsigned char *)HeapReAlloc(heap, 0, p, LIMIT);
    if (!q) {
        fail("HeapReAlloc");
    }

    p = q;
    for (i = 0; i < FIRST; i++) {
        if (p[i] != (unsigned char)(i * 7)) {
            fail("HeapReAlloc lost data");
        }
    }

    if (HeapSize(heap, 0, p) != LIMIT) {
        fail("HeapSize");
    }

    out("heap: HeapAlloc 5000 -> HeapReAlloc 10000 ok, data kept, HeapSize ok\r\n");

    count = sieve(p);
    outf("primes below %d: %lu\r\n", LIMIT, count);

    bytes = count * sizeof(DWORD);

    v = (DWORD *)VirtualAlloc(NULL, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!v) {
        fail("VirtualAlloc");
    }

    if ((ULONG_PTR)v & 0xFFF) {
        fail("VirtualAlloc alignment");
    }

    for (i = 0; i < bytes / sizeof(DWORD); i++) {
        if (v[i]) {
            fail("VirtualAlloc memory not zeroed");
        }
    }
    for (i = 0, n = 0; i < LIMIT; i++) {
        if (p[i]) {
            v[n++] = i;
        }
    }

    if (!VirtualProtect(v, bytes, PAGE_READONLY, &oldprot)) {
        fail("VirtualProtect");
    }

    if (oldprot != PAGE_READWRITE) {
        fail("VirtualProtect old protection");
    }

    for (i = 0; i < n; i++) {
        sum += v[i];
    }
    outn(line, (DWORD)wsprintfA(line, "last 5: %lu %lu %lu %lu %lu\r\n", v[n - 5], v[n - 4],
                                v[n - 3], v[n - 2], v[n - 1]));
    outf("sum: %lu\r\n", sum);

    if (!VirtualFree(v, 0, MEM_RELEASE)) {
        fail("VirtualFree");
    }

    n = memtest();
    if (!n) {
        fail("memset/memcpy/memmove differ from the byte loop");
    }

    outf("heap: memset/memcpy/memmove of apps\\shared\\mini.h: %lu cases equal the byte loop\r\n",
         n);

    t0 = GetTickCount();
    for (i = 0; i < 1000; i++) {
        sieve(p);
    }
    t1 = GetTickCount();

    if (!HeapFree(heap, 0, p)) {
        fail("HeapFree");
    }

    out("heap: ok\r\n");
    outf("time: 1000 sieves in %lu ms\r\n", t1 - t0);
    ExitProcess(0);
}

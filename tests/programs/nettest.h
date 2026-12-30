/* nettest.h - helpers of nettest.c: output lines, FAIL reporting, Winsock
   error names, the test pattern, CRC-32, threads, and socket wrappers that
   FAIL on error. Included only by nettest.c. */
#pragma once
#define _CRT_SECURE_NO_WARNINGS
#define _WINSOCK_DEPRECATED_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

typedef unsigned __int64 u64;
typedef unsigned char u8;

/* ------------------------------------------------------------------ output */

static CRITICAL_SECTION g_out;
static const char *volatile g_step = "start";

static void line(const char *prefix, const char *fmt, va_list ap)
{
    char b[1024];

    int n = snprintf(b, sizeof b, "nettest: %s", prefix);
    if (n < 0) {
        n = 0;
    }

    vsnprintf(b + n, sizeof b - (size_t)n - 2, fmt, ap);
    strcat(b, "\n");
    EnterCriticalSection(&g_out);
    fputs(b, stdout);
    fflush(stdout);
    LeaveCriticalSection(&g_out);
}

static void ok(const char *fmt, ...)
{
    va_list ap;
    char f[300];
    snprintf(f, sizeof f, "%s ok", fmt);
    va_start(ap, fmt);
    line("", f, ap);
    va_end(ap);
}

static void info(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    line("info ", fmt, ap);
    va_end(ap);
}

/* "nettest: FAIL <what>: expected <expected>, got <got...>", exit code 1.
   The output lock is kept, so a second failing thread prints nothing. */
static void fail(const char *what, const char *expected, const char *gotfmt, ...)
{
    char got[600], b[1024];
    va_list ap;
    va_start(ap, gotfmt);
    vsnprintf(got, sizeof got, gotfmt, ap);
    va_end(ap);
    snprintf(b, sizeof b, "nettest: FAIL %s: expected %s, got %s\n", what, expected, got);
    EnterCriticalSection(&g_out);
    fputs(b, stdout);
    fflush(stdout);
    ExitProcess(1);
}

static void step(const char *name) { g_step = name; }

/* Error code as "WSAECONNREFUSED (10061)". Eight rotating buffers. */
static const char *E(int code)
{
    static const struct {
        int c;
        const char *n;
    } t[] = {
        {0, "no error"},
        {10004, "WSAEINTR"},
        {10009, "WSAEBADF"},
        {10013, "WSAEACCES"},
        {10014, "WSAEFAULT"},
        {10022, "WSAEINVAL"},
        {10024, "WSAEMFILE"},
        {10035, "WSAEWOULDBLOCK"},
        {10036, "WSAEINPROGRESS"},
        {10037, "WSAEALREADY"},
        {10038, "WSAENOTSOCK"},
        {10039, "WSAEDESTADDRREQ"},
        {10040, "WSAEMSGSIZE"},
        {10041, "WSAEPROTOTYPE"},
        {10042, "WSAENOPROTOOPT"},
        {10043, "WSAEPROTONOSUPPORT"},
        {10044, "WSAESOCKTNOSUPPORT"},
        {10045, "WSAEOPNOTSUPP"},
        {10046, "WSAEPFNOSUPPORT"},
        {10047, "WSAEAFNOSUPPORT"},
        {10048, "WSAEADDRINUSE"},
        {10049, "WSAEADDRNOTAVAIL"},
        {10050, "WSAENETDOWN"},
        {10051, "WSAENETUNREACH"},
        {10052, "WSAENETRESET"},
        {10053, "WSAECONNABORTED"},
        {10054, "WSAECONNRESET"},
        {10055, "WSAENOBUFS"},
        {10056, "WSAEISCONN"},
        {10057, "WSAENOTCONN"},
        {10058, "WSAESHUTDOWN"},
        {10060, "WSAETIMEDOUT"},
        {10061, "WSAECONNREFUSED"},
        {10064, "WSAEHOSTDOWN"},
        {10065, "WSAEHOSTUNREACH"},
        {10091, "WSASYSNOTREADY"},
        {10093, "WSANOTINITIALISED"},
        {10109, "WSATYPE_NOT_FOUND"},
        {11001, "WSAHOST_NOT_FOUND"},
        {11002, "WSATRY_AGAIN"},
        {11003, "WSANO_RECOVERY"},
        {11004, "WSANO_DATA"},
    };
    static char buf[8][48];
    static volatile LONG k;
    char *b = buf[InterlockedIncrement(&k) & 7];
    const char *n = "error";
    int i;
    for (i = 0; i < (int)(sizeof t / sizeof t[0]); i++) {
        if (t[i].c == code) {
            n = t[i].n;
        }
    }
    snprintf(b, 48, "%s (%d)", n, code);
    return b;
}

/* The call succeeded (cond != 0), else FAIL with the current Winsock error. */
static void need(int cond, const char *what)
{
    if (!cond) {
        fail(what, "success", "%s", E(WSAGetLastError()));
    }
}

/* The call failed (failed != 0) with error `want`. */
static void need_err(int failed, int want, const char *what)
{
    int e = WSAGetLastError();

    if (!failed) {
        fail(what, E(want), "success");
    }

    if (e != want) {
        fail(what, E(want), "%s", E(e));
    }
}

static double now_s(void)
{
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c);
    QueryPerformanceFrequency(&f);
    return (double)c.QuadPart / (double)f.QuadPart;
}

static double mbps(u64 bytes, double secs)
{
    return secs > 0 ? (double)bytes / 1048576.0 / secs : 0.0;
}

/* ------------------------------------------------------------------ pattern */

#define PAT_P 1048573u
static u8 *g_pat; /* 2 * PAT_P bytes: T followed by T */

static void pat_init(void)
{
    u64 x = 0, i;

    u8 *t = (u8 *)malloc(2 * (size_t)PAT_P + 8);
    if (!t) {
        fail("pattern table", "2 MB of memory", "malloc failure");
    }

    for (i = 0; i < PAT_P; i += 8) {
        u64 z;
        int k;
        x += 0x9E3779B97F4A7C15ull;
        z = x;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        z ^= z >> 31;
        for (k = 0; k < 8; k++) {
            t[i + k] = (u8)(z >> (8 * k));
        }
    }
    memcpy(t + PAT_P, t, PAT_P);
    g_pat = t;
}

static size_t pat_off(u64 seed, u64 pos)
{
    return (size_t)((pos % PAT_P + (seed % PAT_P) * 65537u % PAT_P) % PAT_P);
}

static void pat_fill(u8 *b, u64 seed, u64 pos, size_t n)
{
    while (n) {
        size_t o = pat_off(seed, pos), k = n < PAT_P ? n : PAT_P;
        memcpy(b, g_pat + o, k);
        b += k;
        pos += k;
        n -= k;
    }
}

/* Index of the first byte that differs from the pattern, or (size_t)-1. */
static size_t pat_check(const u8 *b, u64 seed, u64 pos, size_t n)
{
    size_t done = 0;
    while (done < n) {
        size_t o = pat_off(seed, pos + done), k = n - done < PAT_P ? n - done : PAT_P, i;
        if (memcmp(b + done, g_pat + o, k) != 0) {
            for (i = 0; i < k; i++) {
                if (b[done + i] != g_pat[o + i]) {
                    return done + i;
                }
            }
        }

        done += k;
    }
    return (size_t)-1;
}

static unsigned crc32(const u8 *p, size_t n)
{
    static unsigned t[256];
    unsigned c, i, k;

    if (!t[1]) {
        for (i = 0; i < 256; i++) {
            for (c = i, k = 0; k < 8; k++) {
                c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            }
            t[i] = c;
        }
    }

    for (c = 0xFFFFFFFFu; n; n--) {
        c = t[(c ^ *p++) & 0xFF] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFu;
}

typedef struct {
    unsigned h[8];
    u64 n;
    u8 b[64];
    size_t bl;
} Sha256;

static unsigned sha_rotr(unsigned x, unsigned n) { return (x >> n) | (x << (32 - n)); }

static void sha256_block(Sha256 *s, const u8 *p)
{
    static const unsigned k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u,
        0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu,
        0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu,
        0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
        0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
        0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
        0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u,
        0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u,
        0xc67178f2u};
    unsigned w[64], a, b, c, d, e, f, g, h;
    int i;
    for (i = 0; i < 16; i++) {
        w[i] = ((unsigned)p[4 * i] << 24) | ((unsigned)p[4 * i + 1] << 16) |
               ((unsigned)p[4 * i + 2] << 8) | p[4 * i + 3];
    }
    for (i = 16; i < 64; i++) {
        unsigned s0 = sha_rotr(w[i - 15], 7) ^ sha_rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        unsigned s1 = sha_rotr(w[i - 2], 17) ^ sha_rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = s->h[0];
    b = s->h[1];
    c = s->h[2];
    d = s->h[3];
    e = s->h[4];
    f = s->h[5];
    g = s->h[6];
    h = s->h[7];
    for (i = 0; i < 64; i++) {
        unsigned t1 = h + (sha_rotr(e, 6) ^ sha_rotr(e, 11) ^ sha_rotr(e, 25)) +
                      ((e & f) ^ (~e & g)) + k[i] + w[i];
        unsigned t2 =
            (sha_rotr(a, 2) ^ sha_rotr(a, 13) ^ sha_rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    s->h[0] += a;
    s->h[1] += b;
    s->h[2] += c;
    s->h[3] += d;
    s->h[4] += e;
    s->h[5] += f;
    s->h[6] += g;
    s->h[7] += h;
}

static void sha256_init(Sha256 *s)
{
    static const unsigned iv[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                                   0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    memcpy(s->h, iv, sizeof iv);
    s->n = 0;
    s->bl = 0;
}

static void sha256_update(Sha256 *s, const u8 *p, size_t n)
{
    s->n += n;

    if (s->bl) {
        size_t take = 64 - s->bl;
        if (take > n) {
            take = n;
        }

        memcpy(s->b + s->bl, p, take);
        s->bl += take;
        p += take;
        n -= take;

        if (s->bl == 64) {
            sha256_block(s, s->b);
            s->bl = 0;
        }
    }

    while (n >= 64) {
        sha256_block(s, p);
        p += 64;
        n -= 64;
    }

    if (n) {
        memcpy(s->b, p, n);
        s->bl = n;
    }
}

static void sha256_hex(Sha256 *s, char out[65])
{
    u64 bits = s->n * 8;
    u8 pad = 0x80;
    u8 z = 0, lenb[8];
    int i;
    sha256_update(s, &pad, 1);
    while (s->bl != 56) {
        sha256_update(s, &z, 1);
    }
    for (i = 0; i < 8; i++) {
        lenb[i] = (u8)(bits >> (56 - 8 * i));
    }
    sha256_update(s, lenb, 8);
    for (i = 0; i < 8; i++) {
        snprintf(out + 8 * i, 9, "%08x", s->h[i]);
    }
    out[64] = 0;
}

/* ------------------------------------------------------------------ helpers */

static HANDLE spawn(LPTHREAD_START_ROUTINE f, void *arg)
{
    HANDLE h = CreateThread(NULL, 0, f, arg, 0, NULL);
    if (!h) {
        fail("CreateThread", "a thread", "error %lu", GetLastError());
    }

    return h;
}

static void join(HANDLE h, DWORD ms, const char *what)
{
    if (WaitForSingleObject(h, ms) != WAIT_OBJECT_0) {
        fail(what, "thread finished", "still running after %lu ms", ms);
    }

    CloseHandle(h);
}

static int fdisset(SOCKET s, const fd_set *f)
{
    u_int i;
    for (i = 0; i < f->fd_count; i++) {
        if (f->fd_array[i] == s) {
            return 1;
        }
    }
    return 0;
}

static struct sockaddr_in sin4(unsigned long ip_host, unsigned short port)
{
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(ip_host);
    a.sin_port = htons(port);
    return a;
}

/* "a.b.c.d:port", eight rotating buffers. */
static const char *astr(const struct sockaddr_in *a)
{
    static char buf[8][40];
    static volatile LONG k;
    char *b = buf[InterlockedIncrement(&k) & 7], ip[INET_ADDRSTRLEN];

    if (!inet_ntop(AF_INET, (void *)&a->sin_addr, ip, sizeof ip)) {
        strcpy(ip, "?");
    }

    snprintf(b, 40, "%s:%u", ip, ntohs(a->sin_port));
    return b;
}

static SOCKET tcp_sock(void)
{
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    need(s != INVALID_SOCKET, "socket(AF_INET, SOCK_STREAM)");
    return s;
}

static SOCKET udp_sock(void)
{
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    need(s != INVALID_SOCKET, "socket(AF_INET, SOCK_DGRAM)");
    return s;
}

static struct sockaddr_in local_addr(SOCKET s)
{
    struct sockaddr_in a;
    int len = sizeof a;
    need(getsockname(s, (struct sockaddr *)&a, &len) == 0, "getsockname");
    return a;
}

static void set_nb(SOCKET s, int on)
{
    u_long v = (u_long)on;
    need(ioctlsocket(s, FIONBIO, &v) == 0, "ioctlsocket(FIONBIO)");
}

static void set_rcvtimeo(SOCKET s, DWORD ms)
{
    need(setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&ms, sizeof ms) == 0,
         "setsockopt(SO_RCVTIMEO)");
}

static int geti(SOCKET s, int level, int opt, const char *what, int *len_out)
{
    int v = 0, len = sizeof v;
    need(getsockopt(s, level, opt, (char *)&v, &len) == 0, what);

    if (len_out) {
        *len_out = len;
    }

    return v;
}

static void seti(SOCKET s, int level, int opt, int v, const char *what)
{
    need(setsockopt(s, level, opt, (const char *)&v, sizeof v) == 0, what);
}

static SOCKET tcp_listen(unsigned long ip, unsigned short port, int backlog)
{
    SOCKET l = tcp_sock();
    struct sockaddr_in a = sin4(ip, port);
    need(bind(l, (struct sockaddr *)&a, sizeof a) == 0, "bind");
    need(listen(l, backlog) == 0, "listen");
    return l;
}

static void tcp_connect(SOCKET s, const struct sockaddr_in *a, const char *what)
{
    need(connect(s, (const struct sockaddr *)a, sizeof *a) == 0, what);
}

/* A connected TCP pair over 127.0.0.1. */
static void tcp_pair(SOCKET *c, SOCKET *s)
{
    SOCKET l = tcp_listen(INADDR_LOOPBACK, 0, 4);
    struct sockaddr_in a = local_addr(l);
    *c = tcp_sock();
    tcp_connect(*c, &a, "connect to 127.0.0.1");
    *s = accept(l, NULL, NULL);
    need(*s != INVALID_SOCKET, "accept");
    closesocket(l);
}

/* send() until all n bytes are sent. Returns 0 or the Winsock error. */
static int send_all(SOCKET s, const void *p, size_t n)
{
    const char *b = (const char *)p;
    while (n) {
        int k = send(s, b, n > 1048576 ? 1048576 : (int)n, 0);
        if (k == SOCKET_ERROR) {
            return WSAGetLastError();
        }

        if (k <= 0) {
            return -1;
        }

        b += k;
        n -= (size_t)k;
    }
    return 0;
}

static void send_str(SOCKET s, const char *str, const char *what)
{
    int e = send_all(s, str, strlen(str));
    if (e) {
        fail(what, "send success", "%s", E(e));
    }
}

/* Receive exactly n bytes; FAIL with `what` otherwise. */
static void recv_exact(SOCKET s, void *p, size_t n, const char *what)
{
    char *b = (char *)p;
    size_t got = 0;
    while (got < n) {
        int k = recv(s, b + got, n - got > 1048576 ? 1048576 : (int)(n - got), 0);
        if (k == SOCKET_ERROR) {
            fail(what, "data", "%s after %zu of %zu bytes", E(WSAGetLastError()), got, n);
        }

        if (k == 0) {
            fail(what, "all bytes", "%zu of %zu bytes, then end of stream", got, n);
        }

        got += (size_t)k;
    }
}

/* The next recv() returns 0 (end of stream). */
static void expect_eof(SOCKET s, const char *what)
{
    char c;

    int k = recv(s, &c, 1, 0);
    if (k == SOCKET_ERROR) {
        fail(what, "end of stream (recv returns 0)", "%s", E(WSAGetLastError()));
    }

    if (k != 0) {
        fail(what, "end of stream (recv returns 0)", "%d more bytes", k);
    }
}

/* One line terminated by '\n', at most cap-1 bytes, without the '\n'. */
static void recv_line(SOCKET s, char *b, int cap, const char *what)
{
    int n = 0;
    for (;;) {
        char c;

        int k = recv(s, &c, 1, 0);
        if (k == SOCKET_ERROR) {
            fail(what, "a reply line", "%s", E(WSAGetLastError()));
        }

        if (k == 0) {
            fail(what, "a reply line", "end of stream after %d bytes", n);
        }

        if (c == '\n') {
            break;
        }

        if (n >= cap - 1) {
            fail(what, "a reply line", "a line longer than %d bytes", cap - 1);
        }

        b[n++] = c;
    }
    b[n] = 0;
}

/* Sender or receiver of `n` pattern bytes on one socket, run as a thread. */
typedef struct {
    SOCKET s;
    u64 seed, n;
    int is_recv, shut; /* shut: shutdown(SD_SEND) after sending */
    const char *what;
    double secs;
} Xfer;

static DWORD WINAPI xfer_thread(void *p)
{
    Xfer *x = (Xfer *)p;
    size_t cap = 262144;
    u8 *b = (u8 *)malloc(cap);
    u64 done = 0;
    double t0 = now_s();

    if (!b) {
        fail(x->what, "memory", "malloc failure");
    }

    if (!x->is_recv) {
        while (done < x->n) {
            size_t k = x->n - done < cap ? (size_t)(x->n - done) : cap;
            int e;
            pat_fill(b, x->seed, done, k);

            e = send_all(x->s, b, k);
            if (e) {
                fail(x->what, "send success", "%s after %llu bytes", E(e), done);
            }

            done += k;
        }

        if (x->shut) {
            need(shutdown(x->s, SD_SEND) == 0, "shutdown(SD_SEND) after bulk send");
        }
    } else {
        for (;;) {
            int k = recv(x->s, (char *)b, (int)cap, 0);
            size_t bad;

            if (k == SOCKET_ERROR) {
                fail(x->what, "data", "%s after %llu bytes", E(WSAGetLastError()), done);
            }

            if (k == 0) {
                break;
            }

            if (done + (u64)k > x->n) {
                fail(x->what, "at most the announced bytes", "more than %llu bytes", x->n);
            }

            bad = pat_check(b, x->seed, done, (size_t)k);
            if (bad != (size_t)-1) {
                fail(x->what, "pattern bytes", "a wrong byte at offset %llu", done + bad);
            }

            done += (u64)k;

            if (done == x->n && !x->shut) {
                break;
            }
        }

        if (done != x->n) {
            fail(x->what, "all bytes", "%llu of %llu bytes, then end of stream", done, x->n);
        }
    }

    x->secs = now_s() - t0;
    free(b);
    return 0;
}

/* Parse "123", "64K", "4M", "2G". */
static int parse_size(const char *s, u64 *out)
{
    u64 v = 0;

    const char *p = s;
    if (*p < '0' || *p > '9') {
        return 0;
    }

    for (; *p >= '0' && *p <= '9'; p++) {
        if (v > (~0ull - 9) / 10) {
            return 0;
        }

        v = v * 10 + (u64)(*p - '0');
    }

    if (*p == 'K' || *p == 'k') {
        v <<= 10;
        p++;
    } else if (*p == 'M' || *p == 'm') {
        v <<= 20;
        p++;
    } else if (*p == 'G' || *p == 'g') {
        v <<= 30;
        p++;
    }

    if (*p) {
        return 0;
    }

    *out = v;
    return 1;
}

static DWORD g_timeout_s = 300;

static DWORD WINAPI watchdog(void *p)
{
    (void)p;
    Sleep((g_timeout_s + 5) * 1000);
    fail("watchdog", "the run to finish within the -timeout limit", "still in step \"%s\"", g_step);
    return 0;
}

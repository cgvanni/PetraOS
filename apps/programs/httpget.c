/* httpget.c - HTTP/1.1 downloader for http:// and https:// URLs. Runs on Windows and on PetraOS.

   httpget <http[s]://host[:port]/path> [output file] [-q] [-t seconds]
           [--ca <path>] [--insecure] [--tls13-only] [--selftest-tls]

   Sends "GET" with "Host" and "Connection: close". Accepts bodies with
   Content-Length, with "Transfer-Encoding: chunked", and bodies ended by the
   server closing the connection. Follows redirects 301, 302, 303, 307 and 308
   to http:// and https:// URLs, at most 5. Sizes are 64-bit; the output file
   is written with WriteFile in blocks of 1 MB.

   -q              no progress lines (progress lines appear only when stdout is a
                   character device, at most one per second)
   -t seconds      time-out for connecting and for receiving (default 30)
   --ca path       PEM CA certificate bundle for HTTPS verification
   --insecure      proceed even if HTTPS certificate verification fails
   --tls13-only    require TLS 1.3 (disable TLS 1.2 fallback)
   --selftest-tls  run internal TLS cryptographic self-tests and exit

   Without an output file the body is printed to stdout if it is text and at
   most 65536 bytes; otherwise it is discarded. In both cases the last line is
       httpget: <bytes> bytes in <s> s, <MB/s> MB/s, sha256 <64 hex digits>
   and the exit code is 0. Every error prints one line "httpget: error: ..."
   and exits with code 1; a partly written output file is deleted.

   Everything the server sends is checked against fixed limits: status line
   and header lines at most 8192 bytes, header section at most 65536 bytes,
   chunk-size lines at most 4096 bytes, lengths at most 2^63 - 1. */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winhttp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "tls.h"

typedef unsigned __int64 u64;
typedef unsigned char u8;

#define MAX_LINE       8192
#define MAX_HEADERS    65536
#define MAX_CHUNK_LINE 4096
#define MAX_REDIRECTS  5
#define MAX_URL        2048
#define WBUF           (1u << 20)
#define RBUF           (1u << 20)
#define SHOW_MAX       65536

/* ------------------------------------------------------------------ SHA-256 (FIPS 180-4) */

typedef struct {
    unsigned h[8];
    u64 len;
    u8 buf[64];
    unsigned n;
} Sha;

static const unsigned K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha_block(Sha *s, const u8 *p)
{
    unsigned w[64], a, b, c, d, e, f, g, h, i;
    for (i = 0; i < 16; i++) {
        w[i] = (unsigned)p[4 * i] << 24 | (unsigned)p[4 * i + 1] << 16 |
               (unsigned)p[4 * i + 2] << 8 | p[4 * i + 3];
    }
    for (i = 16; i < 64; i++) {
        unsigned s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        unsigned s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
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
        unsigned t1 =
            h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
        unsigned t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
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

static void sha_init(Sha *s)
{
    static const unsigned iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(s->h, iv, sizeof iv);
    s->len = 0;
    s->n = 0;
}

static void sha_update(Sha *s, const u8 *p, size_t n)
{
    s->len += n;

    if (s->n) {
        while (n && s->n < 64) {
            s->buf[s->n++] = *p++;
            n--;
        }

        if (s->n < 64) {
            return;
        }

        sha_block(s, s->buf);
        s->n = 0;
    }

    for (; n >= 64; p += 64, n -= 64) {
        sha_block(s, p);
    }
    memcpy(s->buf, p, n);
    s->n = (unsigned)n;
}

static void sha_hex(Sha *s, char out[65])
{
    u64 bits = s->len * 8;
    u8 pad = 0x80, z = 0, l[8];
    int i;
    sha_update(s, &pad, 1);
    while (s->n != 56) {
        sha_update(s, &z, 1);
    }
    for (i = 0; i < 8; i++) {
        l[i] = (u8)(bits >> (56 - 8 * i));
    }
    sha_update(s, l, 8);
    for (i = 0; i < 32; i++) {
        sprintf(out + 2 * i, "%02x", (s->h[i / 4] >> (24 - 8 * (i % 4))) & 0xFF);
    }
    out[64] = 0;
}

/* ------------------------------------------------------------------ errors and output */

static HANDLE g_file = INVALID_HANDLE_VALUE;
static const char *g_path;
static SOCKET g_sock = INVALID_SOCKET;
static TlsConn *g_tls = NULL;
static const char *g_ca_path = NULL;
static unsigned g_tls_flags = 0;
static int g_timeout = 30, g_progress;

static void close_conn(void)
{
    if (g_tls) {
        tls_close(g_tls);
        g_tls = NULL;
    }

    if (g_sock != INVALID_SOCKET) {
        closesocket(g_sock);
        g_sock = INVALID_SOCKET;
    }
}

static void die(const char *fmt, ...)
{
    char b[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    close_conn();

    if (g_file != INVALID_HANDLE_VALUE) {
        CloseHandle(g_file);
        g_file = INVALID_HANDLE_VALUE;
        DeleteFileA(g_path);
    }

    fflush(stdout);
    printf("httpget: error: %s\n", b);
    fflush(stdout);
    exit(1);
}

static double now_s(void)
{
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c);
    QueryPerformanceFrequency(&f);
    return (double)c.QuadPart / (double)f.QuadPart;
}

/* Copy at most cap-1 printable ASCII characters of s (n bytes) for messages. */
static const char *printable(const char *s, size_t n, char *out, size_t cap)
{
    size_t i, k = 0;
    for (i = 0; i < n && k + 1 < cap; i++) {
        out[k++] = s[i] >= 0x20 && s[i] < 0x7F ? s[i] : '?';
    }
    out[k] = 0;
    return out;
}

/* ------------------------------------------------------------------ URL */

typedef struct {
    char host[256];
    unsigned short port;
    int is_https;
    char path[MAX_URL + 2];
} Url;

static int prefix_ci(const char *s, const char *p)
{
    for (; *p; s++, p++) {
        if ((*s | 0x20) != (*p | 0x20) || !*s) {
            return 0;
        }
    }
    return 1;
}

/* Parse an absolute http:// or https:// URL. On error returns a message (static text). */
static const char *parse_url(const char *u, Url *o)
{
    const char *p, *a;
    size_t hl, pl;
    unsigned long port = INTERNET_DEFAULT_HTTP_PORT;

    if (strlen(u) > MAX_URL) {
        return "URL longer than 2048 bytes";
    }

    if (prefix_ci(u, "https://")) {
        o->is_https = 1;
        port = INTERNET_DEFAULT_HTTPS_PORT;
        a = u + 8;
    } else if (prefix_ci(u, "http://")) {
        o->is_https = 0;
        port = INTERNET_DEFAULT_HTTP_PORT;
        a = u + 7;
    } else {
        return "only http:// and https:// URLs are supported";
    }

    for (p = a; *p && *p != '/' && *p != '?' && *p != '#'; p++) {
        if (*p == '@') {
            return "user names in URLs are not supported";
        }

        if (*p == '[') {
            return "IPv6 addresses are not supported";
        }
    }
    /* authority is [a, p) */
    for (hl = 0; a + hl < p && a[hl] != ':'; hl++) {
        char c = a[hl];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '-' || c == '.' || c == '_')) {
            return "invalid character in the host name";
        }
    }

    if (hl == 0) {
        return "no host name";
    }

    if (hl > 253) {
        return "host name longer than 253 characters";
    }

    memcpy(o->host, a, hl);
    o->host[hl] = 0;

    if (a + hl < p) { /* ":port" */
        const char *q = a + hl + 1;
        if (q == p) {
            return "empty port number";
        }

        for (port = 0; q < p; q++) {
            if (*q < '0' || *q > '9') {
                return "invalid port number";
            }

            port = port * 10 + (unsigned long)(*q - '0');
            if (port > 65535) {
                return "port number above 65535";
            }
        }

        if (port == 0) {
            return "port number 0";
        }
    }

    o->port = (unsigned short)port;

    if (*p == '/') {
        for (pl = 0; p[pl] && p[pl] != '#'; pl++) {
        }
        memcpy(o->path, p, pl);
        o->path[pl] = 0;
    } else if (*p == '?') {
        for (pl = 0; p[pl] && p[pl] != '#'; pl++) {
        }
        o->path[0] = '/';
        memcpy(o->path + 1, p, pl);
        o->path[pl + 1] = 0;
    } else {
        strcpy(o->path, "/");
    }

    for (p = o->path; *p; p++) {
        if ((u8)*p <= 0x20 || (u8)*p >= 0x7F) {
            return "invalid character in the path (use %XX escapes)";
        }
    }
    return NULL;
}

/* New URL from a Location header value relative to the current URL. */
static const char *resolve_location(const Url *cur, const char *loc, Url *o)
{
    char abs[MAX_URL + 600];
    const char *p, *scheme = cur->is_https ? "https" : "http";

    if (!*loc) {
        return "empty Location header";
    }

    for (p = loc; *p && *p != '/' && *p != '?' && *p != '#'; p++) {
        if (*p == ':') {
            if (prefix_ci(loc, "http:") || prefix_ci(loc, "https:")) {
                return parse_url(loc, o);
            }

            return "redirect to a URL scheme other than http:// or https://";
        }
    }

    if (loc[0] == '/' && loc[1] == '/') {
        snprintf(abs, sizeof abs, "%s:%s", scheme, loc);
    } else if (loc[0] == '/') {
        snprintf(abs, sizeof abs, "%s://%s:%u%s", scheme, cur->host, cur->port, loc);
    } else {
        size_t dir = 0, i;
        for (i = 0; cur->path[i] && cur->path[i] != '?'; i++) {
            if (cur->path[i] == '/') {
                dir = i + 1;
            }
        }
        snprintf(abs, sizeof abs, "%s://%s:%u%.*s%s", scheme, cur->host, cur->port, (int)dir,
                 cur->path, loc);
    }

    return parse_url(abs, o);
}

/* ------------------------------------------------------------------ connection */

static const char *wsa_name(int e)
{
    switch (e) {
    case WSAECONNREFUSED: return "WSAECONNREFUSED";
    case WSAECONNRESET: return "WSAECONNRESET";
    case WSAECONNABORTED: return "WSAECONNABORTED";
    case WSAETIMEDOUT: return "WSAETIMEDOUT";
    case WSAENETUNREACH: return "WSAENETUNREACH";
    case WSAEHOSTUNREACH: return "WSAEHOSTUNREACH";
    case WSAHOST_NOT_FOUND: return "WSAHOST_NOT_FOUND";
    case WSATRY_AGAIN: return "WSATRY_AGAIN";
    case WSANO_RECOVERY: return "WSANO_RECOVERY";
    case WSANO_DATA: return "WSANO_DATA";
    default: return "error";
    }
}

static void do_connect(const Url *u)
{
    struct addrinfo h, *res = NULL, *ai;
    char port[8], ip[INET_ADDRSTRLEN] = "?";
    int r, last = 0, timed_out = 0;
    memset(&h, 0, sizeof h);
    h.ai_family = AF_INET;
    h.ai_socktype = SOCK_STREAM;
    h.ai_protocol = IPPROTO_TCP;
    snprintf(port, sizeof port, "%u", u->port);

    r = getaddrinfo(u->host, port, &h, &res);
    if (r == WSAHOST_NOT_FOUND || r == WSANO_DATA) {
        die("name %s not found (%s %d)", u->host, wsa_name(r), r);
    }

    if (r) {
        die("cannot resolve %s (%s %d)", u->host, wsa_name(r), r);
    }

    for (ai = res; ai; ai = ai->ai_next) {
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        u_long nb = 1;
        struct sockaddr_in *a = (struct sockaddr_in *)ai->ai_addr;

        if (s == INVALID_SOCKET) {
            die("socket() failed (%s %d)", wsa_name(WSAGetLastError()), WSAGetLastError());
        }

        inet_ntop(AF_INET, &a->sin_addr, ip, sizeof ip);
        ioctlsocket(s, FIONBIO, &nb);

        if (connect(s, ai->ai_addr, (int)ai->ai_addrlen) == SOCKET_ERROR) {
            int e = WSAGetLastError();
            if (e == WSAEWOULDBLOCK) {
                fd_set w, x;
                struct timeval tv;
                int len = sizeof e;
                FD_ZERO(&w);
                FD_ZERO(&x);
                FD_SET(s, &w);
                FD_SET(s, &x);
                tv.tv_sec = g_timeout;
                tv.tv_usec = 0;

                r = select(0, NULL, &w, &x, &tv);
                if (r == 0) {
                    e = WSAETIMEDOUT;
                    timed_out = 1;
                } else if (r < 0) {
                    e = WSAGetLastError();
                } else if (getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&e, &len) != 0) {
                    e = WSAGetLastError();
                }
            }

            if (e) {
                last = e;
                closesocket(s);
                continue;
            }
        }

        nb = 0;
        ioctlsocket(s, FIONBIO, &nb);
        {
            DWORD ms = (DWORD)g_timeout * 1000;
            setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&ms, sizeof ms);
            setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&ms, sizeof ms);
        }
        g_sock = s;
        freeaddrinfo(res);

        if (u->is_https) {
            TlsConfig cfg;
            TlsInfo info;
            char terr[256];
            memset(&cfg, 0, sizeof cfg);
            cfg.flags = g_tls_flags;
            cfg.timeout_ms = g_timeout * 1000;
            cfg.ca_path = g_ca_path;
            cfg.alpn = "http/1.1";

            g_tls = tls_connect(g_sock, u->host, &cfg, &info, terr, sizeof terr);
            if (!g_tls) {
                die("TLS handshake failed: %s", terr);
            }
        }

        return;
    }
    freeaddrinfo(res);

    if (last == WSAECONNREFUSED) {
        die("connection to %s:%u refused", ip, u->port);
    }

    if (timed_out) {
        die("time-out: no connection to %s:%u within %d s", ip, u->port, g_timeout);
    }

    die("connection to %s:%u failed (%s %d)", ip, u->port, wsa_name(last), last);
}

/* Buffered receive. */
static u8 *g_rb;
static size_t g_rpos, g_rlen;
static int g_eof;

static int rd_fill(void)
{
    int k;

    if (g_rpos < g_rlen) {
        return 1;
    }

    if (g_eof) {
        return 0;
    }

    if (g_tls) {
        char terr[256];

        k = tls_read(g_tls, g_rb, RBUF, terr, sizeof terr);
        if (k < 0) {
            if (strcmp(terr, "time-out") == 0) {
                die("time-out: no data for %d s", g_timeout);
            }

            die("TLS receive failed: %s", terr);
        }

        if (k == 0) {
            g_eof = 1;
            return 0;
        }
    } else {
        k = recv(g_sock, (char *)g_rb, RBUF, 0);
        if (k == SOCKET_ERROR) {
            int e = WSAGetLastError();
            if (e == WSAETIMEDOUT) {
                die("time-out: no data for %d s", g_timeout);
            }

            die("receive failed (%s %d)", wsa_name(e), e);
        }

        if (k == 0) {
            g_eof = 1;
            return 0;
        }
    }

    g_rpos = 0;
    g_rlen = (size_t)k;
    return 1;
}

/* Next byte, or -1 at end of stream. */
static int rd_byte(void)
{
    if (!rd_fill()) {
        return -1;
    }

    return g_rb[g_rpos++];
}

/* Up to max buffered bytes at *p; 0 at end of stream. */
static size_t rd_some(size_t max, const u8 **p)
{
    size_t n;

    if (!rd_fill()) {
        return 0;
    }

    n = g_rlen - g_rpos;
    if (n > max) {
        n = max;
    }

    *p = g_rb + g_rpos;
    g_rpos += n;
    return n;
}

/* One line without CR LF into b (cap bytes incl. NUL). Returns its length,
   -1 at end of stream before any byte. *total counts bytes against limit. */
static int rd_line(char *b, int cap, u64 *total, u64 limit, const char *what)
{
    int n = 0, c;
    for (;;) {
        c = rd_byte();
        if (c < 0) {
            if (n == 0) {
                return -1;
            }

            die("connection closed in the middle of the %s", what);
        }

        if (total && ++*total > limit) {
            die("%s longer than %llu bytes", what, limit);
        }

        if (c == '\n') {
            break;
        }

        if (n >= cap - 1) {
            die("%s line longer than %d bytes", what, cap - 1);
        }

        if (c == 0) {
            die("NUL byte in the %s", what);
        }

        b[n++] = (char)c;
    }

    if (n && b[n - 1] == '\r') {
        n--;
    }

    b[n] = 0;
    return n;
}

/* ------------------------------------------------------------------ body sink */

static Sha g_sha;
static u64 g_total, g_expect;
static int g_expect_known;
static u8 *g_wb, *g_show;
static size_t g_wn;
static int g_show_ok = 1;
static double g_t0, g_last_progress;

static void flush_file(void)
{
    DWORD w = 0;

    if (g_file == INVALID_HANDLE_VALUE || !g_wn) {
        return;
    }

    if (!WriteFile(g_file, g_wb, (DWORD)g_wn, &w, NULL) || w != g_wn) {
        DWORD e = GetLastError();
        if (e == ERROR_DISK_FULL || e == ERROR_HANDLE_DISK_FULL) {
            die("writing %s failed: disk full (error %lu) after %llu bytes", g_path, e,
                g_total - g_wn);
        }

        die("writing %s failed (error %lu) after %llu bytes", g_path, e ? e : 0, g_total - g_wn);
    }

    g_wn = 0;
}

static void progress(int force)
{
    double t = now_s();
    if (!g_progress || (!force && t - g_last_progress < 1.0)) {
        return;
    }

    g_last_progress = t;

    if (g_expect_known) {
        printf("httpget: info %.1f of %.1f MB, %.2f MB/s\n", g_total / 1048576.0,
               g_expect / 1048576.0, g_total / 1048576.0 / (t - g_t0 > 0 ? t - g_t0 : 1));
    } else {
        printf("httpget: info %.1f MB, %.2f MB/s\n", g_total / 1048576.0,
               g_total / 1048576.0 / (t - g_t0 > 0 ? t - g_t0 : 1));
    }

    fflush(stdout);
}

static void sink(const u8 *p, size_t n)
{
    sha_update(&g_sha, p, n);

    if (g_file != INVALID_HANDLE_VALUE) {
        while (n) {
            size_t k = WBUF - g_wn < n ? WBUF - g_wn : n;
            memcpy(g_wb + g_wn, p, k);
            g_wn += k;
            g_total += k;
            p += k;
            n -= k;

            if (g_wn == WBUF) {
                flush_file();
            }
        }
    } else {
        size_t i;

        if (g_show_ok && g_total + n <= SHOW_MAX) {
            for (i = 0; i < n; i++) {
                if (p[i] < 0x20 && p[i] != '\t' && p[i] != '\n' && p[i] != '\r') {
                    g_show_ok = 0;
                }
            }
            memcpy(g_show + g_total, p, n);
        } else {
            g_show_ok = 0;
        }

        g_total += n;
    }

    progress(0);
}

/* ------------------------------------------------------------------ HTTP */

typedef struct {
    int status;
    char reason[101];
    int chunked, has_len;
    u64 len;
    char location[MAX_URL + 1];
    int has_location;
} Resp;

static int ieq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        if ((*a | 0x20) != (*b | 0x20)) {
            return 0;
        }
    }
    return *a == *b;
}

static void trim(char **s)
{
    char *e;
    while (**s == ' ' || **s == '\t') {
        (*s)++;
    }
    e = *s + strlen(*s);
    while (e > *s && (e[-1] == ' ' || e[-1] == '\t')) {
        *--e = 0;
    }
}

static void read_head(Resp *r)
{
    static char line[MAX_LINE + 1];
    u64 total = 0;
    int n, interim = 0;
    char tmp[120];
again:
    memset(r, 0, sizeof *r);

    n = rd_line(line, sizeof line, &total, MAX_HEADERS, "response header");
    if (n < 0) {
        die("connection closed before the response");
    }

    if (n < 12 || memcmp(line, "HTTP/1.", 7) != 0 || line[7] < '0' || line[7] > '9' ||
        line[8] != ' ' || line[9] < '1' || line[9] > '5' || line[10] < '0' || line[10] > '9' ||
        line[11] < '0' || line[11] > '9' || (line[12] != 0 && line[12] != ' ')) {
        die("malformed status line \"%s\"", printable(line, (size_t)n, tmp, 60));
    }

    r->status = (line[9] - '0') * 100 + (line[10] - '0') * 10 + (line[11] - '0');
    printable(line + (n > 12 ? 13 : 12), strlen(line + (n > 12 ? 13 : 12)), r->reason,
              sizeof r->reason);
    for (;;) {
        char *v, *c;

        n = rd_line(line, sizeof line, &total, MAX_HEADERS, "response header");
        if (n < 0) {
            die("connection closed in the response header");
        }

        if (n == 0) {
            break;
        }

        if (line[0] == ' ' || line[0] == '\t') {
            die("folded header line (obsolete syntax) in the response");
        }

        c = strchr(line, ':');
        if (!c || c == line) {
            die("malformed header line \"%s\"", printable(line, (size_t)n, tmp, 60));
        }

        for (v = line; v < c; v++) {
            if (*v <= ' ' || *v >= 0x7F) {
                die("malformed header name \"%s\"", printable(line, (size_t)(c - line), tmp, 60));
            }
        }
        *c = 0;
        v = c + 1;
        trim(&v);

        if (ieq(line, "Content-Length")) {
            u64 x = 0;

            const char *q = v;
            if (!*q) {
                die("empty Content-Length");
            }

            for (; *q; q++) {
                if (*q < '0' || *q > '9') {
                    die("invalid Content-Length \"%s\"", printable(v, strlen(v), tmp, 40));
                }

                if (x > (0x7FFFFFFFFFFFFFFFull - 9) / 10) {
                    die("Content-Length above 2^63 - 1");
                }

                x = x * 10 + (u64)(*q - '0');
            }

            if (r->has_len && x != r->len) {
                die("conflicting Content-Length headers (%llu and %llu)", r->len, x);
            }

            r->has_len = 1;
            r->len = x;
        } else if (ieq(line, "Transfer-Encoding")) {
            if (ieq(v, "chunked")) {
                r->chunked = 1;
            } else if (!ieq(v, "identity")) {
                die("unsupported Transfer-Encoding \"%s\"", printable(v, strlen(v), tmp, 40));
            }
        } else if (ieq(line, "Location")) {
            if (strlen(v) > MAX_URL) {
                die("Location header longer than %d bytes", MAX_URL);
            }

            strcpy(r->location, v);
            r->has_location = 1;
        }
    }

    if (r->status < 200) { /* 1xx: an interim response, the real one follows */
        if (++interim > 10) {
            die("more than 10 interim (1xx) responses");
        }

        goto again;
    }
}

static void body_length(u64 n)
{
    g_expect = n;
    g_expect_known = 1;
    while (n) {
        const u8 *p;

        size_t k = rd_some(n > RBUF ? RBUF : (size_t)n, &p);
        if (!k) {
            die("short body: received %llu of %llu bytes", g_expect - n, g_expect);
        }

        sink(p, k);
        n -= k;
    }
}

static void body_chunked(void)
{
    char line[MAX_CHUNK_LINE + 1];
    u64 trailer = 0;
    for (;;) {
        u64 n = 0;
        int digits = 0, len;
        const char *q;

        len = rd_line(line, sizeof line, NULL, 0, "chunk size");
        if (len < 0) {
            die("short body: chunked body ended before the last chunk (%llu bytes received)",
                g_total);
        }

        q = line;
        while (*q == '0' && (q[1] == '0' || (q[1] >= '1' && q[1] <= '9') ||
                             ((q[1] | 0x20) >= 'a' && (q[1] | 0x20) <= 'f'))) {
            q++;
        }
        for (; *q; q++) {
            int d;

            if (*q >= '0' && *q <= '9') {
                d = *q - '0';
            } else if ((*q | 0x20) >= 'a' && (*q | 0x20) <= 'f') {
                d = (*q | 0x20) - 'a' + 10;
            } else {
                break;
            }

            if (++digits > 15) {
                die("chunk size above 2^60");
            }

            n = n * 16 + (u64)d;
        }
        while (*q == ' ' || *q == '\t') {
            q++;
        }

        if (!digits || (*q && *q != ';')) {
            char tmp[60];
            die("malformed chunk size line \"%s\"", printable(line, (size_t)len, tmp, 40));
        }

        if (n == 0) {
            break;
        }

        while (n) {
            const u8 *p;

            size_t k = rd_some(n > RBUF ? RBUF : (size_t)n, &p);
            if (!k) {
                die("short body: chunked body ended inside a chunk (%llu bytes received)", g_total);
            }

            sink(p, k);
            n -= k;
        }

        len = rd_line(line, sizeof line, NULL, 0, "chunk end");
        if (len != 0) {
            die("chunk data not followed by CR LF");
        }
    }
    for (;;) { /* trailer lines up to the empty line */
        int len = rd_line(line, sizeof line, &trailer, MAX_HEADERS, "chunked trailer");
        if (len < 0) {
            die("short body: chunked body ended in the trailer");
        }

        if (len == 0) {
            break;
        }
    }
}

static void body_until_close(void)
{
    const u8 *p;
    size_t k;
    while ((k = rd_some(RBUF, &p)) != 0) {
        sink(p, k);
    }
}

static void send_request(const Url *u)
{
    char req[MAX_URL + 600];
    int n, done = 0;

    if ((!u->is_https && u->port == INTERNET_DEFAULT_HTTP_PORT) ||
        (u->is_https && u->port == INTERNET_DEFAULT_HTTPS_PORT)) {
        n = snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: %s\r\n", u->path, u->host);
    } else {
        n = snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: %s:%u\r\n", u->path, u->host,
                     u->port);
    }

    n += snprintf(req + n, sizeof req - (size_t)n,
                  "User-Agent: httpget/1.0\r\nAccept: */*\r\nConnection: close\r\n\r\n");

    if (g_tls) {
        char terr[256];

        if (tls_write(g_tls, req, n, terr, sizeof terr) != n) {
            die("sending the TLS request failed: %s", terr);
        }

        return;
    }

    while (done < n) {
        int k = send(g_sock, req + done, n - done, 0);
        if (k == SOCKET_ERROR) {
            die("sending the request failed (%s %d)", wsa_name(WSAGetLastError()),
                WSAGetLastError());
        }

        done += k;
    }
}

int main(int argc, char **argv)
{
    WSADATA w;
    Url url, next;
    Resp r;
    const char *urlarg = NULL, *err;
    char hex[65];
    int i, redirects = 0, quiet = 0, selftest = 0;
    double t;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-q") == 0) {
            quiet = 1;
        } else if (strcmp(argv[i], "-t") == 0 && i + 1 < argc) {
            g_timeout = atoi(argv[++i]);
            if (g_timeout < 1 || g_timeout > 3600) {
                die("-t takes 1 to 3600 seconds");
            }
        } else if (strcmp(argv[i], "--ca") == 0) {
            if (i + 1 >= argc) {
                die("--ca requires a file path");
            }

            g_ca_path = argv[++i];
        } else if (strcmp(argv[i], "--insecure") == 0) {
            g_tls_flags |= TLS_OPT_INSECURE;
        } else if (strcmp(argv[i], "--tls13-only") == 0) {
            g_tls_flags |= TLS_OPT_NO_TLS12;
        } else if (strcmp(argv[i], "--no-ca") == 0) {
            g_tls_flags |= TLS_OPT_NO_CA;
        } else if (strcmp(argv[i], "--selftest-tls") == 0) {
            selftest = 1;
        } else if (!urlarg) {
            urlarg = argv[i];
        } else if (!g_path) {
            g_path = argv[i];
        } else {
            die("usage: httpget <http[s]://host[:port]/path> [output file] [-q] [-t seconds] [--ca "
                "path] [--insecure] [--tls13-only]");
        }
    }

    if (selftest) {
        char terr[256] = {0};

        if (tls_selftest(terr, sizeof terr) != 0) {
            die("tls selftest failed: %s", terr);
        }

        printf("httpget: tls selftest PASS\n");
        fflush(stdout);
        return 0;
    }

    if (!urlarg) {
        die("usage: httpget <http[s]://host[:port]/path> [output file] [-q] [-t seconds] [--ca "
            "path] [--insecure] [--tls13-only]");
    }

    err = parse_url(urlarg, &url);
    if (err) {
        die("bad URL \"%.200s\": %s", urlarg, err);
    }

    g_progress = !quiet && GetFileType(GetStdHandle(STD_OUTPUT_HANDLE)) == FILE_TYPE_CHAR;
    g_rb = (u8 *)malloc(RBUF);
    g_wb = (u8 *)malloc(WBUF);

    g_show = (u8 *)malloc(SHOW_MAX);
    if (!g_rb || !g_wb || !g_show) {
        die("out of memory");
    }

    if (WSAStartup(MAKEWORD(2, 2), &w) != 0) {
        die("WSAStartup failed");
    }

    g_t0 = g_last_progress = now_s();

    for (;;) {
        do_connect(&url);
        send_request(&url);
        read_head(&r);

        if (r.status == HTTP_STATUS_MOVED || r.status == HTTP_STATUS_REDIRECT ||
            r.status == HTTP_STATUS_REDIRECT_METHOD || r.status == HTTP_STATUS_REDIRECT_KEEP_VERB ||
            r.status == HTTP_STATUS_PERMANENT_REDIRECT) {
            if (!r.has_location) {
                die("HTTP status %d without a Location header", r.status);
            }

            if (++redirects > MAX_REDIRECTS) {
                die("too many redirects (more than %d)", MAX_REDIRECTS);
            }

            err = resolve_location(&url, r.location, &next);
            if (err) {
                char tmp[120];
                die("redirect to \"%s\": %s", printable(r.location, strlen(r.location), tmp, 100),
                    err);
            }

            close_conn();
            g_rpos = g_rlen = 0;
            g_eof = 0;
            url = next;
            printf("httpget: redirect %d to %s://%s:%u%s\n", r.status,
                   url.is_https ? "https" : "http", url.host, url.port, url.path);
            continue;
        }

        if (r.status >= 300) {
            die("HTTP status %d %s", r.status, r.reason);
        }

        break;
    }

    if (g_path) {
        g_file =
            CreateFileA(g_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (g_file == INVALID_HANDLE_VALUE) {
            DWORD e = GetLastError();
            die("cannot create %s (error %lu)", g_path, e);
        }
    }

    sha_init(&g_sha);

    if (r.status == HTTP_STATUS_NO_CONTENT || r.status == HTTP_STATUS_RESET_CONTENT) { /* no body */
    } else if (r.chunked) {
        body_chunked();
    } else if (r.has_len) {
        body_length(r.len);
    } else {
        body_until_close();
    }

    close_conn();
    t = now_s() - g_t0;

    if (g_last_progress > g_t0) {
        progress(1); /* final line only after earlier progress lines */
    }

    if (g_file != INVALID_HANDLE_VALUE) {
        flush_file();

        if (!CloseHandle(g_file)) {
            g_file = INVALID_HANDLE_VALUE;
            die("closing %s failed (error %lu)", g_path, GetLastError());
        }

        g_file = INVALID_HANDLE_VALUE;
    } else if (g_show_ok && g_total) {
        fwrite(g_show, 1, (size_t)g_total, stdout);

        if (g_show[g_total - 1] != '\n') {
            fputc('\n', stdout);
        }
    } else if (g_total) {
        printf("httpget: body not shown (%s); give an output file to keep it\n",
               g_total > SHOW_MAX ? "more than 65536 bytes" : "not text");
    }

    WSACleanup();
    sha_hex(&g_sha, hex);
    printf("httpget: %llu bytes in %.2f s, %.2f MB/s, sha256 %s\n", g_total, t,
           t > 0 ? g_total / 1048576.0 / t : 0.0, hex);
    fflush(stdout);
    return 0;
}

/* updater.c -- trusted A/B updater worker for PetraOS Settings.
 *
 * Fetches release metadata and signed manifest from GitHub (or a compile-time
 * test feed in automated QEMU test builds), verifies the manifest's ECDSA P-256
 * signature against the built-in public key (apps/shared/update_pubkey.h),
 * checks version ordering, downloads the system image to a temporary staging
 * file, verifies its SHA-256 before writing a single sector, writes and reads
 * back the unused A/B system partition, and commits State last.
 *
 * Invoked by settings.exe on user click only. Never modifies user files on C:.
 */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winhttp.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <ctype.h>
#include "tls.h"
#include "tls_crypto.h"
#include "update_pubkey.h"
#include "../../kernel/core/bootstate.h"

#define DEFAULT_GITHUB_API "https://api.github.com/repos/cgvanni/PetraOS/releases/latest"
#define MANIFEST_ASSET     "petraos-update.manifest"
#define STAGE_DIR          "C:\\Home\\.petra"
#define STAGE_FILE         "C:\\Home\\.petra\\update.tmp"

#define MAX_URL            4096
#define MAX_HDR_LINE_DRAIN 65536
#define MAX_REDIRECTS      6
#define MAX_MANIFEST_BYTES 65536
#define MAX_JSON_BYTES     262144
#define IO_CHUNK           (256u * 1024u)
#define HTTP_TIMEOUT_MS    25000

typedef ULONGLONG(WINAPI *FnPetraUpdateInfo)(PetraUpdateInfoAbi *, unsigned int);
typedef ULONGLONG(WINAPI *FnPetraUpdateReadSpare)(ULONGLONG, ULONGLONG, void *);
typedef ULONGLONG(WINAPI *FnPetraUpdateWriteSpare)(ULONGLONG, ULONGLONG, const void *);
typedef ULONGLONG(WINAPI *FnPetraUpdateFlushSpare)(void);
typedef ULONGLONG(WINAPI *FnPetraUpdateCommit)(const char *);

static FnPetraUpdateInfo g_fn_info;
static FnPetraUpdateReadSpare g_fn_read_spare;
static FnPetraUpdateWriteSpare g_fn_write_spare;
static FnPetraUpdateFlushSpare g_fn_flush_spare;
static FnPetraUpdateCommit g_fn_commit;

static const char *g_cancel_file = NULL;

static int is_canceled_cb(void *ctx)
{
    (void)ctx;

    if (!g_cancel_file || !g_cancel_file[0]) {
        return 0;
    }

    DWORD attr = GetFileAttributesA(g_cancel_file);
    return attr != INVALID_FILE_ATTRIBUTES;
}

static void emit_line(const char *s)
{
    printf("%s\n", s);
    fflush(stdout);
}

static void emit_err(const char *code, const char *msg)
{
    printf("ERROR %s %s\n", code, msg);
    fflush(stdout);
}

static int load_kernel_apis(void)
{
    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    if (!k32) {
        return 0;
    }

    g_fn_info = (FnPetraUpdateInfo)GetProcAddress(k32, "PetraUpdateInfo");
    g_fn_read_spare = (FnPetraUpdateReadSpare)GetProcAddress(k32, "PetraUpdateReadSpare");
    g_fn_write_spare = (FnPetraUpdateWriteSpare)GetProcAddress(k32, "PetraUpdateWriteSpare");
    g_fn_flush_spare = (FnPetraUpdateFlushSpare)GetProcAddress(k32, "PetraUpdateFlushSpare");
    g_fn_commit = (FnPetraUpdateCommit)GetProcAddress(k32, "PetraUpdateCommit");
    return g_fn_info && g_fn_read_spare && g_fn_write_spare && g_fn_flush_spare && g_fn_commit;
}

/* ------------------------------------------------------------------ Version comparison */

typedef struct SemVer {
    unsigned major, minor, patch;
    int has_pre;
    char pre[24];
} SemVer;

static int parse_semver(const char *s, SemVer *out)
{
    memset(out, 0, sizeof *out);

    if (!s || !*s) {
        return 0;
    }

    if (*s == 'v' || *s == 'V') {
        s++;
    }

    char *end = NULL;
    unsigned long a = strtoul(s, &end, 10);

    if (!end || end == s || *end != '.') {
        return 0;
    }

    s = end + 1;
    unsigned long b = strtoul(s, &end, 10);

    if (!end || end == s || *end != '.') {
        return 0;
    }

    s = end + 1;
    unsigned long c = strtoul(s, &end, 10);

    if (!end || end == s) {
        return 0;
    }

    out->major = (unsigned)a;
    out->minor = (unsigned)b;
    out->patch = (unsigned)c;

    if (*end == '-') {
        out->has_pre = 1;
        strncpy(out->pre, end + 1, sizeof(out->pre) - 1);
        out->pre[sizeof(out->pre) - 1] = 0;
    } else if (*end != 0) {
        return 0;
    }

    return 1;
}

/* Returns >0 if a > b, 0 if equal, <0 if a < b. Invalid versions fail closed (-1). */
static int compare_versions(const char *a_str, const char *b_str)
{
    SemVer a, b;

    if (!parse_semver(a_str, &a) || !parse_semver(b_str, &b)) {
        return -1;
    }

    if (a.major != b.major) {
        return a.major > b.major ? 1 : -1;
    }

    if (a.minor != b.minor) {
        return a.minor > b.minor ? 1 : -1;
    }

    if (a.patch != b.patch) {
        return a.patch > b.patch ? 1 : -1;
    }

    if (a.has_pre != b.has_pre) {
        return a.has_pre ? -1 : 1; /* 0.6.0-dev < 0.6.0 */
    }

    if (a.has_pre) {
        return _stricmp(a.pre, b.pre);
    }

    return 0;
}

/* ------------------------------------------------------------------ Hex helpers */

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }

    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }

    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }

    return -1;
}

static int hex_decode(const char *hex, uint8_t *out, size_t out_len)
{
    for (size_t i = 0; i < out_len; i++) {
        int hi = hex_val(hex[i * 2]);

        int lo = hex_val(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            return 0;
        }

        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return hex[out_len * 2] == 0;
}

/* ------------------------------------------------------------------ HTTP(S) client */

typedef struct ParsedUrl {
    int is_https;
    char host[256];
    char port[16];
    char path[MAX_URL];
} ParsedUrl;

static int parse_url(const char *url, ParsedUrl *u)
{
    memset(u, 0, sizeof *u);

    if (_strnicmp(url, "https://", 8) == 0) {
        u->is_https = 1;
        url += 8;
        strcpy(u->port, "443");
    } else if (_strnicmp(url, "http://", 7) == 0) {
        u->is_https = 0;
        url += 7;
        strcpy(u->port, "80");
    } else {
        return 0;
    }

    const char *slash = strchr(url, '/');

    size_t hlen = slash ? (size_t)(slash - url) : strlen(url);
    if (hlen == 0 || hlen >= sizeof(u->host)) {
        return 0;
    }

    char hostport[256];
    memcpy(hostport, url, hlen);
    hostport[hlen] = 0;

    char *colon = strrchr(hostport, ':');
    if (colon && !strchr(colon + 1, ']')) {
        *colon = 0;
        if (!colon[1] || strlen(colon + 1) >= sizeof(u->port)) {
            return 0;
        }

        strcpy(u->port, colon + 1);
    }

    if (!hostport[0] || strlen(hostport) >= sizeof(u->host)) {
        return 0;
    }

    strcpy(u->host, hostport);

    if (slash) {
        if (strlen(slash) >= sizeof(u->path)) {
            return 0;
        }

        strcpy(u->path, slash);
    } else {
        strcpy(u->path, "/");
    }

    return 1;
}

static int url_allowed(const ParsedUrl *u)
{
#ifdef PETRA_UPDATE_TEST_PUBKEY_HEADER
    (void)u;
    return 1;
#else
    if (!u->is_https) {
        return 0;
    }

    if (_stricmp(u->host, "api.github.com") == 0) {
        return 1;
    }

    if (_stricmp(u->host, "github.com") == 0) {
        return 1;
    }

    size_t n = strlen(u->host);
    const char *suf = ".githubusercontent.com";

    size_t sn = strlen(suf);
    if (n > sn && _stricmp(u->host + n - sn, suf) == 0) {
        return 1;
    }

    return 0;
#endif
}

typedef struct HttpStream {
    SOCKET sock;
    TlsConn *tls;
    uint8_t buf[16384];
    size_t pos, len;
} HttpStream;

static void hs_close(HttpStream *hs)
{
    if (hs->tls) {
        tls_close(hs->tls);
        hs->tls = NULL;
    }

    if (hs->sock != INVALID_SOCKET) {
        closesocket(hs->sock);
        hs->sock = INVALID_SOCKET;
    }

    hs->pos = hs->len = 0;
}

static int hs_fill(HttpStream *hs, char *err, size_t err_cap)
{
    if (is_canceled_cb(NULL)) {
        snprintf(err, err_cap, "canceled");
        return -2;
    }

    hs->pos = 0;
    int r;

    if (hs->tls) {
        r = tls_read(hs->tls, hs->buf, (int)sizeof(hs->buf), err, err_cap);
    } else {
        r = recv(hs->sock, (char *)hs->buf, (int)sizeof(hs->buf), 0);
        if (r < 0) {
            snprintf(err, err_cap, "network read failed");
        }
    }

    if (r < 0) {
        return is_canceled_cb(NULL) ? -2 : -1;
    }

    hs->len = (size_t)r;
    return r;
}

static int hs_read_line(HttpStream *hs, char *out, size_t cap, int *truncated, char *err,
                        size_t err_cap)
{
    size_t n = 0, total = 0;
    int trunc = 0;

    if (truncated) {
        *truncated = 0;
    }

    for (;;) {
        if (hs->pos >= hs->len) {
            int r = hs_fill(hs, err, err_cap);
            if (r <= 0) {
                return r == 0 ? -1 : r;
            }
        }

        char c = (char)hs->buf[hs->pos++];
        if (c == '\n') {
            if (!trunc && n > 0 && out[n - 1] == '\r') {
                n--;
            }

            out[n] = 0;

            if (truncated) {
                *truncated = trunc;
            }

            return (int)n;
        }

        total++;

        if (n + 1 < cap) {
            out[n++] = c;
        } else {
            if (!truncated || total > MAX_HDR_LINE_DRAIN) {
                snprintf(err, err_cap, "HTTP header line too long");
                return -1;
            }

            trunc = 1;
        }
    }
}

static int hs_read_exact(HttpStream *hs, void *dst, size_t want, char *err, size_t err_cap)
{
    uint8_t *p = (uint8_t *)dst;
    size_t got = 0;
    while (got < want) {
        if (hs->pos < hs->len) {
            size_t take = hs->len - hs->pos;
            if (take > want - got) {
                take = want - got;
            }

            memcpy(p + got, hs->buf + hs->pos, take);
            hs->pos += take;
            got += take;
            continue;
        }

        int r = hs_fill(hs, err, err_cap);
        if (r <= 0) {
            return r == -2 ? -2 : -1;
        }
    }
    return 0;
}

static int hs_write_all(HttpStream *hs, const void *src, size_t n, char *err, size_t err_cap)
{
    const uint8_t *p = (const uint8_t *)src;
    size_t done = 0;
    while (done < n) {
        int r;

        if (hs->tls) {
            r = tls_write(hs->tls, p + done, (int)(n - done), err, err_cap);
        } else {
            r = send(hs->sock, (const char *)(p + done), (int)(n - done), 0);
            if (r <= 0) {
                snprintf(err, err_cap, "network write failed");
            }
        }

        if (r <= 0) {
            return -1;
        }

        done += (size_t)r;
    }
    return 0;
}

typedef int (*HttpBodyCb)(void *ctx, const uint8_t *data, size_t len, uint64_t total_hint);

/* Perform HTTP/HTTPS GET following redirects. Returns 0 on HTTP 200, -2 on cancel, -1 on error. */
static int http_get(const char *start_url, const char *accept_hdr, uint64_t max_bytes,
                    HttpBodyCb cb, void *ctx, uint64_t *out_bytes, char *err, size_t err_cap)
{
    char cur_url[MAX_URL];
    strncpy(cur_url, start_url, sizeof(cur_url) - 1);
    cur_url[sizeof(cur_url) - 1] = 0;

    if (out_bytes) {
        *out_bytes = 0;
    }

    for (int hop = 0; hop <= MAX_REDIRECTS; hop++) {
        if (is_canceled_cb(NULL)) {
            snprintf(err, err_cap, "canceled");
            return -2;
        }

        ParsedUrl u;

        if (!parse_url(cur_url, &u) || !url_allowed(&u)) {
            snprintf(err, err_cap, "disallowed or invalid update URL");
            return -1;
        }

        struct addrinfo hints, *res = NULL;
        memset(&hints, 0, sizeof hints);
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;

        if (getaddrinfo(u.host, u.port, &hints, &res) != 0 || !res) {
            snprintf(err, err_cap, "could not resolve %s", u.host);
            return -1;
        }

        HttpStream hs;
        memset(&hs, 0, sizeof hs);

        hs.sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
        if (hs.sock == INVALID_SOCKET) {
            freeaddrinfo(res);
            snprintf(err, err_cap, "could not create socket");
            return -1;
        }

        DWORD tv = HTTP_TIMEOUT_MS;
        setsockopt(hs.sock, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof tv);
        setsockopt(hs.sock, SOL_SOCKET, SO_SNDTIMEO, (const char *)&tv, sizeof tv);

        int cr = connect(hs.sock, res->ai_addr, (int)res->ai_addrlen);
        freeaddrinfo(res);

        if (cr != 0) {
            hs_close(&hs);
            snprintf(err, err_cap, "could not connect to %s", u.host);
            return -1;
        }

        if (u.is_https) {
            TlsConfig cfg;
            memset(&cfg, 0, sizeof cfg);
            cfg.timeout_ms = HTTP_TIMEOUT_MS;
            cfg.alpn = "http/1.1";
            cfg.is_canceled = is_canceled_cb;
            TlsInfo ti;
            memset(&ti, 0, sizeof ti);

            hs.tls = tls_connect(hs.sock, u.host, &cfg, &ti, err, err_cap);
            if (!hs.tls) {
                hs_close(&hs);
                return is_canceled_cb(NULL) ? -2 : -1;
            }

            if (ti.verify_status != TLS_VERIFIED) {
                hs_close(&hs);
                snprintf(err, err_cap, "TLS certificate verification failed (%s)",
                         ti.verify_detail);
                return -1;
            }
        }

        char req[MAX_URL + 512];

        int rlen = snprintf(req, sizeof req,
                            "GET %s HTTP/1.1\r\n"
                            "Host: %s\r\n"
                            "User-Agent: PetraOS-Updater/1.0\r\n"
                            "%s%s%s"
                            "Connection: close\r\n\r\n",
                            u.path, u.host, accept_hdr ? "Accept: " : "",
                            accept_hdr ? accept_hdr : "", accept_hdr ? "\r\n" : "");
        if (rlen <= 0 || (size_t)rlen >= sizeof req ||
            hs_write_all(&hs, req, (size_t)rlen, err, err_cap) != 0) {
            hs_close(&hs);
            return -1;
        }

        char line[8192];

        int ll = hs_read_line(&hs, line, sizeof line, NULL, err, err_cap);
        if (ll < 0) {
            hs_close(&hs);
            return ll;
        }

        int status = 0;

        if (strncmp(line, "HTTP/1.", 7) == 0) {
            const char *sp = strchr(line, ' ');
            if (sp) {
                status = atoi(sp + 1);
            }
        }

        if (status <= 0) {
            hs_close(&hs);
            snprintf(err, err_cap, "invalid HTTP response");
            return -1;
        }

        int chunked = 0;
        int has_clen = 0;
        uint64_t clen = 0;
        char loc[MAX_URL];
        loc[0] = 0;

        for (int hc = 0; hc < 256; hc++) {
            int trunc = 0;

            ll = hs_read_line(&hs, line, sizeof line, &trunc, err, err_cap);
            if (ll < 0) {
                hs_close(&hs);
                return ll;
            }

            if (ll == 0) {
                break;
            }

            char *col = strchr(line, ':');
            if (!col) {
                continue;
            }

            *col = 0;
            char *val = col + 1;
            while (*val == ' ' || *val == '\t') {
                val++;
            }

            if (_stricmp(line, "Location") == 0) {
                if (trunc || strlen(val) >= sizeof(loc)) {
                    hs_close(&hs);
                    snprintf(err, err_cap, "redirect URL too long");
                    return -1;
                }

                strncpy(loc, val, sizeof(loc) - 1);
                loc[sizeof(loc) - 1] = 0;
            } else if (_stricmp(line, "Content-Length") == 0) {
                if (trunc) {
                    hs_close(&hs);
                    snprintf(err, err_cap, "HTTP header line too long");
                    return -1;
                }

                has_clen = 1;
                clen = _strtoui64(val, NULL, 10);
            } else if (_stricmp(line, "Transfer-Encoding") == 0) {
                if (trunc) {
                    hs_close(&hs);
                    snprintf(err, err_cap, "HTTP header line too long");
                    return -1;
                }

                if (strstr(val, "chunked")) {
                    chunked = 1;
                }
            }
        }

        if ((status == HTTP_STATUS_MOVED || status == HTTP_STATUS_REDIRECT ||
             status == HTTP_STATUS_REDIRECT_METHOD || status == HTTP_STATUS_REDIRECT_KEEP_VERB ||
             status == HTTP_STATUS_PERMANENT_REDIRECT) &&
            loc[0]) {
            hs_close(&hs);

            if (hop == MAX_REDIRECTS) {
                snprintf(err, err_cap, "too many redirects");
                return -1;
            }

            if (loc[0] == '/') {
                int nw = snprintf(cur_url, sizeof cur_url, "%s://%s:%s%s",
                                  u.is_https ? "https" : "http", u.host, u.port, loc);
                if (nw < 0 || (size_t)nw >= sizeof cur_url) {
                    snprintf(err, err_cap, "redirect URL too long");
                    return -1;
                }
            } else {
                strncpy(cur_url, loc, sizeof(cur_url) - 1);
                cur_url[sizeof(cur_url) - 1] = 0;
            }

            continue;
        }

        if (status != HTTP_STATUS_OK) {
            hs_close(&hs);
            snprintf(err, err_cap, "server returned HTTP %d", status);
            return -1;
        }

        if (has_clen && clen > max_bytes) {
            hs_close(&hs);
            snprintf(err, err_cap, "download size exceeds limit");
            return -1;
        }

        uint64_t got_total = 0;

        if (chunked) {
            for (;;) {
                ll = hs_read_line(&hs, line, sizeof line, NULL, err, err_cap);
                if (ll < 0) {
                    hs_close(&hs);
                    return ll;
                }

                uint64_t csz = _strtoui64(line, NULL, 16);
                if (csz == 0) {
                    break;
                }

                if (csz > max_bytes - got_total) {
                    hs_close(&hs);
                    snprintf(err, err_cap, "download size exceeds limit");
                    return -1;
                }

                uint64_t rem = csz;
                while (rem > 0) {
                    if (hs.pos >= hs.len) {
                        int fr = hs_fill(&hs, err, err_cap);
                        if (fr <= 0) {
                            hs_close(&hs);
                            return fr == -2 ? -2 : -1;
                        }
                    }

                    size_t take = hs.len - hs.pos;
                    if ((uint64_t)take > rem) {
                        take = (size_t)rem;
                    }

                    int cbr = cb(ctx, hs.buf + hs.pos, take, 0);
                    hs.pos += take;
                    rem -= take;
                    got_total += take;

                    if (cbr != 0) {
                        hs_close(&hs);
                        return cbr;
                    }
                }
                char crlf[2];

                int er = hs_read_exact(&hs, crlf, 2, err, err_cap);
                if (er != 0) {
                    hs_close(&hs);
                    return er;
                }
            }
        } else if (has_clen) {
            while (got_total < clen) {
                if (hs.pos >= hs.len) {
                    int fr = hs_fill(&hs, err, err_cap);
                    if (fr <= 0) {
                        hs_close(&hs);

                        if (fr == -2) {
                            return -2;
                        }

                        snprintf(err, err_cap, "connection lost before download finished");
                        return -1;
                    }
                }

                size_t take = hs.len - hs.pos;
                if ((uint64_t)take > clen - got_total) {
                    take = (size_t)(clen - got_total);
                }

                int cbr = cb(ctx, hs.buf + hs.pos, take, clen);
                hs.pos += take;
                got_total += take;

                if (cbr != 0) {
                    hs_close(&hs);
                    return cbr;
                }
            }
        } else {
            for (;;) {
                if (hs.pos >= hs.len) {
                    int fr = hs_fill(&hs, err, err_cap);
                    if (fr == 0) {
                        break;
                    }

                    if (fr < 0) {
                        hs_close(&hs);
                        return fr;
                    }
                }

                size_t take = hs.len - hs.pos;
                if (got_total + take > max_bytes) {
                    hs_close(&hs);
                    snprintf(err, err_cap, "download size exceeds limit");
                    return -1;
                }

                int cbr = cb(ctx, hs.buf + hs.pos, take, 0);
                hs.pos += take;
                got_total += take;

                if (cbr != 0) {
                    hs_close(&hs);
                    return cbr;
                }
            }
        }

        hs_close(&hs);

        if (out_bytes) {
            *out_bytes = got_total;
        }

        return 0;
    }
    snprintf(err, err_cap, "too many redirects");
    return -1;
}

typedef struct MemBuf {
    uint8_t *data;
    size_t len, cap;
} MemBuf;

static int mem_cb(void *ctx, const uint8_t *data, size_t len, uint64_t total_hint)
{
    (void)total_hint;

    MemBuf *m = (MemBuf *)ctx;
    if (m->len + len + 1 > m->cap) {
        return -1;
    }

    memcpy(m->data + m->len, data, len);
    m->len += len;
    m->data[m->len] = 0;
    return 0;
}

/* ------------------------------------------------------------------ GitHub JSON asset finder */

/* Forward JSON scanner: finds an object inside the JSON whose top-level
   `"name"` string equals `want_name` and extracts its sibling
   `"browser_download_url"`, properly skipping string literals and nested objects. */
static const char *json_skip_string(const char *p)
{
    if (*p != '"') {
        return p;
    }

    p++;
    while (*p) {
        if (*p == '\\' && p[1]) {
            p += 2;
            continue;
        }

        if (*p == '"') {
            return p + 1;
        }

        p++;
    }
    return p;
}

static const char *json_read_string(const char *p, char *out, size_t cap)
{
    out[0] = 0;

    if (*p != '"') {
        return p;
    }

    p++;
    size_t k = 0;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) {
            p++;
        }

        if (k + 1 < cap) {
            out[k++] = *p;
        }

        p++;
    }
    out[k] = 0;
    return (*p == '"') ? p + 1 : p;
}

static int json_find_asset_url(const char *json, const char *want_name, char *out_url, size_t cap)
{
    out_url[0] = 0;
    const char *p = json;
    while (*p) {
        if (*p == '"') {
            p = json_skip_string(p);
            continue;
        }

        if (*p != '{') {
            p++;
            continue;
        }

        /* Inspect direct key:value pairs at depth 1 inside this '{ ... }' object. */
        const char *q = p + 1;
        int depth = 1;
        int name_match = 0;
        char url[MAX_URL];
        url[0] = 0;
        while (*q && depth > 0) {
            if (*q == '"') {
                if (depth == 1) {
                    char key[64];
                    const char *after_key = json_read_string(q, key, sizeof key);
                    const char *v = after_key;
                    while (*v == ' ' || *v == '\t' || *v == '\r' || *v == '\n') {
                        v++;
                    }

                    if (*v == ':') {
                        v++;
                        while (*v == ' ' || *v == '\t' || *v == '\r' || *v == '\n') {
                            v++;
                        }

                        if (*v == '"' && strcmp(key, "name") == 0) {
                            char val[160];
                            q = json_read_string(v, val, sizeof val);

                            if (strcmp(val, want_name) == 0) {
                                name_match = 1;
                            }

                            continue;
                        }

                        if (*v == '"' && strcmp(key, "browser_download_url") == 0) {
                            q = json_read_string(v, url, sizeof url);
                            continue;
                        }
                    }

                    q = after_key;
                    continue;
                }

                q = json_skip_string(q);
                continue;
            }

            if (*q == '{') {
                depth++;
            } else if (*q == '}') {
                depth--;
            }

            q++;
        }

        if (name_match && url[0]) {
            strncpy(out_url, url, cap - 1);
            out_url[cap - 1] = 0;
            return 1;
        }

        p++;
    }
    return 0;
}

/* ------------------------------------------------------------------ Manifest parse & ECDSA P-256
 * verify */

#define MAX_NOTES 12

typedef struct Manifest {
    char version[32];
    char date[32];
    uint64_t size;
    uint8_t sha256[32];
    char sha256_hex[65];
    char asset[128];
    char notes[MAX_NOTES][160];
    int nnotes;
} Manifest;

static int verify_and_parse_manifest(const uint8_t *raw, size_t raw_len, Manifest *out,
                                     char *err_code, size_t code_cap, char *err_msg, size_t msg_cap)
{
    memset(out, 0, sizeof *out);

    if (!PETRA_UPDATE_PUBKEY_CONFIGURED || !tls_p256_point_valid(g_petra_update_pubkey)) {
        snprintf(err_code, code_cap, "untrusted");
        snprintf(err_msg, msg_cap,
                 "This build does not have a PetraOS release signing key configured.");
        return 0;
    }

    if (!raw || raw_len == 0 || raw_len > MAX_MANIFEST_BYTES) {
        snprintf(err_code, code_cap, "untrusted");
        snprintf(err_msg, msg_cap,
                 "The update manifest is missing or invalid. Nothing on this PC changed.");
        return 0;
    }

    /* Normalize CRLF -> LF into a clean buffer. */
    char *norm = (char *)malloc(raw_len + 1);
    if (!norm) {
        snprintf(err_code, code_cap, "io");
        snprintf(err_msg, msg_cap, "Out of memory.");
        return 0;
    }

    size_t nlen = 0;
    for (size_t i = 0; i < raw_len; i++) {
        if (raw[i] == '\r') {
            continue;
        }

        if (raw[i] == 0) {
            free(norm);
            snprintf(err_code, code_cap, "untrusted");
            snprintf(err_msg, msg_cap,
                     "The download isn't signed by PetraOS, so it was deleted. Nothing on this PC "
                     "changed.");
            return 0;
        }

        norm[nlen++] = (char)raw[i];
    }
    norm[nlen] = 0;

    /* Locate the final "\nsig=" line. Everything before it (including its trailing '\n') is signed.
     */
    const char *sig_pos = NULL;
    for (const char *s = norm; (s = strstr(s, "\nsig=")) != NULL; s += 5) {
        sig_pos = s;
    }

    if (!sig_pos) {
        free(norm);
        snprintf(err_code, code_cap, "untrusted");
        snprintf(
            err_msg, msg_cap,
            "The download isn't signed by PetraOS, so it was deleted. Nothing on this PC changed.");
        return 0;
    }

    size_t payload_len = (size_t)(sig_pos - norm) + 1; /* include '\n' before "sig=" */
    const char *sig_hex_p = sig_pos + 5;
    char sig_hex[132];
    size_t sl = 0;
    while (sig_hex_p[sl] && sig_hex_p[sl] != '\n' && sl < sizeof(sig_hex) - 1) {
        sig_hex[sl] = sig_hex_p[sl];
        sl++;
    }
    sig_hex[sl] = 0;
    /* Reject trailing junk after sig= line. */
    const char *after = sig_hex_p + sl;
    while (*after == '\n' || *after == ' ' || *after == '\t') {
        after++;
    }
    uint8_t sig64[64];

    if (*after != 0 || sl != 128 || !hex_decode(sig_hex, sig64, 64)) {
        free(norm);
        snprintf(err_code, code_cap, "untrusted");
        snprintf(
            err_msg, msg_cap,
            "The download isn't signed by PetraOS, so it was deleted. Nothing on this PC changed.");
        return 0;
    }

    uint8_t digest[32];
    tls_sha256(norm, payload_len, digest);

    int sig_ok =
        tls_p256_ecdsa_verify(g_petra_update_pubkey, digest, 32, sig64, 32, sig64 + 32, 32);
    if (sig_ok != 0) {
        free(norm);
        snprintf(err_code, code_cap, "untrusted");
        snprintf(
            err_msg, msg_cap,
            "The download isn't signed by PetraOS, so it was deleted. Nothing on this PC changed.");
        return 0;
    }

    /* Signature verified! Now parse fields from the authenticated payload only. */
    int has_fmt = 0, has_ver = 0, has_sz = 0, has_sha = 0;
    strcpy(out->asset, "petraos-system.img");
    size_t pos = 0;
    while (pos < payload_len) {
        size_t start = pos;
        while (pos < payload_len && norm[pos] != '\n') {
            pos++;
        }
        size_t len = pos - start;

        if (pos < payload_len && norm[pos] == '\n') {
            pos++;
        }

        if (len == 0) {
            continue;
        }

        char *line = norm + start;
        line[len] = 0;

        char *eq = strchr(line, '=');
        if (!eq) {
            continue;
        }

        *eq = 0;

        const char *k = line, *v = eq + 1;
        if (strcmp(k, "format") == 0) {
            if (strcmp(v, "1") == 0) {
                has_fmt = 1;
            }
        } else if (strcmp(k, "version") == 0) {
            strncpy(out->version, v, sizeof(out->version) - 1);
            has_ver = 1;
        } else if (strcmp(k, "date") == 0) {
            strncpy(out->date, v, sizeof(out->date) - 1);
        } else if (strcmp(k, "size") == 0) {
            out->size = _strtoui64(v, NULL, 10);
            has_sz = 1;
        } else if (strcmp(k, "sha256") == 0) {
            if (strlen(v) == 64 && hex_decode(v, out->sha256, 32)) {
                strcpy(out->sha256_hex, v);
                has_sha = 1;
            }
        } else if (strcmp(k, "asset") == 0 && v[0]) {
            strncpy(out->asset, v, sizeof(out->asset) - 1);
        } else if (strcmp(k, "notes") == 0 && v[0] && out->nnotes < MAX_NOTES) {
            strncpy(out->notes[out->nnotes], v, sizeof(out->notes[0]) - 1);
            out->nnotes++;
        }
    }
    free(norm);

    if (!has_fmt || !has_ver || !has_sz || !has_sha || !out->version[0]) {
        snprintf(err_code, code_cap, "untrusted");
        snprintf(err_msg, msg_cap,
                 "The update manifest is incomplete. Nothing on this PC changed.");
        return 0;
    }

    return 1;
}

/* ------------------------------------------------------------------ Fetch manifest + asset URL */

static int fetch_release(const char *feed_url, Manifest *m_out, char *img_url_out,
                         size_t img_url_cap, char *err_code, size_t code_cap, char *err_msg,
                         size_t msg_cap)
{
    MemBuf jbuf;

    jbuf.data = (uint8_t *)malloc(MAX_JSON_BYTES);
    if (!jbuf.data) {
        snprintf(err_code, code_cap, "io");
        snprintf(err_msg, msg_cap, "Out of memory.");
        return -1;
    }

    jbuf.len = 0;
    jbuf.cap = MAX_JSON_BYTES;

    char herr[160];
    herr[0] = 0;

    int r = http_get(feed_url, "application/vnd.github+json", MAX_JSON_BYTES - 1, mem_cb, &jbuf,
                     NULL, herr, sizeof herr);
    if (r == -2) {
        free(jbuf.data);
        return -2;
    }

    if (r != 0) {
        free(jbuf.data);
        snprintf(err_code, code_cap, "network");
        snprintf(err_msg, msg_cap, "Could not reach GitHub (%s). Nothing on this PC changed.",
                 herr[0] ? herr : "connection failed");
        return -1;
    }

    char man_url[MAX_URL];

    if (!json_find_asset_url((const char *)jbuf.data, MANIFEST_ASSET, man_url, sizeof man_url)) {
        free(jbuf.data);
        snprintf(err_code, code_cap, "untrusted");
        snprintf(err_msg, msg_cap,
                 "The latest release has no signed manifest. Nothing on this PC changed.");
        return -1;
    }

    MemBuf mbuf;

    mbuf.data = (uint8_t *)malloc(MAX_MANIFEST_BYTES + 1);
    if (!mbuf.data) {
        free(jbuf.data);
        snprintf(err_code, code_cap, "io");
        snprintf(err_msg, msg_cap, "Out of memory.");
        return -1;
    }

    mbuf.len = 0;
    mbuf.cap = MAX_MANIFEST_BYTES + 1;

    herr[0] = 0;

    r = http_get(man_url, NULL, MAX_MANIFEST_BYTES, mem_cb, &mbuf, NULL, herr, sizeof herr);
    if (r == -2) {
        free(mbuf.data);
        free(jbuf.data);
        return -2;
    }

    if (r != 0) {
        free(mbuf.data);
        free(jbuf.data);
        snprintf(err_code, code_cap, "network");
        snprintf(err_msg, msg_cap,
                 "Could not download the update manifest (%s). Nothing on this PC changed.",
                 herr[0] ? herr : "connection failed");
        return -1;
    }

    if (!verify_and_parse_manifest(mbuf.data, mbuf.len, m_out, err_code, code_cap, err_msg,
                                   msg_cap)) {
        free(mbuf.data);
        free(jbuf.data);
        return -1;
    }

    free(mbuf.data);

    if (!json_find_asset_url((const char *)jbuf.data, m_out->asset, img_url_out, img_url_cap)) {
        free(jbuf.data);
        snprintf(err_code, code_cap, "network");
        snprintf(err_msg, msg_cap,
                 "The release image asset is missing. Nothing on this PC changed.");
        return -1;
    }

    free(jbuf.data);
    return 0;
}

/* ------------------------------------------------------------------ Streaming download to stage
 * file */

typedef struct DlCtx {
    HANDLE hf;
    TlsSha256 sha;
    uint64_t expected_size;
    uint64_t written;
    uint64_t last_report_bytes;
    DWORD last_report_ms;
    int io_err;
} DlCtx;

static int dl_cb(void *vctx, const uint8_t *data, size_t len, uint64_t total_hint)
{
    (void)total_hint;
    DlCtx *c = (DlCtx *)vctx;

    if (is_canceled_cb(NULL)) {
        return -2;
    }

    if (c->written + len > c->expected_size) {
        c->io_err = 2; /* larger than signed manifest size */
        return -1;
    }

    tls_sha256_update(&c->sha, data, len);

    DWORD wr = 0;
    if (!WriteFile(c->hf, data, (DWORD)len, &wr, NULL) || wr != (DWORD)len) {
        c->io_err = 1;
        return -1;
    }

    c->written += len;

    DWORD now = GetTickCount();
    if (c->written == c->expected_size || c->written - c->last_report_bytes >= (512u * 1024u) ||
        now - c->last_report_ms >= 250u) {
        c->last_report_bytes = c->written;
        c->last_report_ms = now;
        printf("PROGRESS download %llu %llu\n", (unsigned long long)c->written,
               (unsigned long long)c->expected_size);
        fflush(stdout);
    }

    return 0;
}

static void delete_stage_file(void) { DeleteFileA(STAGE_FILE); }

/* ------------------------------------------------------------------ Commands */

static int cmd_check(const char *feed_url, const char *cur_ver)
{
    PetraUpdateInfoAbi info;

    if (!g_fn_info(&info, sizeof info) || !info.installed) {
        emit_err("usb", "PetraOS is running from a USB drive.");
        return 2;
    }

    const char *running_ver =
        (cur_ver && cur_ver[0])
            ? cur_ver
            : (info.running_slot < 2 ? info.slot[info.running_slot].version : "");
    Manifest m;
    char img_url[MAX_URL], ecode[32], emsg[256];

    int r = fetch_release(feed_url, &m, img_url, sizeof img_url, ecode, sizeof ecode, emsg,
                          sizeof emsg);
    if (r == -2) {
        emit_line("CANCELED");
        return 3;
    }

    if (r != 0) {
        emit_err(ecode, emsg);
        return 1;
    }

    if (m.size < (1ull << 20) || (m.size % PETRA_SYSTEM_SECTOR_SIZE) != 0 ||
        m.size > info.spare_bytes) {
        emit_err("untrusted",
                 "The release image size is invalid for this drive. Nothing on this PC changed.");
        return 1;
    }

    int cmp = compare_versions(m.version, running_ver);
    if (cmp <= 0) {
        printf("UPTODATE %s\n", running_ver[0] ? running_ver : m.version);
        fflush(stdout);
        return 0;
    }

    printf("FOUND_VER %s\n", m.version);
    printf("FOUND_SIZE %llu\n", (unsigned long long)m.size);
    printf("FOUND_DATE %s\n", m.date);
    printf("FOUND_SHA256 %s\n", m.sha256_hex);
    for (int i = 0; i < m.nnotes; i++) {
        printf("FOUND_NOTE %s\n", m.notes[i]);
    }
    emit_line("FOUND_DONE");
    return 0;
}

static int cmd_install(const char *feed_url, const char *cur_ver)
{
    PetraUpdateInfoAbi info;

    if (!g_fn_info(&info, sizeof info) || !info.installed || info.spare_bytes == 0) {
        emit_err("usb", "PetraOS is running from a USB drive.");
        return 2;
    }

    const char *running_ver =
        (cur_ver && cur_ver[0])
            ? cur_ver
            : (info.running_slot < 2 ? info.slot[info.running_slot].version : "");

    delete_stage_file();

    emit_line("PHASE manifest");
    Manifest m;
    char img_url[MAX_URL], ecode[32], emsg[256];

    int r = fetch_release(feed_url, &m, img_url, sizeof img_url, ecode, sizeof ecode, emsg,
                          sizeof emsg);
    if (r == -2) {
        emit_line("CANCELED");
        return 3;
    }

    if (r != 0) {
        emit_err(ecode, emsg);
        return 1;
    }

    if (m.size < (1ull << 20) || (m.size % PETRA_SYSTEM_SECTOR_SIZE) != 0 ||
        m.size > info.spare_bytes) {
        emit_err("untrusted",
                 "The release image size is invalid for this drive. Nothing on this PC changed.");
        return 1;
    }

    if (compare_versions(m.version, running_ver) <= 0) {
        emit_err(
            "older",
            "That version is not newer than the one you're running. Nothing on this PC changed.");
        return 1;
    }

    /* Phase 1: Download system image to temporary staging file while hashing. */
    emit_line("PHASE download");
    CreateDirectoryA("C:\\Home", NULL);
    CreateDirectoryA(STAGE_DIR, NULL);

    HANDLE hf = CreateFileA(STAGE_FILE, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) {
        emit_err("io",
                 "Could not create temporary download file on C:. Nothing on this PC changed.");
        return 1;
    }

    DlCtx dl;
    memset(&dl, 0, sizeof dl);
    dl.hf = hf;
    dl.expected_size = m.size;
    dl.last_report_ms = GetTickCount();
    tls_sha256_init(&dl.sha);

    char herr[160];
    herr[0] = 0;
    uint64_t got_bytes = 0;

    r = http_get(img_url, NULL, m.size, dl_cb, &dl, &got_bytes, herr, sizeof herr);
    if (r == -2) {
        CloseHandle(hf);
        delete_stage_file();
        emit_line("CANCELED");
        return 3;
    }

    if (r != 0 || dl.written != m.size) {
        CloseHandle(hf);
        delete_stage_file();

        if (dl.io_err == 2) {
            emit_err("hash", "The download didn't match its checksum, so it was deleted. Nothing "
                             "on this PC changed.");
        } else if (dl.io_err == 1) {
            emit_err("io", "Could not save the download to C:. Check free disk space. Nothing on "
                           "this PC changed.");
        } else {
            emit_err("network",
                     "The connection was lost while downloading. Nothing on this PC changed.");
        }

        return 1;
    }

    /* Phase 2: Verify SHA-256 and FAT32 header BEFORE writing a single sector to spare slot. */
    emit_line("PHASE verify");
    uint8_t got_sha[32];
    tls_sha256_final(&dl.sha, got_sha);

    if (!tls_ct_memeq(got_sha, m.sha256, 32)) {
        CloseHandle(hf);
        delete_stage_file();
        emit_err("hash", "The download didn't match its checksum, so it was deleted. Nothing on "
                         "this PC changed.");
        return 1;
    }

    /* Check FAT32 boot sector signature in the staged image. */
    uint8_t bsec[512];
    LARGE_INTEGER zpos;
    zpos.QuadPart = 0;

    DWORD br = 0;
    if (!SetFilePointerEx(hf, zpos, NULL, FILE_BEGIN) ||
        !ReadFile(hf, bsec, sizeof bsec, &br, NULL) || br != sizeof bsec || bsec[510] != 0x55 ||
        bsec[511] != 0xAA || memcmp(bsec + 82, "FAT32   ", 8) != 0) {
        CloseHandle(hf);
        delete_stage_file();
        emit_err("hash", "The downloaded system image is not a valid PetraOS FAT32 image. Nothing "
                         "on this PC changed.");
        return 1;
    }

    if (!SetFilePointerEx(hf, zpos, NULL, FILE_BEGIN)) {
        CloseHandle(hf);
        delete_stage_file();
        emit_err("io", "Failed to seek staged update file. Nothing on this PC changed.");
        return 1;
    }

    /* Phase 3: Write to unused system partition, flush, and read back full SHA-256. */
    emit_line("PHASE copy");

    uint8_t *buf =
        (uint8_t *)VirtualAlloc(NULL, IO_CHUNK, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!buf) {
        CloseHandle(hf);
        delete_stage_file();
        emit_err("io", "Out of memory while copying update.");
        return 1;
    }

    uint64_t off = 0;
    DWORD last_ms = GetTickCount();
    while (off < m.size) {
        if (is_canceled_cb(NULL)) {
            VirtualFree(buf, 0, MEM_RELEASE);
            CloseHandle(hf);
            delete_stage_file();
            emit_line("CANCELED");
            return 3;
        }

        uint64_t take = m.size - off;
        if (take > IO_CHUNK) {
            take = IO_CHUNK;
        }

        DWORD nread = 0;
        if (!ReadFile(hf, buf, (DWORD)take, &nread, NULL) || nread != (DWORD)take) {
            VirtualFree(buf, 0, MEM_RELEASE);
            CloseHandle(hf);
            delete_stage_file();
            emit_err("io", "Failed to read the downloaded update file.");
            return 1;
        }

        ULONGLONG rc = g_fn_write_spare(off, take, buf);
        if (rc != PETRA_UPD_OK) {
            VirtualFree(buf, 0, MEM_RELEASE);
            CloseHandle(hf);
            delete_stage_file();
            emit_err("io", "Failed to write to the spare system partition. Your running system was "
                           "not changed.");
            return 1;
        }

        off += take;

        DWORD now = GetTickCount();
        if (off == m.size || now - last_ms >= 250u) {
            last_ms = now;
            /* Report 0..50% for write, 50..100% for read-back verify. */
            printf("PROGRESS copy %llu %llu\n", (unsigned long long)(off / 2),
                   (unsigned long long)m.size);
            fflush(stdout);
        }
    }

    CloseHandle(hf);
    delete_stage_file();

    if (g_fn_flush_spare() != PETRA_UPD_OK) {
        VirtualFree(buf, 0, MEM_RELEASE);
        emit_err(
            "io",
            "Failed to flush the spare system partition. Your running system was not changed.");
        return 1;
    }

    /* Read back every byte from the spare partition and verify SHA-256 before committing State. */
    TlsSha256 rb_sha;
    tls_sha256_init(&rb_sha);
    off = 0;
    while (off < m.size) {
        if (is_canceled_cb(NULL)) {
            VirtualFree(buf, 0, MEM_RELEASE);
            emit_line("CANCELED");
            return 3;
        }

        uint64_t take = m.size - off;
        if (take > IO_CHUNK) {
            take = IO_CHUNK;
        }

        if (g_fn_read_spare(off, take, buf) != PETRA_UPD_OK) {
            VirtualFree(buf, 0, MEM_RELEASE);
            emit_err("io", "Failed to read back the spare system partition.");
            return 1;
        }

        tls_sha256_update(&rb_sha, buf, (size_t)take);
        off += take;

        DWORD now = GetTickCount();
        if (off == m.size || now - last_ms >= 250u) {
            last_ms = now;
            printf("PROGRESS copy %llu %llu\n", (unsigned long long)(m.size / 2 + off / 2),
                   (unsigned long long)m.size);
            fflush(stdout);
        }
    }
    VirtualFree(buf, 0, MEM_RELEASE);

    uint8_t rb_digest[32];
    tls_sha256_final(&rb_sha, rb_digest);

    if (!tls_ct_memeq(rb_digest, m.sha256, 32)) {
        emit_err("io", "Read-back verification of the spare system partition failed. Your running "
                       "system was not changed.");
        return 1;
    }

    /* Commit State last: marks spare TRIAL (3 attempts) and sets active_slot = spare. */
    if (g_fn_commit(m.version) != PETRA_UPD_OK) {
        emit_err("io", "Could not update boot state. Your running system was not changed.");
        return 1;
    }

    printf("READY %s\n", m.version);
    fflush(stdout);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        emit_err("inval", "usage: updater <check|install> [--current <ver>]");
        return 2;
    }

    if (!load_kernel_apis()) {
        emit_err("denied", "Updater kernel service is not available.");
        return 2;
    }

    const char *cmd = argv[1];
    const char *feed_url = DEFAULT_GITHUB_API;
    const char *cur_ver = NULL;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--current") == 0 && i + 1 < argc) {
            cur_ver = argv[++i];
        } else if (strcmp(argv[i], "--cancel-file") == 0 && i + 1 < argc) {
            g_cancel_file = argv[++i];
        }

#ifdef PETRA_UPDATE_TEST_PUBKEY_HEADER
        else if (strcmp(argv[i], "--feed") == 0 && i + 1 < argc) {
            feed_url = argv[++i];
        }
#endif
    }

    WSADATA wsa;

    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        emit_err("network", "Could not initialize networking.");
        return 1;
    }

    int rc = 2;

    if (strcmp(cmd, "check") == 0) {
        rc = cmd_check(feed_url, cur_ver);
    } else if (strcmp(cmd, "install") == 0) {
        rc = cmd_install(feed_url, cur_ver);
    } else {
        emit_err("inval", "unknown updater command");
    }

    WSACleanup();
    return rc;
}

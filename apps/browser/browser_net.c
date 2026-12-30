/* browser_net.c - HTTP/1.1 + HTTPS/TLS client, URL utilities, gzip/deflate
 * decompressor, session cookies, and base64 decoder for Petra Browser.
 */
#define _CRT_SECURE_NO_WARNINGS
#include "browser_net.h"
#include <winhttp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#define ZLIB_CM_DEFLATE 8

/* ------------------------------------------------------------------ helpers */

static void scpy_n(char *dst, const char *src, size_t cap)
{
    size_t n;

    if (!cap) {
        return;
    }

    if (!src) {
        dst[0] = 0;
        return;
    }

    n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
    }

    memcpy(dst, src, n);
    dst[n] = 0;
}

int bnet_ch_lo(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

int bnet_str_ieq(const char *a, const char *b)
{
    for (;; a++, b++) {
        int ca = bnet_ch_lo((unsigned char)*a), cb = bnet_ch_lo((unsigned char)*b);
        if (ca != cb) {
            return 0;
        }

        if (!ca) {
            return 1;
        }
    }
}

int bnet_str_iprefix(const char *s, const char *p)
{
    for (; *p; s++, p++) {
        if (bnet_ch_lo((unsigned char)*s) != bnet_ch_lo((unsigned char)*p) || !*s) {
            return 0;
        }
    }
    return 1;
}

int bnet_str_icontains(const char *hay, const char *needle)
{
    size_t nl = strlen(needle);
    if (!nl) {
        return 1;
    }

    for (; *hay; hay++) {
        size_t i;
        for (i = 0; i < nl && hay[i]; i++) {
            if (bnet_ch_lo((unsigned char)hay[i]) != bnet_ch_lo((unsigned char)needle[i])) {
                break;
            }
        }

        if (i == nl) {
            return 1;
        }
    }
    return 0;
}

double bnet_now_ms(void)
{
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c);
    QueryPerformanceFrequency(&f);
    return f.QuadPart ? (double)c.QuadPart * 1000.0 / (double)f.QuadPart : 0.0;
}

const char *bnet_wsa_name(int e)
{
    switch (e) {
    case WSAECONNREFUSED: return "WSAECONNREFUSED";
    case WSAECONNRESET: return "WSAECONNRESET";
    case WSAETIMEDOUT: return "WSAETIMEDOUT";
    case WSAEHOSTUNREACH: return "WSAEHOSTUNREACH";
    case WSAENETUNREACH: return "WSAENETUNREACH";
    case WSAHOST_NOT_FOUND: return "WSAHOST_NOT_FOUND";
    default: return "WSA_ERROR";
    }
}

int bnet_append_buf(char **buf, size_t *len, size_t *cap, const void *src, size_t n, size_t max_len)
{
    if (!n) {
        return 1;
    }

    if (*len >= max_len) {
        return 0;
    }

    if (n > max_len - *len) {
        n = max_len - *len;
    }

    if (*len + n + 1 > *cap) {
        size_t nc = *cap ? *cap * 2 : 16384;
        while (nc < *len + n + 1) {
            nc *= 2;
        }

        if (nc > max_len + 1) {
            nc = max_len + 1;
        }

        char *nb = (char *)realloc(*buf, nc);
        if (!nb) {
            return 0;
        }

        *buf = nb;
        *cap = nc;
    }

    memcpy(*buf + *len, src, n);
    *len += n;
    (*buf)[*len] = 0;
    return 1;
}

/* ------------------------------------------------------------------ base64 */

static int b64_val(int c)
{
    if (c >= 'A' && c <= 'Z') {
        return c - 'A';
    }

    if (c >= 'a' && c <= 'z') {
        return c - 'a' + 26;
    }

    if (c >= '0' && c <= '9') {
        return c - '0' + 52;
    }

    if (c == '+' || c == '-') {
        return 62;
    }

    if (c == '/' || c == '_') {
        return 63;
    }

    return -1;
}

int bnet_decode_base64(const char *in, size_t in_len, unsigned char **out_buf, size_t *out_len)
{
    size_t cap = (in_len * 3) / 4 + 4;
    unsigned char *out = (unsigned char *)malloc(cap);
    size_t o = 0;
    unsigned acc = 0;
    int bits = 0;

    if (!out) {
        return 0;
    }

    for (size_t i = 0; i < in_len; i++) {
        int c = (unsigned char)in[i];
        if (c == '=') {
            break;
        }

        int v = b64_val(c);
        if (v < 0) {
            continue;
        }

        acc = (acc << 6) | (unsigned)v;
        bits += 6;

        if (bits >= 8) {
            bits -= 8;

            if (o < cap) {
                out[o++] = (unsigned char)((acc >> bits) & 0xFF);
            }
        }
    }
    *out_buf = out;
    *out_len = o;
    return 1;
}

/* ------------------------------------------------------------------ RFC 1951/1952 inflate (gzip /
 * zlib / raw deflate) */

typedef struct InfBits {
    const uint8_t *p, *end;
    uint32_t bitbuf;
    int bitcnt;
} InfBits;

static int inf_need(InfBits *b, int n)
{
    while (b->bitcnt < n) {
        if (b->p >= b->end) {
            return 0;
        }

        b->bitbuf |= (uint32_t)(*b->p++) << b->bitcnt;
        b->bitcnt += 8;
    }
    return 1;
}

static uint32_t inf_take(InfBits *b, int n)
{
    uint32_t v = b->bitbuf & ((1u << n) - 1u);
    b->bitbuf >>= n;
    b->bitcnt -= n;
    return v;
}

typedef struct InfHuff {
    uint16_t count[16];
    uint16_t sym[288];
} InfHuff;

static int inf_build(InfHuff *h, const uint8_t *lens, int n)
{
    uint16_t offs[16];
    int i, left = 1;
    memset(h->count, 0, sizeof h->count);
    for (i = 0; i < n; i++) {
        if (lens[i] > 15) {
            return 0;
        }

        h->count[lens[i]]++;
    }

    if (h->count[0] == (uint16_t)n) {
        return 1;
    }

    for (i = 1; i <= 15; i++) {
        left = (left << 1) - h->count[i];
        if (left < 0) {
            return 0;
        }
    }
    offs[1] = 0;
    for (i = 1; i < 15; i++) {
        offs[i + 1] = (uint16_t)(offs[i] + h->count[i]);
    }
    for (i = 0; i < n; i++) {
        if (lens[i]) {
            h->sym[offs[lens[i]]++] = (uint16_t)i;
        }
    }
    return 1;
}

static int inf_decode(InfBits *b, const InfHuff *h)
{
    int code = 0, first = 0, idx = 0;
    for (int len = 1; len <= 15; len++) {
        if (!inf_need(b, 1)) {
            return -1;
        }

        code |= (int)inf_take(b, 1);

        int cnt = h->count[len];
        if (code - cnt < first) {
            return h->sym[idx + (code - first)];
        }

        idx += cnt;
        first = (first + cnt) << 1;
        code <<= 1;
    }
    return -1;
}

static int inf_raw(const uint8_t *src, size_t src_len, char **out_p, size_t *out_len_p,
                   size_t max_out)
{
    static const uint16_t lbase[29] = {3,  4,  5,  6,   7,   8,   9,   10,  11, 13,
                                       15, 17, 19, 23,  27,  31,  35,  43,  51, 59,
                                       67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const uint8_t lextra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                       2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const uint16_t dbase[30] = {
        1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
        193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static const uint8_t dextra[30] = {0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                                       6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    static const uint8_t cl_order[19] = {16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
                                         11, 4,  12, 3, 13, 2, 14, 1, 15};

    InfBits b = {src, src + src_len, 0, 0};
    char *out = NULL;
    size_t len = 0, cap = 0;
    int bfinal = 0;

    while (!bfinal) {
        if (!inf_need(&b, 3)) {
            goto fail;
        }

        bfinal = (int)inf_take(&b, 1);

        int btype = (int)inf_take(&b, 2);
        if (btype == 0) {
            /* Stored block */
            b.bitbuf = 0;
            b.bitcnt = 0;

            if ((size_t)(b.end - b.p) < 4) {
                goto fail;
            }

            uint16_t blen = (uint16_t)(b.p[0] | ((uint16_t)b.p[1] << 8));
            uint16_t nlen = (uint16_t)(b.p[2] | ((uint16_t)b.p[3] << 8));
            b.p += 4;

            if ((uint16_t)(blen ^ nlen) != 0xFFFFu || (size_t)(b.end - b.p) < blen) {
                goto fail;
            }

            if (len + blen > max_out) {
                goto fail;
            }

            if (!bnet_append_buf(&out, &len, &cap, b.p, blen, max_out)) {
                goto fail;
            }

            b.p += blen;
        } else if (btype == 1 || btype == 2) {
            InfHuff hl, hd;
            uint8_t lens[320];

            if (btype == 1) {
                int i;
                for (i = 0; i <= 143; i++) {
                    lens[i] = 8;
                }
                for (; i <= 255; i++) {
                    lens[i] = 9;
                }
                for (; i <= 279; i++) {
                    lens[i] = 7;
                }
                for (; i <= 287; i++) {
                    lens[i] = 8;
                }
                inf_build(&hl, lens, 288);
                memset(lens, 5, 32);
                inf_build(&hd, lens, 32);
            } else {
                if (!inf_need(&b, 14)) {
                    goto fail;
                }

                int hlit = (int)inf_take(&b, 5) + 257;
                int hdist = (int)inf_take(&b, 5) + 1;
                int hclen = (int)inf_take(&b, 4) + 4;

                if (hlit > 286 || hdist > 30) {
                    goto fail;
                }

                uint8_t clens[19];
                memset(clens, 0, sizeof clens);
                for (int i = 0; i < hclen; i++) {
                    if (!inf_need(&b, 3)) {
                        goto fail;
                    }

                    clens[cl_order[i]] = (uint8_t)inf_take(&b, 3);
                }
                InfHuff hc;

                if (!inf_build(&hc, clens, 19)) {
                    goto fail;
                }

                int tot = hlit + hdist, idx = 0;
                while (idx < tot) {
                    int s = inf_decode(&b, &hc);
                    if (s < 0) {
                        goto fail;
                    }

                    if (s < 16) {
                        lens[idx++] = (uint8_t)s;
                    } else {
                        uint8_t val = 0;
                        int rep = 0;

                        if (s == 16) {
                            if (idx == 0 || !inf_need(&b, 2)) {
                                goto fail;
                            }

                            val = lens[idx - 1];
                            rep = 3 + (int)inf_take(&b, 2);
                        } else if (s == 17) {
                            if (!inf_need(&b, 3)) {
                                goto fail;
                            }

                            rep = 3 + (int)inf_take(&b, 3);
                        } else {
                            if (!inf_need(&b, 7)) {
                                goto fail;
                            }

                            rep = 11 + (int)inf_take(&b, 7);
                        }

                        if (idx + rep > tot) {
                            goto fail;
                        }

                        while (rep--) {
                            lens[idx++] = val;
                        }
                    }
                }

                if (!inf_build(&hl, lens, hlit) || !inf_build(&hd, lens + hlit, hdist)) {
                    goto fail;
                }
            }

            for (;;) {
                int sym = inf_decode(&b, &hl);
                if (sym < 0) {
                    goto fail;
                }

                if (sym < 256) {
                    uint8_t ch = (uint8_t)sym;

                    if (len >= max_out) {
                        goto fail;
                    }

                    if (!bnet_append_buf(&out, &len, &cap, &ch, 1, max_out)) {
                        goto fail;
                    }
                } else if (sym == 256) {
                    break;
                } else {
                    int li = sym - 257;
                    if (li < 0 || li >= 29) {
                        goto fail;
                    }

                    int ml = lbase[li];

                    if (lextra[li]) {
                        if (!inf_need(&b, lextra[li])) {
                            goto fail;
                        }

                        ml += (int)inf_take(&b, lextra[li]);
                    }

                    int ds = inf_decode(&b, &hd);
                    if (ds < 0 || ds >= 30) {
                        goto fail;
                    }

                    int dist = dbase[ds];

                    if (dextra[ds]) {
                        if (!inf_need(&b, dextra[ds])) {
                            goto fail;
                        }

                        dist += (int)inf_take(&b, dextra[ds]);
                    }

                    if ((size_t)dist > len || len + (size_t)ml > max_out) {
                        goto fail;
                    }

                    if (len + (size_t)ml + 1 > cap) {
                        size_t nc = cap ? cap * 2 : 16384;
                        while (nc < len + (size_t)ml + 1) {
                            nc *= 2;
                        }

                        if (nc > max_out + 1) {
                            nc = max_out + 1;
                        }

                        char *nb = (char *)realloc(out, nc);
                        if (!nb) {
                            goto fail;
                        }

                        out = nb;
                        cap = nc;
                    }

                    for (int k = 0; k < ml; k++) {
                        out[len + (size_t)k] = out[len + (size_t)k - (size_t)dist];
                    }
                    len += (size_t)ml;
                    out[len] = 0;
                }
            }
        } else {
            goto fail;
        }
    }

    if (!out) {
        out = (char *)calloc(1, 1);
        if (!out) {
            return 0;
        }
    }

    *out_p = out;
    *out_len_p = len;
    return 1;
fail:
    free(out);
    return 0;
}

static int inflate_content(const char *enc, const uint8_t *src, size_t n, char **out_p,
                           size_t *out_len_p, size_t max_out)
{
    if (bnet_str_icontains(enc, "gzip")) {
        /* RFC 1952 gzip header */
        if (n < 18 || src[0] != 0x1F || src[1] != 0x8B || src[2] != ZLIB_CM_DEFLATE) {
            return 0;
        }

        uint8_t flg = src[3];
        size_t pos = 10;

        if (flg & 0x04) {
            if (pos + 2 > n) {
                return 0;
            }

            size_t xl = (size_t)src[pos] | ((size_t)src[pos + 1] << 8);
            pos += 2 + xl;
        }

        if (flg & 0x08) {
            while (pos < n && src[pos]) {
                pos++;
            }
            pos++;
        }

        if (flg & 0x10) {
            while (pos < n && src[pos]) {
                pos++;
            }
            pos++;
        }

        if (flg & 0x02) {
            pos += 2;
        }

        if (pos + 8 > n) {
            return 0;
        }

        return inf_raw(src + pos, n - pos - 8, out_p, out_len_p, max_out);
    }

    if (bnet_str_icontains(enc, "deflate")) {
        /* Try zlib wrapper first if valid header, else raw deflate */
        if (n >= 6 && (src[0] & 0x0F) == ZLIB_CM_DEFLATE &&
            (((unsigned)src[0] << 8) | src[1]) % 31 == 0) {
            size_t pos = (src[1] & 0x20) ? 6 : 2;
            if (pos + 4 <= n && inf_raw(src + pos, n - pos - 4, out_p, out_len_p, max_out)) {
                return 1;
            }
        }

        return inf_raw(src, n, out_p, out_len_p, max_out);
    }

    return 0;
}

/* ------------------------------------------------------------------ URL parsing */

void bnet_normalize_path(char *path)
{
    char query[BNET_MAX_URL];

    char *q = strchr(path, '?');
    if (q) {
        scpy_n(query, q, sizeof query);
        *q = 0;
    } else {
        query[0] = 0;
    }

    char segs[64][256];
    int nsegs = 0, trailing = 0;

    const char *p = path;
    if (*p == '/') {
        p++;
    }

    while (*p) {
        const char *s = p;
        while (*p && *p != '/') {
            p++;
        }
        size_t sl = (size_t)(p - s);
        trailing = (*p == '/');

        if (*p == '/') {
            p++;
        }

        if (sl == 0 || (sl == 1 && s[0] == '.')) {
            continue;
        }

        if (sl == 2 && s[0] == '.' && s[1] == '.') {
            if (nsegs > 0) {
                nsegs--;
            }

            continue;
        }

        if (nsegs < 64) {
            if (sl >= sizeof segs[0]) {
                sl = sizeof segs[0] - 1;
            }

            memcpy(segs[nsegs], s, sl);
            segs[nsegs][sl] = 0;
            nsegs++;
        }
    }
    char out[BNET_MAX_URL + 2];
    size_t o = 0;
    out[o++] = '/';
    for (int i = 0; i < nsegs; i++) {
        size_t sl = strlen(segs[i]);
        if (o + sl + 2 >= sizeof out) {
            break;
        }

        memcpy(out + o, segs[i], sl);
        o += sl;

        if (i + 1 < nsegs || trailing) {
            out[o++] = '/';
        }
    }
    out[o] = 0;

    if (query[0]) {
        size_t ql = strlen(query);
        if (o + ql < sizeof out) {
            memcpy(out + o, query, ql);
            o += ql;
            out[o] = 0;
        }
    }

    scpy_n(path, out, BNET_MAX_URL + 2);
}

void bnet_split_fragment(const char *url, char *base_out, size_t base_cap, char *frag_out,
                         size_t frag_cap)
{
    const char *hash = url ? strchr(url, '#') : NULL;
    if (hash) {
        size_t bl = (size_t)(hash - url);

        if (base_out && base_cap) {
            if (bl >= base_cap) {
                bl = base_cap - 1;
            }

            memcpy(base_out, url, bl);
            base_out[bl] = 0;
        }

        if (frag_out && frag_cap) {
            scpy_n(frag_out, hash + 1, frag_cap);
        }
    } else {
        if (base_out && base_cap) {
            scpy_n(base_out, url ? url : "", base_cap);
        }

        if (frag_out && frag_cap) {
            frag_out[0] = 0;
        }
    }
}

int bnet_parse_url(const char *raw, BUrl *u, char *err, size_t err_cap)
{
    const char *p, *h_end, *path_start;
    memset(u, 0, sizeof *u);

    if (!raw || !raw[0]) {
        if (err) {
            snprintf(err, err_cap, "Empty URL");
        }

        return 0;
    }

    if (bnet_str_iprefix(raw, "https://")) {
        u->is_https = 1;
        u->port = INTERNET_DEFAULT_HTTPS_PORT;
        p = raw + 8;
    } else if (bnet_str_iprefix(raw, "http://")) {
        u->is_https = 0;
        u->port = INTERNET_DEFAULT_HTTP_PORT;
        p = raw + 7;
    } else {
        if (err) {
            snprintf(err, err_cap, "Unsupported URL scheme (use http:// or https://)");
        }

        return 0;
    }

    if (*p == '[') {
        if (err) {
            snprintf(err, err_cap, "IPv6 addresses are not supported");
        }

        return 0;
    }

    h_end = p;
    while (*h_end && *h_end != '/' && *h_end != '?' && *h_end != '#' && *h_end != ':') {
        h_end++;
    }

    size_t hl = (size_t)(h_end - p);
    if (hl == 0 || hl >= sizeof u->host) {
        if (err) {
            snprintf(err, err_cap, "Invalid hostname in URL");
        }

        return 0;
    }

    for (size_t i = 0; i < hl; i++) {
        u->host[i] = (char)bnet_ch_lo((unsigned char)p[i]);
    }
    u->host[hl] = 0;

    if (*h_end == ':') {
        unsigned long port = 0;

        const char *pp = h_end + 1;
        if (*pp < '0' || *pp > '9') {
            if (err) {
                snprintf(err, err_cap, "Invalid port number in URL");
            }

            return 0;
        }

        while (*pp >= '0' && *pp <= '9') {
            port = port * 10 + (unsigned long)(*pp - '0');
            if (port > 65535) {
                if (err) {
                    snprintf(err, err_cap, "Port out of range");
                }

                return 0;
            }

            pp++;
        }

        if (port == 0 || (*pp && *pp != '/' && *pp != '?' && *pp != '#')) {
            if (err) {
                snprintf(err, err_cap, "Invalid port in URL");
            }

            return 0;
        }

        u->port = (unsigned short)port;
        path_start = pp;
    } else {
        path_start = h_end;
    }

    size_t o = 0;

    if (!*path_start || *path_start == '#') {
        u->path[o++] = '/';
    } else {
        if (*path_start == '?') {
            u->path[o++] = '/';
        }

        for (; *path_start && *path_start != '#'; path_start++) {
            unsigned char ch = (unsigned char)*path_start;
            if (ch == ' ' || ch >= 0x7F || ch < 0x20) {
                if (o + 3 >= sizeof u->path) {
                    break;
                }

                static const char hex[] = "0123456789ABCDEF";
                u->path[o++] = '%';
                u->path[o++] = hex[ch >> 4];
                u->path[o++] = hex[ch & 15];
            } else {
                if (o + 1 >= sizeof u->path) {
                    break;
                }

                u->path[o++] = (char)ch;
            }
        }
    }

    u->path[o] = 0;

    if (*path_start == '#') {
        scpy_n(u->fragment, path_start + 1, sizeof u->fragment);
    }

    bnet_normalize_path(u->path);
    return 1;
}

void bnet_format_url(const BUrl *u, char *out, size_t cap, int include_fragment)
{
    const char *scheme = u->is_https ? "https" : "http";
    unsigned short def_port =
        u->is_https ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT;
    char frag[260] = "";

    if (include_fragment && u->fragment[0]) {
        snprintf(frag, sizeof frag, "#%s", u->fragment);
    }

    if (u->port == def_port) {
        snprintf(out, cap, "%s://%s%s%s", scheme, u->host, u->path, frag);
    } else {
        snprintf(out, cap, "%s://%s:%u%s%s", scheme, u->host, (unsigned)u->port, u->path, frag);
    }
}

void bnet_canon_url(const char *in, char *out, size_t cap)
{
    BUrl u;

    if (bnet_parse_url(in, &u, NULL, 0)) {
        bnet_format_url(&u, out, cap, 1);
    } else {
        scpy_n(out, in, cap);
    }
}

void bnet_resolve_rel_url(const char *base, const char *rel, char *out, size_t cap)
{
    while (*rel == ' ' || *rel == '\t' || *rel == '\r' || *rel == '\n') {
        rel++;
    }

    if (!rel[0]) {
        out[0] = 0;
        return;
    }

    if (bnet_str_iprefix(rel, "http://") || bnet_str_iprefix(rel, "https://")) {
        bnet_canon_url(rel, out, cap);
        return;
    }

    if (bnet_str_iprefix(rel, "about:") || bnet_str_iprefix(rel, "data:")) {
        scpy_n(out, rel, cap);
        return;
    }

    if (bnet_str_iprefix(rel, "javascript:") || bnet_str_iprefix(rel, "mailto:")) {
        out[0] = 0;
        return;
    }

    if (rel[0] == '#') {
        /* Keep fragment relative to base URL */
        char base_no_frag[BNET_MAX_URL];
        bnet_split_fragment(base, base_no_frag, sizeof base_no_frag, NULL, 0);

        if (rel[1] == 0) {
            out[0] = 0;
            return;
        }

        snprintf(out, cap, "%s%s", base_no_frag, rel);
        return;
    }

    BUrl bu;

    if (!bnet_parse_url(base, &bu, NULL, 0)) {
        out[0] = 0;
        return;
    }

    if (rel[0] == '/' && rel[1] == '/') {
        char tmp[BNET_MAX_URL];
        snprintf(tmp, sizeof tmp, "%s:%s", bu.is_https ? "https" : "http", rel);
        bnet_canon_url(tmp, out, cap);
        return;
    }

    char frag[256] = "";
    char rel_clean[BNET_MAX_URL];
    bnet_split_fragment(rel, rel_clean, sizeof rel_clean, frag, sizeof frag);

    char combined[BNET_MAX_URL + 2];

    if (rel_clean[0] == '/') {
        scpy_n(combined, rel_clean, sizeof combined);
    } else if (rel_clean[0] == '?') {
        char bp[BNET_MAX_URL];
        scpy_n(bp, bu.path, sizeof bp);

        char *q = strchr(bp, '?');
        if (q) {
            *q = 0;
        }

        snprintf(combined, sizeof combined, "%s%s", bp, rel_clean);
    } else {
        char bp[BNET_MAX_URL];
        scpy_n(bp, bu.path, sizeof bp);

        char *q = strchr(bp, '?');
        if (q) {
            *q = 0;
        }

        char *sl = strrchr(bp, '/');
        if (sl) {
            sl[1] = 0;
        } else {
            scpy_n(bp, "/", sizeof bp);
        }

        snprintf(combined, sizeof combined, "%s%s", bp, rel_clean);
    }

    scpy_n(bu.path, combined, sizeof bu.path);
    scpy_n(bu.fragment, frag, sizeof bu.fragment);
    bnet_normalize_path(bu.path);
    bnet_format_url(&bu, out, cap, 1);
}

void bnet_url_encode(const char *in, char *out, size_t cap)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    for (; *in && o + 4 < cap; in++) {
        unsigned char c = (unsigned char)*in;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out[o++] = (char)c;
        } else if (c == ' ') {
            out[o++] = '+';
        } else {
            out[o++] = '%';
            out[o++] = hex[c >> 4];
            out[o++] = hex[c & 15];
        }
    }
    out[o] = 0;
}

/* ------------------------------------------------------------------ session cookie jar */

#define MAX_COOKIES 64

typedef struct Cookie {
    int used;
    char host[128];
    char path[128];
    char name[96];
    char val[256];
    int secure;
    int subdomains;
} Cookie;

static SRWLOCK g_cookie_lock = SRWLOCK_INIT;
static Cookie g_cookies[MAX_COOKIES];

void bnet_cookies_clear(void)
{
    AcquireSRWLockExclusive(&g_cookie_lock);
    memset(g_cookies, 0, sizeof g_cookies);
    ReleaseSRWLockExclusive(&g_cookie_lock);
}

static int cookie_host_match(const Cookie *c, const char *host)
{
    if (bnet_str_ieq(c->host, host)) {
        return 1;
    }

    if (!c->subdomains) {
        return 0;
    }

    size_t hl = strlen(host), cl = strlen(c->host);
    if (hl > cl && host[hl - cl - 1] == '.' && bnet_str_ieq(host + hl - cl, c->host)) {
        return 1;
    }

    return 0;
}

static int cookie_path_match(const Cookie *c, const char *path)
{
    size_t pl = strlen(c->path);
    if (!pl || (pl == 1 && c->path[0] == '/')) {
        return 1;
    }

    if (strncmp(path, c->path, pl) != 0) {
        return 0;
    }

    return path[pl] == 0 || path[pl] == '/' || path[pl] == '?' || c->path[pl - 1] == '/';
}

static void cookie_store(const BUrl *u, const char *hdr)
{
    while (*hdr == ' ' || *hdr == '\t') {
        hdr++;
    }
    const char *eq = strchr(hdr, '=');

    const char *semi = strchr(hdr, ';');
    if (!eq || (semi && eq > semi)) {
        return;
    }

    size_t nl = (size_t)(eq - hdr);
    while (nl > 0 && (hdr[nl - 1] == ' ' || hdr[nl - 1] == '\t')) {
        nl--;
    }

    if (nl == 0 || nl >= sizeof g_cookies[0].name) {
        return;
    }

    const char *vs = eq + 1;
    const char *ve = semi ? semi : vs + strlen(vs);
    while (vs < ve && (*vs == ' ' || *vs == '\t')) {
        vs++;
    }
    while (ve > vs && (ve[-1] == ' ' || ve[-1] == '\t')) {
        ve--;
    }

    size_t vl = (size_t)(ve - vs);
    if (vl >= sizeof g_cookies[0].val) {
        return;
    }

    Cookie nc;
    memset(&nc, 0, sizeof nc);
    nc.used = 1;
    scpy_n(nc.host, u->host, sizeof nc.host);
    scpy_n(nc.path, "/", sizeof nc.path);
    memcpy(nc.name, hdr, nl);
    nc.name[nl] = 0;
    memcpy(nc.val, vs, vl);
    nc.val[vl] = 0;
    int del = 0;

    for (const char *p = semi; p && *p;) {
        while (*p == ';' || *p == ' ' || *p == '\t') {
            p++;
        }

        if (!*p) {
            break;
        }

        const char *e = strchr(p, ';');
        size_t al = e ? (size_t)(e - p) : strlen(p);
        while (al > 0 && (p[al - 1] == ' ' || p[al - 1] == '\t')) {
            al--;
        }
        char attr[160];

        if (al >= sizeof attr) {
            al = sizeof attr - 1;
        }

        memcpy(attr, p, al);
        attr[al] = 0;

        if (bnet_str_ieq(attr, "secure")) {
            nc.secure = 1;
        } else if (bnet_str_iprefix(attr, "path=")) {
            if (attr[5] == '/') {
                scpy_n(nc.path, attr + 5, sizeof nc.path);
            }
        } else if (bnet_str_iprefix(attr, "domain=")) {
            const char *d = attr + 7;
            if (*d == '.') {
                d++;
            }

            if (d[0] &&
                (bnet_str_ieq(d, u->host) ||
                 (strlen(u->host) > strlen(d) && u->host[strlen(u->host) - strlen(d) - 1] == '.' &&
                  bnet_str_ieq(u->host + strlen(u->host) - strlen(d), d)))) {
                scpy_n(nc.host, d, sizeof nc.host);
                nc.subdomains = 1;
            }
        } else if (bnet_str_iprefix(attr, "max-age=")) {
            if (atoi(attr + 8) <= 0) {
                del = 1;
            }
        }

        p = e;
    }

    AcquireSRWLockExclusive(&g_cookie_lock);
    int slot = -1;
    for (int i = 0; i < MAX_COOKIES; i++) {
        if (g_cookies[i].used && bnet_str_ieq(g_cookies[i].host, nc.host) &&
            strcmp(g_cookies[i].path, nc.path) == 0 && strcmp(g_cookies[i].name, nc.name) == 0) {
            slot = i;
            break;
        }

        if (!g_cookies[i].used && slot < 0) {
            slot = i;
        }
    }

    if (del) {
        if (slot >= 0 && g_cookies[slot].used) {
            g_cookies[slot].used = 0;
        }
    } else {
        if (slot < 0) {
            slot = 0;
        }

        g_cookies[slot] = nc;
    }

    ReleaseSRWLockExclusive(&g_cookie_lock);
}

static void cookie_build_header(const BUrl *u, char *out, size_t cap)
{
    size_t o = 0;
    out[0] = 0;
    AcquireSRWLockShared(&g_cookie_lock);
    for (int i = 0; i < MAX_COOKIES; i++) {
        const Cookie *c = &g_cookies[i];
        if (!c->used) {
            continue;
        }

        if (c->secure && !u->is_https) {
            continue;
        }

        if (!cookie_host_match(c, u->host) || !cookie_path_match(c, u->path)) {
            continue;
        }

        int n = snprintf(out + o, cap - o, "%s%s=%s", o ? "; " : "", c->name, c->val);
        if (n <= 0 || o + (size_t)n >= cap) {
            break;
        }

        o += (size_t)n;
    }
    ReleaseSRWLockShared(&g_cookie_lock);
}

/* ------------------------------------------------------------------ stream reader (TCP or TLS) */

typedef struct NetStream {
    SOCKET s;
    TlsConn *tls;
    char buf[16384];
    int pos, len;
    int eof, err;
    char err_msg[256];
    const FetchOpts *opts;
} NetStream;

static int is_canceled(const FetchOpts *opts)
{
    return opts && opts->is_canceled && opts->is_canceled(opts->cancel_ctx);
}

static void report_status(const FetchOpts *opts, const char *msg, int pct)
{
    if (opts && opts->on_status) {
        opts->on_status(opts->status_ctx, msg, pct);
    }
}

static int ns_fill(NetStream *ns)
{
    if (ns->eof || ns->err) {
        return 0;
    }

    if (is_canceled(ns->opts)) {
        ns->err = 1;
        return 0;
    }

    if (ns->tls) {
        int r = tls_read(ns->tls, ns->buf, (int)sizeof ns->buf, ns->err_msg, sizeof ns->err_msg);
        if (r > 0) {
            ns->pos = 0;
            ns->len = r;
            return 1;
        }

        if (r == 0) {
            ns->eof = 1;
            return 0;
        }

        ns->err = 1;
        return 0;
    }

    double t0 = bnet_now_ms();
    for (;;) {
        if (is_canceled(ns->opts)) {
            ns->err = 1;
            return 0;
        }

        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(ns->s, &rfds);
        struct timeval tv = {0, 250000};

        int sel = select(0, &rfds, NULL, NULL, &tv);
        if (sel > 0) {
            break;
        }

        if (sel < 0) {
            snprintf(ns->err_msg, sizeof ns->err_msg, "select failed (%s)",
                     bnet_wsa_name(WSAGetLastError()));
            ns->err = 1;
            return 0;
        }

        if (bnet_now_ms() - t0 > (double)BNET_TIMEOUT_S * 1000.0) {
            snprintf(ns->err_msg, sizeof ns->err_msg, "Receive timed out (%ds)", BNET_TIMEOUT_S);
            ns->err = 1;
            return 0;
        }
    }

    int r = recv(ns->s, ns->buf, (int)sizeof ns->buf, 0);
    if (r > 0) {
        ns->pos = 0;
        ns->len = r;
        return 1;
    }

    if (r == 0) {
        ns->eof = 1;
        return 0;
    }

    snprintf(ns->err_msg, sizeof ns->err_msg, "recv failed (%s)", bnet_wsa_name(WSAGetLastError()));
    ns->err = 1;
    return 0;
}

static int ns_byte(NetStream *ns)
{
    if (ns->pos >= ns->len && !ns_fill(ns)) {
        return -1;
    }

    return (unsigned char)ns->buf[ns->pos++];
}

static int ns_readline(NetStream *ns, char *out, size_t cap)
{
    size_t n = 0;
    for (;;) {
        int c = ns_byte(ns);
        if (c < 0) {
            return n > 0 ? (int)n : -1;
        }

        if (c == '\n') {
            if (n > 0 && out[n - 1] == '\r') {
                n--;
            }

            out[n] = 0;
            return (int)n;
        }

        if (n + 1 < cap) {
            out[n++] = (char)c;
        }
    }
}

static int ns_send_all(NetStream *ns, const char *data, size_t len)
{
    if (ns->tls) {
        int r = tls_write(ns->tls, data, (int)len, ns->err_msg, sizeof ns->err_msg);
        return r == (int)len;
    }

    size_t off = 0;
    double t0 = bnet_now_ms();
    while (off < len) {
        if (is_canceled(ns->opts)) {
            return 0;
        }

        int r = send(ns->s, data + off, (int)(len - off), 0);
        if (r > 0) {
            off += (size_t)r;
            continue;
        }

        int we = WSAGetLastError();
        if (r < 0 && we == WSAEWOULDBLOCK) {
            fd_set wfds;
            FD_ZERO(&wfds);
            FD_SET(ns->s, &wfds);
            struct timeval tv = {0, 200000};
            select(0, NULL, &wfds, NULL, &tv);

            if (bnet_now_ms() - t0 > (double)BNET_TIMEOUT_S * 1000.0) {
                return 0;
            }

            continue;
        }

        return 0;
    }
    return 1;
}

static SOCKET connect_with_cancel(const char *host, unsigned short port, const FetchOpts *opts,
                                  char *err, size_t err_cap)
{
    struct addrinfo hints, *res = NULL, *ai;
    char port_s[16];
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(port_s, sizeof port_s, "%u", (unsigned)port);

    char msg[300];
    snprintf(msg, sizeof msg, "Resolving %s...", host);
    report_status(opts, msg, 10);

    int ga = getaddrinfo(host, port_s, &hints, &res);
    if (ga != 0 || !res) {
        snprintf(err, err_cap, "DNS lookup failed: host '%s' not found", host);
        return INVALID_SOCKET;
    }

    if (is_canceled(opts)) {
        freeaddrinfo(res);
        return INVALID_SOCKET;
    }

    SOCKET sock = INVALID_SOCKET;
    int last_err = 0;
    for (ai = res; ai; ai = ai->ai_next) {
        if (is_canceled(opts)) {
            break;
        }

        struct sockaddr_in *sin = (struct sockaddr_in *)ai->ai_addr;
        unsigned char *b = (unsigned char *)&sin->sin_addr;
        snprintf(msg, sizeof msg, "Connecting to %s (%u.%u.%u.%u:%u)...", host, b[0], b[1], b[2],
                 b[3], (unsigned)port);
        report_status(opts, msg, 20);

        sock = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (sock == INVALID_SOCKET) {
            last_err = WSAGetLastError();
            continue;
        }

        /* The TLS handshake and the request are several small writes; without TCP_NODELAY
         * each one waits for the acknowledgement of the previous one. */
        int nodelay = 1;
        setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, (const char *)&nodelay, sizeof nodelay);
        u_long nb = 1;
        ioctlsocket(sock, FIONBIO, &nb);

        int rc = connect(sock, ai->ai_addr, (int)ai->ai_addrlen);
        if (rc == 0) {
            nb = 0;
            ioctlsocket(sock, FIONBIO, &nb);
            break;
        }

        int we = WSAGetLastError();
        if (we != WSAEWOULDBLOCK && we != WSAEINPROGRESS) {
            last_err = we;
            closesocket(sock);
            sock = INVALID_SOCKET;
            continue;
        }

        double t0 = bnet_now_ms();
        int connected = 0;
        for (;;) {
            if (is_canceled(opts)) {
                closesocket(sock);
                sock = INVALID_SOCKET;
                break;
            }

            fd_set wfds, efds;
            FD_ZERO(&wfds);
            FD_ZERO(&efds);
            FD_SET(sock, &wfds);
            FD_SET(sock, &efds);
            struct timeval tv = {0, 250000};

            int sel = select(0, NULL, &wfds, &efds, &tv);
            if (sel > 0) {
                int soerr = 0, slen = (int)sizeof soerr;
                getsockopt(sock, SOL_SOCKET, SO_ERROR, (char *)&soerr, &slen);

                if (soerr == 0 && FD_ISSET(sock, &wfds)) {
                    connected = 1;
                } else {
                    last_err = soerr ? soerr : WSAECONNREFUSED;
                }

                break;
            }

            if (sel < 0) {
                last_err = WSAGetLastError();
                break;
            }

            if (bnet_now_ms() - t0 > (double)BNET_TIMEOUT_S * 1000.0) {
                last_err = WSAETIMEDOUT;
                break;
            }
        }

        if (connected) {
            nb = 0;
            ioctlsocket(sock, FIONBIO, &nb);
            break;
        }

        if (sock != INVALID_SOCKET) {
            closesocket(sock);
            sock = INVALID_SOCKET;
        }
    }
    freeaddrinfo(res);

    if (sock == INVALID_SOCKET && !is_canceled(opts)) {
        snprintf(err, err_cap, "Could not connect to %s:%u (%s)", host, (unsigned)port,
                 bnet_wsa_name(last_err));
    }

    return sock;
}

/* ------------------------------------------------------------------ servers that limit requests */

#define PAUSE_HOSTS     16
#define PAUSE_DEFAULT_S 60 /* the server gives no number of seconds */
#define PAUSE_MAX_S     3600

/* Servers that answered 429 (or 503 with Retry-After). Until until_ms the files of a page
 * (images, style sheets) are not requested from them; a page the user opens is. */
static SRWLOCK g_pause_lock = SRWLOCK_INIT;
static struct {
    char host[256];
    unsigned short port;
    double until_ms;
} g_pause[PAUSE_HOSTS];

static void pause_set(const BUrl *u, const char *retry_after)
{
    int s = atoi(retry_after); /* 0 for a date */
    if (s <= 0) {
        s = PAUSE_DEFAULT_S;
    }

    if (s > PAUSE_MAX_S) {
        s = PAUSE_MAX_S;
    }

    AcquireSRWLockExclusive(&g_pause_lock);
    int slot = 0;
    for (int i = 0; i < PAUSE_HOSTS; i++) {
        if (g_pause[i].port == u->port && bnet_str_ieq(g_pause[i].host, u->host)) {
            slot = i;
            break;
        }

        if (g_pause[i].until_ms < g_pause[slot].until_ms) {
            slot = i;
        }
    }
    scpy_n(g_pause[slot].host, u->host, sizeof g_pause[slot].host);
    g_pause[slot].port = u->port;
    g_pause[slot].until_ms = bnet_now_ms() + s * 1000.0;
    ReleaseSRWLockExclusive(&g_pause_lock);
}

/* Seconds until files can be requested from the server of u again; 0 if they can be now. */
static int pause_left(const BUrl *u)
{
    double left = 0.0;
    AcquireSRWLockShared(&g_pause_lock);
    for (int i = 0; i < PAUSE_HOSTS; i++) {
        if (g_pause[i].port == u->port && bnet_str_ieq(g_pause[i].host, u->host)) {
            left = g_pause[i].until_ms - bnet_now_ms();
        }
    }
    ReleaseSRWLockShared(&g_pause_lock);
    return left > 0.0 ? (int)(left / 1000.0) + 1 : 0;
}

/* ------------------------------------------------------------------ connections kept open */

#define POOL_CONNS   8
#define POOL_IDLE_MS 20000.0

/* One server connection. Connections whose response was read completely wait in g_pool for
 * the next request to the same server with the same TLS options. */
typedef struct NetConn {
    SOCKET s;
    TlsConn *tls;
    TlsInfo info;
    int is_https;
    char host[256];
    unsigned short port;
    unsigned tls_flags;
    char ca_path[260];
    double idle_since;
} NetConn;

static SRWLOCK g_pool_lock = SRWLOCK_INIT;
static NetConn *g_pool[POOL_CONNS];

static void conn_close(NetConn *c)
{
    if (!c) {
        return;
    }

    tls_close(c->tls);

    if (c->s != INVALID_SOCKET) {
        closesocket(c->s);
    }

    free(c);
}

static int format_url_origin(const BUrl *u, char *out, size_t cap)
{
    if (!u || !out || !cap || !u->is_https || !u->host[0] || !u->port) {
        return 0;
    }

    snprintf(out, cap, "%s:%u", u->host, (unsigned)u->port);
    for (char *p = out; *p; p++) {
        *p = (char)bnet_ch_lo(*p);
    }
    return 1;
}

int bnet_url_origin(const char *url, char *out, size_t cap)
{
    if (!url || !out || !cap) {
        return 0;
    }

    out[0] = 0;
    BUrl u;

    if (!bnet_parse_url(url, &u, NULL, 0)) {
        return 0;
    }

    return format_url_origin(&u, out, cap);
}

static unsigned effective_tls_flags(const BUrl *u, const FetchOpts *opts)
{
    unsigned flags = opts ? opts->tls_flags : 0;

    if (opts && opts->insecure_origin && opts->insecure_origin[0]) {
        char hp[300];

        if (format_url_origin(u, hp, sizeof hp) && bnet_str_ieq(hp, opts->insecure_origin)) {
            flags |= TLS_OPT_INSECURE;
        }
    }

    return flags;
}

/* Removes and returns a pooled connection that fits (u, opts), or NULL. */
static NetConn *pool_take(const BUrl *u, const FetchOpts *opts)
{
    const char *ca = (opts && opts->ca_path) ? opts->ca_path : "";
    unsigned flags = effective_tls_flags(u, opts);
    for (;;) {
        NetConn *found = NULL, *expired = NULL;
        double now = bnet_now_ms();
        AcquireSRWLockExclusive(&g_pool_lock);
        for (int i = 0; i < POOL_CONNS && !found && !expired; i++) {
            NetConn *c = g_pool[i];
            if (!c) {
                continue;
            }

            if (now - c->idle_since > POOL_IDLE_MS) {
                expired = c;
            } else if (c->port == u->port && c->is_https == u->is_https &&
                       bnet_str_ieq(c->host, u->host) &&
                       (!u->is_https || (c->tls_flags == flags && strcmp(c->ca_path, ca) == 0))) {
                found = c;
            }

            if (found || expired) {
                g_pool[i] = NULL;
            }
        }
        ReleaseSRWLockExclusive(&g_pool_lock);

        if (expired) {
            conn_close(expired);
            continue;
        }

        if (!found) {
            return NULL;
        }

        /* Nothing was requested on it: readable means the server closed it. */
        fd_set rfds;
        struct timeval tv = {0, 0};
        FD_ZERO(&rfds);
        FD_SET(found->s, &rfds);

        if (select(0, &rfds, NULL, NULL, &tv) == 0) {
            if (found->tls) {
                tls_set_cancel(found->tls, opts ? opts->is_canceled : NULL,
                               opts ? opts->cancel_ctx : NULL);
            }

            return found;
        }

        conn_close(found);
    }
}

static void pool_put(NetConn *c)
{
    if (c->tls) {
        tls_set_cancel(c->tls, NULL, NULL);
    }

    c->idle_since = bnet_now_ms();
    AcquireSRWLockExclusive(&g_pool_lock);
    int slot = 0;
    for (int i = 0; i < POOL_CONNS; i++) {
        if (!g_pool[i]) {
            slot = i;
            break;
        }

        if (g_pool[i]->idle_since < g_pool[slot]->idle_since) {
            slot = i;
        }
    }
    NetConn *evicted = g_pool[slot];
    g_pool[slot] = c;
    ReleaseSRWLockExclusive(&g_pool_lock);
    conn_close(evicted);
}

void bnet_close_idle(void)
{
    for (int i = 0; i < POOL_CONNS; i++) {
        AcquireSRWLockExclusive(&g_pool_lock);
        NetConn *c = g_pool[i];
        g_pool[i] = NULL;
        ReleaseSRWLockExclusive(&g_pool_lock);
        conn_close(c);
    }
}

/* Opens a connection for (u, opts). On failure returns NULL with the reason in r. */
static NetConn *conn_open(const BUrl *u, const FetchOpts *opts, FetchResult *r)
{
    NetConn *c = (NetConn *)calloc(1, sizeof *c);
    if (!c) {
        snprintf(r->error, sizeof r->error, "Out of memory");
        return NULL;
    }

    c->is_https = u->is_https;
    scpy_n(c->host, u->host, sizeof c->host);
    c->port = u->port;
    c->tls_flags = effective_tls_flags(u, opts);
    scpy_n(c->ca_path, (opts && opts->ca_path) ? opts->ca_path : "", sizeof c->ca_path);

    c->s = connect_with_cancel(u->host, u->port, opts, r->error, sizeof r->error);
    if (c->s == INVALID_SOCKET) {
        conn_close(c);
        return NULL;
    }

    if (u->is_https) {
        char smsg[300];
        snprintf(smsg, sizeof smsg, "TLS handshake with %s...", u->host);
        report_status(opts, smsg, 35);
        TlsConfig tcfg;
        memset(&tcfg, 0, sizeof tcfg);
        tcfg.flags = c->tls_flags;
        tcfg.timeout_ms = BNET_TIMEOUT_S * 1000;
        tcfg.ca_path = opts ? opts->ca_path : NULL;
        tcfg.alpn = "http/1.1";
        tcfg.is_canceled = opts ? opts->is_canceled : NULL;
        tcfg.cancel_ctx = opts ? opts->cancel_ctx : NULL;

        c->tls = tls_connect(c->s, u->host, &tcfg, &c->info, r->error, sizeof r->error);
        if (!c->tls) {
            r->tls_info = c->info;

            if (c->info.verify_status == TLS_VERIFY_FAILED) {
                r->tls_cert_err = 1;
            }

            conn_close(c);
            return NULL;
        }
    }

    return c;
}

/* Parse simple <meta http-equiv="refresh" content="0;url=..."> (delay <= 2s). */
static int find_meta_refresh(const char *html, size_t len, char *out_url, size_t cap)
{
    size_t scan = len < 8192 ? len : 8192;
    for (size_t i = 0; i + 5 < scan; i++) {
        if (html[i] != '<') {
            continue;
        }

        if (!bnet_str_iprefix(html + i + 1, "meta")) {
            continue;
        }

        size_t j = i + 5;
        while (j < scan && html[j] != '>') {
            j++;
        }

        if (j >= scan) {
            break;
        }

        char tag[512];

        size_t tl = j - i;
        if (tl >= sizeof tag) {
            tl = sizeof tag - 1;
        }

        memcpy(tag, html + i, tl);
        tag[tl] = 0;

        if (!bnet_str_icontains(tag, "refresh")) {
            i = j;
            continue;
        }

        const char *cp = tag;
        while (*cp) {
            if (bnet_str_iprefix(cp, "content=")) {
                cp += 8;
                char q = (*cp == '"' || *cp == '\'') ? *cp++ : 0;
                const char *ce = cp;
                while (*ce && (q ? *ce != q : (*ce != ' ' && *ce != '>'))) {
                    ce++;
                }

                int delay = atoi(cp);
                if (delay > 2) {
                    return 0;
                }

                const char *u = cp;
                while (u < ce && !bnet_str_iprefix(u, "url=")) {
                    u++;
                }

                if (u + 4 < ce) {
                    u += 4;
                    while (u < ce && (*u == ' ' || *u == '\'' || *u == '"')) {
                        u++;
                    }
                    while (ce > u && (ce[-1] == ' ' || ce[-1] == '\'' || ce[-1] == '"')) {
                        ce--;
                    }

                    size_t ul = (size_t)(ce - u);
                    if (ul > 0 && ul < cap) {
                        memcpy(out_url, u, ul);
                        out_url[ul] = 0;
                        return 1;
                    }
                }
            }

            cp++;
        }
        i = j;
    }
    return 0;
}

/* Handle data: URI (e.g. data:image/png;base64,... or data:text/html,...). */
static FetchResult *fetch_data_uri(const char *url, size_t max_body)
{
    FetchResult *r = (FetchResult *)calloc(1, sizeof *r);
    if (!r) {
        return NULL;
    }

    scpy_n(r->final_url, url, sizeof r->final_url);
    const char *p = url + 5;

    const char *comma = strchr(p, ',');
    if (!comma) {
        snprintf(r->error, sizeof r->error, "Malformed data: URI");
        return r;
    }

    int is_b64 = 0;
    char meta[160];

    size_t ml = (size_t)(comma - p);
    if (ml >= sizeof meta) {
        ml = sizeof meta - 1;
    }

    memcpy(meta, p, ml);
    meta[ml] = 0;

    if (ml >= 7 && bnet_str_ieq(meta + ml - 7, ";base64")) {
        is_b64 = 1;
        meta[ml - 7] = 0;
    }

    scpy_n(r->content_type, meta[0] ? meta : "text/plain", sizeof r->content_type);
    const char *payload = comma + 1;
    size_t plen = strlen(payload);

    if (is_b64) {
        unsigned char *dec = NULL;

        size_t dlen = 0;
        if (!bnet_decode_base64(payload, plen, &dec, &dlen) || dlen > max_body) {
            free(dec);
            snprintf(r->error, sizeof r->error, "Failed to decode base64 data: URI");
            return r;
        }

        r->body = (char *)dec;
        r->body_len = dlen;
    } else {
        if (plen > max_body) {
            plen = max_body;
        }

        r->body = (char *)malloc(plen + 1);
        if (!r->body) {
            return r;
        }

        memcpy(r->body, payload, plen);
        r->body[plen] = 0;
        r->body_len = plen;
    }

    r->http_status = 200;
    r->ok = 1;
    return r;
}

/* ------------------------------------------------------------------ main HTTP/HTTPS fetch */

/* Reads a response body: chunked, content_len bytes, or (content_len < 0) up to the end of
 * the connection. Returns 1 if the next response can follow on the same connection. */
static int read_body(NetStream *ns, const FetchOpts *opts, int chunked, long long content_len,
                     size_t max_body, char **body, size_t *blen)
{
    size_t bcap = 0;
    double last_rep = bnet_now_ms();
    char line[4096];
    int complete = 0;

    if (chunked) {
        for (;;) {
            if (is_canceled(opts)) {
                break;
            }

            if (ns_readline(ns, line, sizeof line) < 0) {
                break;
            }

            char *semi = strchr(line, ';');
            if (semi) {
                *semi = 0;
            }

            unsigned long long csz = _strtoui64(line, NULL, 16);
            if (csz == 0) {
                /* Drain trailers */
                int valid = line[0] == '0', ll;
                while ((ll = ns_readline(ns, line, sizeof line)) > 0) {
                }
                complete = valid && ll == 0;
                break;
            }

            unsigned long long rem = csz;
            while (rem > 0) {
                if (ns->pos >= ns->len && !ns_fill(ns)) {
                    break;
                }

                size_t avail = (size_t)(ns->len - ns->pos);
                size_t take = (rem < avail) ? (size_t)rem : avail;

                if (*blen < max_body) {
                    bnet_append_buf(body, blen, &bcap, ns->buf + ns->pos, take, max_body);
                }

                ns->pos += (int)take;
                rem -= take;

                if (bnet_now_ms() - last_rep > 150.0) {
                    char smsg[128];
                    snprintf(smsg, sizeof smsg, "Downloading (%zu KB)...", *blen / 1024);
                    report_status(opts, smsg, 75);
                    last_rep = bnet_now_ms();
                }
            }

            if (rem > 0) {
                break;
            }

            int c1 = ns_byte(ns);
            if (c1 == '\r') {
                ns_byte(ns);
            }
        }
    } else if (content_len >= 0) {
        long long rem = content_len;
        while (rem > 0) {
            if (is_canceled(opts)) {
                break;
            }

            if (ns->pos >= ns->len && !ns_fill(ns)) {
                break;
            }

            size_t avail = (size_t)(ns->len - ns->pos);
            size_t take = ((long long)avail > rem) ? (size_t)rem : avail;

            if (*blen < max_body) {
                bnet_append_buf(body, blen, &bcap, ns->buf + ns->pos, take, max_body);
            }

            ns->pos += (int)take;
            rem -= (long long)take;

            if (bnet_now_ms() - last_rep > 150.0) {
                int pct = content_len > 0 ? 55 + (int)((*blen * 40) / (size_t)content_len) : 75;
                if (pct > 95) {
                    pct = 95;
                }

                char smsg[128];
                snprintf(smsg, sizeof smsg, "Downloading (%zu / %lld KB)...", *blen / 1024,
                         content_len / 1024);
                report_status(opts, smsg, pct);
                last_rep = bnet_now_ms();
            }
        }
        complete = rem == 0;
    } else {
        for (;;) {
            if (is_canceled(opts)) {
                break;
            }

            if (ns->pos >= ns->len && !ns_fill(ns)) {
                break;
            }

            size_t avail = (size_t)(ns->len - ns->pos);

            if (*blen < max_body) {
                bnet_append_buf(body, blen, &bcap, ns->buf + ns->pos, avail, max_body);
            }

            ns->pos += (int)avail;
        }
    }

    return complete && ns->pos >= ns->len && !(ns->tls && tls_pending(ns->tls));
}

FetchResult *bnet_fetch(const char *start_url, const FetchOpts *opts)
{
    size_t max_body = (opts && opts->max_body) ? opts->max_body : BNET_MAX_BODY;

    if (bnet_str_iprefix(start_url, "data:")) {
        return fetch_data_uri(start_url, max_body);
    }

    FetchResult *r = (FetchResult *)calloc(1, sizeof *r);
    if (!r) {
        return NULL;
    }

    double t_start = bnet_now_ms();
    char cur[BNET_MAX_URL];
    scpy_n(cur, start_url, sizeof cur);

    const char *method = (opts && opts->method && opts->method[0]) ? opts->method : "GET";
    const char *post_body = (opts && opts->post_body) ? opts->post_body : NULL;
    size_t post_len = (opts && opts->post_body) ? opts->post_len : 0;

    int no_pool = 0; /* set to repeat a request whose pooled connection turned out closed */

    for (int hop = 0; hop <= BNET_MAX_REDIRECT; hop++) {
        BUrl u;

        if (!bnet_parse_url(cur, &u, r->error, sizeof r->error)) {
            scpy_n(r->final_url, cur, sizeof r->final_url);
            return r;
        }

        bnet_format_url(&u, r->final_url, sizeof r->final_url, 1);
        r->is_https = u.is_https;
        r->tls_cert_err = 0;
        memset(&r->tls_info, 0, sizeof r->tls_info);

        int wait_s = (opts && opts->no_meta_refresh) ? pause_left(&u) : 0;
        if (wait_s > 0) {
            snprintf(r->error, sizeof r->error, "%s limits requests; next request in %d s", u.host,
                     wait_s);
            return r;
        }

        int is_post = bnet_str_ieq(method, "POST");
        NetConn *conn = (is_post || no_pool) ? NULL : pool_take(&u, opts);
        int reused = conn != NULL;

        if (!conn) {
            conn = conn_open(&u, opts, r);
        }

        if (!conn) {
            return r;
        }

        r->tls_info = conn->info;

        NetStream ns;
        memset(&ns, 0, sizeof ns);
        ns.s = conn->s;
        ns.tls = conn->tls;
        ns.opts = opts;

        char host_hdr[300];

        unsigned short def_port =
            u.is_https ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT;
        if (u.port == def_port) {
            scpy_n(host_hdr, u.host, sizeof host_hdr);
        } else {
            snprintf(host_hdr, sizeof host_hdr, "%s:%u", u.host, (unsigned)u.port);
        }

        char cookie_hdr[2048];
        cookie_build_header(&u, cookie_hdr, sizeof cookie_hdr);

        char req[8192], post_hdrs[128] = "";

        if (is_post) {
            snprintf(post_hdrs, sizeof post_hdrs,
                     "Content-Type: application/x-www-form-urlencoded\r\nContent-Length: %zu\r\n",
                     post_len);
        }

        int rl = snprintf(req, sizeof req,
                          "%s %s HTTP/1.1\r\n"
                          "Host: %s\r\n"
                          "User-Agent: " BNET_USER_AGENT "\r\n"
                          "Accept: "
                          "text/html,application/xhtml+xml,image/webp,image/svg+xml,image/"
                          "png,image/jpeg,image/gif,*/*;q=0.8\r\n"
                          "Accept-Encoding: gzip, deflate\r\n"
                          "%s%s%s"
                          "%s"
                          "Connection: keep-alive\r\n\r\n",
                          method, u.path, host_hdr, cookie_hdr[0] ? "Cookie: " : "", cookie_hdr,
                          cookie_hdr[0] ? "\r\n" : "", post_hdrs);

        report_status(opts, "Sending HTTP request...", 45);

        if (rl <= 0 || rl >= (int)sizeof req || !ns_send_all(&ns, req, (size_t)rl) ||
            (is_post && post_len > 0 && !ns_send_all(&ns, post_body, post_len))) {
            conn_close(conn);

            if (is_canceled(opts)) {
                return r;
            }

            if (reused) {
                no_pool = 1;
                hop--;
                continue;
            }

            snprintf(r->error, sizeof r->error, "Failed to send HTTP request%s%s",
                     ns.err_msg[0] ? ": " : "", ns.err_msg);
            return r;
        }

        report_status(opts, "Waiting for response...", 55);

        /* Read response headers (looping past any 1xx interim responses like 100/103) */
        char *hdrs = NULL;
        size_t hlen = 0, hcap = 0;
        int status = 0, chunked = 0, keep = 0, retry = 0;
        long long content_len = -1;
        char location[BNET_MAX_URL] = "";
        char retry_after[64] = "";
        char ctype[128] = "";
        char cenc[64] = "";
        char line[4096];

        for (;;) {
            free(hdrs);
            hdrs = NULL;
            hlen = hcap = 0;
            status = 0;
            chunked = 0;
            content_len = -1;
            keep = 1;
            location[0] = 0;
            ctype[0] = 0;
            cenc[0] = 0;
            retry_after[0] = 0;

            if (ns_readline(&ns, line, sizeof line) < 0) {
                conn_close(conn);

                if (is_canceled(opts)) {
                    return r;
                }

                if (reused) {
                    retry = 1;
                    break;
                }

                snprintf(r->error, sizeof r->error, "%s",
                         ns.err_msg[0] ? ns.err_msg : "Empty response from server");
                return r;
            }

            bnet_append_buf(&hdrs, &hlen, &hcap, line, strlen(line), BNET_MAX_HDRS);
            bnet_append_buf(&hdrs, &hlen, &hcap, "\n", 1, BNET_MAX_HDRS);

            if (!bnet_str_iprefix(line, "HTTP/")) {
                snprintf(r->error, sizeof r->error, "Invalid HTTP response: %.80s", line);
                free(hdrs);
                conn_close(conn);
                return r;
            }

            const char *sp = strchr(line, ' ');
            if (sp) {
                status = atoi(sp + 1);
            }

            if (!bnet_str_iprefix(line, "HTTP/1.1")) {
                keep = 0;
            }

            for (;;) {
                int ll = ns_readline(&ns, line, sizeof line);
                if (ll < 0) {
                    keep = 0;
                }

                if (ll <= 0) {
                    break;
                }

                bnet_append_buf(&hdrs, &hlen, &hcap, line, (size_t)ll, BNET_MAX_HDRS);
                bnet_append_buf(&hdrs, &hlen, &hcap, "\n", 1, BNET_MAX_HDRS);

                char *col = strchr(line, ':');
                if (!col) {
                    continue;
                }

                *col = 0;
                char *val = col + 1;
                while (*val == ' ' || *val == '\t') {
                    val++;
                }

                if (bnet_str_ieq(line, "Transfer-Encoding")) {
                    if (bnet_str_icontains(val, "chunked")) {
                        chunked = 1;
                    }
                } else if (bnet_str_ieq(line, "Content-Length")) {
                    if (content_len >= 0) {
                        keep = 0; /* sent twice: the end is uncertain */
                    }

                    content_len = _strtoi64(val, NULL, 10);
                } else if (bnet_str_ieq(line, "Connection")) {
                    if (bnet_str_icontains(val, "close")) {
                        keep = 0;
                    }
                } else if (bnet_str_ieq(line, "Content-Type")) {
                    scpy_n(ctype, val, sizeof ctype);
                } else if (bnet_str_ieq(line, "Content-Encoding")) {
                    scpy_n(cenc, val, sizeof cenc);
                } else if (bnet_str_ieq(line, "Location")) {
                    scpy_n(location, val, sizeof location);
                } else if (bnet_str_ieq(line, "Retry-After")) {
                    scpy_n(retry_after, val, sizeof retry_after);
                } else if (bnet_str_ieq(line, "Set-Cookie")) {
                    cookie_store(&u, val);
                }
            }

            if (status >= 100 && status < 200) {
                continue;
            }

            break;
        }

        if (retry) {
            no_pool = 1;
            hop--;
            continue;
        }

        no_pool = 0;

        if (status == 429 || (status == HTTP_STATUS_SERVICE_UNAVAIL && retry_after[0])) {
            pause_set(&u, retry_after);
        }

        if ((status == HTTP_STATUS_MOVED || status == HTTP_STATUS_REDIRECT ||
             status == HTTP_STATUS_REDIRECT_METHOD || status == HTTP_STATUS_REDIRECT_KEEP_VERB ||
             status == HTTP_STATUS_PERMANENT_REDIRECT) &&
            location[0]) {
            free(hdrs);
            char *rbody = NULL;

            size_t rlen = 0;
            if (keep && !chunked && content_len >= 0 && content_len <= 16384 &&
                read_body(&ns, opts, 0, content_len, 16384, &rbody, &rlen)) {
                pool_put(conn);
            } else {
                conn_close(conn);
            }

            free(rbody);

            if (hop >= BNET_MAX_REDIRECT) {
                snprintf(r->error, sizeof r->error, "Too many HTTP redirects");
                return r;
            }

            char next_url[BNET_MAX_URL];
            bnet_resolve_rel_url(r->final_url, location, next_url, sizeof next_url);

            if (!next_url[0] || (!bnet_str_iprefix(next_url, "http://") &&
                                 !bnet_str_iprefix(next_url, "https://"))) {
                snprintf(r->error, sizeof r->error,
                         "Blocked redirect to disallowed address: %.120s", location);
                return r;
            }

            /* Preserve fragment if redirect Location had none */
            if (u.fragment[0] && !strchr(next_url, '#')) {
                char with_f[BNET_MAX_URL];
                snprintf(with_f, sizeof with_f, "%s#%s", next_url, u.fragment);
                scpy_n(next_url, with_f, sizeof next_url);
            }

            if (status == HTTP_STATUS_MOVED || status == HTTP_STATUS_REDIRECT ||
                status == HTTP_STATUS_REDIRECT_METHOD) {
                method = "GET";
                post_body = NULL;
                post_len = 0;
            }

            scpy_n(cur, next_url, sizeof cur);
            continue;
        }

        char *body = NULL;
        size_t blen = 0;

        int no_body = (status == HTTP_STATUS_NO_CONTENT || status == HTTP_STATUS_RESET_CONTENT ||
                       status == HTTP_STATUS_NOT_MODIFIED);
        if (!no_body && !read_body(&ns, opts, chunked, content_len, max_body, &body, &blen)) {
            keep = 0;
        }

        if (no_body && ns.pos < ns.len) {
            keep = 0;
        }

        if (keep && !is_canceled(opts)) {
            pool_put(conn);
        } else {
            conn_close(conn);
        }

        if (is_canceled(opts)) {
            free(hdrs);
            free(body);
            return r;
        }

        if (!body) {
            body = (char *)calloc(1, 1);
            blen = 0;
        }

        /* Decompress gzip / deflate if needed */
        if (cenc[0] && blen > 0 &&
            (bnet_str_icontains(cenc, "gzip") || bnet_str_icontains(cenc, "deflate"))) {
            char *dec = NULL;

            size_t dlen = 0;
            if (inflate_content(cenc, (const uint8_t *)body, blen, &dec, &dlen, max_body)) {
                free(body);
                body = dec;
                blen = dlen;
            }
        }

        /* Optional single-hop <meta http-equiv="refresh"> on HTML */
        if (!(opts && opts->no_meta_refresh) && hop < BNET_MAX_REDIRECT && status >= 200 &&
            status < 300 && bnet_str_icontains(ctype, "html")) {
            char murl[BNET_MAX_URL];

            if (find_meta_refresh(body, blen, murl, sizeof murl)) {
                if (bnet_str_iprefix(murl, "about:")) {
                    free(hdrs);
                    free(body);
                    snprintf(r->error, sizeof r->error,
                             "Blocked meta refresh to disallowed address: %.120s", murl);
                    return r;
                }

                char next_url[BNET_MAX_URL];
                bnet_resolve_rel_url(r->final_url, murl, next_url, sizeof next_url);

                if (next_url[0] &&
                    (bnet_str_iprefix(next_url, "http://") ||
                     bnet_str_iprefix(next_url, "https://")) &&
                    !bnet_str_ieq(next_url, r->final_url)) {
                    free(hdrs);
                    free(body);
                    method = "GET";
                    post_body = NULL;
                    post_len = 0;
                    scpy_n(cur, next_url, sizeof cur);
                    continue;
                }
            }
        }

        r->ok = 1;
        r->http_status = status;
        scpy_n(r->content_type, ctype, sizeof r->content_type);
        r->headers = hdrs;
        r->headers_len = hlen;
        r->body = body;
        r->body_len = blen;
        r->elapsed_ms = bnet_now_ms() - t_start;
        return r;
    }
    snprintf(r->error, sizeof r->error, "Too many HTTP redirects");
    return r;
}

void bnet_free_result(FetchResult *r)
{
    if (!r) {
        return;
    }

    free(r->headers);
    free(r->body);
    free(r);
}

int bnet_result_is_html(const FetchResult *r)
{
    if (!r) {
        return 0;
    }

    if (bnet_str_icontains(r->content_type, "html") ||
        bnet_str_icontains(r->content_type, "xhtml")) {
        return 1;
    }

    if (r->content_type[0] && !bnet_str_icontains(r->content_type, "octet-stream")) {
        return 0;
    }

    if (!r->body || !r->body_len) {
        return 0;
    }

    const char *p = r->body;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    return bnet_str_iprefix(p, "<!doctype") || bnet_str_iprefix(p, "<html") ||
           bnet_str_iprefix(p, "<head") || bnet_str_iprefix(p, "<body");
}

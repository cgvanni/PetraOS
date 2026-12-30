/* zip.c -- standalone command-line ZIP archive utility for PetraOS (and Windows).
 *
 * Subcommands:
 *   zip x <archive.zip> [dest_dir]    extract archive (aliases: unzip, -x)
 *   zip l <archive.zip>               list entries    (aliases: list, -l)
 *   zip t <archive.zip>               verify CRCs     (aliases: test, -t)
 *   zip c <archive.zip> <path...>     create archive  (aliases: create, a, -c)
 *
 * Supports Store (method 0) and RFC 1951 Deflate (method 8), Central Directory
 * and ZIP64 headers, IEEE CRC-32 verification, Zip-Slip path sanitization, and
 * recursive directory archiving with hash-chain LZ77 + fixed-Huffman Deflate.
 */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

/* ----------------------------------------------------------- helpers & CRC32 */

#define ZIP_CRC32_POLY 0xEDB88320u

static uint32_t g_crc_tab[256];

static void crc32_init(void)
{
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) {
            c = (c & 1u) ? (ZIP_CRC32_POLY ^ (c >> 1)) : (c >> 1);
        }
        g_crc_tab[i] = c;
    }
}

static uint32_t crc32_calc(const uint8_t *buf, size_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        c = g_crc_tab[(c ^ buf[i]) & 0xFFu] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFu;
}

static uint16_t rd16(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }

static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

/* ----------------------------------------------------- RFC 1951 Inflate */

typedef struct {
    uint16_t count[16];
    uint16_t sym[288];
} HuffDec;

typedef struct {
    const uint8_t *in;
    size_t in_len;
    size_t in_pos;
    uint32_t bitbuf;
    int bitcnt;
} BitReader;

static int br_fill(BitReader *b, int need)
{
    while (b->bitcnt < need) {
        if (b->in_pos >= b->in_len) {
            return 0;
        }

        b->bitbuf |= (uint32_t)b->in[b->in_pos++] << b->bitcnt;
        b->bitcnt += 8;
    }
    return 1;
}

static int br_bits(BitReader *b, int n, uint32_t *out)
{
    if (n == 0) {
        *out = 0;
        return 1;
    }

    if (!br_fill(b, n)) {
        return 0;
    }

    *out = b->bitbuf & ((1u << n) - 1u);
    b->bitbuf >>= n;
    b->bitcnt -= n;
    return 1;
}

static int huff_build(HuffDec *h, const uint8_t *lens, int n)
{
    uint16_t offs[16];
    memset(h->count, 0, sizeof h->count);
    for (int i = 0; i < n; i++) {
        if (lens[i] > 15) {
            return 0;
        }

        h->count[lens[i]]++;
    }

    if (h->count[0] == n) {
        return 1;
    }

    int left = 1;
    for (int len = 1; len <= 15; len++) {
        left <<= 1;
        left -= h->count[len];

        if (left < 0) {
            return 0;
        }
    }
    offs[1] = 0;
    for (int len = 1; len < 15; len++) {
        offs[len + 1] = (uint16_t)(offs[len] + h->count[len]);
    }
    for (int i = 0; i < n; i++) {
        if (lens[i]) {
            h->sym[offs[lens[i]]++] = (uint16_t)i;
        }
    }
    return 1;
}

static int huff_decode(BitReader *b, const HuffDec *h, int *out_sym)
{
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= 15; len++) {
        uint32_t bit = 0;
        if (!br_bits(b, 1, &bit)) {
            return 0;
        }

        code |= (int)bit;

        int cnt = h->count[len];
        if (code - cnt < first) {
            *out_sym = h->sym[index + (code - first)];
            return 1;
        }

        index += cnt;
        first = (first + cnt) << 1;
        code <<= 1;
    }
    return 0;
}

static int inflate_raw(const uint8_t *in, size_t in_len, uint8_t *out, size_t out_cap,
                       size_t *out_len)
{
    static const uint16_t len_base[29] = {3,  4,  5,  6,   7,   8,   9,   10,  11, 13,
                                          15, 17, 19, 23,  27,  31,  35,  43,  51, 59,
                                          67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const uint8_t len_ext[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                        2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const uint16_t dist_base[30] = {
        1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
        193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static const uint8_t dist_ext[30] = {0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                                         6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    static const uint8_t cl_ord[19] = {16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
                                       11, 4,  12, 3, 13, 2, 14, 1, 15};

    BitReader br = {in, in_len, 0, 0, 0};
    size_t pos = 0;

    for (;;) {
        uint32_t bfinal = 0, btype = 0;
        if (!br_bits(&br, 1, &bfinal) || !br_bits(&br, 2, &btype)) {
            return 0;
        }

        if (btype == 0) {
            br.bitbuf = 0;
            br.bitcnt = 0;

            if (br.in_pos + 4 > br.in_len) {
                return 0;
            }

            uint16_t len = rd16(br.in + br.in_pos);
            uint16_t nlen = rd16(br.in + br.in_pos + 2);
            br.in_pos += 4;

            if ((uint16_t)(len ^ 0xFFFFu) != nlen) {
                return 0;
            }

            if (br.in_pos + len > br.in_len || pos + len > out_cap) {
                return 0;
            }

            memcpy(out + pos, br.in + br.in_pos, len);
            br.in_pos += len;
            pos += len;
        } else if (btype == 1 || btype == 2) {
            HuffDec lit, dst;

            if (btype == 1) {
                uint8_t ll[288], dl[32];
                for (int i = 0; i <= 143; i++) {
                    ll[i] = 8;
                }
                for (int i = 144; i <= 255; i++) {
                    ll[i] = 9;
                }
                for (int i = 256; i <= 279; i++) {
                    ll[i] = 7;
                }
                for (int i = 280; i <= 287; i++) {
                    ll[i] = 8;
                }
                for (int i = 0; i < 32; i++) {
                    dl[i] = 5;
                }

                if (!huff_build(&lit, ll, 288) || !huff_build(&dst, dl, 32)) {
                    return 0;
                }
            } else {
                uint32_t hlit = 0, hdist = 0, hclen = 0;
                if (!br_bits(&br, 5, &hlit) || !br_bits(&br, 5, &hdist) ||
                    !br_bits(&br, 4, &hclen)) {
                    return 0;
                }

                hlit += 257;
                hdist += 1;
                hclen += 4;

                if (hlit > 286 || hdist > 30) {
                    return 0;
                }

                uint8_t cl[19];
                memset(cl, 0, sizeof cl);
                for (uint32_t i = 0; i < hclen; i++) {
                    uint32_t v = 0;
                    if (!br_bits(&br, 3, &v)) {
                        return 0;
                    }

                    cl[cl_ord[i]] = (uint8_t)v;
                }
                HuffDec ch;

                if (!huff_build(&ch, cl, 19)) {
                    return 0;
                }

                uint8_t lens[286 + 32];
                uint32_t tot = hlit + hdist, idx = 0;
                while (idx < tot) {
                    int sym = 0;
                    if (!huff_decode(&br, &ch, &sym)) {
                        return 0;
                    }

                    if (sym < 16) {
                        lens[idx++] = (uint8_t)sym;
                    } else {
                        uint32_t rep = 0, extra = 0;
                        uint8_t val = 0;

                        if (sym == 16) {
                            if (idx == 0 || !br_bits(&br, 2, &extra)) {
                                return 0;
                            }

                            val = lens[idx - 1];
                            rep = 3 + extra;
                        } else if (sym == 17) {
                            if (!br_bits(&br, 3, &extra)) {
                                return 0;
                            }

                            rep = 3 + extra;
                        } else if (sym == 18) {
                            if (!br_bits(&br, 7, &extra)) {
                                return 0;
                            }

                            rep = 11 + extra;
                        } else {
                            return 0;
                        }

                        if (idx + rep > tot) {
                            return 0;
                        }

                        while (rep--) {
                            lens[idx++] = val;
                        }
                    }
                }

                if (!huff_build(&lit, lens, (int)hlit) ||
                    !huff_build(&dst, lens + hlit, (int)hdist)) {
                    return 0;
                }
            }

            for (;;) {
                int sym = 0;
                if (!huff_decode(&br, &lit, &sym)) {
                    return 0;
                }

                if (sym < 256) {
                    if (pos >= out_cap) {
                        return 0;
                    }

                    out[pos++] = (uint8_t)sym;
                } else if (sym == 256) {
                    break;
                } else {
                    int li = sym - 257;
                    if (li < 0 || li >= 29) {
                        return 0;
                    }

                    uint32_t ex = 0;
                    if (!br_bits(&br, len_ext[li], &ex)) {
                        return 0;
                    }

                    size_t mlen = (size_t)len_base[li] + ex;

                    int dsym = 0;
                    if (!huff_decode(&br, &dst, &dsym) || dsym < 0 || dsym >= 30) {
                        return 0;
                    }

                    uint32_t dex = 0;
                    if (!br_bits(&br, dist_ext[dsym], &dex)) {
                        return 0;
                    }

                    size_t dist = (size_t)dist_base[dsym] + dex;
                    if (dist == 0 || dist > pos || pos + mlen > out_cap) {
                        return 0;
                    }

                    for (size_t k = 0; k < mlen; k++) {
                        out[pos] = out[pos - dist];
                        pos++;
                    }
                }
            }
        } else {
            return 0;
        }

        if (bfinal) {
            break;
        }
    }

    *out_len = pos;
    return 1;
}

/* ------------------------------------------- RFC 1951 Deflate (fixed Huffman) */

typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t len;
    uint32_t bitbuf;
    int bitcnt;
    int oom;
} BitWriter;

static void bw_put(BitWriter *w, uint32_t val, int nbits)
{
    if (w->oom) {
        return;
    }

    w->bitbuf |= val << w->bitcnt;
    w->bitcnt += nbits;
    while (w->bitcnt >= 8) {
        if (w->len >= w->cap) {
            size_t ncap = w->cap ? w->cap * 2 : 4096;

            uint8_t *nb = (uint8_t *)realloc(w->buf, ncap);
            if (!nb) {
                w->oom = 1;
                return;
            }

            w->buf = nb;
            w->cap = ncap;
        }

        w->buf[w->len++] = (uint8_t)(w->bitbuf & 0xFFu);
        w->bitbuf >>= 8;
        w->bitcnt -= 8;
    }
}

static void bw_flush(BitWriter *w)
{
    if (w->bitcnt > 0) {
        bw_put(w, 0, 8 - w->bitcnt);
    }
}

static uint32_t rev_bits(uint32_t v, int n)
{
    uint32_t r = 0;
    for (int i = 0; i < n; i++) {
        r = (r << 1) | (v & 1u);
        v >>= 1;
    }
    return r;
}

static void bw_litlen(BitWriter *w, int sym)
{
    if (sym <= 143) {
        bw_put(w, rev_bits((uint32_t)(0x30 + sym), 8), 8);
    } else if (sym <= 255) {
        bw_put(w, rev_bits((uint32_t)(0x190 + (sym - 144)), 9), 9);
    } else if (sym <= 279) {
        bw_put(w, rev_bits((uint32_t)(sym - 256), 7), 7);
    } else {
        bw_put(w, rev_bits((uint32_t)(0xC0 + (sym - 280)), 8), 8);
    }
}

static int deflate_raw(const uint8_t *in, size_t in_len, uint8_t **out_buf, size_t *out_len)
{
    static const uint16_t len_base[29] = {3,  4,  5,  6,   7,   8,   9,   10,  11, 13,
                                          15, 17, 19, 23,  27,  31,  35,  43,  51, 59,
                                          67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const uint8_t len_ext[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                        2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const uint16_t dist_base[30] = {
        1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
        193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static const uint8_t dist_ext[30] = {0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                                         6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

    enum { HT_BITS = 15, HT_SIZE = 1 << HT_BITS, WIN_MASK = 32767 };
    int32_t *head = (int32_t *)malloc(HT_SIZE * sizeof(int32_t));

    int32_t *prev = (int32_t *)malloc(32768 * sizeof(int32_t));
    if (!head || !prev) {
        free(head);
        free(prev);
        return 0;
    }

    for (int i = 0; i < HT_SIZE; i++) {
        head[i] = -1;
    }

    BitWriter bw = {NULL, 0, 0, 0, 0, 0};
    bw.cap = in_len < 4096 ? 4096 : in_len;

    bw.buf = (uint8_t *)malloc(bw.cap);
    if (!bw.buf) {
        free(head);
        free(prev);
        return 0;
    }

    /* Single final block using fixed Huffman (BFINAL=1, BTYPE=01). */
    bw_put(&bw, 1, 1);
    bw_put(&bw, 1, 2);

    size_t i = 0;
    while (i < in_len && !bw.oom) {
        size_t best_len = 0, best_dist = 0;

        if (i + 3 <= in_len) {
            uint32_t h =
                (((uint32_t)in[i] << 10) ^ ((uint32_t)in[i + 1] << 5) ^ in[i + 2]) & (HT_SIZE - 1);
            int32_t cur = head[h];
            prev[i & WIN_MASK] = cur;
            head[h] = (int32_t)i;
            int chain = 0;

            size_t max_len = in_len - i;
            if (max_len > 258) {
                max_len = 258;
            }

            while (cur >= 0 && chain++ < 32) {
                size_t dist = i - (size_t)cur;
                if (dist == 0 || dist > 32768) {
                    break;
                }

                if (best_len < 3 || in[cur + best_len] == in[i + best_len]) {
                    size_t ml = 0;
                    while (ml < max_len && in[cur + ml] == in[i + ml]) {
                        ml++;
                    }

                    if (ml >= 3 && ml > best_len) {
                        best_len = ml;
                        best_dist = dist;

                        if (best_len == max_len) {
                            break;
                        }
                    }
                }

                int32_t nxt = prev[cur & WIN_MASK];
                if (nxt >= cur) {
                    break;
                }

                cur = nxt;
            }
        }

        if (best_len >= 3) {
            int li = 0;
            while (li < 28 && best_len >= len_base[li + 1]) {
                li++;
            }
            bw_litlen(&bw, 257 + li);

            if (len_ext[li]) {
                bw_put(&bw, (uint32_t)(best_len - len_base[li]), len_ext[li]);
            }

            int di = 0;
            while (di < 29 && best_dist >= dist_base[di + 1]) {
                di++;
            }
            bw_put(&bw, rev_bits((uint32_t)di, 5), 5);

            if (dist_ext[di]) {
                bw_put(&bw, (uint32_t)(best_dist - dist_base[di]), dist_ext[di]);
            }

            for (size_t k = 1; k < best_len && i + k + 3 <= in_len; k++) {
                size_t p = i + k;
                uint32_t h = (((uint32_t)in[p] << 10) ^ ((uint32_t)in[p + 1] << 5) ^ in[p + 2]) &
                             (HT_SIZE - 1);
                prev[p & WIN_MASK] = head[h];
                head[h] = (int32_t)p;
            }
            i += best_len;
        } else {
            bw_litlen(&bw, in[i++]);
        }
    }
    bw_litlen(&bw, 256);
    bw_flush(&bw);
    free(head);
    free(prev);

    if (bw.oom) {
        free(bw.buf);
        return 0;
    }

    *out_buf = bw.buf;
    *out_len = bw.len;
    return 1;
}

/* ----------------------------------------------------- ZIP path & FS helpers */

static int sanitize_entry_path(const char *raw, char *out, size_t cap)
{
    if (!raw || !raw[0]) {
        return 0;
    }

    if (raw[0] == '/' || raw[0] == '\\') {
        return 0;
    }

    if (raw[1] == ':') {
        return 0;
    }

    size_t pos = 0;
    const char *p = raw;
    while (*p) {
        while (*p == '/' || *p == '\\') {
            p++;
        }

        if (!*p) {
            break;
        }

        const char *seg = p;
        while (*p && *p != '/' && *p != '\\') {
            p++;
        }

        size_t slen = (size_t)(p - seg);
        if (slen == 1 && seg[0] == '.') {
            continue;
        }

        if (slen == 2 && seg[0] == '.' && seg[1] == '.') {
            return 0; /* Zip-Slip */
        }

        for (size_t i = 0; i < slen; i++) {
            if (seg[i] == ':') {
                return 0;
            }
        }

        if (pos > 0) {
            if (pos + 1 >= cap) {
                return 0;
            }

            out[pos++] = '\\';
        }

        if (pos + slen >= cap) {
            return 0;
        }

        memcpy(out + pos, seg, slen);
        pos += slen;
    }
    out[pos] = 0;
    return 1;
}

static void ensure_dirs(const char *path)
{
    char buf[1024];

    size_t n = strlen(path);
    if (n >= sizeof buf) {
        return;
    }

    memcpy(buf, path, n + 1);
    size_t start = (n >= 2 && buf[1] == ':') ? 3 : 0;
    for (size_t i = start; i < n; i++) {
        if (buf[i] == '\\' || buf[i] == '/') {
            char saved = buf[i];
            buf[i] = 0;

            if (buf[0]) {
                CreateDirectoryA(buf, NULL);
            }

            buf[i] = saved;
        }
    }
}

static void ensure_dir_itself(const char *path)
{
    ensure_dirs(path);

    if (path[0]) {
        CreateDirectoryA(path, NULL);
    }
}

/* ----------------------------------------------------- ZIP reader (CD + ZIP64) */

typedef struct {
    char name[1024];
    uint16_t method;
    uint16_t flags;
    uint32_t crc;
    uint64_t comp_size;
    uint64_t uncomp_size;
    uint64_t lfh_off;
    int is_dir;
} ZipEntry;

typedef struct {
    FILE *f;
    uint64_t file_size;
    ZipEntry *ent;
    size_t count;
} ZipArchive;

static void zip_close(ZipArchive *z)
{
    if (z->f) {
        fclose(z->f);
    }

    free(z->ent);
    memset(z, 0, sizeof *z);
}

static int zip_open_read(const char *path, ZipArchive *z)
{
    memset(z, 0, sizeof *z);

    z->f = fopen(path, "rb");
    if (!z->f) {
        fprintf(stderr, "zip: cannot open '%s'\n", path);
        return 0;
    }

    if (_fseeki64(z->f, 0, SEEK_END) != 0) {
        zip_close(z);
        return 0;
    }

    __int64 fsz = _ftelli64(z->f);
    if (fsz < 22) {
        fprintf(stderr, "zip: '%s' is too small to be a zip archive\n", path);
        zip_close(z);
        return 0;
    }

    z->file_size = (uint64_t)fsz;

    /* Locate EOCD signature (0x06054B50) in the trailing up to 64 KB + 22 bytes. */
    size_t tail = z->file_size < 65557 ? (size_t)z->file_size : 65557;

    uint8_t *tbuf = (uint8_t *)malloc(tail);
    if (!tbuf) {
        zip_close(z);
        return 0;
    }

    uint64_t tail_off = z->file_size - tail;
    if (_fseeki64(z->f, (__int64)tail_off, SEEK_SET) != 0 || fread(tbuf, 1, tail, z->f) != tail) {
        free(tbuf);
        zip_close(z);
        return 0;
    }

    int eocd_rel = -1;
    for (int i = (int)tail - 22; i >= 0; i--) {
        if (rd32(tbuf + i) == 0x06054B50u) {
            uint16_t clen = rd16(tbuf + i + 20);
            if ((size_t)i + 22 + clen == tail) {
                eocd_rel = i;
                break;
            }
        }
    }

    if (eocd_rel < 0) {
        fprintf(stderr, "zip: '%s': end-of-central-directory record not found\n", path);
        free(tbuf);
        zip_close(z);
        return 0;
    }

    uint64_t cd_entries = rd16(tbuf + eocd_rel + 10);
    uint64_t cd_size = rd32(tbuf + eocd_rel + 12);
    uint64_t cd_off = rd32(tbuf + eocd_rel + 16);

    /* Check ZIP64 EOCD locator immediately preceding EOCD. */
    if (eocd_rel >= 20 && rd32(tbuf + eocd_rel - 20) == 0x07064B50u) {
        uint64_t z64_off = rd64(tbuf + eocd_rel - 12);
        uint8_t z64[56];

        if (z64_off + 56 <= z->file_size && _fseeki64(z->f, (__int64)z64_off, SEEK_SET) == 0 &&
            fread(z64, 1, 56, z->f) == 56 && rd32(z64) == 0x06064B50u) {
            if (cd_entries == 0xFFFFu) {
                cd_entries = rd64(z64 + 32);
            }

            if (cd_size == 0xFFFFFFFFu) {
                cd_size = rd64(z64 + 40);
            }

            if (cd_off == 0xFFFFFFFFu) {
                cd_off = rd64(z64 + 48);
            }
        }
    }

    free(tbuf);

    if (cd_off > z->file_size || cd_size > z->file_size - cd_off || cd_entries > 1000000ull) {
        fprintf(stderr, "zip: '%s': corrupt central directory\n", path);
        zip_close(z);
        return 0;
    }

    uint8_t *cd = (uint8_t *)malloc((size_t)(cd_size ? cd_size : 1));
    if (!cd) {
        zip_close(z);
        return 0;
    }

    if (cd_size && (_fseeki64(z->f, (__int64)cd_off, SEEK_SET) != 0 ||
                    fread(cd, 1, (size_t)cd_size, z->f) != (size_t)cd_size)) {
        free(cd);
        zip_close(z);
        return 0;
    }

    z->ent = (ZipEntry *)calloc((size_t)(cd_entries ? cd_entries : 1), sizeof(ZipEntry));
    if (!z->ent) {
        free(cd);
        zip_close(z);
        return 0;
    }

    size_t pos = 0;
    for (uint64_t i = 0; i < cd_entries; i++) {
        if (pos + 46 > cd_size || rd32(cd + pos) != 0x02014B50u) {
            fprintf(stderr, "zip: '%s': bad central directory entry %llu\n", path,
                    (unsigned long long)i);
            free(cd);
            zip_close(z);
            return 0;
        }

        uint16_t flags = rd16(cd + pos + 8);
        uint16_t method = rd16(cd + pos + 10);
        uint32_t crc = rd32(cd + pos + 16);
        uint64_t csz = rd32(cd + pos + 20);
        uint64_t usz = rd32(cd + pos + 24);
        uint16_t nlen = rd16(cd + pos + 28);
        uint16_t xlen = rd16(cd + pos + 30);
        uint16_t clen = rd16(cd + pos + 32);
        uint64_t loff = rd32(cd + pos + 42);

        if (pos + 46 + (size_t)nlen + (size_t)xlen + (size_t)clen > cd_size) {
            free(cd);
            zip_close(z);
            return 0;
        }

        /* Parse ZIP64 extra field (0x0001) if needed. */
        size_t xp = pos + 46 + nlen, xend = xp + xlen;
        while (xp + 4 <= xend) {
            uint16_t tag = rd16(cd + xp), esz = rd16(cd + xp + 2);
            xp += 4;

            if (xp + esz > xend) {
                break;
            }

            if (tag == 0x0001u) {
                size_t p2 = xp;
                if (usz == 0xFFFFFFFFu && p2 + 8 <= xp + esz) {
                    usz = rd64(cd + p2);
                    p2 += 8;
                }

                if (csz == 0xFFFFFFFFu && p2 + 8 <= xp + esz) {
                    csz = rd64(cd + p2);
                    p2 += 8;
                }

                if (loff == 0xFFFFFFFFu && p2 + 8 <= xp + esz) {
                    loff = rd64(cd + p2);
                    p2 += 8;
                }
            }

            xp += esz;
        }

        ZipEntry *e = &z->ent[z->count++];
        size_t copy_n = nlen < sizeof(e->name) - 1 ? nlen : sizeof(e->name) - 1;
        memcpy(e->name, cd + pos + 46, copy_n);
        e->name[copy_n] = 0;
        e->flags = flags;
        e->method = method;
        e->crc = crc;
        e->comp_size = csz;
        e->uncomp_size = usz;
        e->lfh_off = loff;
        e->is_dir = (copy_n > 0 && (e->name[copy_n - 1] == '/' || e->name[copy_n - 1] == '\\'));
        pos += 46 + (size_t)nlen + (size_t)xlen + (size_t)clen;
    }

    free(cd);
    return 1;
}

static int zip_read_entry(const ZipArchive *z, const ZipEntry *e, uint8_t **out_data)
{
    if (e->flags & 1u) {
        fprintf(stderr, "zip: '%s': encrypted entries are not supported\n", e->name);
        return 0;
    }

    if (e->method != 0 && e->method != 8) {
        fprintf(stderr, "zip: '%s': unsupported compression method %u\n", e->name, e->method);
        return 0;
    }

    if (e->lfh_off + 30 > z->file_size) {
        fprintf(stderr, "zip: '%s': local header out of bounds\n", e->name);
        return 0;
    }

    uint8_t lfh[30];

    if (_fseeki64(z->f, (__int64)e->lfh_off, SEEK_SET) != 0 || fread(lfh, 1, 30, z->f) != 30 ||
        rd32(lfh) != 0x04034B50u) {
        fprintf(stderr, "zip: '%s': bad local file header\n", e->name);
        return 0;
    }

    uint64_t data_off = e->lfh_off + 30ull + rd16(lfh + 26) + rd16(lfh + 28);
    if (data_off > z->file_size || e->comp_size > z->file_size - data_off) {
        fprintf(stderr, "zip: '%s': compressed data out of bounds\n", e->name);
        return 0;
    }

    if (e->uncomp_size > (512ull << 20)) {
        fprintf(stderr, "zip: '%s': entry exceeds 512 MB safety cap\n", e->name);
        return 0;
    }

    uint8_t *cbuf = NULL;

    if (e->comp_size > 0) {
        cbuf = (uint8_t *)malloc((size_t)e->comp_size);
        if (!cbuf) {
            fprintf(stderr, "zip: out of memory\n");
            return 0;
        }

        if (_fseeki64(z->f, (__int64)data_off, SEEK_SET) != 0 ||
            fread(cbuf, 1, (size_t)e->comp_size, z->f) != (size_t)e->comp_size) {
            fprintf(stderr, "zip: '%s': read error\n", e->name);
            free(cbuf);
            return 0;
        }
    }

    uint8_t *ubuf = (uint8_t *)malloc((size_t)(e->uncomp_size ? e->uncomp_size : 1));
    if (!ubuf) {
        free(cbuf);
        fprintf(stderr, "zip: out of memory\n");
        return 0;
    }

    if (e->method == 0) {
        if (e->comp_size != e->uncomp_size) {
            fprintf(stderr, "zip: '%s': stored size mismatch\n", e->name);
            free(cbuf);
            free(ubuf);
            return 0;
        }

        if (e->uncomp_size > 0) {
            memcpy(ubuf, cbuf, (size_t)e->uncomp_size);
        }
    } else {
        size_t got = 0;
        if (!inflate_raw(cbuf ? cbuf : (const uint8_t *)"", (size_t)e->comp_size, ubuf,
                         (size_t)e->uncomp_size, &got) ||
            got != (size_t)e->uncomp_size) {
            fprintf(stderr, "zip: '%s': deflate decompression failed\n", e->name);
            free(cbuf);
            free(ubuf);
            return 0;
        }
    }

    free(cbuf);

    uint32_t crc = crc32_calc(ubuf, (size_t)e->uncomp_size);
    if (crc != e->crc) {
        fprintf(stderr, "zip: '%s': CRC mismatch (got %08X, expected %08X)\n", e->name, crc,
                e->crc);
        free(ubuf);
        return 0;
    }

    *out_data = ubuf;
    return 1;
}

/* ----------------------------------------------------- commands: list/test/extract */

static int cmd_list(const char *archive)
{
    ZipArchive z;

    if (!zip_open_read(archive, &z)) {
        return 1;
    }

    printf("   Length      Packed  Method  Name\n");
    printf("---------  ----------  ------  ----\n");
    uint64_t tot_u = 0, tot_c = 0;
    for (size_t i = 0; i < z.count; i++) {
        const ZipEntry *e = &z.ent[i];
        const char *m = e->method == 0 ? "Store" : (e->method == 8 ? "Defl" : "Other");
        printf("%9llu  %10llu  %-6s  %s\n", (unsigned long long)e->uncomp_size,
               (unsigned long long)e->comp_size, m, e->name);
        tot_u += e->uncomp_size;
        tot_c += e->comp_size;
    }
    printf("---------  ----------          ----\n");
    printf("%9llu  %10llu          %zu file(s)\n", (unsigned long long)tot_u,
           (unsigned long long)tot_c, z.count);
    zip_close(&z);
    return 0;
}

static int cmd_extract(const char *archive, const char *dest, int test_only)
{
    ZipArchive z;

    if (!zip_open_read(archive, &z)) {
        return 1;
    }

    char base[1024];

    if (!test_only) {
        if (dest && dest[0]) {
            if (!GetFullPathNameA(dest, sizeof base, base, NULL)) {
                strncpy(base, dest, sizeof base - 1);
            }

            base[sizeof base - 1] = 0;
            ensure_dir_itself(base);
        } else {
            if (!GetCurrentDirectoryA(sizeof base, base)) {
                strcpy(base, ".");
            }
        }
    }

    size_t files_ok = 0, dirs_ok = 0;
    uint64_t bytes_ok = 0;
    int errs = 0;

    for (size_t i = 0; i < z.count; i++) {
        const ZipEntry *e = &z.ent[i];
        char rel[1024];

        if (!sanitize_entry_path(e->name, rel, sizeof rel)) {
            fprintf(stderr, "zip: refusing unsafe path '%s'\n", e->name);
            errs++;
            continue;
        }

        if (e->is_dir || !rel[0]) {
            if (!test_only && rel[0]) {
                char full[1024];
                size_t bl = strlen(base);
                snprintf(full, sizeof full, (bl > 0 && base[bl - 1] == '\\') ? "%s%s" : "%s\\%s",
                         base, rel);
                ensure_dir_itself(full);
            }

            dirs_ok++;
            continue;
        }

        uint8_t *data = NULL;
        if (!zip_read_entry(&z, e, &data)) {
            errs++;
            continue;
        }

        if (!test_only) {
            char full[1024];
            size_t bl = strlen(base);
            snprintf(full, sizeof full, (bl > 0 && base[bl - 1] == '\\') ? "%s%s" : "%s\\%s", base,
                     rel);
            ensure_dirs(full);

            FILE *of = fopen(full, "wb");
            if (!of) {
                fprintf(stderr, "zip: cannot write '%s'\n", full);
                free(data);
                errs++;
                continue;
            }

            int wok = (e->uncomp_size == 0) ||
                      (fwrite(data, 1, (size_t)e->uncomp_size, of) == (size_t)e->uncomp_size);
            fclose(of);

            if (!wok) {
                fprintf(stderr, "zip: write error on '%s'\n", full);
                free(data);
                errs++;
                continue;
            }
        }

        free(data);
        files_ok++;
        bytes_ok += e->uncomp_size;
    }

    zip_close(&z);

    if (test_only) {
        printf("zip: verified %zu file(s), %llu bytes, %d error(s)\n", files_ok,
               (unsigned long long)bytes_ok, errs);
    } else {
        printf("zip: extracted %zu file(s) (%zu dir(s), %llu bytes) to %s%s\n", files_ok, dirs_ok,
               (unsigned long long)bytes_ok, base, errs ? " (with errors)" : "");
    }

    return errs ? 1 : 0;
}

/* ----------------------------------------------------- command: create */

typedef struct {
    char name[1024];
    uint16_t method;
    uint32_t crc;
    uint32_t comp_size;
    uint32_t uncomp_size;
    uint32_t lfh_off;
} OutRec;

typedef struct {
    FILE *f;
    OutRec *rec;
    size_t nrec, cap;
    uint64_t off;
    int errs;
} ZipWriter;

static int zw_add_file(ZipWriter *w, const char *disk_path, const char *arc_name)
{
    FILE *in = fopen(disk_path, "rb");
    if (!in) {
        fprintf(stderr, "zip: cannot open '%s'\n", disk_path);
        w->errs++;
        return 0;
    }

    _fseeki64(in, 0, SEEK_END);
    __int64 fsz = _ftelli64(in);
    _fseeki64(in, 0, SEEK_SET);

    if (fsz < 0 || fsz > (512ll << 20)) {
        fprintf(stderr, "zip: '%s': invalid size\n", disk_path);
        fclose(in);
        w->errs++;
        return 0;
    }

    size_t usize = (size_t)fsz;

    uint8_t *raw = (uint8_t *)malloc(usize ? usize : 1);
    if (!raw || (usize && fread(raw, 1, usize, in) != usize)) {
        fprintf(stderr, "zip: read error on '%s'\n", disk_path);
        free(raw);
        fclose(in);
        w->errs++;
        return 0;
    }

    fclose(in);

    uint32_t crc = crc32_calc(raw, usize);
    uint16_t method = 0;
    uint8_t *comp = NULL;
    size_t csize = usize;
    const uint8_t *payload = raw;

    if (usize > 16 && deflate_raw(raw, usize, &comp, &csize) && csize < usize) {
        method = 8;
        payload = comp;
    } else {
        free(comp);
        comp = NULL;
        csize = usize;
        method = 0;
        payload = raw;
    }

    size_t nlen = strlen(arc_name);
    if (w->off > 0xFFFFFFFFull || nlen > 0xFFFFu) {
        free(comp);
        free(raw);
        w->errs++;
        return 0;
    }

    if (w->nrec == w->cap) {
        size_t ncap = w->cap ? w->cap * 2 : 64;

        OutRec *nr = (OutRec *)realloc(w->rec, ncap * sizeof(OutRec));
        if (!nr) {
            free(comp);
            free(raw);
            w->errs++;
            return 0;
        }

        w->rec = nr;
        w->cap = ncap;
    }

    OutRec *r = &w->rec[w->nrec++];
    strncpy(r->name, arc_name, sizeof r->name - 1);
    r->name[sizeof r->name - 1] = 0;
    r->method = method;
    r->crc = crc;
    r->comp_size = (uint32_t)csize;
    r->uncomp_size = (uint32_t)usize;
    r->lfh_off = (uint32_t)w->off;

    uint8_t lfh[30];
    memset(lfh, 0, sizeof lfh);
    wr32(lfh + 0, 0x04034B50u);
    wr16(lfh + 4, 20);
    wr16(lfh + 8, method);
    wr32(lfh + 14, crc);
    wr32(lfh + 18, (uint32_t)csize);
    wr32(lfh + 22, (uint32_t)usize);
    wr16(lfh + 26, (uint16_t)nlen);

    int ok = fwrite(lfh, 1, 30, w->f) == 30 && fwrite(arc_name, 1, nlen, w->f) == nlen &&
             (csize == 0 || fwrite(payload, 1, csize, w->f) == csize);
    free(comp);
    free(raw);

    if (!ok) {
        fprintf(stderr, "zip: write error adding '%s'\n", arc_name);
        w->errs++;
        return 0;
    }

    w->off += 30 + nlen + csize;
    return 1;
}

static void zw_add_path(ZipWriter *w, const char *disk_path, const char *arc_prefix)
{
    DWORD attr = GetFileAttributesA(disk_path);
    if (attr == INVALID_FILE_ATTRIBUTES) {
        fprintf(stderr, "zip: not found: '%s'\n", disk_path);
        w->errs++;
        return;
    }

    if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        zw_add_file(w, disk_path, arc_prefix);
        return;
    }

    char pat[1024];
    size_t dl = strlen(disk_path);
    snprintf(pat, sizeof pat,
             (dl > 0 && (disk_path[dl - 1] == '\\' || disk_path[dl - 1] == '/')) ? "%s*" : "%s\\*",
             disk_path);
    WIN32_FIND_DATAA fd;

    HANDLE hf = FindFirstFileA(pat, &fd);
    if (hf == INVALID_HANDLE_VALUE) {
        return;
    }

    do {
        if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) {
            continue;
        }

        char child_disk[1024], child_arc[1024];
        snprintf(child_disk, sizeof child_disk,
                 (dl > 0 && (disk_path[dl - 1] == '\\' || disk_path[dl - 1] == '/')) ? "%s%s"
                                                                                     : "%s\\%s",
                 disk_path, fd.cFileName);

        if (arc_prefix[0]) {
            snprintf(child_arc, sizeof child_arc, "%s/%s", arc_prefix, fd.cFileName);
        } else {
            snprintf(child_arc, sizeof child_arc, "%s", fd.cFileName);
        }

        zw_add_path(w, child_disk, child_arc);
    } while (FindNextFileA(hf, &fd));
    FindClose(hf);
}

static int cmd_create(const char *archive, int nsrc, char **srcs)
{
    ZipWriter w;
    memset(&w, 0, sizeof w);

    w.f = fopen(archive, "wb");
    if (!w.f) {
        fprintf(stderr, "zip: cannot create '%s'\n", archive);
        return 1;
    }

    for (int i = 0; i < nsrc; i++) {
        char p[1024];
        strncpy(p, srcs[i], sizeof p - 1);
        p[sizeof p - 1] = 0;
        size_t n = strlen(p);
        while (n > 1 && (p[n - 1] == '\\' || p[n - 1] == '/')) {
            p[--n] = 0;
        }
        const char *leaf = p;
        for (const char *q = p; *q; q++) {
            if ((*q == '\\' || *q == '/') && q[1]) {
                leaf = q + 1;
            }
        }
        zw_add_path(&w, p, leaf);
    }

    uint64_t cd_off = w.off, cd_sz = 0;
    for (size_t i = 0; i < w.nrec; i++) {
        const OutRec *r = &w.rec[i];
        size_t nlen = strlen(r->name);
        uint8_t cd[46];
        memset(cd, 0, sizeof cd);
        wr32(cd + 0, 0x02014B50u);
        wr16(cd + 4, 20);
        wr16(cd + 6, 20);
        wr16(cd + 10, r->method);
        wr32(cd + 16, r->crc);
        wr32(cd + 20, r->comp_size);
        wr32(cd + 24, r->uncomp_size);
        wr16(cd + 28, (uint16_t)nlen);
        wr32(cd + 42, r->lfh_off);

        if (fwrite(cd, 1, 46, w.f) != 46 || fwrite(r->name, 1, nlen, w.f) != nlen) {
            w.errs++;
            break;
        }

        cd_sz += 46 + nlen;
    }

    uint8_t eocd[22];
    memset(eocd, 0, sizeof eocd);
    wr32(eocd + 0, 0x06054B50u);
    wr16(eocd + 8, (uint16_t)w.nrec);
    wr16(eocd + 10, (uint16_t)w.nrec);
    wr32(eocd + 12, (uint32_t)cd_sz);
    wr32(eocd + 16, (uint32_t)cd_off);

    if (fwrite(eocd, 1, 22, w.f) != 22) {
        w.errs++;
    }

    fclose(w.f);
    free(w.rec);
    printf("zip: created %s (%zu file(s), %llu bytes)%s\n", archive, w.nrec,
           (unsigned long long)(cd_off + cd_sz + 22), w.errs ? " (with errors)" : "");
    return w.errs ? 1 : 0;
}

static void usage(void)
{
    printf("Usage:\n"
           "  zip x <archive.zip> [dest_dir]    extract archive\n"
           "  zip l <archive.zip>               list contents\n"
           "  zip t <archive.zip>               test CRC-32 integrity\n"
           "  zip c <archive.zip> <path...>     create archive\n");
}

int main(int argc, char **argv)
{
    crc32_init();

    if (argc < 3) {
        usage();
        return argc < 2 ? 0 : 1;
    }

    const char *cmd = argv[1];
    if (strcmp(cmd, "x") == 0 || strcmp(cmd, "unzip") == 0 || strcmp(cmd, "-x") == 0) {
        return cmd_extract(argv[2], argc >= 4 ? argv[3] : NULL, 0);
    }

    if (strcmp(cmd, "l") == 0 || strcmp(cmd, "list") == 0 || strcmp(cmd, "-l") == 0) {
        return cmd_list(argv[2]);
    }

    if (strcmp(cmd, "t") == 0 || strcmp(cmd, "test") == 0 || strcmp(cmd, "-t") == 0) {
        return cmd_extract(argv[2], NULL, 1);
    }

    if (strcmp(cmd, "c") == 0 || strcmp(cmd, "create") == 0 || strcmp(cmd, "a") == 0 ||
        strcmp(cmd, "-c") == 0) {
        if (argc < 4) {
            usage();
            return 1;
        }

        return cmd_create(argv[2], argc - 3, argv + 3);
    }

    usage();
    return 1;
}

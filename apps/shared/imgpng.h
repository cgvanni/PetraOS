/* imgpng.h - PNG decoder (with its inflate) for imgdec.h. Written for this
   repository. Every colour type and bit depth of the PNG standard, palette
   and colour-key transparency (tRNS), and Adam7 interlacing. 16-bit samples
   are reduced to 8 bits. Check sums (CRC-32, Adler-32) are not verified. */
#pragma once
#include "imgdec.h"

#define ZLIB_CM_DEFLATE 8

/* -------------------------------------------------------------- inflate */

/* One Huffman code of a deflate block. Codes of up to 9 bits are found in
   `fast` (length << 9 | symbol); longer ones by their length. */
typedef struct ZHuff {
    U16 fast[512];
    U16 firstcode[16], firstsym[16];
    int maxcode[17];
    U8 size[288];
    U16 value[288];
} ZHuff;

typedef struct ZState {
    const U8 *in, *in_end;
    U32 buf;
    int bits;
    U8 *out;
    size_t pos, cap;
} ZState;

static ZHuff s_zlen, s_zdist;

static int z_rev16(int v)
{
    v = ((v & 0xAAAA) >> 1) | ((v & 0x5555) << 1);
    v = ((v & 0xCCCC) >> 2) | ((v & 0x3333) << 2);
    v = ((v & 0xF0F0) >> 4) | ((v & 0x0F0F) << 4);
    return ((v & 0xFF00) >> 8) | ((v & 0x00FF) << 8);
}

static int z_build(ZHuff *z, const U8 *sizes, int num)
{
    int i, k = 0, code = 0, next[16], cnt[17];
    memset(cnt, 0, sizeof cnt);
    memset(z->fast, 0, sizeof z->fast);
    for (i = 0; i < num; i++) {
        cnt[sizes[i]]++;
    }
    cnt[0] = 0;
    for (i = 1; i < 16; i++) {
        next[i] = code;
        z->firstcode[i] = (U16)code;
        z->firstsym[i] = (U16)k;
        code += cnt[i];

        if (cnt[i] && code - 1 >= (1 << i)) {
            return 0;
        }

        z->maxcode[i] = code << (16 - i);
        code <<= 1;
        k += cnt[i];
    }
    z->maxcode[16] = 0x10000;
    for (i = 0; i < num; i++) {
        int s = sizes[i];
        if (s) {
            int c = next[s] - z->firstcode[s] + z->firstsym[s];
            z->size[c] = (U8)s;
            z->value[c] = (U16)i;

            if (s <= 9) {
                int j = z_rev16(next[s]) >> (16 - s);
                for (; j < 512; j += 1 << s) {
                    z->fast[j] = (U16)(s << 9 | i);
                }
            }

            next[s]++;
        }
    }
    return 1;
}

static void z_fill(ZState *z)
{
    do {
        if (z->in < z->in_end) {
            z->buf |= (U32)*z->in << z->bits;
        }

        z->in++; /* past the end: zero bits; the caller checks */
        z->bits += 8;
    } while (z->bits <= 24);
}

static U32 z_bits(ZState *z, int n)
{
    U32 v;

    if (z->bits < n) {
        z_fill(z);
    }

    v = z->buf & ((1u << n) - 1);
    z->buf >>= n;
    z->bits -= n;
    return v;
}

static int z_sym(ZState *z, const ZHuff *h)
{
    int b, s, k;

    if (z->bits < 16) {
        z_fill(z);
    }

    b = h->fast[z->buf & 511];
    if (b) {
        s = b >> 9;
        z->buf >>= s;
        z->bits -= s;
        return b & 511;
    }

    k = z_rev16((int)(z->buf & 0xFFFF));
    for (s = 10; s < 16 && k >= h->maxcode[s]; s++) {
    }

    if (s >= 16) {
        return -1;
    }

    b = (k >> (16 - s)) - h->firstcode[s] + h->firstsym[s];
    if (b < 0 || b >= 288 || h->size[b] != s) {
        return -1;
    }

    z->buf >>= s;
    z->bits -= s;
    return h->value[b];
}

/* Raw deflate data -> out[0..cap). Returns the number of bytes produced; it
   stops early at damaged data, at the end of the input and when out is full. */
static size_t z_inflate(const U8 *in, size_t n, U8 *out, size_t cap)
{
    static const U16 lbase[31] = {3,  4,   5,   6,   7,   8,   9,   10, 11, 13, 15,
                                  17, 19,  23,  27,  31,  35,  43,  51, 59, 67, 83,
                                  99, 115, 131, 163, 195, 227, 258, 0,  0};
    static const U8 lextra[31] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
                                  3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0, 0, 0};
    static const U16 dbase[32] = {
        1,   2,   3,   4,   5,    7,    9,    13,   17,   25,   33,   49,    65,    97,    129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577, 0,   0};
    static const U8 dextra[32] = {0, 0, 0, 0, 1, 1, 2,  2,  3,  3,  4,  4,  5,  5,  6, 6,
                                  7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13, 0, 0};
    static const U8 order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    static U8 lens[288 + 32 + 138];
    ZState z;
    int final, type, i;

    z.in = in;
    z.in_end = in + n;
    z.buf = 0;
    z.bits = 0;
    z.out = out;
    z.pos = 0;
    z.cap = cap;
    do {
        if (z.in > z.in_end + 4) {
            break; /* ran out of input */
        }

        final = (int)z_bits(&z, 1);

        type = (int)z_bits(&z, 2);
        if (type == 0) { /* stored */
            U32 len;
            z_bits(&z, z.bits & 7);
            len = z_bits(&z, 16);
            z_bits(&z, 16);
            while (len && z.bits >= 8 && z.pos < cap) {
                out[z.pos++] = (U8)z_bits(&z, 8);
                len--;
            }
            while (len && z.in < z.in_end && z.pos < cap) {
                out[z.pos++] = *z.in++;
                len--;
            }

            if (len) {
                break;
            }

            continue;
        }

        if (type == 3) {
            break;
        }

        if (type == 1) { /* fixed codes */
            for (i = 0; i < 144; i++) {
                lens[i] = 8;
            }
            for (; i < 256; i++) {
                lens[i] = 9;
            }
            for (; i < 280; i++) {
                lens[i] = 7;
            }
            for (; i < 288; i++) {
                lens[i] = 8;
            }
            for (i = 0; i < 32; i++) {
                lens[288 + i] = 5;
            }

            if (!z_build(&s_zlen, lens, 288) || !z_build(&s_zdist, lens + 288, 32)) {
                break;
            }
        } else { /* codes sent in the block */
            int hlit = (int)z_bits(&z, 5) + 257, hdist = (int)z_bits(&z, 5) + 1,
                hclen = (int)z_bits(&z, 4) + 4, k = 0;
            U8 cl[19];
            memset(cl, 0, sizeof cl);
            for (i = 0; i < hclen; i++) {
                cl[order[i]] = (U8)z_bits(&z, 3);
            }

            if (!z_build(&s_zlen, cl, 19)) {
                break;
            }

            while (k < hlit + hdist) {
                int c = z_sym(&z, &s_zlen), rep, fill = 0;
                if (c < 0 || c > 18) {
                    break;
                }

                if (c < 16) {
                    lens[k++] = (U8)c;
                    continue;
                }

                if (c == 16) {
                    if (!k) {
                        break;
                    }

                    rep = 3 + (int)z_bits(&z, 2);
                    fill = lens[k - 1];
                } else if (c == 17) {
                    rep = 3 + (int)z_bits(&z, 3);
                } else {
                    rep = 11 + (int)z_bits(&z, 7);
                }

                if (k + rep > hlit + hdist) {
                    break;
                }

                while (rep--) {
                    lens[k++] = (U8)fill;
                }
            }

            if (k != hlit + hdist) {
                break;
            }

            for (i = hdist - 1; i >= 0; i--) {
                lens[288 + i] = lens[hlit + i]; /* moves up (hlit <= 288): last one first */
            }

            if (!z_build(&s_zlen, lens, hlit) || !z_build(&s_zdist, lens + 288, hdist)) {
                break;
            }
        }

        for (;;) {
            int s = z_sym(&z, &s_zlen);
            if (s < 0) {
                return z.pos;
            }

            if (s < 256) {
                if (z.pos >= cap) {
                    return z.pos;
                }

                out[z.pos++] = (U8)s;
            } else if (s == 256) {
                break;
            } else {
                U32 len, dist;
                int ds;
                s -= 257;

                if (s >= 29) {
                    return z.pos;
                }

                len = lbase[s] + (lextra[s] ? z_bits(&z, lextra[s]) : 0);

                ds = z_sym(&z, &s_zdist);
                if (ds < 0 || ds >= 30) {
                    return z.pos;
                }

                dist = dbase[ds] + (dextra[ds] ? z_bits(&z, dextra[ds]) : 0);
                if (dist > z.pos) {
                    return z.pos;
                }

                if (len > cap - z.pos) {
                    len = (U32)(cap - z.pos);
                }

                {
                    U8 *o = out + z.pos;
                    const U8 *f = o - dist;
                    z.pos += len;
                    while (len--) {
                        *o++ = *f++;
                    }
                }

                if (z.pos >= cap) {
                    return z.pos;
                }
            }

            if (z.in > z.in_end + 4) {
                return z.pos;
            }
        }
    } while (!final);
    return z.pos;
}

/* ------------------------------------------------------------------ PNG */

typedef struct PngInfo {
    int w, h, depth, ctype, interlace;
    int ch, bpp_bits, fbpp; /* channels, bits per pixel, bytes per pixel for the filters */
    U32 pal[256];           /* 0xAARRGGBB */
    int key, kr, kg, kb;    /* colour key of tRNS (as stored, up to 16 bits) */
} PngInfo;

static __inline int png_iabs(int x)
{
    int m = x >> 31;
    return (x ^ m) - m;
}

static __inline int png_paeth(int a, int b, int c)
{
    int d1 = b - c, d2 = a - c;
    int pa = png_iabs(d1), pb = png_iabs(d2), pc = png_iabs(d1 + d2);
    return (pa <= pb && pa <= pc) ? a : (pb <= pc ? b : c);
}

/* Undo the filter of one row in place. prior: the row above, or NULL. */
static int png_unfilter(int ft, U8 *cur, const U8 *prior, int n, int bpp)
{
    int i, lim = bpp < n ? bpp : n;
    switch (ft) {
    case 0: break;
    case 1:
        for (i = bpp; i < n; i++) {
            cur[i] = (U8)(cur[i] + cur[i - bpp]);
        }
        break;
    case 2:
        if (prior) {
            for (i = 0; i < n; i++) {
                cur[i] = (U8)(cur[i] + prior[i]);
            }
        }

        break;
    case 3:
        if (!prior) {
            for (i = bpp; i < n; i++) {
                cur[i] = (U8)(cur[i] + (cur[i - bpp] >> 1));
            }
        } else {
            for (i = 0; i < lim; i++) {
                cur[i] = (U8)(cur[i] + (prior[i] >> 1));
            }
            for (i = bpp; i < n; i++) {
                cur[i] = (U8)(cur[i] + (((int)cur[i - bpp] + (int)prior[i]) >> 1));
            }
        }

        break;
    case 4:
        if (!prior) {
            for (i = bpp; i < n; i++) {
                cur[i] = (U8)(cur[i] + cur[i - bpp]);
            }
        } else {
            for (i = 0; i < lim; i++) {
                cur[i] = (U8)(cur[i] + prior[i]);
            }
            for (i = bpp; i < n; i++) {
                cur[i] = (U8)(cur[i] + png_paeth(cur[i - bpp], prior[i], prior[i - bpp]));
            }
        }

        break;
    default: return 0;
    }
    return 1;
}

/* Turn `count` pixels of one unfiltered row into 0xAARRGGBB at out[0], out[step], ... */
static void png_row(const PngInfo *pi, const U8 *row, int count, U32 *out, int step)
{
    int i, depth = pi->depth;

    if (pi->ctype == 2 && depth == 8 && !pi->key) {
        for (i = 0; i < count; i++, row += 3, out += step) {
            *out = IMG_RGB(row[0], row[1], row[2]);
        }
        return;
    }

    if (pi->ctype == 6 && depth == 8) {
        for (i = 0; i < count; i++, row += 4, out += step) {
            *out = (U32)row[3] << 24 | (U32)row[0] << 16 | (U32)row[1] << 8 | row[2];
        }
        return;
    }

    for (i = 0; i < count; i++, out += step) {
        U32 s[4] = {0, 0, 0, 0}, v[4] = {0, 0, 0, 0}, a = 255;
        int c;
        for (c = 0; c < pi->ch; c++) { /* the samples as stored */
            if (depth == 16) {
                s[c] = rd16be(row + (i * pi->ch + c) * 2);
            } else if (depth == 8) {
                s[c] = row[i * pi->ch + c];
            } else {
                s[c] = (row[(i * depth) >> 3] >> (8 - depth - ((i * depth) & 7))) &
                       ((1u << depth) - 1);
            }

            v[c] = depth == 16 ? s[c] >> 8 : depth == 8 ? s[c] : s[c] * 255 / ((1u << depth) - 1);
        }
        switch (pi->ctype) {
        case 0:
            if (pi->key && s[0] == (U32)pi->kr) {
                a = 0;
            }

            *out = a << 24 | v[0] << 16 | v[0] << 8 | v[0];
            break;
        case 2:
            if (pi->key && s[0] == (U32)pi->kr && s[1] == (U32)pi->kg && s[2] == (U32)pi->kb) {
                a = 0;
            }

            *out = a << 24 | v[0] << 16 | v[1] << 8 | v[2];
            break;
        case 3: *out = pi->pal[s[0] & 255]; break;
        case 4: *out = v[1] << 24 | v[0] << 16 | v[0] << 8 | v[0]; break;
        default: *out = v[3] << 24 | v[0] << 16 | v[1] << 8 | v[2]; break;
        }
    }
}

static const char *png_decode(const U8 *d, size_t n, Image *im)
{
    static const U8 xorig[7] = {0, 4, 0, 2, 0, 1, 0}, yorig[7] = {0, 0, 4, 0, 2, 0, 1};
    static const U8 xspc[7] = {8, 8, 4, 4, 2, 2, 1}, yspc[7] = {8, 8, 8, 4, 4, 2, 2};
    static PngInfo pi;
    size_t pos, zlen = 0, zpos = 0, rawsize = 0, got, k, np;
    int pass, npass, seen_ihdr = 0, npal = 0, i;
    U8 *zbuf = NULL, *raw = NULL, *p;
    const char *e = NULL;

    memset(&pi, 0, sizeof pi);

    if (n < 8 || rd32be(d + 4) != 0x0D0A1A0Au) {
        return "the PNG signature is damaged";
    }

    /* first pass over the chunks: the header, the palette, and the size of the image data */
    for (pos = 8; pos + 12 <= n;) {
        U32 len = rd32be(d + pos), type = rd32be(d + pos + 4);
        const U8 *c = d + pos + 8;

        if (len > n - pos - 12) {
            if (type != 0x49444154u) {
                break; /* a cut-short IDAT: use what is there */
            }

            len = (U32)(n - pos - 8);
        }

        if (type == 0x49484452u) { /* IHDR */
            if (len < 13) {
                return "the PNG header is damaged";
            }

            pi.w = (int)rd32be(c);
            pi.h = (int)rd32be(c + 4);
            pi.depth = c[8];
            pi.ctype = c[9];
            pi.interlace = c[12];

            if (rd32be(c) > IMG_MAX_SIDE || rd32be(c + 4) > IMG_MAX_SIDE) {
                return img_new(im, IMG_MAX_SIDE + 1, 1);
            }

            if (c[10] || c[11] || pi.interlace > 1) {
                return "this kind of PNG is not supported";
            }

            pi.ch = pi.ctype == 0 || pi.ctype == 3 ? 1
                    : pi.ctype == 2                ? 3
                    : pi.ctype == 4                ? 2
                    : pi.ctype == 6                ? 4
                                                   : 0;
            if (!pi.ch ||
                (pi.depth != 1 && pi.depth != 2 && pi.depth != 4 && pi.depth != 8 &&
                 pi.depth != 16) ||
                (pi.depth < 8 && pi.ctype != 0 && pi.ctype != 3) ||
                (pi.depth == 16 && pi.ctype == 3)) {
                return "the PNG header is damaged";
            }

            pi.bpp_bits = pi.ch * pi.depth;
            pi.fbpp = pi.bpp_bits >= 8 ? pi.bpp_bits / 8 : 1;
            for (i = 0; i < 256; i++) {
                pi.pal[i] = 0xFF000000u;
            }
            seen_ihdr = 1;
        } else if (!seen_ihdr) {
            return "the PNG header is missing";
        } else if (type == 0x504C5445u) { /* PLTE */
            npal = (int)(len / 3 > 256 ? 256 : len / 3);
            for (i = 0; i < npal; i++) {
                pi.pal[i] = IMG_RGB(c[i * 3], c[i * 3 + 1], c[i * 3 + 2]);
            }
        } else if (type == 0x74524E53u) { /* tRNS */
            if (pi.ctype == 3) {
                for (i = 0; i < (int)len && i < 256; i++) {
                    pi.pal[i] = (pi.pal[i] & 0x00FFFFFFu) | (U32)c[i] << 24;
                }
            } else if (pi.ctype == 0 && len >= 2) {
                pi.key = 1;
                pi.kr = (int)rd16be(c);
            } else if (pi.ctype == 2 && len >= 6) {
                pi.key = 1;
                pi.kr = (int)rd16be(c);
                pi.kg = (int)rd16be(c + 2);
                pi.kb = (int)rd16be(c + 4);
            }
        } else if (type == 0x49444154u) { /* IDAT */
            zlen += len;
        } else if (type == 0x49454E44u) { /* IEND */
            break;
        }

        pos += (size_t)len + 12;
    }

    if (!seen_ihdr) {
        return "the PNG header is missing";
    }

    if (zlen < 3) {
        return "the file holds no picture data";
    }

    if ((e = img_new(im, pi.w, pi.h)) != NULL) {
        return e;
    }

    im->fmt = "PNG";
    im->bits = pi.bpp_bits;

    /* size of the unfiltered data: every row has one filter byte in front */
    npass = pi.interlace ? 7 : 1;
    for (pass = 0; pass < npass; pass++) {
        int pw = pi.interlace ? (pi.w - xorig[pass] + xspc[pass] - 1) / xspc[pass] : pi.w;

        int ph = pi.interlace ? (pi.h - yorig[pass] + yspc[pass] - 1) / yspc[pass] : pi.h;
        if (pw > 0 && ph > 0) {
            rawsize += (size_t)ph * (1 + ((size_t)pw * pi.bpp_bits + 7) / 8);
        }
    }
    zbuf = (U8 *)img_alloc(zlen);

    raw = (U8 *)img_alloc(rawsize);
    if (!zbuf || !raw) {
        e = "not enough memory for the picture";
        goto done;
    }

    for (pos = 8; pos + 12 <= n;) { /* second pass: join the IDAT chunks */
        U32 len = rd32be(d + pos), type = rd32be(d + pos + 4);
        if (len > n - pos - 12) {
            if (type != 0x49444154u) {
                break;
            }

            len = (U32)(n - pos - 8);
        }

        if (type == 0x49444154u) {
            const U8 *c = d + pos + 8;
            for (k = 0; k < len && zpos < zlen; k++) {
                zbuf[zpos++] = c[k];
            }
        } else if (type == 0x49454E44u) {
            break;
        }

        pos += (size_t)len + 12;
    }

    if ((zbuf[0] & 15) != ZLIB_CM_DEFLATE) {
        e = "the picture data is damaged";
        goto done;
    }

    got = z_inflate(zbuf + 2, zlen - 2, raw, rawsize);
    if (!got) {
        e = "the picture data is damaged";
        goto done;
    }

    /* Missing data (a cut-short or damaged file) stays zero: the rows that
       arrived are shown, the rest is black. */

    p = raw;
    for (pass = 0; pass < npass && !e; pass++) {
        int x0 = pi.interlace ? xorig[pass] : 0, dx = pi.interlace ? xspc[pass] : 1;
        int y0 = pi.interlace ? yorig[pass] : 0, dy = pi.interlace ? yspc[pass] : 1;
        int pw = (pi.w - x0 + dx - 1) / dx, ph = (pi.h - y0 + dy - 1) / dy, y;
        int rb = (int)(((size_t)pw * pi.bpp_bits + 7) / 8);
        const U8 *prior = NULL;

        if (pw <= 0 || ph <= 0) {
            continue;
        }

        for (y = 0; y < ph; y++, p += rb + 1) {
            if ((size_t)(p - raw) >= got) {
                break; /* nothing more arrived */
            }

            if (!png_unfilter(p[0], p + 1, prior, rb, pi.fbpp)) {
                e = "the picture data is damaged";
                break;
            }

            png_row(&pi, p + 1, pw, im->px + (size_t)(y0 + y * dy) * pi.w + x0, dx);
            prior = p + 1;
        }

        if ((size_t)(p - raw) >= got) {
            break;
        }
    }
    np = (size_t)pi.w * pi.h;

    if (!e && (pi.ctype >= 4 || pi.key || pi.ctype == 3)) {
        for (k = 0; k < np && !im->alpha; k++) {
            im->alpha = (im->px[k] >> 24) != 255;
        }
    }

    if (!e && got < rawsize && !pi.interlace) {
        /* rows that never arrived are opaque black, not transparent */
        size_t rows = got / (1 + ((size_t)pi.w * pi.bpp_bits + 7) / 8);
        for (k = rows * pi.w; k < np; k++) {
            im->px[k] = 0xFF000000u;
        }
    }

done:
    img_release(zbuf);
    img_release(raw);
    return e;
}

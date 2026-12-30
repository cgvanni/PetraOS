/* imgjpeg.h - JPEG decoder for imgdec.h. Written for this repository.
   Baseline, extended sequential and progressive JPEG with Huffman coding and
   8-bit samples; grey, YCbCr, RGB and CMYK/YCCK; any sampling factors (the
   smaller planes are enlarged with linear interpolation); restart intervals;
   the Exif orientation is applied. Not supported: arithmetic coding, lossless
   and hierarchical JPEG, 12-bit samples.

   The whole file is first decoded to coefficients (the only way for a
   progressive file), then each component is transformed to samples, then the
   components are combined into pixels. Damaged scan data ends that scan; what
   was decoded before it is shown. */
#pragma once
#include "imgdec.h"

#ifndef PropertyTagOrientation
#define PropertyTagOrientation 0x0112
#endif

typedef struct JHuff {
    U16 fast[512]; /* index of the symbol for codes of up to 9 bits; 0xFFFF: a longer code */
    U16 code[256];
    U8 values[256];
    U8 size[257];
    U32 maxcode[18];
    int delta[17];
    int ok;
} JHuff;

typedef struct JComp {
    int id, h, v, tq; /* sampling factors, quantization table */
    int td, ta;       /* Huffman tables of the current scan */
    int pred;         /* DC predictor */
    int bw, bh;       /* blocks stored: per row, rows (whole MCUs) */
    int cw, ch;       /* samples that belong to the picture */
    int sbw, sbh;     /* blocks per row / rows in a scan of this component alone */
    short *coef;      /* bw * bh * 64 coefficients, each block in natural order */
    U8 *plane;        /* bw * 8 by bh * 8 samples */
} JComp;

typedef struct Jpeg {
    const U8 *d;
    size_t n, pos;
    U32 buf; /* bit buffer, next bit at the top */
    int bits, marker, nomore;
    int w, h, ncomp, progressive, hmax, vmax, mcux, mcuy, restart;
    int ss, se, ah, al, eobrun;
    int adobe;  /* colour transform of the Adobe marker; -1: no such marker */
    int orient; /* Exif orientation 1..8 */
    int have_frame, scans, streamed;
    U16 q[4][64]; /* natural order */
    JHuff hdc[4], hac[4];
    JComp c[4];
} Jpeg;

static Jpeg s_jpg;

/* zigzag position -> natural position; 15 more entries so that a damaged run cannot leave the block
 */
static const U8 j_zig[64 + 15] = {0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,
                                  12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6,  7,  14, 21, 28,
                                  35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
                                  58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
                                  63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63};

static int j_build(JHuff *h, const U8 *count)
{
    int i, j, k = 0, n;
    U32 code = 0;
    h->ok = 0;
    for (i = 0; i < 16; i++) {
        for (j = 0; j < count[i]; j++) {
            if (k >= 256) {
                return 0;
            }

            h->size[k++] = (U8)(i + 1);
        }
    }
    h->size[k] = 0;
    n = k;
    k = 0;
    for (j = 1; j <= 16; j++) {
        h->delta[j] = k - (int)code;

        if (h->size[k] == j) {
            while (h->size[k] == j) {
                h->code[k++] = (U16)code++;
            }

            if (code - 1 >= (1u << j)) {
                return 0;
            }
        }

        h->maxcode[j] = code << (16 - j);
        code <<= 1;
    }
    h->maxcode[17] = 0xFFFFFFFFu;
    for (i = 0; i < 512; i++) {
        h->fast[i] = 0xFFFF;
    }
    for (i = 0; i < n; i++) {
        int s = h->size[i];
        if (s <= 9) {
            int c = h->code[i] << (9 - s), m = 1 << (9 - s);
            for (j = 0; j < m; j++) {
                h->fast[c + j] = (U16)i;
            }
        }
    }
    h->ok = 1;
    return 1;
}

/* Put more bytes of the scan into the bit buffer. At a marker (and at the end
   of the file) it stops taking bytes; from then on it supplies zero bits. */
static void j_grow(Jpeg *j)
{
    do {
        U32 b = 0;

        if (!j->nomore) {
            if (j->pos >= j->n) {
                j->nomore = 1;
            } else {
                b = j->d[j->pos++];
                if (b == 0xFF) {
                    U32 c = j->pos < j->n ? j->d[j->pos++] : 0xD9;
                    while (c == 0xFF) {
                        c = j->pos < j->n ? j->d[j->pos++] : 0xD9;
                    }

                    if (c) {
                        j->marker = (int)c;
                        j->nomore = 1;
                        return;
                    }
                }
            }
        }

        j->buf |= b << (24 - j->bits);
        j->bits += 8;
    } while (j->bits <= 24);
}

/* The next Huffman symbol, or -1 (damaged data, or the data ended). */
static int j_decode(Jpeg *j, const JHuff *h)
{
    U32 temp;
    int c, k;

    if (j->bits < 16) {
        j_grow(j);
    }

    k = h->fast[(j->buf >> 23) & 511];
    if (k != 0xFFFF) {
        int s = h->size[k];
        if (s > j->bits) {
            return -1;
        }

        j->buf <<= s;
        j->bits -= s;
        return h->values[k];
    }

    temp = j->buf >> 16;
    for (k = 10; k < 17 && temp >= h->maxcode[k]; k++) {
    }

    if (k == 17 || k > j->bits) {
        return -1;
    }

    c = (int)((j->buf >> (32 - k)) & ((1u << k) - 1)) + h->delta[k];
    if (c < 0 || c >= 256) {
        return -1;
    }

    j->buf <<= k;
    j->bits -= k;
    return h->values[c];
}

/* The next n bits (0..16) as a number. */
static int j_receive(Jpeg *j, int n)
{
    U32 k;

    if (n <= 0 || n > 16) {
        return 0;
    }

    if (j->bits < n) {
        j_grow(j);
    }

    if (j->bits < n) {
        j_grow(j); /* the first call may have stopped at a marker */
    }

    k = j->buf >> (32 - n);
    j->buf <<= n;
    j->bits -= n;
    return (int)k;
}

/* The next n bits as a signed coefficient value (JPEG "EXTEND"). */
static int j_extend(Jpeg *j, int n)
{
    int k;

    if (n <= 0 || n > 16) {
        return 0;
    }

    k = j_receive(j, n);
    return k < (1 << (n - 1)) ? k - (1 << n) + 1 : k;
}

/* One block of a sequential scan: all 64 coefficients. 0 = damaged data. */
static int j_block_seq(Jpeg *j, JComp *c, short *data)
{
    const JHuff *ha = &j->hac[c->ta];

    int t = j_decode(j, &j->hdc[c->td]), k = 1;
    if (t < 0 || t > 15) {
        return 0;
    }

    c->pred += t ? j_extend(j, t) : 0;
    data[0] = (short)c->pred;
    do {
        int rs = j_decode(j, ha), s, r;
        if (rs < 0) {
            return 0;
        }

        s = rs & 15;
        r = rs >> 4;

        if (!s) {
            if (rs != 0xF0) {
                break;
            }

            k += 16;
        } else {
            k += r;
            data[j_zig[k++]] = (short)j_extend(j, s);
        }
    } while (k < 64);
    return 1;
}

/* One block of a progressive DC scan. */
static int j_block_dc(Jpeg *j, JComp *c, short *data)
{
    if (j->ah == 0) {
        int t = j_decode(j, &j->hdc[c->td]);
        if (t < 0 || t > 15) {
            return 0;
        }

        c->pred += t ? j_extend(j, t) : 0;
        data[0] = (short)(c->pred * (1 << j->al));
    } else if (j_receive(j, 1)) {
        data[0] = (short)(data[0] + (1 << j->al));
    }

    return 1;
}

static void j_refine(Jpeg *j, short *p, int bit)
{
    if (j_receive(j, 1) && !(*p & bit)) {
        *p = (short)(*p > 0 ? *p + bit : *p - bit);
    }
}

/* One block of a progressive AC scan (coefficients ss..se of one component). */
static int j_block_ac(Jpeg *j, JComp *c, short *data)
{
    const JHuff *ha = &j->hac[c->ta];
    int k = j->ss, bit = 1 << j->al;

    if (j->ah == 0) { /* first pass over these coefficients */
        if (j->eobrun) {
            j->eobrun--;
            return 1;
        }

        do {
            int rs = j_decode(j, ha), s, r;
            if (rs < 0) {
                return 0;
            }

            s = rs & 15;
            r = rs >> 4;

            if (!s) {
                if (r < 15) { /* this block and eobrun more end here */
                    j->eobrun = (1 << r) - 1;

                    if (r) {
                        j->eobrun += j_receive(j, r);
                    }

                    break;
                }

                k += 16;
            } else {
                k += r;
                data[j_zig[k++]] = (short)(j_extend(j, s) * bit);
            }
        } while (k <= j->se);
        return 1;
    }

    if (j->eobrun) { /* refinement: one more bit for the coefficients set so far */
        j->eobrun--;
        for (; k <= j->se; k++) {
            short *p = &data[j_zig[k]];
            if (*p) {
                j_refine(j, p, bit);
            }
        }
        return 1;
    }

    do {
        int rs = j_decode(j, ha), s, r;
        if (rs < 0) {
            return 0;
        }

        s = rs & 15;
        r = rs >> 4;

        if (!s) {
            if (r < 15) {
                j->eobrun = (1 << r) - 1;

                if (r) {
                    j->eobrun += j_receive(j, r);
                }

                r = 64; /* to the end of the block */
            }
        } else {
            if (s != 1) {
                return 0;
            }

            s = j_receive(j, 1) ? bit : -bit;
        }

        while (k <= j->se) {
            short *p = &data[j_zig[k++]];
            if (*p) {
                j_refine(j, p, bit);
            } else {
                if (!r) {
                    *p = (short)s;
                    break;
                }

                r--;
            }
        }
    } while (k <= j->se);
    return 1;
}

static int j_block(Jpeg *j, JComp *c, short *data)
{
    return !j->progressive ? j_block_seq(j, c, data)
           : j->ss == 0    ? j_block_dc(j, c, data)
                           : j_block_ac(j, c, data);
}

/* At the end of a restart interval: 1 if the restart marker is there (the decoder state is reset).
 */
static int j_restart(Jpeg *j)
{
    int i;

    if (j->bits < 24) {
        j_grow(j);
    }

    if (j->marker < 0xD0 || j->marker > 0xD7) {
        return 0;
    }

    j->buf = 0;
    j->bits = 0;
    j->nomore = 0;
    j->marker = 0;
    j->eobrun = 0;
    for (i = 0; i < 4; i++) {
        j->c[i].pred = 0;
    }
    return 1;
}

/* Decode the scan data that starts at j->pos. ci: the ns components of the scan. */
static void j_scan(Jpeg *j, int ns, const int *ci)
{
    int todo = j->restart ? j->restart : 0x7FFFFFFF, i, x, y, mx, my;
    j->buf = 0;
    j->bits = 0;
    j->nomore = 0;
    j->marker = 0;
    j->eobrun = 0;
    for (i = 0; i < 4; i++) {
        j->c[i].pred = 0;
    }

    if (ns == 1) { /* one component: its own blocks, row by row */
        JComp *c = &j->c[ci[0]];
        for (y = 0; y < c->sbh; y++) {
            for (x = 0; x < c->sbw; x++) {
                if (!j_block(j, c, c->coef + ((size_t)y * c->bw + x) * 64)) {
                    return;
                }

                if (--todo <= 0) {
                    if (!j_restart(j)) {
                        return;
                    }

                    todo = j->restart;
                }
            }
        }
        return;
    }

    for (my = 0; my < j->mcuy; my++) { /* interleaved: MCU by MCU */
        for (mx = 0; mx < j->mcux; mx++) {
            for (i = 0; i < ns; i++) {
                JComp *c = &j->c[ci[i]];
                for (y = 0; y < c->v; y++) {
                    for (x = 0; x < c->h; x++) {
                        if (!j_block(j, c,
                                     c->coef +
                                         ((size_t)(my * c->v + y) * c->bw + mx * c->h + x) * 64)) {
                            return;
                        }
                    }
                }
            }

            if (--todo <= 0) {
                if (!j_restart(j)) {
                    return;
                }

                todo = j->restart;
            }
        }
    }
}

/* Inverse DCT of one block (coefficients times q) to 8 x 8 samples. The
   integer algorithm of Loeffler, Ligtenberg and Moschytz, 13-bit constants. */
static void j_idct(const short *in, const U16 *q, U8 *out, int stride)
{
    int ws[64], *w = ws, i;
    int t0, t1, t2, t3, t10, t11, t12, t13, z1, z2, z3, z4, z5;

    for (i = 0; i < 8; i++, in++, q++, w++) { /* columns */
        if (!(in[8] | in[16] | in[24] | in[32] | in[40] | in[48] | in[56])) {
            int dc = in[0] * q[0] * 4;
            w[0] = w[8] = w[16] = w[24] = w[32] = w[40] = w[48] = w[56] = dc;
            continue;
        }

        z2 = in[16] * q[16];
        z3 = in[48] * q[48];
        z1 = (z2 + z3) * 4433;
        t2 = z1 - z3 * 15137;
        t3 = z1 + z2 * 6270;
        z2 = in[0] * q[0];
        z3 = in[32] * q[32];
        t0 = (z2 + z3) * 8192;
        t1 = (z2 - z3) * 8192;
        t10 = t0 + t3;
        t13 = t0 - t3;
        t11 = t1 + t2;
        t12 = t1 - t2;
        t0 = in[56] * q[56];
        t1 = in[40] * q[40];
        t2 = in[24] * q[24];
        t3 = in[8] * q[8];
        z1 = t0 + t3;
        z2 = t1 + t2;
        z3 = t0 + t2;
        z4 = t1 + t3;
        z5 = (z3 + z4) * 9633;
        t0 *= 2446;
        t1 *= 16819;
        t2 *= 25172;
        t3 *= 12299;
        z1 *= -7373;
        z2 *= -20995;
        z3 *= -16069;
        z4 *= -3196;
        z3 += z5;
        z4 += z5;
        t0 += z1 + z3;
        t1 += z2 + z4;
        t2 += z2 + z3;
        t3 += z1 + z4;
#define J_D1(x) (((x) + (1 << 10)) >> 11)
        w[0] = J_D1(t10 + t3);
        w[56] = J_D1(t10 - t3);
        w[8] = J_D1(t11 + t2);
        w[48] = J_D1(t11 - t2);
        w[16] = J_D1(t12 + t1);
        w[40] = J_D1(t12 - t1);
        w[24] = J_D1(t13 + t0);
        w[32] = J_D1(t13 - t0);
#undef J_D1
    }
    for (i = 0, w = ws; i < 8; i++, w += 8, out += stride) { /* rows */
        int v[8], k;
        z2 = w[2];
        z3 = w[6];
        z1 = (z2 + z3) * 4433;
        t2 = z1 - z3 * 15137;
        t3 = z1 + z2 * 6270;
        t0 = (w[0] + w[4]) * 8192;
        t1 = (w[0] - w[4]) * 8192;
        t10 = t0 + t3;
        t13 = t0 - t3;
        t11 = t1 + t2;
        t12 = t1 - t2;
        t0 = w[7];
        t1 = w[5];
        t2 = w[3];
        t3 = w[1];
        z1 = t0 + t3;
        z2 = t1 + t2;
        z3 = t0 + t2;
        z4 = t1 + t3;
        z5 = (z3 + z4) * 9633;
        t0 *= 2446;
        t1 *= 16819;
        t2 *= 25172;
        t3 *= 12299;
        z1 *= -7373;
        z2 *= -20995;
        z3 *= -16069;
        z4 *= -3196;
        z3 += z5;
        z4 += z5;
        t0 += z1 + z3;
        t1 += z2 + z4;
        t2 += z2 + z3;
        t3 += z1 + z4;
        v[0] = t10 + t3;
        v[7] = t10 - t3;
        v[1] = t11 + t2;
        v[6] = t11 - t2;
        v[2] = t12 + t1;
        v[5] = t12 - t1;
        v[3] = t13 + t0;
        v[4] = t13 - t0;
        for (k = 0; k < 8; k++) {
            int s = ((v[k] + (1 << 17)) >> 18) + 128;
            out[k] = (U8)(s < 0 ? 0 : s > 255 ? 255 : s);
        }
    }
}

/* Exif data: take the orientation (tag 0x0112) of the first directory. */
static void j_exif(Jpeg *j, const U8 *s, int n)
{
    int le, cnt, i;
    U32 off;

    if (n < 16 || s[0] != 'E' || s[1] != 'x' || s[2] != 'i' || s[3] != 'f' || s[4] || s[5]) {
        return;
    }

    s += 6;
    n -= 6;

    if ((s[0] != 'I' && s[0] != 'M') || s[1] != s[0]) {
        return;
    }

    le = s[0] == 'I';

    off = le ? rd32le(s + 4) : rd32be(s + 4);
    if (off > (U32)n - 2) {
        return;
    }

    cnt = (int)(le ? rd16le(s + off) : rd16be(s + off));
    for (i = 0; i < cnt && off + 2 + (U32)(i + 1) * 12 <= (U32)n; i++) {
        const U8 *e = s + off + 2 + i * 12;
        if ((le ? rd16le(e) : rd16be(e)) == PropertyTagOrientation) {
            U32 v = le ? rd16le(e + 8) : rd16be(e + 8);
            if (v >= 1 && v <= 8) {
                j->orient = (int)v;
            }

            return;
        }
    }
}

/* Turn or mirror the picture as the Exif orientation o (2..8) says.
   Orientations 5..8 transpose rows and columns; 32x32 tiling keeps reads
   and writes in L1 cache. */
static const char *j_orient(Image *im, int o)
{
    int w = im->w, h = im->h, nw = o >= 5 ? h : w, nh = o >= 5 ? w : h, x, y, tx, ty;
    U32 *src = im->px, *dst = (U32 *)img_alloc((size_t)w * h * 4);

    if (!dst) {
        return "not enough memory for the picture";
    }

    if (o == 2) {
        for (y = 0; y < nh; y++) {
            const U32 *sr = src + (size_t)y * w;
            U32 *dr = dst + (size_t)y * nw;
            for (x = 0; x < nw; x++) {
                dr[x] = sr[w - 1 - x];
            }
        }
    } else if (o == 3) {
        for (y = 0; y < nh; y++) {
            const U32 *sr = src + (size_t)(h - 1 - y) * w;
            U32 *dr = dst + (size_t)y * nw;
            for (x = 0; x < nw; x++) {
                dr[x] = sr[w - 1 - x];
            }
        }
    } else if (o == 4) {
        for (y = 0; y < nh; y++) {
            memcpy(dst + (size_t)y * nw, src + (size_t)(h - 1 - y) * w, (size_t)nw * 4);
        }
    } else {
        for (ty = 0; ty < nh; ty += 32) {
            int y1 = ty + 32 < nh ? ty + 32 : nh;
            for (tx = 0; tx < nw; tx += 32) {
                int x1 = tx + 32 < nw ? tx + 32 : nw;

                if (o == 5) {
                    for (y = ty; y < y1; y++) {
                        U32 *dr = dst + (size_t)y * nw;
                        for (x = tx; x < x1; x++) {
                            dr[x] = src[(size_t)x * w + y];
                        }
                    }
                } else if (o == 6) {
                    for (y = ty; y < y1; y++) {
                        U32 *dr = dst + (size_t)y * nw;
                        for (x = tx; x < x1; x++) {
                            dr[x] = src[(size_t)(h - 1 - x) * w + y];
                        }
                    }
                } else if (o == 7) {
                    for (y = ty; y < y1; y++) {
                        U32 *dr = dst + (size_t)y * nw;
                        for (x = tx; x < x1; x++) {
                            dr[x] = src[(size_t)(h - 1 - x) * w + (w - 1 - y)];
                        }
                    }
                } else {
                    for (y = ty; y < y1; y++) {
                        U32 *dr = dst + (size_t)y * nw;
                        for (x = tx; x < x1; x++) {
                            dr[x] = src[(size_t)x * w + (w - 1 - y)];
                        }
                    }
                }
            }
        }
    }

    img_release(src);
    im->px = dst;
    im->w = nw;
    im->h = nh;
    return NULL;
}

static __inline U32 j_clamp(int v) { return (U32)(v < 0 ? 0 : v > 255 ? 255 : v); }

/* Convert one row of component samples into 0xFFRRGGBB pixels; colour-space
   dispatch is hoisted outside the pixel loop. */
static void j_colour_row(const Jpeg *j, int rgb, U32 *o, const U8 *const s[4], int w)
{
    int x;

    if (j->ncomp == 1) {
        const U8 *s0 = s[0];
        for (x = 0; x < w; x++) {
            o[x] = IMG_RGB(s0[x], s0[x], s0[x]);
        }
    } else if (rgb) {
        const U8 *s0 = s[0], *s1 = s[1], *s2 = s[2];
        for (x = 0; x < w; x++) {
            o[x] = IMG_RGB(s0[x], s1[x], s2[x]);
        }
    } else if (j->ncomp == 4 && j->adobe == 0) { /* CMYK, stored inverted */
        const U8 *s0 = s[0], *s1 = s[1], *s2 = s[2], *s3 = s[3];
        for (x = 0; x < w; x++) {
            U32 kk = s3[x];
            U32 r = (s0[x] * kk + 127) / 255;
            U32 g = (s1[x] * kk + 127) / 255;
            U32 b = (s2[x] * kk + 127) / 255;
            o[x] = IMG_RGB(r, g, b);
        }
    } else if (j->ncomp == 4 && j->adobe == 2) { /* YCCK */
        const U8 *s0 = s[0], *s1 = s[1], *s2 = s[2], *s3 = s[3];
        for (x = 0; x < w; x++) {
            int yy = (s0[x] << 20) + (1 << 19), cb = s1[x] - 128, cr = s2[x] - 128;
            U32 r = 255 - j_clamp((yy + cr * 1470104) >> 20);
            U32 g = 255 - j_clamp((yy - cr * 748826 - cb * 360853) >> 20);
            U32 b = 255 - j_clamp((yy + cb * 1858077) >> 20);
            U32 kk = s3[x];
            r = (r * kk + 127) / 255;
            g = (g * kk + 127) / 255;
            b = (b * kk + 127) / 255;
            o[x] = IMG_RGB(r, g, b);
        }
    } else { /* YCbCr */
        const U8 *s0 = s[0], *s1 = s[1], *s2 = s[2];
        for (x = 0; x < w; x++) {
            int yy = (s0[x] << 20) + (1 << 19), cb = s1[x] - 128, cr = s2[x] - 128;
            U32 r = j_clamp((yy + cr * 1470104) >> 20);
            U32 g = j_clamp((yy - cr * 748826 - cb * 360853) >> 20);
            U32 b = j_clamp((yy + cb * 1858077) >> 20);
            o[x] = IMG_RGB(r, g, b);
        }
    }
}

/* Build horizontal resampling lookup tables for components with h < hmax or v < vmax. */
static const char *j_init_resample(const Jpeg *j, int resample[4], U32 *xt[4], U8 *line[4])
{
    int ci, x;
    for (ci = 0; ci < j->ncomp; ci++) {
        const JComp *c = &j->c[ci];
        if (c->h == j->hmax && c->v == j->vmax) {
            continue;
        }

        resample[ci] = 1;
        xt[ci] = (U32 *)img_alloc((size_t)j->w * 4);

        line[ci] = (U8 *)img_alloc((size_t)j->w);
        if (!xt[ci] || !line[ci]) {
            return "not enough memory for the picture";
        }

        for (x = 0; x < j->w; x++) { /* sample position ((x + 1/2) * h / hmax) - 1/2 */
            int t = (2 * x + 1) * c->h - j->hmax, den = 2 * j->hmax, x0, f;
            if (t < 0) {
                t = 0;
            }

            x0 = t / den;
            f = (t % den) * 256 / den;

            if (x0 >= c->cw - 1) {
                x0 = c->cw - 1;
                f = 0;
            }

            xt[ci][x] = (U32)x0 << 8 | (U32)f;
        }
    }
    return NULL;
}

/* Stream a non-progressive single-scan JPEG one MCU row at a time: decode
   blocks into a 128-byte stack buffer, run IDCT into a 2-MCU-row circular
   strip per component, resample and colour-convert straight to im->px. */
static const char *j_scan_stream(Jpeg *j, int ns, const int *ci, Image *im)
{
    int todo = j->restart ? j->restart : 0x7FFFFFFF;
    int resample[4] = {0, 0, 0, 0}, strip_h[4] = {0, 0, 0, 0};
    U8 *strip[4] = {NULL, NULL, NULL, NULL};
    U32 *xt[4] = {NULL, NULL, NULL, NULL};
    U8 *line[4] = {NULL, NULL, NULL, NULL};
    int i, k, x, y, mx, my, y_out = 0, eof = 0, rgb;
    const char *e = NULL;

    if ((e = img_new(im, j->w, j->h)) != NULL) {
        return e;
    }

    im->fmt = "JPEG";
    im->bits = j->ncomp * 8;

    if ((e = j_init_resample(j, resample, xt, line)) != NULL) {
        goto done;
    }

    for (i = 0; i < j->ncomp; i++) {
        int pw = j->c[i].bw * 8;
        strip_h[i] = 16 * j->c[i].v; /* 2 MCU rows */

        strip[i] = (U8 *)img_alloc((size_t)pw * strip_h[i]);
        if (!strip[i]) {
            e = "not enough memory for the picture";
            goto done;
        }
    }
    rgb = j->ncomp == 3 && (j->adobe == 0 || (j->adobe < 0 && j->c[0].id == 'R' &&
                                              j->c[1].id == 'G' && j->c[2].id == 'B'));

    j->buf = 0;
    j->bits = 0;
    j->nomore = 0;
    j->marker = 0;
    j->eobrun = 0;
    for (i = 0; i < 4; i++) {
        j->c[i].pred = 0;
    }

    for (my = 0; my < j->mcuy; my++) {
        int slot = my & 1;

        if (ns == 1) {
            JComp *c = &j->c[ci[0]];
            int pw = c->bw * 8, base_y = slot * 8 * c->v;
            for (x = 0; x < c->sbw; x++) {
                short coef[64];
                memset(coef, 0, sizeof coef);

                if (!eof && !j_block_seq(j, c, coef)) {
                    eof = 1;
                }

                j_idct(coef, j->q[c->tq], strip[ci[0]] + (size_t)base_y * pw + x * 8, pw);

                if (!eof && --todo <= 0) {
                    if (!j_restart(j)) {
                        eof = 1;
                    } else {
                        todo = j->restart;
                    }
                }
            }
        } else {
            for (mx = 0; mx < j->mcux; mx++) {
                for (i = 0; i < ns; i++) {
                    JComp *c = &j->c[ci[i]];
                    int pw = c->bw * 8, base_y = slot * 8 * c->v;
                    for (y = 0; y < c->v; y++) {
                        for (x = 0; x < c->h; x++) {
                            short coef[64];
                            memset(coef, 0, sizeof coef);

                            if (!eof && !j_block_seq(j, c, coef)) {
                                eof = 1;
                            }

                            j_idct(coef, j->q[c->tq],
                                   strip[ci[i]] + (size_t)(base_y + y * 8) * pw +
                                       (mx * c->h + x) * 8,
                                   pw);
                        }
                    }
                }

                if (!eof && --todo <= 0) {
                    if (!j_restart(j)) {
                        eof = 1;
                    } else {
                        todo = j->restart;
                    }
                }
            }
        }

        /* Emit every image row whose needed sample rows are now in the strip. */
        while (y_out < j->h) {
            const U8 *s[4] = {NULL, NULL, NULL, NULL};
            int ready = 1;
            for (k = 0; k < j->ncomp; k++) {
                const JComp *c = &j->c[k];

                int avail = (my + 1) * 8 * c->v - 1;
                if (avail > c->ch - 1) {
                    avail = c->ch - 1;
                }

                if (!resample[k]) {
                    if (y_out > avail) {
                        ready = 0;
                        break;
                    }
                } else {
                    int t = (2 * y_out + 1) * c->v - j->vmax, den = 2 * j->vmax, y0, fy, y1;
                    if (t < 0) {
                        t = 0;
                    }

                    y0 = t / den;
                    fy = (t % den) * 256 / den;

                    if (y0 >= c->ch - 1) {
                        y0 = c->ch - 1;
                        fy = 0;
                    }

                    y1 = fy ? y0 + 1 : y0;
                    if (y1 > avail) {
                        ready = 0;
                        break;
                    }
                }
            }

            if (!ready) {
                break;
            }

            for (k = 0; k < j->ncomp; k++) {
                const JComp *c = &j->c[k];
                int pw = c->bw * 8;

                if (!resample[k]) {
                    s[k] = strip[k] + (size_t)(y_out % strip_h[k]) * pw;
                } else {
                    int t = (2 * y_out + 1) * c->v - j->vmax, den = 2 * j->vmax, y0, fy, y1;
                    const U8 *r0, *r1;
                    const U32 *tab = xt[k];
                    U8 *l = line[k];

                    if (t < 0) {
                        t = 0;
                    }

                    y0 = t / den;
                    fy = (t % den) * 256 / den;

                    if (y0 >= c->ch - 1) {
                        y0 = c->ch - 1;
                        fy = 0;
                    }

                    y1 = fy ? y0 + 1 : y0;
                    r0 = strip[k] + (size_t)(y0 % strip_h[k]) * pw;
                    r1 = strip[k] + (size_t)(y1 % strip_h[k]) * pw;
                    for (x = 0; x < j->w; x++) {
                        int x0 = (int)(tab[x] >> 8), f = (int)(tab[x] & 255), x1 = f ? x0 + 1 : x0;
                        int a = r0[x0] * (256 - f) + r0[x1] * f,
                            b = r1[x0] * (256 - f) + r1[x1] * f;
                        l[x] = (U8)((a * (256 - fy) + b * fy + 32768) >> 16);
                    }
                    s[k] = l;
                }
            }
            j_colour_row(j, rgb, im->px + (size_t)y_out * j->w, s, j->w);
            y_out++;
        }
    }
    j->streamed = 1;
done:
    for (k = 0; k < 4; k++) {
        img_release(strip[k]);
        img_release(xt[k]);
        img_release(line[k]);
    }
    return e;
}

/* Coefficients -> samples -> pixels (used for progressive and multi-scan files). */
static const char *j_output(Jpeg *j, Image *im)
{
    int ci, x, y, k, resample[4] = {0, 0, 0, 0}, rgb;
    U32 *xt[4] = {NULL, NULL, NULL,
                  NULL}; /* per column: left sample << 8 | weight of the right one */
    U8 *line[4] = {NULL, NULL, NULL, NULL};
    const char *e = NULL;

    if (j->streamed) {
        return j->orient >= 2 ? j_orient(im, j->orient) : NULL;
    }

    for (ci = 0; ci < j->ncomp; ci++) {
        JComp *c = &j->c[ci];
        int pw = c->bw * 8, bx, by;

        c->plane = (U8 *)img_alloc((size_t)pw * c->bh * 8);
        if (!c->plane) {
            return "not enough memory for the picture";
        }

        for (by = 0; by < c->bh; by++) {
            for (bx = 0; bx < c->bw; bx++) {
                j_idct(c->coef + ((size_t)by * c->bw + bx) * 64, j->q[c->tq],
                       c->plane + (size_t)by * 8 * pw + bx * 8, pw);
            }
        }
        img_release(c->coef);
        c->coef = NULL;
    }

    if ((e = img_new(im, j->w, j->h)) != NULL) {
        return e;
    }

    im->fmt = "JPEG";
    im->bits = j->ncomp * 8;

    if ((e = j_init_resample(j, resample, xt, line)) != NULL) {
        goto done;
    }

    rgb = j->ncomp == 3 && (j->adobe == 0 || (j->adobe < 0 && j->c[0].id == 'R' &&
                                              j->c[1].id == 'G' && j->c[2].id == 'B'));

    for (y = 0; y < j->h; y++) {
        const U8 *s[4] = {NULL, NULL, NULL, NULL};
        U32 *o = im->px + (size_t)y * j->w;
        for (ci = 0; ci < j->ncomp; ci++) {
            JComp *c = &j->c[ci];
            int pw = c->bw * 8;

            if (!resample[ci]) {
                s[ci] = c->plane + (size_t)y * pw;
            } else {
                int t = (2 * y + 1) * c->v - j->vmax, den = 2 * j->vmax, y0, fy;
                const U8 *r0, *r1;
                const U32 *tab = xt[ci];
                U8 *l = line[ci];

                if (t < 0) {
                    t = 0;
                }

                y0 = t / den;
                fy = (t % den) * 256 / den;

                if (y0 >= c->ch - 1) {
                    y0 = c->ch - 1;
                    fy = 0;
                }

                r0 = c->plane + (size_t)y0 * pw;
                r1 = fy ? r0 + pw : r0;
                for (x = 0; x < j->w; x++) {
                    int x0 = (int)(tab[x] >> 8), f = (int)(tab[x] & 255), x1 = f ? x0 + 1 : x0;
                    int a = r0[x0] * (256 - f) + r0[x1] * f, b = r1[x0] * (256 - f) + r1[x1] * f;
                    l[x] = (U8)((a * (256 - fy) + b * fy + 32768) >> 16);
                }
                s[ci] = l;
            }
        }
        j_colour_row(j, rgb, o, s, j->w);
    }

    if (j->orient >= 2) {
        e = j_orient(im, j->orient);
    }

done:
    for (k = 0; k < 4; k++) {
        img_release(xt[k]);
        img_release(line[k]);
    }
    return e;
}

/* The next marker code at or after j->pos; -1 at the end of the data. */
static int j_next_marker(Jpeg *j)
{
    int m;

    if (j->marker) {
        m = j->marker;
        j->marker = 0;
        return m;
    }

    while (j->pos + 1 < j->n) {
        if (j->d[j->pos] != 0xFF) {
            j->pos++;
            continue;
        }

        m = j->d[j->pos + 1];
        if (m == 0xFF) {
            j->pos++;
            continue;
        }

        j->pos += 2;

        if (m) {
            return m;
        }
    }
    return -1;
}

static const char *j_alloc_coefs(Jpeg *j)
{
    int i;
    for (i = 0; i < j->ncomp; i++) {
        JComp *c = &j->c[i];
        if (c->coef) {
            continue;
        }

        c->coef = (short *)img_alloc((size_t)c->bw * c->bh * 128);
        if (!c->coef) {
            return "not enough memory for the picture";
        }
    }
    return NULL;
}

static const char *j_frame(Jpeg *j, const U8 *s, int n)
{
    int i;
    unsigned __int64 total = 0;

    if (j->have_frame) {
        return "the file holds more than one picture frame";
    }

    if (n < 6) {
        return "the JPEG header is damaged";
    }

    if (s[0] != 8) {
        return "JPEG with 12-bit samples is not supported";
    }

    j->h = (int)rd16be(s + 1);
    j->w = (int)rd16be(s + 3);

    j->ncomp = s[5];
    if (j->ncomp != 1 && j->ncomp != 3 && j->ncomp != 4) {
        return "unsupported number of colour components";
    }

    if (n < 6 + j->ncomp * 3) {
        return "the JPEG header is damaged";
    }

    if (j->w <= 0 || j->h <= 0) {
        return "the picture has no size";
    }

    if (j->w > IMG_MAX_SIDE || j->h > IMG_MAX_SIDE ||
        (unsigned __int64)j->w * (unsigned)j->h > IMG_MAX_PIXELS) {
        return "the picture is too large (limit: 16384 pixels a side, 48 million pixels)";
    }

    j->hmax = j->vmax = 1;
    for (i = 0; i < j->ncomp; i++) {
        JComp *c = &j->c[i];
        c->id = s[6 + i * 3];
        c->h = s[7 + i * 3] >> 4;
        c->v = s[7 + i * 3] & 15;

        c->tq = s[8 + i * 3];
        if (c->h < 1 || c->h > 4 || c->v < 1 || c->v > 4 || c->tq > 3) {
            return "the JPEG header is damaged";
        }

        if (c->h > j->hmax) {
            j->hmax = c->h;
        }

        if (c->v > j->vmax) {
            j->vmax = c->v;
        }
    }
    j->mcux = (j->w + 8 * j->hmax - 1) / (8 * j->hmax);
    j->mcuy = (j->h + 8 * j->vmax - 1) / (8 * j->vmax);
    for (i = 0; i < j->ncomp; i++) {
        JComp *c = &j->c[i];
        c->bw = j->mcux * c->h;
        c->bh = j->mcuy * c->v;
        c->cw = (j->w * c->h + j->hmax - 1) / j->hmax;
        c->ch = (j->h * c->v + j->vmax - 1) / j->vmax;
        c->sbw = (c->cw + 7) / 8;
        c->sbh = (c->ch + 7) / 8;
        total += (unsigned __int64)c->bw * c->bh * 128;
    }

    if (total > (unsigned __int64)1 << 30) {
        return "not enough memory for the picture";
    }

    if (j->progressive) {
        const char *ce = j_alloc_coefs(j);
        if (ce) {
            return ce;
        }
    }

    j->have_frame = 1;
    return NULL;
}

static const char *jpeg_decode(const U8 *d, size_t n, Image *im)
{
    Jpeg *j = &s_jpg;
    const char *e = NULL;
    int i, k;

    memset(j, 0, sizeof *j);
    j->d = d;
    j->n = n;
    j->pos = 2;
    j->adobe = -1;
    j->orient = 1;
    for (;;) {
        int m = j_next_marker(j), len;
        const U8 *s;

        if (m < 0 || m == 0xD9) {
            break;
        }

        if (m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7)) {
            continue; /* markers without a length */
        }

        if (j->pos + 2 > n) {
            break;
        }

        len = (int)rd16be(d + j->pos);
        if (len < 2 || j->pos + (size_t)len > n) {
            break; /* the file is cut short here */
        }

        s = d + j->pos + 2;
        j->pos += (size_t)len;
        len -= 2;

        if (m == 0xDB) { /* quantization tables */
            while (len >= 65) {
                int wide = s[0] >> 4, t = s[0] & 15, sz = wide ? 129 : 65;
                if (t > 3 || wide > 1 || len < sz) {
                    e = "the JPEG tables are damaged";
                    break;
                }

                for (i = 0; i < 64; i++) {
                    j->q[t][j_zig[i]] = (U16)(wide ? rd16be(s + 1 + i * 2) : s[1 + i]);
                }
                s += sz;
                len -= sz;
            }
        } else if (m == 0xC4) { /* Huffman tables */
            while (len >= 17) {
                int tc = s[0] >> 4, th = s[0] & 15, total = 0;
                JHuff *h;
                for (i = 0; i < 16; i++) {
                    total += s[1 + i];
                }

                if (tc > 1 || th > 3 || total > 256 || len < 17 + total) {
                    e = "the JPEG tables are damaged";
                    break;
                }

                h = tc ? &j->hac[th] : &j->hdc[th];
                if (!j_build(h, s + 1)) {
                    e = "the JPEG tables are damaged";
                    break;
                }

                for (i = 0; i < total; i++) {
                    h->values[i] = s[17 + i];
                }
                s += 17 + total;
                len -= 17 + total;
            }
        } else if (m == 0xDD) { /* restart interval */
            if (len >= 2) {
                j->restart = (int)rd16be(s);
            }
        } else if (m == 0xC0 || m == 0xC1 || m == 0xC2) { /* frame header */
            j->progressive = m == 0xC2;
            e = j_frame(j, s, len);
        } else if (m == 0xC3 || (m >= 0xC5 && m <= 0xCF && m != 0xC8 && m != 0xCC)) {
            e = "this kind of JPEG (lossless, hierarchical or arithmetic coding) is not supported";
        } else if (m == 0xE1) {
            j_exif(j, s, len);
        } else if (m == 0xEE) {
            if (len >= 12 && s[0] == 'A' && s[1] == 'd' && s[2] == 'o' && s[3] == 'b' &&
                s[4] == 'e') {
                j->adobe = s[11];
            }
        } else if (m == 0xDA) { /* scan */
            int ns, ci[4];

            if (!j->have_frame) {
                e = "the JPEG header is missing";
                break;
            }

            ns = len >= 1 ? s[0] : 0;
            if (ns < 1 || ns > j->ncomp || len < 4 + ns * 2) {
                e = "the JPEG scan header is damaged";
                break;
            }

            for (i = 0; i < ns && !e; i++) {
                for (k = 0; k < j->ncomp && j->c[k].id != s[1 + i * 2]; k++) {
                }

                if (k == j->ncomp) {
                    e = "the JPEG scan header is damaged";
                    break;
                }

                ci[i] = k;
                j->c[k].td = s[2 + i * 2] >> 4;

                j->c[k].ta = s[2 + i * 2] & 15;
                if (j->c[k].td > 3 || j->c[k].ta > 3) {
                    e = "the JPEG scan header is damaged";
                }
            }

            if (e) {
                break;
            }

            j->ss = s[1 + ns * 2];
            j->se = s[2 + ns * 2];
            j->ah = s[3 + ns * 2] >> 4;
            j->al = s[3 + ns * 2] & 15;

            if (!j->progressive) {
                j->ss = 0;
                j->se = 63;
                j->ah = j->al = 0;
            } else if (j->ss > j->se || j->se > 63 || j->al > 13 || (j->ss == 0 && j->se != 0) ||
                       (j->ss > 0 && ns != 1)) {
                e = "the JPEG scan header is damaged";
                break;
            }

            for (i = 0; i < ns && !e; i++) { /* the tables this scan reads */
                const JComp *c = &j->c[ci[i]];

                int need_dc = !j->progressive || (j->ss == 0 && j->ah == 0),
                    need_ac = !j->progressive || j->ss > 0;
                if ((need_dc && !j->hdc[c->td].ok) || (need_ac && !j->hac[c->ta].ok)) {
                    e = "a JPEG table is missing";
                }
            }

            if (e) {
                break;
            }

            if (!j->progressive && j->scans == 0 && ns == j->ncomp) {
                e = j_scan_stream(j, ns, ci, im);
                if (e) {
                    break;
                }
            } else if (!j->streamed) {
                if ((e = j_alloc_coefs(j)) != NULL) {
                    break;
                }

                j_scan(j, ns, ci);
            }

            j->scans++;
        }

        if (e) {
            break;
        }
    }

    if (!e && !j->have_frame) {
        e = "the file holds no picture";
    }

    if (!e && !j->scans) {
        e = "the file holds no picture data";
    }

    if (!e) {
        e = j_output(j, im);
    }

    for (i = 0; i < 4; i++) {
        img_release(j->c[i].coef);
        img_release(j->c[i].plane);
        j->c[i].coef = NULL;
        j->c[i].plane = NULL;
    }
    return e;
}

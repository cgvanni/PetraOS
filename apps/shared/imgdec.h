/* imgdec.h - image decoders for PetraOS programs: the common part, and the
   small formats BMP, GIF (first picture) and PPM/PGM. PNG is in imgpng.h,
   JPEG in imgjpeg.h. Written for this repository; no C runtime is used.

   img_decode(data, size, &image) looks at the first bytes of the file,
   decodes it, and fills an Image: w * h pixels, top row first, each one
   0xAARRGGBB (the layout of a 32-bit top-down Windows DIB). It returns NULL,
   or a text that says why the file cannot be shown; then the Image is empty.
   img_free() releases the pixels.

   Memory comes from VirtualAlloc, so every block starts out zeroed. */
#pragma once
#include "mini.h"

typedef unsigned char U8;
typedef unsigned short U16;
typedef unsigned int U32;

typedef struct Image {
    int w, h;
    U32 *px;         /* w * h pixels, 0xAARRGGBB, top row first */
    int alpha;       /* 1: at least one pixel is not opaque */
    int bits;        /* bits per pixel as stored in the file */
    const char *fmt; /* "PNG", "JPEG", "BMP", "GIF", "PPM", "PGM" */
} Image;

#define IMG_MAX_SIDE   16384
#define IMG_MAX_PIXELS (48u * 1024 * 1024) /* 192 MB of pixels */

static void *img_alloc(size_t n)
{
    return n ? VirtualAlloc(NULL, n, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE) : NULL;
}

static void img_release(void *p)
{
    if (p) {
        VirtualFree(p, 0, MEM_RELEASE);
    }
}

static void img_free(Image *im)
{
    img_release(im->px);
    memset(im, 0, sizeof *im);
}

/* Set the size and allocate the (zeroed) pixels. NULL, or the reason it cannot be done. */
static const char *img_new(Image *im, int w, int h)
{
    if (w <= 0 || h <= 0) {
        return "the picture has no size";
    }

    if (w > IMG_MAX_SIDE || h > IMG_MAX_SIDE ||
        (unsigned __int64)w * (unsigned)h > IMG_MAX_PIXELS) {
        return "the picture is too large (limit: 16384 pixels a side, 48 million pixels)";
    }

    im->px = (U32 *)img_alloc((size_t)w * (size_t)h * 4);
    if (!im->px) {
        return "not enough memory for the picture";
    }

    im->w = w;
    im->h = h;
    return NULL;
}

static U32 rd16le(const U8 *p) { return p[0] | (U32)p[1] << 8; }
static U32 rd32le(const U8 *p) { return p[0] | (U32)p[1] << 8 | (U32)p[2] << 16 | (U32)p[3] << 24; }
static U32 rd16be(const U8 *p) { return (U32)p[0] << 8 | p[1]; }
static U32 rd32be(const U8 *p) { return (U32)p[0] << 24 | (U32)p[1] << 16 | (U32)p[2] << 8 | p[3]; }

#define IMG_RGB(r, g, b) (0xFF000000u | (U32)(r) << 16 | (U32)(g) << 8 | (U32)(b))

/* ------------------------------------------------------------------ BMP */

/* The field of `v` selected by `mask`, scaled to 0..255. */
static U32 bmp_field(U32 v, U32 mask)
{
    U32 shift = 0, bits = 0, m = mask;

    if (!mask) {
        return 0;
    }

    while (!(m & 1)) {
        m >>= 1;
        shift++;
    }
    while (m & 1) {
        m >>= 1;
        bits++;
    }
    v = (v & mask) >> shift;

    if (bits >= 8) {
        return v >> (bits - 8);
    }

    return v * 255 / ((1u << bits) - 1);
}

/* Run-length data (compression 1: 8 bits, 2: 4 bits) -> one palette index per pixel, in file row
 * order. */
static void bmp_rle(const U8 *p, const U8 *end, int bpp, U8 *idx, int w, int h)
{
    int x = 0, y = 0, i;
    while (p + 1 < end && y < h) {
        int c = *p++, v = *p++;
        if (c) {
            for (i = 0; i < c; i++, x++) {
                if (x < w) {
                    idx[y * w + x] = (U8)(bpp == 8 ? v : (i & 1) ? (v & 15) : (v >> 4));
                }
            }
        } else if (v == 0) {
            x = 0;
            y++;
        } else if (v == 1) {
            break;
        } else if (v == 2) {
            if (p + 1 >= end) {
                break;
            }

            x += *p++;
            y += *p++;
        } else {
            int bytes = bpp == 8 ? v : (v + 1) / 2;
            if (p + bytes > end) {
                break;
            }

            for (i = 0; i < v; i++, x++) {
                if (x < w) {
                    idx[y * w + x] = (U8)(bpp == 8  ? p[i]
                                          : (i & 1) ? (p[i / 2] & 15)
                                                    : (p[i / 2] >> 4));
                }
            }
            p += bytes + (bytes & 1);
        }
    }
}

static const char *bmp_decode(const U8 *d, size_t n, Image *im)
{
    U32 off, hs, comp = 0, ncol = 0, mr = 0, mg = 0, mb = 0, ma = 0, pal[256], seen_alpha = 0;
    int w, h, bpp, flip = 1, palsz = 4, x, y, i;
    unsigned __int64 stride;
    const U8 *palp;
    const char *e;
    U8 *idx = NULL;

    if (n < sizeof(BITMAPFILEHEADER) + sizeof(BITMAPCOREHEADER)) {
        return "the file is cut short";
    }

    off = rd32le(d + FIELD_OFFSET(BITMAPFILEHEADER, bfOffBits));

    hs = rd32le(d + sizeof(BITMAPFILEHEADER) + FIELD_OFFSET(BITMAPINFOHEADER, biSize));
    if (hs == (U32)sizeof(BITMAPCOREHEADER)) {
        w = (int)rd16le(d + sizeof(BITMAPFILEHEADER) + FIELD_OFFSET(BITMAPCOREHEADER, bcWidth));
        h = (int)rd16le(d + sizeof(BITMAPFILEHEADER) + FIELD_OFFSET(BITMAPCOREHEADER, bcHeight));
        bpp =
            (int)rd16le(d + sizeof(BITMAPFILEHEADER) + FIELD_OFFSET(BITMAPCOREHEADER, bcBitCount));
        palsz = 3;
    } else if (hs >= (U32)sizeof(BITMAPINFOHEADER) && hs <= (U32)sizeof(BITMAPV5HEADER) &&
               n >= sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER)) {
        w = (int)rd32le(d + sizeof(BITMAPFILEHEADER) + FIELD_OFFSET(BITMAPINFOHEADER, biWidth));
        h = (int)rd32le(d + sizeof(BITMAPFILEHEADER) + FIELD_OFFSET(BITMAPINFOHEADER, biHeight));
        bpp =
            (int)rd16le(d + sizeof(BITMAPFILEHEADER) + FIELD_OFFSET(BITMAPINFOHEADER, biBitCount));
        comp = rd32le(d + sizeof(BITMAPFILEHEADER) + FIELD_OFFSET(BITMAPINFOHEADER, biCompression));
        ncol = rd32le(d + sizeof(BITMAPFILEHEADER) + FIELD_OFFSET(BITMAPINFOHEADER, biClrUsed));
    } else {
        return "this kind of BMP header is not supported";
    }

    if (h < 0) {
        h = -h;
        flip = 0;
    }

    if (bpp != 1 && bpp != 4 && bpp != 8 && bpp != 16 && bpp != 24 && bpp != 32) {
        return "unsupported number of bits per pixel";
    }

    if (comp == BI_RLE8                       ? bpp != 8
        : comp == BI_RLE4                     ? bpp != 4
        : (comp == BI_BITFIELDS || comp == 6) ? (bpp != 16 && bpp != 32)
                                              : comp != 0) {
        return "this kind of BMP compression is not supported";
    }

    if ((e = img_new(im, w, h)) != NULL) {
        return e;
    }

    im->fmt = "BMP";
    im->bits = bpp;

    palp = d + 14 + hs;

    if (comp == BI_BITFIELDS || comp == 6) {
        if (n < 70) {
            return "the file is cut short";
        }

        mr = rd32le(d + sizeof(BITMAPFILEHEADER) + FIELD_OFFSET(BITMAPV4HEADER, bV4RedMask));
        mg = rd32le(d + sizeof(BITMAPFILEHEADER) + FIELD_OFFSET(BITMAPV4HEADER, bV4GreenMask));
        mb = rd32le(d + sizeof(BITMAPFILEHEADER) + FIELD_OFFSET(BITMAPV4HEADER, bV4BlueMask));

        if (comp == 6 || hs >= 56) {
            ma = rd32le(d + sizeof(BITMAPFILEHEADER) + FIELD_OFFSET(BITMAPV4HEADER, bV4AlphaMask));
        }

        if (hs == (U32)sizeof(BITMAPINFOHEADER)) {
            palp += comp == 6 ? 16 : 12;
        }
    } else if (bpp == 16) {
        mr = 0x7C00;
        mg = 0x03E0;
        mb = 0x001F;
    } else if (bpp == 32) {
        mr = 0xFF0000;
        mg = 0x00FF00;
        mb = 0x0000FF;
    }

    if (bpp <= 8) {
        if (!ncol || ncol > (1u << bpp)) {
            ncol = 1u << bpp;
        }

        for (i = 0; i < 256; i++) {
            pal[i] = 0xFF000000u;
        }
        for (i = 0; i < (int)ncol && palp + (i + 1) * palsz <= d + n; i++) {
            pal[i] = IMG_RGB(palp[i * palsz + 2], palp[i * palsz + 1], palp[i * palsz]);
        }
    }

    if (off >= n) {
        return "the file is cut short";
    }

    if (comp == BI_RLE8 || comp == BI_RLE4) {
        idx = (U8 *)img_alloc((size_t)w * h);
        if (!idx) {
            return "not enough memory for the picture";
        }

        bmp_rle(d + off, d + n, bpp, idx, w, h);
        for (y = 0; y < h; y++) {
            const U8 *s = idx + (size_t)(flip ? h - 1 - y : y) * w;
            U32 *o = im->px + (size_t)y * w;
            for (x = 0; x < w; x++) {
                o[x] = pal[s[x]];
            }
        }
        img_release(idx);
        return NULL;
    }

    stride = (((unsigned __int64)w * bpp + 31) / 32) * 4;
    if (off + stride * h > n) {
        return "the file is cut short";
    }

    for (y = 0; y < h; y++) {
        const U8 *s = d + off + stride * (flip ? h - 1 - y : y);
        U32 *o = im->px + (size_t)y * w;

        if (bpp == 24) {
            for (x = 0; x < w; x++, s += 3) {
                o[x] = IMG_RGB(s[2], s[1], s[0]);
            }
        } else if (bpp <= 8) {
            for (x = 0; x < w; x++) {
                o[x] = pal[(s[(x * bpp) >> 3] >> (8 - bpp - ((x * bpp) & 7))) & ((1 << bpp) - 1)];
            }
        } else {
            for (x = 0; x < w; x++) {
                U32 v = bpp == 16 ? rd16le(s + x * 2) : rd32le(s + x * 4);
                U32 a = ma ? bmp_field(v, ma) : 255;
                seen_alpha |= a;
                o[x] = a << 24 | bmp_field(v, mr) << 16 | bmp_field(v, mg) << 8 | bmp_field(v, mb);
            }
        }
    }

    if (ma) {
        /* Alpha that is 0 everywhere means the writer left the field unused. */
        size_t k, np = (size_t)w * h;

        if (!seen_alpha) {
            for (k = 0; k < np; k++) {
                im->px[k] |= 0xFF000000u;
            }
        } else {
            for (k = 0; k < np && !im->alpha; k++) {
                im->alpha = (im->px[k] >> 24) != 255;
            }
        }
    }

    return NULL;
}

/* ------------------------------------------------------------------ GIF */

static U16 s_gif_prefix[4096];
static U8 s_gif_suffix[4096], s_gif_stack[4097];

/* Decode the LZW data sub-blocks at d[*pp...] into `out` (count bytes). Missing data stays 0. */
static void gif_lzw(const U8 *d, size_t n, size_t *pp, int mincode, U8 *out, size_t count)
{
    size_t p = *pp, done = 0;
    int clear = 1 << mincode, eoi = clear + 1, avail = clear + 2, size = mincode + 1,
        mask = (1 << size) - 1;
    int old = -1, first = 0, blen = 0, bits = 0, code, in, sp, i;
    U32 datum = 0;

    for (i = 0; i < clear; i++) {
        s_gif_prefix[i] = 0;
        s_gif_suffix[i] = (U8)i;
    }
    while (done < count) {
        while (bits < size) {
            if (!blen) {
                if (p >= n || !(blen = d[p++])) {
                    goto out;
                }
            }

            if (p >= n) {
                goto out;
            }

            datum |= (U32)d[p++] << bits;
            bits += 8;
            blen--;
        }
        code = (int)(datum & (U32)mask);
        datum >>= size;
        bits -= size;

        if (code == clear) {
            size = mincode + 1;
            mask = (1 << size) - 1;
            avail = clear + 2;
            old = -1;
            continue;
        }

        if (code == eoi) {
            break;
        }

        if (old < 0) {
            if (code >= clear) {
                break; /* damaged data */
            }

            out[done++] = (U8)code;
            first = old = code;
            continue;
        }

        in = code;
        sp = 0;

        if (code >= avail) {
            if (code > avail) {
                break; /* damaged data */
            }

            s_gif_stack[sp++] = (U8)first;
            code = old;
        }

        while (code >= clear && sp < 4096) {
            s_gif_stack[sp++] = s_gif_suffix[code];
            code = s_gif_prefix[code];
        }
        first = s_gif_suffix[code];
        s_gif_stack[sp++] = (U8)first;

        if (avail < 4096) {
            s_gif_prefix[avail] = (U16)old;
            s_gif_suffix[avail] = (U8)first;
            avail++;

            if (!(avail & mask) && avail < 4096) {
                size++;
                mask += avail;
            }
        }

        old = in;
        while (sp > 0 && done < count) {
            out[done++] = s_gif_stack[--sp];
        }
    }
out:
    *pp = p;
}

/* The first picture of the file, on the file's canvas; what it does not cover is transparent. */
static const char *gif_decode(const U8 *d, size_t n, Image *im)
{
    size_t p = 13;
    const U8 *gpal = NULL;
    int gcol = 0, trans = -1, w, h;

    if (n < 13) {
        return "the file is cut short";
    }

    w = (int)rd16le(d + 6);
    h = (int)rd16le(d + 8);

    if (d[10] & 0x80) {
        gcol = 2 << (d[10] & 7);
        gpal = d + p;
        p += (size_t)gcol * 3;
    }

    for (;;) {
        int b;

        if (p >= n) {
            return "the file holds no picture";
        }

        b = d[p++];
        if (b == 0x21) { /* extension */
            if (p + 1 >= n) {
                return "the file is cut short";
            }

            if (d[p] == 0xF9 && p + 6 <= n && d[p + 1] == 4 && (d[p + 2] & 1)) {
                trans = d[p + 5];
            }

            p++;
            while (p < n && d[p]) {
                p += (size_t)d[p] + 1;
            }
            p++;
        } else if (b == 0x2C) { /* picture */
            int ix, iy, iw, ih, flags, ncol, mincode, x, y, row, pass;
            const U8 *pal;
            const char *e;
            U8 *idx;

            if (p + 9 > n) {
                return "the file is cut short";
            }

            ix = (int)rd16le(d + p);
            iy = (int)rd16le(d + p + 2);
            iw = (int)rd16le(d + p + 4);
            ih = (int)rd16le(d + p + 6);
            flags = d[p + 8];
            p += 9;
            pal = gpal;
            ncol = gcol;

            if (flags & 0x80) {
                ncol = 2 << (flags & 7);
                pal = d + p;
                p += (size_t)ncol * 3;
            }

            if (!pal) {
                return "the picture has no colour table";
            }

            if (p + 1 >= n || pal + ncol * 3 > d + n) {
                return "the file is cut short";
            }

            mincode = d[p++];
            if (mincode < 1 || mincode > 8) {
                return "the picture data is damaged";
            }

            if (!w || !h) {
                w = ix + iw;
                h = iy + ih;
            }

            if (iw <= 0 || ih <= 0) {
                return "the picture has no size";
            }

            if ((e = img_new(im, w, h)) != NULL) {
                return e;
            }

            im->fmt = "GIF";
            im->bits = 8;

            idx = (U8 *)img_alloc((size_t)iw * ih);
            if (!idx) {
                return "not enough memory for the picture";
            }

            gif_lzw(d, n, &p, mincode, idx, (size_t)iw * ih);
            /* interlaced: rows 0,8,16.. then 4,12.. then 2,6.. then 1,3.. */
            for (row = 0, pass = 0, y = 0; row < ih; row++) {
                static const U8 start[4] = {0, 4, 2, 1}, step[4] = {8, 8, 4, 2};

                int dy = (flags & 0x40) ? y : row;
                if (iy + dy < h) {
                    U32 *o = im->px + (size_t)(iy + dy) * w;
                    const U8 *s = idx + (size_t)row * iw;
                    for (x = 0; x < iw && ix + x < w; x++) {
                        if (s[x] != trans && s[x] < ncol) {
                            o[ix + x] =
                                IMG_RGB(pal[s[x] * 3], pal[s[x] * 3 + 1], pal[s[x] * 3 + 2]);
                        }
                    }
                }

                if (flags & 0x40) {
                    y += step[pass];
                    while (y >= ih && pass < 3) {
                        y = start[++pass];
                    }
                }
            }
            img_release(idx);
            {
                size_t k, np = (size_t)w * h;
                for (k = 0; k < np && !im->alpha; k++) {
                    im->alpha = (im->px[k] >> 24) != 255;
                }
            }
            return NULL;
        } else {
            return "the file holds no picture";
        }
    }
}

/* ------------------------------------------------------------ PPM / PGM */

/* The next number of a PNM header (white space and # comments are skipped); -1 if there is none. */
static int pnm_num(const U8 *d, size_t n, size_t *pp)
{
    size_t p = *pp;
    int v = 0, digits = 0;
    for (;;) {
        while (p < n && (d[p] == ' ' || d[p] == '\t' || d[p] == '\r' || d[p] == '\n')) {
            p++;
        }

        if (p < n && d[p] == '#') {
            while (p < n && d[p] != '\n') {
                p++;
            }
        } else {
            break;
        }
    }
    while (p < n && d[p] >= '0' && d[p] <= '9' && digits < 9) {
        v = v * 10 + (d[p++] - '0');
        digits++;
    }
    *pp = p;
    return digits ? v : -1;
}

/* Binary PPM (P6, colour) and PGM (P5, grey). */
static const char *pnm_decode(const U8 *d, size_t n, Image *im)
{
    size_t p = 2, need;
    int ch = d[1] == '6' ? 3 : 1, w, h, maxv, bytes, x, y, c;
    const char *e;
    w = pnm_num(d, n, &p);
    h = pnm_num(d, n, &p);

    maxv = pnm_num(d, n, &p);
    if (w < 0 || h < 0 || maxv < 1 || maxv > 65535) {
        return "the header is damaged";
    }

    p++; /* one white-space character ends the header */
    bytes = maxv > 255 ? 2 : 1;

    if ((e = img_new(im, w, h)) != NULL) {
        return e;
    }

    im->fmt = ch == 3 ? "PPM" : "PGM";
    im->bits = ch * bytes * 8;

    need = (size_t)w * h * ch * bytes;
    if (p > n || n - p < need) {
        return "the file is cut short";
    }

    for (y = 0; y < h; y++) {
        U32 *o = im->px + (size_t)y * w;
        for (x = 0; x < w; x++) {
            U32 v[3];
            for (c = 0; c < ch; c++, p += bytes) {
                U32 s = bytes == 2 ? rd16be(d + p) : d[p];
                v[c] = s >= (U32)maxv ? 255 : s * 255 / (U32)maxv;
            }
            o[x] = ch == 3 ? IMG_RGB(v[0], v[1], v[2]) : IMG_RGB(v[0], v[0], v[0]);
        }
    }
    return NULL;
}

/* -------------------------------------------------------------- any file */

static const char *png_decode(const U8 *d, size_t n, Image *im);  /* imgpng.h */
static const char *jpeg_decode(const U8 *d, size_t n, Image *im); /* imgjpeg.h */

static const char *img_decode(const U8 *d, size_t n, Image *im)
{
    const char *e;
    memset(im, 0, sizeof *im);

    if (n >= 8 && d[0] == 0x89 && d[1] == 'P' && d[2] == 'N' && d[3] == 'G') {
        e = png_decode(d, n, im);
    } else if (n >= 4 && d[0] == 0xFF && d[1] == 0xD8) {
        e = jpeg_decode(d, n, im);
    } else if (n >= 2 && d[0] == 'B' && d[1] == 'M') {
        e = bmp_decode(d, n, im);
    } else if (n >= 6 && d[0] == 'G' && d[1] == 'I' && d[2] == 'F' && d[3] == '8') {
        e = gif_decode(d, n, im);
    } else if (n >= 8 && d[0] == 'P' && (d[1] == '5' || d[1] == '6')) {
        e = pnm_decode(d, n, im);
    } else {
        e = "not a PNG, JPEG, BMP, GIF, PPM or PGM file";
    }

    if (e) {
        img_free(im);
    }

    return e;
}

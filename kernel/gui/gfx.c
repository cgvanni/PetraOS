/* gfx.c -- drawing primitives on 32-bit surfaces. */
#include "gui.h"
#include "fontdata.h"

int _fltused = 1; /* the linker wants this once floating point is used */

/* Mask all SSE exceptions while kernel float code runs under an app's MXCSR. */
static __inline u32 fp_enter(void)
{
    u32 old = _mm_getcsr();
    if ((old & 0x1F80u) != 0x1F80u) {
        _mm_setcsr(0x1F80u);
    }

    return old;
}

static __inline void fp_leave(u32 old)
{
    if ((old & 0x1F80u) != 0x1F80u) {
        _mm_setcsr(old);
    }
}

float gfx_sqrt(float x) { return _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(x))); }

static u64 surf_pages(const Surface *s)
{
    return ((u64)s->pitch * s->h * 4 + PAGE_SIZE - 1) / PAGE_SIZE;
}

int gfx_alloc_pitch(Surface *s, i32 w, i32 h, i32 pitch)
{
    if (pitch < w) {
        pitch = w;
    }

    s->w = w;
    s->h = h;
    s->pitch = pitch;
    s->px = w > 0 && h > 0 ? pages_alloc(surf_pages(s), 0) : NULL;
    return s->px != NULL;
}

int gfx_alloc(Surface *s, i32 w, i32 h) { return gfx_alloc_pitch(s, w, h, w); }

void gfx_free(Surface *s)
{
    if (s->px) {
        pages_free(s->px, surf_pages(s));
    }

    s->px = NULL;
}

static Rect clipped(const Surface *s, const Rect *clip, Rect r)
{
    r = rect_and(r, rect(0, 0, s->w, s->h));
    return clip ? rect_and(r, *clip) : r;
}

Surface gfx_sub(const Surface *s, Rect r)
{
    Surface v;

    r = clipped(s, NULL, r);
    if (rect_empty(r)) {
        r = rect(0, 0, 0, 0);
    }

    v.px = s->px + (i64)r.y0 * s->pitch + r.x0;
    v.w = r.x1 - r.x0;
    v.h = r.y1 - r.y0;
    v.pitch = s->pitch;
    return v;
}

void gfx_fill(Surface *s, const Rect *clip, Rect r, u32 color)
{
    r = clipped(s, clip, r);
    if (rect_empty(r)) {
        return;
    }

    u32 *p = s->px + (i64)r.y0 * s->pitch + r.x0;
    for (i32 y = r.y0; y < r.y1; y++, p += s->pitch) {
        __stosd((unsigned long *)p, color, (usize)(r.x1 - r.x0));
    }
}

void gfx_frame(Surface *s, const Rect *clip, Rect r, u32 color)
{
    gfx_fill(s, clip, rect(r.x0, r.y0, r.x1, r.y0 + 1), color);
    gfx_fill(s, clip, rect(r.x0, r.y1 - 1, r.x1, r.y1), color);
    gfx_fill(s, clip, rect(r.x0, r.y0, r.x0 + 1, r.y1), color);
    gfx_fill(s, clip, rect(r.x1 - 1, r.y0, r.x1, r.y1), color);
}

void gfx_blit(Surface *dst, const Rect *clip, i32 dx, i32 dy, const Surface *src, Rect sr)
{
    /* Clip the source rectangle to the source, then the destination. */
    Rect c = rect_and(sr, rect(0, 0, src->w, src->h));
    dx += c.x0 - sr.x0;
    dy += c.y0 - sr.y0;

    Rect d = clipped(dst, clip, rect_wh(dx, dy, c.x1 - c.x0, c.y1 - c.y0));
    if (rect_empty(c) || rect_empty(d)) {
        return;
    }

    i32 sx = c.x0 + (d.x0 - dx), sy = c.y0 + (d.y0 - dy);
    i32 w = d.x1 - d.x0, h = d.y1 - d.y0;
    const u32 *sp = src->px + (i64)sy * src->pitch + sx;

    u32 *dp = dst->px + (i64)d.y0 * dst->pitch + d.x0;
    if (dp <= sp || dp >= sp + (i64)h * src->pitch) { /* forward copy is safe */
        for (i32 y = 0; y < h; y++, sp += src->pitch, dp += dst->pitch) {
            __movsd((unsigned long *)dp, (const unsigned long *)sp, (usize)w);
        }
    } else { /* overlapping, moving down */
        sp += (i64)(h - 1) * src->pitch;
        dp += (i64)(h - 1) * dst->pitch;
        for (i32 y = 0; y < h; y++, sp -= src->pitch, dp -= dst->pitch) {
            memmove(dp, sp, (usize)w * 4);
        }
    }
}

void gfx_vgrad(Surface *s, const Rect *clip, Rect r, u32 top, u32 bot)
{
    Rect c = clipped(s, clip, r);

    i32 h = r.y1 - r.y0;
    if (rect_empty(c) || h <= 0) {
        return;
    }

    u32 *p = s->px + (i64)c.y0 * s->pitch + c.x0;
    i32 w = c.x1 - c.x0;
    for (i32 y = c.y0; y < c.y1; y++, p += s->pitch) {
        u32 t = h > 1 ? (u32)((y - r.y0) * 255 / (h - 1)) : 0;
        __stosd((unsigned long *)p, gfx_mix(bot, top, t), (usize)w);
    }
}

void gfx_round(Surface *s, const Rect *clip, Rect r, i32 radius, u32 color)
{
    Rect c = clipped(s, clip, r);
    i32 maxr = (r.x1 - r.x0 < r.y1 - r.y0 ? r.x1 - r.x0 : r.y1 - r.y0) / 2;

    if (rect_empty(c)) {
        return;
    }

    if (radius > maxr) {
        radius = maxr;
    }

    u32 mxcsr = fp_enter();
    for (i32 y = c.y0; y < c.y1; y++) {
        u32 *p = s->px + (i64)y * s->pitch;
        float dyc;

        if (y < r.y0 + radius) {
            dyc = (float)(r.y0 + radius - y) - 0.5f;
        } else if (y >= r.y1 - radius) {
            dyc = (float)(y - (r.y1 - radius)) + 0.5f;
        } else {
            __stosd((unsigned long *)(p + c.x0), color, (usize)(c.x1 - c.x0));
            continue;
        }

        for (i32 i = 0; i < radius; i++) { /* the two corner runs of this row */
            float dxc = (float)(radius - i) - 0.5f;

            float cov = (float)radius - gfx_sqrt(dxc * dxc + dyc * dyc) + 0.5f;
            if (cov <= 0) {
                continue;
            }

            u32 a = cov >= 1 ? 255 : (u32)(cov * 255);

            i32 xl = r.x0 + i, xr = r.x1 - 1 - i;
            if (xl >= c.x0 && xl < c.x1) {
                p[xl] = gfx_mix(color, p[xl], a);
            }

            if (xr >= c.x0 && xr < c.x1 && xr != xl) {
                p[xr] = gfx_mix(color, p[xr], a);
            }
        }

        Rect mid = rect_and(c, rect(r.x0 + radius, y, r.x1 - radius, y + 1));
        if (!rect_empty(mid)) {
            __stosd((unsigned long *)(p + mid.x0), color, (usize)(mid.x1 - mid.x0));
        }
    }
    fp_leave(mxcsr);
}

void gfx_round_frame(Surface *s, const Rect *clip, Rect r, i32 radius, u32 color)
{
    Rect c = clipped(s, clip, r);
    i32 w = r.x1 - r.x0, h = r.y1 - r.y0;
    i32 maxr = (w < h ? w : h) / 2;

    if (rect_empty(c) || w < 2 || h < 2) {
        return;
    }

    if (radius < 0) {
        radius = 0;
    }

    if (radius > maxr) {
        radius = maxr;
    }

    if (radius == 0) {
        gfx_frame(s, clip, r, color);
        return;
    }

    /* Straight spans between the rounded corners. */
    gfx_fill(s, &c, rect(r.x0 + radius, r.y0, r.x1 - radius, r.y0 + 1), color);
    gfx_fill(s, &c, rect(r.x0 + radius, r.y1 - 1, r.x1 - radius, r.y1), color);
    gfx_fill(s, &c, rect(r.x0, r.y0 + radius, r.x0 + 1, r.y1 - radius), color);
    gfx_fill(s, &c, rect(r.x1 - 1, r.y0 + radius, r.x1, r.y1 - radius), color);
    /* Anti-aliased 1-pixel arcs at the four corners. */
    u32 mxcsr = fp_enter();
    for (i32 j = 0; j < radius; j++) {
        float dyc = (float)(radius - j) - 0.5f;
        i32 yt = r.y0 + j, yb = r.y1 - 1 - j;
        for (i32 i = 0; i < radius; i++) {
            float dxc = (float)(radius - i) - 0.5f;
            float d = gfx_sqrt(dxc * dxc + dyc * dyc);
            float out = (float)radius - d + 0.5f;
            float in = (float)(radius - 1) - d + 0.5f;

            if (out < 0) {
                out = 0;
            }

            if (out > 1) {
                out = 1;
            }

            if (in < 0) {
                in = 0;
            }

            if (in > 1) {
                in = 1;
            }

            float ring = out - in;
            if (ring <= 0) {
                continue;
            }

            u32 a = ring >= 1 ? 255 : (u32)(ring * 255 + 0.5f);
            if (!a) {
                continue;
            }

            i32 xl = r.x0 + i, xr = r.x1 - 1 - i;

            if (yt >= c.y0 && yt < c.y1) {
                u32 *pt = s->px + (i64)yt * s->pitch;

                if (xl >= c.x0 && xl < c.x1) {
                    pt[xl] = gfx_mix(color, pt[xl], a);
                }

                if (xr >= c.x0 && xr < c.x1 && xr != xl) {
                    pt[xr] = gfx_mix(color, pt[xr], a);
                }
            }

            if (yb >= c.y0 && yb < c.y1 && yb != yt) {
                u32 *pb = s->px + (i64)yb * s->pitch;

                if (xl >= c.x0 && xl < c.x1) {
                    pb[xl] = gfx_mix(color, pb[xl], a);
                }

                if (xr >= c.x0 && xr < c.x1 && xr != xl) {
                    pb[xr] = gfx_mix(color, pb[xr], a);
                }
            }
        }
    }
    fp_leave(mxcsr);
}

static u32 alpha_of(float cov) { return cov <= 0 ? 0 : cov >= 1 ? 255 : (u32)(cov * 255 + 0.5f); }
static i32 ffloor(float v)
{
    i32 i = (i32)v;
    return (float)i > v ? i - 1 : i;
}
static i32 fceil(float v) { return -ffloor(-v); }
static float fabs_(float v) { return v < 0 ? -v : v; }

/* Lines. Horizontal and vertical ones are crisp rectangles (and, as in GDI,
   exclude the end point). Anything else is anti-aliased with round ends: a
   pixel's coverage is how far its centre is inside the line, so only the few
   pixels next to the line along its longer axis are ever looked at. */
void gfx_line(Surface *s, const Rect *clip, i32 x0, i32 y0, i32 x1, i32 y1, i32 width, u32 color)
{
    if (width < 1) {
        width = 1;
    }

    i32 o = (width - 1) / 2;

    if (y0 == y1 || x0 == x1) {
        i32 a = x0 < x1 ? x0 : x1, b = y0 < y1 ? y0 : y1;
        i32 len = x0 == x1 ? (y1 > y0 ? y1 - y0 : y0 - y1) : (x1 > x0 ? x1 - x0 : x0 - x1);

        if (x0 > x1) {
            a++;
        }

        if (y0 > y1) {
            b++;
        }

        if (y0 == y1) {
            gfx_fill(s, clip, rect_wh(a, y0 - o, len, width), color);
        } else {
            gfx_fill(s, clip, rect_wh(x0 - o, b, width, len), color);
        }

        return;
    }

    Rect c = clipped(s, clip, rect(0, 0, s->w, s->h));
    if (rect_empty(c)) {
        return;
    }

    if (width == 1) {
        /* 1-pixel diagonal lines: integer Bresenham, excluding the end point. */
        i32 dx = x1 > x0 ? x1 - x0 : x0 - x1;
        i32 dy = y1 > y0 ? y1 - y0 : y0 - y1;
        i32 sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1;
        i32 err = dx - dy, x = x0, y = y0;
        while (x != x1 || y != y1) {
            if (x >= c.x0 && x < c.x1 && y >= c.y0 && y < c.y1) {
                s->px[(i64)y * s->pitch + x] = color;
            }

            i32 e2 = err * 2;
            if (e2 > -dy) {
                err -= dy;
                x += sx;
            }

            if (e2 < dx) {
                err += dx;
                y += sy;
            }
        }
        return;
    }

    u32 mxcsr = fp_enter();
    float ax = (float)x0 + 0.5f, ay = (float)y0 + 0.5f, vx = (float)(x1 - x0),
          vy = (float)(y1 - y0);
    float len2 = vx * vx + vy * vy, hw = (float)width / 2;
    int steep = fabs_(vy) > fabs_(vx); /* walk along y, scan across x */
    float slope = steep ? vx / vy : vy / vx;
    float ext = (hw + 1) * gfx_sqrt(len2) / fabs_(steep ? vy : vx);
    i32 pad = width / 2 + 2;
    i32 m0 = steep ? y0 : x0, m1 = steep ? y1 : x1, lo = steep ? c.y0 : c.x0,
        hi = steep ? c.y1 : c.x1;
    i32 nlo = steep ? c.x0 : c.y0, nhi = steep ? c.x1 : c.y1;

    if (m0 > m1) {
        i32 t = m0;
        m0 = m1;
        m1 = t;
    }

    m0 = m0 - pad < lo ? lo : m0 - pad;
    m1 = m1 + pad + 1 > hi ? hi : m1 + pad + 1;
    for (i32 m = m0; m < m1; m++) {
        float mid = (steep ? ax : ay) + ((float)m + 0.5f - (steep ? ay : ax)) * slope;

        i32 n0 = ffloor(mid - ext), n1 = fceil(mid + ext);
        if (n0 < nlo) {
            n0 = nlo;
        }

        if (n1 > nhi) {
            n1 = nhi;
        }

        for (i32 n = n0; n < n1; n++) {
            float qx = (float)(steep ? n : m) + 0.5f - ax, qy = (float)(steep ? m : n) + 0.5f - ay;
            float u = (qx * vx + qy * vy) / len2;
            u = u < 0 ? 0 : u > 1 ? 1 : u;
            float ex = qx - u * vx, ey = qy - u * vy;
            u32 al = alpha_of(hw + 0.5f - gfx_sqrt(ex * ex + ey * ey));
            u32 *p = steep ? &s->px[(i64)m * s->pitch + n] : &s->px[(i64)n * s->pitch + m];

            if (al == 255) {
                *p = color;
            } else if (al) {
                *p = gfx_mix(color, *p, al);
            }
        }
    }
    fp_leave(mxcsr);
}

/* One pixel row of an ellipse, sampled on four sub-scanlines: its left and
   right edge on each, the pixels it touches at all [lo, hi) and the pixels it
   covers completely [flo, fhi). */
typedef struct EllRow {
    float l[4], r[4];
    i32 lo, hi, flo, fhi;
    int any;
} EllRow;

static void ell_row(EllRow *e, float cx, float cy, float a, float b, i32 y)
{
    int n = 0;
    e->lo = e->fhi = 0x7FFFFFFF;
    e->hi = e->flo = -0x7FFFFFFF;
    for (int k = 0; k < 4; k++) {
        float t = ((float)y + 0.125f + 0.25f * (float)k - cy) / b, h = 1 - t * t;
        e->l[k] = e->r[k] = 0;

        if (h <= 0) {
            continue;
        }

        float hw = a * gfx_sqrt(h);
        e->l[k] = cx - hw;
        e->r[k] = cx + hw;

        i32 fl = ffloor(e->l[k]), cl = fceil(e->l[k]), fr = ffloor(e->r[k]), cr = fceil(e->r[k]);
        if (fl < e->lo) {
            e->lo = fl;
        }

        if (cr > e->hi) {
            e->hi = cr;
        }

        if (cl > e->flo) {
            e->flo = cl;
        }

        if (fr < e->fhi) {
            e->fhi = fr;
        }

        n++;
    }
    e->any = n > 0;

    if (n < 4) {
        e->flo = e->fhi = 0;
    }
}

static float ell_cov(const EllRow *e, i32 x)
{
    float cov = 0, x0 = (float)x, x1 = x0 + 1;
    for (int k = 0; k < 4; k++) {
        float lo = e->l[k] > x0 ? e->l[k] : x0, hi = e->r[k] < x1 ? e->r[k] : x1;
        if (hi > lo) {
            cov += hi - lo;
        }
    }
    return cov * 0.25f;
}

/* Ellipse inscribed in r: filled, and outlined inside with a pen of line_w
   pixels. Anti-aliased; the solid inside of each row is one run, only edge
   and outline pixels are computed one by one. */
void gfx_ellipse(Surface *s, const Rect *clip, Rect r, u32 fill, int do_fill, u32 line, i32 line_w)
{
    Rect c = clipped(s, clip, r);
    if (rect_empty(c)) {
        return;
    }

    u32 mxcsr = fp_enter();
    float a = (float)(r.x1 - r.x0) / 2, b = (float)(r.y1 - r.y0) / 2, cx = (float)r.x0 + a,
          cy = (float)r.y0 + b;
    float lw = (float)line_w;

    int ring = line_w > 0;
    if (a <= 0 || b <= 0 || (!ring && !do_fill)) {
        fp_leave(mxcsr);
        return;
    }

    for (i32 y = c.y0; y < c.y1; y++) {
        EllRow o, in;
        u32 *p = s->px + (i64)y * s->pitch;
        ell_row(&o, cx, cy, a, b, y);

        if (!o.any) {
            continue;
        }

        if (!ring) {
            in = o;
        } else if (a > lw && b > lw) {
            ell_row(&in, cx, cy, a - lw, b - lw, y);
        } else {
            in.any = 0, in.flo = in.fhi = 0;
        }

        i32 xb = o.hi < c.x1 ? o.hi : c.x1;
        for (i32 x = o.lo > c.x0 ? o.lo : c.x0; x < xb; x++) {
            if (x >= in.flo && x < in.fhi) { /* the inside */
                i32 e = in.fhi < xb ? in.fhi : xb;

                if (do_fill) {
                    __stosd((unsigned long *)(p + x), fill, (usize)(e - x));
                }

                x = e - 1;
                continue;
            }

            if (ring && x >= o.flo && x < o.fhi && (!in.any || x < in.lo || x >= in.hi)) {
                p[x] = line; /* well inside the outline */
                continue;
            }

            float co = ell_cov(&o, x), ci = !in.any ? 0 : ring ? ell_cov(&in, x) : co;
            u32 px = p[x];

            if (ring) {
                px = gfx_mix(line, px, alpha_of(do_fill ? co : co - ci));
            }

            if (do_fill) {
                px = gfx_mix(fill, px, alpha_of(ci));
            }

            p[x] = px;
        }
    }
    fp_leave(mxcsr);
}

static const Glyph *ext_find(const Font *f, u32 cp)
{
    if (!f->ext || !f->ext_count) {
        return NULL;
    }

    u32 lo = 0, hi = f->ext_count;
    while (lo < hi) {
        u32 mid = lo + ((hi - lo) >> 1);

        u32 mcp = f->ext[mid].cp;
        if (mcp == cp) {
            return &f->ext[mid].g;
        }

        if (mcp < cp) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return NULL;
}

const Glyph *gfx_glyph_of(const Font *f, u32 cp)
{
    if (cp >= 32u && cp < 127u) {
        return &f->glyphs[cp - 32u];
    }

    if (cp >= 160u && cp <= 255u) {
        return &f->glyphs[cp - 65u];
    }

    if (cp >= 0x100u) {
        const Glyph *g = ext_find(f, cp);
        if (g) {
            return g;
        }

        g = ext_find(f, 0xFFFDu);
        if (g) {
            return g;
        }
    }

    return &f->glyphs['?' - 32];
}

u32 gfx_utf8_next(const char *s, i32 n, i32 *pos)
{
    if (!s || !pos || *pos < 0 || *pos >= n) {
        return 0;
    }

    i32 i = *pos;

    u8 b0 = (u8)s[i];
    if (b0 < 0x80u) {
        *pos = i + 1;
        return (u32)b0;
    }

    if ((b0 & 0xE0u) == 0xC0u) {
        if (b0 >= 0xC2u && i + 1 < n) {
            u8 b1 = (u8)s[i + 1];
            if ((b1 & 0xC0u) == 0x80u) {
                *pos = i + 2;
                return ((u32)(b0 & 0x1Fu) << 6) | (u32)(b1 & 0x3Fu);
            }
        }
    } else if ((b0 & 0xF0u) == 0xE0u) {
        if (i + 2 < n) {
            u8 b1 = (u8)s[i + 1], b2 = (u8)s[i + 2];
            if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u) {
                u32 cp = ((u32)(b0 & 0x0Fu) << 12) | ((u32)(b1 & 0x3Fu) << 6) | (u32)(b2 & 0x3Fu);
                if (cp >= 0x800u && (cp < HIGH_SURROGATE_START || cp > LOW_SURROGATE_END)) {
                    *pos = i + 3;
                    return cp;
                }
            }
        }
    } else if ((b0 & 0xF8u) == 0xF0u) {
        if (b0 <= 0xF4u && i + 3 < n) {
            u8 b1 = (u8)s[i + 1], b2 = (u8)s[i + 2], b3 = (u8)s[i + 3];
            if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u) {
                u32 cp = ((u32)(b0 & 0x07u) << 18) | ((u32)(b1 & 0x3Fu) << 12) |
                         ((u32)(b2 & 0x3Fu) << 6) | (u32)(b3 & 0x3Fu);
                if (cp >= 0x10000u && cp <= 0x10FFFFu) {
                    *pos = i + 4;
                    return cp;
                }
            }
        }
    }

    /* Not valid UTF-8: preserve legacy raw Latin-1 / CP1252 single-byte text. */
    *pos = i + 1;
    return (u32)b0;
}

i32 gfx_cp_w(const Font *f, u32 cp) { return gfx_glyph_of(f, cp)->adv; }

i32 gfx_char_w(const Font *f, u8 ch) { return gfx_glyph_of(f, (u32)ch)->adv; }

i32 gfx_text_w(const Font *f, const char *str, i32 n)
{
    i32 w = 0, i = 0;

    if (!str) {
        return 0;
    }

    if (n < 0) {
        n = (i32)kstrlen(str);
    }

    while (i < n) {
        u32 cp = gfx_utf8_next(str, n, &i);
        w += gfx_glyph_of(f, cp)->adv;
    }
    return w;
}

i32 gfx_text_fit(const Font *f, const char *str, i32 n, i32 max_px)
{
    i32 w = 0, i = 0;

    if (!str || max_px <= 0) {
        return 0;
    }

    if (n < 0) {
        n = (i32)kstrlen(str);
    }

    while (i < n) {
        i32 prev = i;
        u32 cp = gfx_utf8_next(str, n, &i);

        i32 a = gfx_glyph_of(f, cp)->adv;
        if (w + a > max_px) {
            return prev;
        }

        w += a;
    }
    return i;
}

u32 gfx_mix_text(u32 fg, u32 bg, u32 a)
{
    if (a >= 255u) {
        return fg;
    }

    if (!a) {
        return bg;
    }

    u32 ia = 255u - a;
    u32 r = s_text_lin_to_srgb[((u32)s_text_srgb_to_lin[(fg >> 16) & 0xFFu] * a +
                                (u32)s_text_srgb_to_lin[(bg >> 16) & 0xFFu] * ia + 127u) /
                                   255u >>
                               4];
    u32 g = s_text_lin_to_srgb[((u32)s_text_srgb_to_lin[(fg >> 8) & 0xFFu] * a +
                                (u32)s_text_srgb_to_lin[(bg >> 8) & 0xFFu] * ia + 127u) /
                                   255u >>
                               4];
    u32 b = s_text_lin_to_srgb[((u32)s_text_srgb_to_lin[fg & 0xFFu] * a +
                                (u32)s_text_srgb_to_lin[bg & 0xFFu] * ia + 127u) /
                                   255u >>
                               4];
    return (r << 16) | (g << 8) | b;
}

i32 gfx_text(Surface *s, const Rect *clip, i32 x, i32 y, const Font *f, const char *str, i32 n,
             u32 color, i64 bg)
{
    if (!str) {
        return x;
    }

    Rect c = clipped(s, clip, rect(0, 0, s->w, s->h));

    if (n < 0) {
        n = (i32)kstrlen(str);
    }

    if (bg >= 0) {
        gfx_fill(s, &c, rect_wh(x, y, gfx_text_w(f, str, n), f->height), (u32)bg);
    }

    u32 fr = s_text_srgb_to_lin[(color >> 16) & 0xFFu];
    u32 fg = s_text_srgb_to_lin[(color >> 8) & 0xFFu];
    u32 fb = s_text_srgb_to_lin[color & 0xFFu];
    i32 i = 0;
    while (i < n) {
        u32 cp = gfx_utf8_next(str, n, &i);
        const Glyph *g = gfx_glyph_of(f, cp);
        Rect gr = rect_and(c, rect_wh(x + g->dx, y + g->dy, g->w, g->h));

        if (x >= c.x1) {
            break;
        }

        if (!rect_empty(gr)) {
            for (i32 py = gr.y0; py < gr.y1; py++) {
                const u8 *a = f->data + g->off + (py - (y + g->dy)) * g->w + (gr.x0 - (x + g->dx));
                u32 *p = s->px + (i64)py * s->pitch + gr.x0;
                for (i32 k = 0; k < gr.x1 - gr.x0; k++) {
                    u32 al = a[k];
                    if (al == 255u) {
                        p[k] = color;
                    } else if (al) {
                        u32 d = p[k], ia = 255u - al;
                        u32 r = s_text_lin_to_srgb
                            [(fr * al + (u32)s_text_srgb_to_lin[(d >> 16) & 0xFFu] * ia + 127u) /
                                 255u >>
                             4];
                        u32 gv = s_text_lin_to_srgb
                            [(fg * al + (u32)s_text_srgb_to_lin[(d >> 8) & 0xFFu] * ia + 127u) /
                                 255u >>
                             4];
                        u32 b = s_text_lin_to_srgb
                            [(fb * al + (u32)s_text_srgb_to_lin[d & 0xFFu] * ia + 127u) / 255u >>
                             4];
                        p[k] = (r << 16) | (gv << 8) | b;
                    }
                }
            }
        }

        x += g->adv;
    }
    return x;
}

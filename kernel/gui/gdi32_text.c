/* gdi32_text.c -- gdi32.dll: fonts and text; ScriptFreeCache of usp10.dll.
 */
#include "gui32_int.h"

#define DT_VCENTER       0x004
#define DT_BOTTOM        0x008
#define DT_SINGLELINE    0x020
#define DT_NOCLIP        0x100
#define DT_CALCRECT      0x400
#define DT_NOPREFIX      0x800
#define DT_PATH_ELLIPSIS 0x4000
#define DT_END_ELLIPSIS  0x8000

/* --------------------------------------------------------- gdi32: text */

/* Decode one Unicode codepoint from UTF-16 (handles surrogate pairs). */
static u32 utf16_next(const u16 *ws, i32 n, i32 *pos)
{
    if (!ws || !pos || *pos < 0 || *pos >= n) {
        return 0;
    }

    u32 u = ws[(*pos)++];
    if (u >= HIGH_SURROGATE_START && u <= HIGH_SURROGATE_END && *pos < n) {
        u32 lo = ws[*pos];
        if (lo >= LOW_SURROGATE_START && lo <= LOW_SURROGATE_END) {
            (*pos)++;
            return 0x10000u + (((u - HIGH_SURROGATE_START) << 10) | (lo - LOW_SURROGATE_START));
        }
    }

    return u;
}

static i32 utf8_encode_cp(u32 cp, char out[4])
{
    if (cp < 0x80u) {
        out[0] = (char)cp;
        return 1;
    }

    if (cp < 0x800u) {
        out[0] = (char)(0xC0u | (cp >> 6));
        out[1] = (char)(0x80u | (cp & 0x3Fu));
        return 2;
    }

    if (cp < 0x10000u) {
        if (cp >= HIGH_SURROGATE_START && cp <= LOW_SURROGATE_END) {
            cp = 0xFFFDu;
        }

        out[0] = (char)(0xE0u | (cp >> 12));
        out[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[2] = (char)(0x80u | (cp & 0x3Fu));
        return 3;
    }

    if (cp <= 0x10FFFFu) {
        out[0] = (char)(0xF0u | (cp >> 18));
        out[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
        out[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[3] = (char)(0x80u | (cp & 0x3Fu));
        return 4;
    }

    out[0] = (char)0xEF;
    out[1] = (char)0xBF;
    out[2] = (char)0xBD;
    return 3;
}

/* Copy a user UTF-16 string (wn < 0: NUL-terminated; wn >= 0: wn code units) as UTF-8
   into dst[0..cap] without splitting multi-byte sequences. Returns bytes written, or -1 on fault.
 */
static i32 copy_utf16_to_utf8(u64 p, i32 wn, char *dst, i32 cap)
{
    i32 out = 0;

    if (cap <= 0) {
        return 0;
    }

    if (wn >= 0) {
        if (wn > cap) {
            wn = cap; /* every UTF-16 code unit yields >= 1 UTF-8 byte */
        }

        if (wn > 0 && !uok(p, (u64)wn * 2, 0)) {
            return -1;
        }

        const u16 *ws = (const u16 *)p;
        i32 i = 0;
        while (i < wn) {
            u32 cp = utf16_next(ws, wn, &i);
            char enc[4];

            i32 elen = utf8_encode_cp(cp, enc);
            if (out + elen > cap) {
                break;
            }

            memcpy(dst + out, enc, (usize)elen);
            out += elen;
        }
        return out;
    }

    for (i32 i = 0; out < cap;) {
        u64 addr = p + (u64)i * 2;
        if ((i == 0 || ((addr + 1) & 0xFFFull) < 2) && !uok(addr, 2, 0)) {
            return -1;
        }

        u32 u = *(const u16 *)addr;
        if (!u) {
            break;
        }

        i++;

        if (u >= HIGH_SURROGATE_START && u <= HIGH_SURROGATE_END) {
            u64 a2 = p + (u64)i * 2;
            if (((a2 + 1) & 0xFFFull) < 2 && !uok(a2, 2, 0)) {
                return -1;
            }

            u32 lo = *(const u16 *)a2;
            if (lo >= LOW_SURROGATE_START && lo <= LOW_SURROGATE_END) {
                i++;
                u = 0x10000u + (((u - HIGH_SURROGATE_START) << 10) | (lo - LOW_SURROGATE_START));
            }
        }

        char enc[4];

        i32 elen = utf8_encode_cp(u, enc);
        if (out + elen > cap) {
            break;
        }

        memcpy(dst + out, enc, (usize)elen);
        out += elen;
    }
    return out;
}

/* Bottom-up DIB text helper (mirrors gfx_text with flipped Y into memory rows). */
static i32 gfx_text_bu(Surface *s, const Rect *clip, i32 x, i32 y, const Font *f, const char *str,
                       i32 n, u32 color, i64 bg)
{
    Rect c = rect_and(rect(0, 0, s->w, s->h), clip ? *clip : rect(0, 0, s->w, s->h));

    if (bg >= 0) {
        Rect br = rect_and(c, rect_wh(x, y, gfx_text_w(f, str, n), f->height));
        for (i32 py = br.y0; py < br.y1; py++) {
            u32 *p = s->px + (i64)(s->h - 1 - py) * s->pitch + br.x0;
            for (i32 k = 0; k < br.x1 - br.x0; k++) {
                p[k] = (u32)bg;
            }
        }
    }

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
                u32 *p = s->px + (i64)(s->h - 1 - py) * s->pitch + gr.x0;
                for (i32 k = 0; k < gr.x1 - gr.x0; k++) {
                    if (a[k] == 255) {
                        p[k] = color;
                    } else if (a[k]) {
                        p[k] = gfx_mix_text(color, p[k], a[k]);
                    }
                }
            }
        }

        x += g->adv;
    }
    return x;
}

static i32 gfx_text_8(Target *t, const Rect *clip, i32 x, i32 y, const Font *f, const char *str,
                      i32 n, u32 color, i64 bg)
{
    Rect c = rect_and(rect(0, 0, t->s.w, t->s.h), clip ? *clip : rect(0, 0, t->s.w, t->s.h));

    if (bg >= 0) {
        Rect br = rect_and(c, rect_wh(x, y, gfx_text_w(f, str, n), f->height));
        u8 bg8 = rgb_luma((u32)bg);

        if (!rect_empty(br)) {
            usize len = (usize)(br.x1 - br.x0);
            for (i32 py = br.y0; py < br.y1; py++) {
                i32 ry = t->bottom_up ? (t->s.h - 1 - py) : py;
                memset((u8 *)t->s.px + (i64)ry * t->stride + br.x0, bg8, len);
            }
        }
    }

    u8 fg8 = rgb_luma(color);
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
                i32 ry = t->bottom_up ? (t->s.h - 1 - py) : py;
                u8 *p = (u8 *)t->s.px + (i64)ry * t->stride + gr.x0;
                for (i32 k = 0; k < gr.x1 - gr.x0; k++) {
                    if (a[k] == 255) {
                        p[k] = fg8;
                    } else if (a[k]) {
                        p[k] = (u8)(((u32)fg8 * a[k] + (u32)p[k] * (255u - a[k]) + 127u) / 255u);
                    }
                }
            }
        }

        x += g->adv;
    }
    return x;
}

static i32 draw_str_target(Target *t, const Rect *clip, i32 x, i32 y, const Font *f, const char *s,
                           i32 n, u32 col, i64 bg)
{
    if (t->bpp == 8) {
        return gfx_text_8(t, clip, x, y, f, s, n, col, bg);
    }

    return t->bottom_up ? gfx_text_bu(&t->s, clip, x, y, f, s, n, col, bg)
                        : gfx_text(&t->s, clip, x, y, f, s, n, col, bg);
}

/* ------------------------------------------------------------- text log */

void text_log_free(TextLog *l)
{
    if (l->run) {
        pages_free(l->run, TEXT_LOG_PAGES);
    }

    l->run = NULL;
    l->n = 0;
}

void text_log_drop_bitmap(GuiProc *gp, u64 hbmp)
{
    for (int i = 0; i < MAX_BMP_LOG; i++) {
        if (gp->bmp_log[i].hbmp != hbmp) {
            continue;
        }

        text_log_free(&gp->bmp_log[i].log);
        gp->bmp_log[i].hbmp = 0;
    }
}

#define BMP_LOG_MIN_W 120
#define BMP_LOG_MIN_H 40

static int rect_center_in(Rect inner, Rect outer)
{
    return rect_has(outer, (inner.x0 + inner.x1) / 2, (inner.y0 + inner.y1) / 2);
}

/* Return the existing text log for dc, or NULL if none is tracked yet. */
static TextLog *text_log_find(const DC *dc)
{
    if (dc->kind == DC_WINDOW) {
        Win *w = dc_win(dc);
        return w ? &w->text_log : NULL;
    }

    GuiProc *gp = g_proc ? g_proc->gui_state : NULL;
    if (dc->kind != DC_MEMORY || !dc->bitmap || !gp) {
        return NULL;
    }

    for (int i = 0; i < MAX_BMP_LOG; i++) {
        if (gp->bmp_log[i].hbmp == dc->bitmap) {
            return &gp->bmp_log[i].log;
        }
    }
    return NULL;
}

/* Return the text log for dc, starting a bitmap log when the surface is large enough
   (small bitmaps hold glyphs or icons rather than back buffers). */
static TextLog *text_log_get_or_create(const DC *dc, i32 w, i32 h)
{
    TextLog *l = text_log_find(dc);
    if (l) {
        return l;
    }

    GuiProc *gp = g_proc ? g_proc->gui_state : NULL;
    if (dc->kind != DC_MEMORY || !dc->bitmap || !gp) {
        return NULL;
    }

    if (w < BMP_LOG_MIN_W || h < BMP_LOG_MIN_H) {
        return NULL;
    }

    BmpLog *b = NULL;
    for (int i = 0; i < MAX_BMP_LOG && !b; i++) {
        if (!gp->bmp_log[i].hbmp) {
            b = &gp->bmp_log[i];
        }
    }

    if (!b) {
        b = &gp->bmp_log[gp->bmp_log_next++ % MAX_BMP_LOG];
    }

    b->hbmp = dc->bitmap;
    b->log.n = 0;
    return &b->log;
}

/* Forgets the runs whose middle is inside r: something was drawn over them. */
void text_log_erase_in(TextLog *l, Rect r)
{
    i32 k = 0;
    for (i32 i = 0; i < l->n; i++) {
        if (rect_center_in(l->run[i].r, r)) {
            continue;
        }

        if (k != i) {
            l->run[k] = l->run[i];
        }

        k++;
    }
    l->n = k;
}

/* What BeginPaint marks goes at EndPaint, unless it was drawn again: until then the old text is
   what a reader finds, not an empty window. */
void text_log_begin_paint(TextLog *l, Rect r)
{
    for (i32 i = 0; i < l->n; i++) {
        l->run[i].old = (u8)rect_center_in(l->run[i].r, r);
    }
}

void text_log_end_paint(TextLog *l, Rect r)
{
    (void)r;
    i32 k = 0;
    for (i32 i = 0; i < l->n; i++) {
        if (l->run[i].old) {
            continue;
        }

        if (k != i) {
            l->run[k] = l->run[i];
        }

        k++;
    }
    l->n = k;
}

void text_log_erase(DC *dc, const Target *t, Rect r)
{
    TextLog *l = dc ? text_log_find(dc) : NULL;
    if (l && l->n) {
        text_log_erase_in(l, rect_move(rect_and(r, t->clip), -t->ox, -t->oy));
    }
}

static void text_log_put(TextLog *l, Rect r, const char *s, i32 n)
{
    if (!l->run) {
        l->run = pages_alloc(TEXT_LOG_PAGES, 0);
        if (!l->run) {
            return;
        }
    }

    text_log_erase_in(l, r);

    if (l->n) { /* the next piece of the same line */
        GdiTextRun *p = &l->run[l->n - 1];

        i32 have = (i32)kstrlen(p->text), gap = r.x0 - p->r.x1;
        if (!p->old && p->r.y0 == r.y0 && gap >= -1 && gap <= 1 && have + n < (i32)sizeof p->text) {
            memcpy(p->text + have, s, (usize)n);
            p->text[have + n] = 0;
            p->r.x1 = r.x1;
            return;
        }
    }

    if (l->n >= TEXT_LOG_MAX) {
        return;
    }

    GdiTextRun *tr = &l->run[l->n++];
    if (n > (i32)sizeof tr->text - 1) {
        n = (i32)sizeof tr->text - 1;
        while (n > 0 && ((u8)s[n] & 0xC0) == 0x80) {
            n--; /* not in the middle of a character */
        }
    }

    tr->r = r;
    memcpy(tr->text, s, (usize)n);
    tr->text[n] = 0;
    tr->old = 0;
}

static void win_log_text(DC *dc, const Target *t, Rect r, const char *s, i32 n)
{
    i32 i = 0;

    if (!dc || !s || n <= 0 || rect_empty(rect_and(r, t->clip))) {
        return;
    }

    while (i < n && (s[i] == ' ' || s[i] == '\t')) {
        i++;
    }

    if (i == n) {
        return;
    }

    TextLog *l = text_log_get_or_create(dc, t->s.w, t->s.h);
    if (!l) {
        return;
    }

    const Win *w = dc_win(dc);
    r = rect_move(r, -t->ox, -t->oy);

    if (win_is_password_edit(w)) {
        text_log_put(l, r, "****", 4);
    } else {
        text_log_put(l, r, s, n);
    }
}

static void win_log_text_w(DC *dc, const Target *t, Rect r, u64 p, i32 n)
{
    char logb[112];

    i32 k = copy_utf16_to_utf8(p, n, logb, (i32)sizeof logb - 1);
    if (k > 0) {
        win_log_text(dc, t, r, logb, k);
    }
}

/* A copy of w x h pixels between two DCs: (x, y) and (sx, sy) in surface coordinates. */
void text_log_blit(DC *dst, const Target *d, i32 x, i32 y, i32 w, i32 h, const DC *src, i32 sx,
                   i32 sy)
{
    TextLog *from = src->kind == DC_MEMORY ? text_log_find(src) : NULL;
    Rect all = rect_and(rect_wh(x, y, w, h), d->clip);
    text_log_erase(dst, d, all);

    if (!from || !from->n || rect_empty(all)) {
        return;
    }

    TextLog *to = text_log_get_or_create(dst, d->s.w, d->s.h);
    if (!to || to == from) {
        return;
    }

    for (i32 i = 0; i < from->n; i++) {
        const GdiTextRun *q = &from->run[i];

        Rect r = rect_move(q->r, x - sx, y - sy);
        if (!rect_center_in(r, all)) {
            continue;
        }

        text_log_put(to, rect_move(r, -d->ox, -d->oy), q->text, (i32)kstrlen(q->text));
    }
}

/* TextOut / ExtTextOut core: honours DC text_align (TA_BASELINE, TA_BOTTOM, TA_RIGHT, TA_CENTER),
   optional ETO_CLIPPED rectangle, optional lpDx (with ETO_PDY dx,dy pairs), and 8/32-bpp DIBs. */
u64 text_out_ex(u64 hdc, i32 x, i32 y, u64 p, i32 n, int wide, const Rect *clip_rc, u64 lpDx,
                u32 opts)
{
    Target t;

    DC *dc = draw_dc(hdc, &t);
    if (!dc || n < 0 || n > 8192 || !uok(p, (u64)n << wide, 0)) {
        return 0;
    }

    x = tx_of(dc, &t, x);
    y = ty_of(dc, &t, y);
    const Font *f = font_of(dc->font);
    i64 bg = dc->opaque ? (i64)dc->bk : -1;

    /* Apply vertical & horizontal SetTextAlign (Qt5 uses TA_BASELINE=0x18 for glyph DIBs!). */
    u32 va = dc->text_align & TA_BASELINE;
    if (va == TA_BASELINE) {
        y -= f->ascent;
    } else if (va == TA_BOTTOM) {
        y -= f->height;
    }

    u32 ha = dc->text_align & TA_CENTER;
    i32 total_w = 0;

    if (!wide) {
        total_w = gfx_text_w(f, (const char *)p, n);
    } else {
        const u16 *ws = (const u16 *)p;
        i32 i = 0;
        while (i < n) {
            u32 cp = utf16_next(ws, n, &i);
            total_w += gfx_cp_w(f, cp);
        }
    }

    if (ha == TA_RIGHT) {
        x -= total_w;
    } else if (ha == TA_CENTER) {
        x -= total_w / 2;
    }

    Rect clip = clip_rc ? rect_and(t.clip, trect_of(dc, &t, *clip_rc)) : t.clip;

    int pdy = (opts & ETO_PDY) != 0; /* ETO_PDY: pairs of (dx, dy) */
    if (lpDx && uok(lpDx, (u64)n * (pdy ? 8ull : 4ull), 0)) {
        const i32 *dx = (const i32 *)lpDx;
        i32 x0 = x, y0 = y, x1 = x, y1 = y;

        if (wide) {
            const u16 *ws = (const u16 *)p;
            for (i32 i = 0; i < n;) {
                i32 next = i;
                u32 cp = utf16_next(ws, n, &next);
                char u8b[4];
                i32 ulen = utf8_encode_cp(cp, u8b);
                i32 adv = gfx_cp_w(f, cp);
                draw_str_target(&t, &clip, x, y, f, u8b, ulen, dc->text, bg);

                if (x < x0) {
                    x0 = x;
                }

                if (y < y0) {
                    y0 = y;
                }

                if (x + adv > x1) {
                    x1 = x + adv;
                }

                if (x + f->advance > x1) {
                    x1 = x + f->advance;
                }

                if (y + f->height > y1) {
                    y1 = y + f->height;
                }

                for (i32 j = i; j < next; j++) {
                    if (pdy) {
                        x += dx[j * 2];
                        y += dx[j * 2 + 1];
                    } else {
                        x += dx[j];
                    }
                }
                i = next;
            }
        } else {
            for (i32 i = 0; i < n; i++) {
                char ch = ((const char *)p)[i];
                draw_str_target(&t, &clip, x, y, f, &ch, 1, dc->text, bg);

                if (x < x0) {
                    x0 = x;
                }

                if (y < y0) {
                    y0 = y;
                }

                if (x + f->advance > x1) {
                    x1 = x + f->advance;
                }

                if (y + f->height > y1) {
                    y1 = y + f->height;
                }

                if (pdy) {
                    x += dx[i * 2];
                    y += dx[i * 2 + 1];
                } else {
                    x += dx[i];
                }
            }
        }

        if (x > x1) {
            x1 = x;
        }

        if (!wide) {
            win_log_text(dc, &t, rect(x0, y0, x1, y1), (const char *)p, n);
        } else {
            win_log_text_w(dc, &t, rect(x0, y0, x1, y1), p, n);
        }

        damage(&t, rect_and(rect(x0, y0, x1, y1), clip));
        return 1;
    }

    Rect r = rect_wh(x, y, total_w, f->height);

    if (!wide) {
        draw_str_target(&t, &clip, x, y, f, (const char *)p, n, dc->text, bg);
        win_log_text(dc, &t, r, (const char *)p, n);
    } else {
        const u16 *ws = (const u16 *)p;
        for (i32 i = 0; i < n;) {
            char buf[256];
            i32 k = 0;
            while (i < n && k + 4 <= (i32)sizeof buf) {
                u32 cp = utf16_next(ws, n, &i);
                k += utf8_encode_cp(cp, buf + k);
            }
            x = draw_str_target(&t, &clip, x, y, f, buf, k, dc->text, bg);
        }
        win_log_text_w(dc, &t, r, p, n);
    }

    damage(&t, rect_and(r, clip));
    return 1;
}

static u64 text_out(u64 *a, int wide)
{
    return text_out_ex(a[0], A32(1), A32(2), a[3], (i32)a[4], wide, NULL, 0, 0);
}

u64 TextOutA(u64 *a) { return text_out(a, 0); }

u64 TextOutW(u64 *a) { return text_out(a, 1); }

/* GetTextExtentPoint32A/W(hdc, str, n, size): exact glyph-summed width */
u64 text_extent(u64 *a, int wide)
{
    DC *dc = dc_get(a[0]);

    i32 n = (i32)a[2], *size = (i32 *)a[3];
    if (!dc || n < 0 || n > 0x100000 || !uok(a[3], 8, 1)) {
        return 0;
    }

    const Font *f = font_of(dc->font);
    i32 w = 0;

    if (n > 0) {
        if (!uok(a[1], (u64)n << wide, 0)) {
            return 0;
        }

        if (!wide) {
            w = gfx_text_w(f, (const char *)a[1], n);
        } else {
            const u16 *ws = (const u16 *)a[1];
            i32 i = 0;
            while (i < n) {
                u32 cp = utf16_next(ws, n, &i);
                w += gfx_cp_w(f, cp);
            }
        }
    }

    size[0] = w;
    size[1] = f->height;
    return 1;
}

u64 GetTextExtentPoint32A(u64 *a) { return text_extent(a, 0); }

enum {
    TEXT_EXTENT_EX_MAX_CHARS = 65536,
};

static i32 measure_narrow_text_extents(const Font *font, const char *text, i32 char_count,
                                       i32 max_extent, i32 *partial_dx, i32 *fit_count_out)
{
    i32 total_width = 0;
    i32 fit_count = 0;
    int still_fits = 1;

    for (i32 i = 0; i < char_count; i++) {
        total_width += gfx_char_w(font, text[i]);

        if (partial_dx) {
            partial_dx[i] = total_width;
        }

        if (still_fits && total_width <= max_extent) {
            fit_count = i + 1;
        } else {
            still_fits = 0;
        }
    }

    *fit_count_out = fit_count;
    return total_width;
}

static i32 measure_wide_text_extents(const Font *font, const u16 *wide_text, i32 char_count,
                                     i32 max_extent, i32 *partial_dx, i32 *fit_count_out)
{
    i32 total_width = 0;
    i32 fit_count = 0;
    int still_fits = 1;
    i32 i = 0;

    while (i < char_count) {
        i32 next_index = i;
        u32 codepoint = utf16_next(wide_text, char_count, &next_index);
        total_width += gfx_cp_w(font, codepoint);

        if (partial_dx) {
            for (i32 slot = i; slot < next_index; slot++) {
                partial_dx[slot] = total_width;
            }
        }

        if (still_fits && total_width <= max_extent) {
            fit_count = next_index;
        } else {
            still_fits = 0;
        }

        i = next_index;
    }

    *fit_count_out = fit_count;
    return total_width;
}

static u64 text_extent_ex_point(u64 *a, int wide)
{
    /* GetTextExtentExPointA/W(hdc, lpString, cchString, nMaxExtent, lpnFit, alpDx, lpSize) */
    DC *dc = dc_get(a[0]);
    i32 char_count = (i32)a[2];
    i32 max_extent = (i32)a[3];
    u64 fit_va = a[4];
    u64 partial_dx_va = a[5];
    u64 size_va = a[6];

    if (!dc || char_count < 0 || char_count > TEXT_EXTENT_EX_MAX_CHARS ||
        !uok(size_va, sizeof(WinSize), 1)) {
        return 0;
    }

    if (char_count > 0 && (!a[1] || !uok(a[1], (u64)char_count << wide, 0))) {
        return 0;
    }

    if (fit_va && !uok(fit_va, sizeof(i32), 1)) {
        return 0;
    }

    if (partial_dx_va && char_count > 0 && !uok(partial_dx_va, (u64)char_count * sizeof(i32), 1)) {
        return 0;
    }

    const Font *font = font_of(dc->font);
    i32 *partial_dx = (i32 *)partial_dx_va;
    i32 fit_count = 0;
    i32 total_width = wide ? measure_wide_text_extents(font, (const u16 *)a[1], char_count,
                                                       max_extent, partial_dx, &fit_count)
                           : measure_narrow_text_extents(font, (const char *)a[1], char_count,
                                                         max_extent, partial_dx, &fit_count);

    if (fit_va) {
        *(i32 *)fit_va = fit_count;
    }

    WinSize *size_out = (WinSize *)size_va;
    size_out->cx = total_width;
    size_out->cy = font->height;
    return 1;
}

u64 GetTextExtentExPointA(u64 *a) { return text_extent_ex_point(a, 0); }

u64 GetTextExtentExPointW(u64 *a) { return text_extent_ex_point(a, 1); }

/* TEXTMETRICA (56 bytes): tmHeight 0, tmAscent 4, tmDescent 8, tmAveCharWidth 20,
   tmMaxCharWidth 24, tmWeight 28. */
u64 GetTextMetricsA(u64 *a)
{
    DC *dc = dc_get(a[0]);
    WinTextMetricA *tm = (WinTextMetricA *)a[1];

    if (!dc || !uok(a[1], sizeof(WinTextMetricA), 1)) {
        return 0;
    }

    const Font *f = font_of(dc->font);
    memset(tm, 0, sizeof(WinTextMetricA));
    tm->height = f->height;
    tm->ascent = f->ascent;
    tm->descent = f->height - f->ascent;
    tm->ave_char_width = f->advance;
    tm->max_char_width = gfx_char_w(f, 'W');
    tm->weight = font_weight_of(f);
    return 1;
}

/* DrawTextA/W(hdc, str, count, rect, format): honors DT_CALCRECT, DT_WORDBREAK,
   DT_SINGLELINE, DT_CENTER, DT_RIGHT, DT_VCENTER, DT_BOTTOM, DT_NOPREFIX,
   DT_END_ELLIPSIS, DT_NOCLIP. Returns text height in pixels. */
static u64 draw_text(u64 *a, int wide)
{
    GuiProc *gp = gp_cur();
    DC *dc = dc_get(a[0]);
    Target t;
    Rect rc, drc, clip = {0, 0, 0, 0}, box = {0, 0, 0, 0};
    i32 n = (i32)a[2], cap = (i32)sizeof gp->text - 1, maxw = 0, lines = 0;
    u32 fmt = (u32)a[4];
    int single = (fmt & DT_SINGLELINE) != 0, draw = !(fmt & DT_CALCRECT);
    int wbreak = !single && ((fmt & DT_WORDBREAK) != 0);

    if (!gp || !dc || !get_rect(a[3], &rc) || (draw && !target(dc, &t))) {
        return 0;
    }

    char *s = gp->text; /* work on a copy: at most 1023 bytes */

    if (!a[1]) {
        n = 0;
    } else if (wide) {
        i32 k = copy_utf16_to_utf8(a[1], n, s, cap);
        if (k < 0) {
            return 0;
        }

        n = k;
    } else if (n < 0) {
        i64 k = w32_ucopy(a[1], 0, s, sizeof gp->text);
        if (k == -1) {
            return 0;
        }

        n = k < 0 ? cap : (i32)k;
    } else {
        if (n > cap) {
            n = cap;
        }

        if (!uok(a[1], (u64)n, 0)) {
            return 0;
        }

        memcpy(s, (const void *)a[1], (usize)n);
    }

    s[n] = 0;

    if (!(fmt & DT_NOPREFIX)) { /* "&File" -> "File", "&&" -> "&" */
        i32 j = 0;
        for (i32 i = 0; i < n; i++) {
            if (s[i] == '&' && i + 1 < n) {
                i++;
            }

            s[j++] = s[i];
        }
        n = j;
        s[n] = 0;
    }

    const Font *f = font_of(dc->font);
    i64 bg = dc->opaque ? (i64)dc->bk : -1;
    drc = draw ? trect_of(dc, &t, rc) : rc;
    i32 rc_w = drc.x1 - drc.x0;
    i32 y = drc.y0;

    if (single && (fmt & DT_VCENTER)) {
        y += (drc.y1 - drc.y0 - f->height) / 2;
    } else if (single && (fmt & DT_BOTTOM)) {
        y = drc.y1 - f->height;
    }

    if (draw) {
        clip = fmt & DT_NOCLIP ? t.clip : rect_and(t.clip, drc);
    }

    i32 i = 0;
    for (;;) {
        i32 e = i, next_i;

        if (single) {
            e = n;
            next_i = n + 1;
        } else {
            while (e < n && s[e] != '\n') {
                e++;
            }

            i32 line_end = e - (e > i && s[e - 1] == '\r');
            if (wbreak && rc_w > 0 && gfx_text_w(f, s + i, line_end - i) > rc_w) {
                i32 fit = gfx_text_fit(f, s + i, line_end - i, rc_w);
                if (fit < 1) {
                    i32 p0 = 0;
                    gfx_utf8_next(s + i, line_end - i, &p0);
                    fit = p0 > 0 ? p0 : 1;
                }

                i32 br = i + fit;
                i32 sp = br;
                while (sp > i && s[sp] != ' ' && s[sp] != '\t') {
                    sp--;
                }

                if (sp > i) {
                    e = sp;
                    next_i = sp + 1;
                } else {
                    e = br;
                    next_i = br;
                }
            } else {
                e = line_end;
                next_i = (e < n && s[e] == '\r') ? e + 2 : e + 1;
            }
        }

        i32 len = e - i;
        if (len < 0) {
            len = 0;
        }

        char ell[128];
        const char *lptr = s + i;
        i32 dlen = len;

        if (draw && (fmt & (DT_END_ELLIPSIS | DT_PATH_ELLIPSIS)) && rc_w > 0 &&
            gfx_text_w(f, lptr, len) > rc_w) {
            i32 ell_w = gfx_text_w(f, "...", 3);

            i32 fit = rc_w > ell_w ? gfx_text_fit(f, lptr, len, rc_w - ell_w) : 0;
            if (fit > (i32)sizeof ell - 4) {
                i32 lim = (i32)sizeof ell - 4, p0 = 0;
                while (p0 < fit) {
                    i32 prev = p0;
                    gfx_utf8_next(lptr, fit, &p0);

                    if (p0 > lim) {
                        fit = prev;
                        break;
                    }
                }
            }

            if (fit > 0) {
                memcpy(ell, lptr, (usize)fit);
                ell[fit] = '.';
                ell[fit + 1] = '.';
                ell[fit + 2] = '.';
                dlen = fit + 3;
            } else {
                dlen = 0;
            }

            lptr = ell;
        }

        i32 lw = gfx_text_w(f, lptr, dlen);
        i32 x = fmt & DT_CENTER ? drc.x0 + (rc_w - lw) / 2 : fmt & DT_RIGHT ? drc.x1 - lw : drc.x0;

        if (lw > maxw) {
            maxw = lw;
        }

        if (draw) {
            draw_str_target(&t, &clip, x, y, f, lptr, dlen, dc->text, bg);
            Rect lr = rect_wh(x, y, lw, f->height);
            win_log_text(dc, &t, lr, lptr, dlen);
            box = rect_or(box, lr);
        }

        lines++;
        y += f->height;

        i = next_i;
        if (single || i > n) {
            break;
        }

        if (i == n && (n == 0 || s[n - 1] != '\n')) {
            break;
        }
    }

    if (draw) {
        damage(&t, rect_and(box, clip));
    } else if (!put_rect(a[3], rect(rc.x0, rc.y0, rc.x0 + maxw, rc.y0 + lines * f->height))) {
        return 0;
    }

    return (u64)(lines * f->height);
}

u64 DrawTextA(u64 *a) { return draw_text(a, 0); }

u64 DrawTextW(u64 *a) { return draw_text(a, 1); }

u64 DrawTextExA(u64 *a) { return DrawTextA(a); }

u64 DrawTextExW(u64 *a) { return DrawTextW(a); }

/* --- usp10.dll: the other functions are in user/ntdll/ntdll_path.c --- */

u64 ScriptFreeCache(u64 *a)
{
    if (a[0] && uok(a[0], 8, 1)) {
        *(u64 *)a[0] = 0;
    }

    return S_OK;
}

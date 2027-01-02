/* gdi32_draw.c -- gdi32.dll: lines, shapes, copies, device-independent bitmaps.
 *
 * Known gaps:
 *   - SetROP2 / GetROP2 track the per-DC foreground mix mode (and SaveDC /
 *     RestoreDC preserve it), but shape rasterization currently draws using
 *     R2_COPYPEN rather than bitwise ROP2 mixing.
 */
#include "gui32_int.h"

enum {
    HATCH_PATTERN_PERIOD = 8,
    HATCH_PATTERN_MASK = HATCH_PATTERN_PERIOD - 1,
    HATCH_LINE_OFFSET = 4,
    BITS_PER_PIXEL_8 = 8,
};

#define SRCCOPY   0x00CC0020u
#define PATCOPY   0x00F00021u
#define BLACKNESS 0x00000042u
#define WHITENESS 0x00FF0062u

/* ------------------------------------------------------ gdi32: drawing */

static void fill_target_8(Target *t, Rect r, u32 col)
{
    Rect c = rect_and(t->clip, r);
    if (rect_empty(c)) {
        return;
    }

    u8 v = rgb_luma(col);
    usize len = (usize)(c.x1 - c.x0);
    for (i32 py = c.y0; py < c.y1; py++) {
        i32 ry = t->bottom_up ? (t->s.h - 1 - py) : py;
        memset((u8 *)t->s.px + (i64)ry * t->stride + c.x0, v, len);
    }
}

static int is_hatch_style(i32 hatch_style)
{
    return hatch_style >= HS_HORIZONTAL && hatch_style <= HS_DIAGCROSS;
}

static int hatch_pixel_on(i32 hatch_style, i32 pattern_x, i32 pattern_y)
{
    switch (hatch_style) {
    case HS_HORIZONTAL: return pattern_y == HATCH_LINE_OFFSET;
    case HS_VERTICAL: return pattern_x == HATCH_LINE_OFFSET;
    case HS_FDIAGONAL: return pattern_x == pattern_y;
    case HS_BDIAGONAL: return ((pattern_x + pattern_y) & HATCH_PATTERN_MASK) == HATCH_PATTERN_MASK;
    case HS_CROSS: return pattern_x == HATCH_LINE_OFFSET || pattern_y == HATCH_LINE_OFFSET;
    case HS_DIAGCROSS:
        return pattern_x == pattern_y ||
               ((pattern_x + pattern_y) & HATCH_PATTERN_MASK) == HATCH_PATTERN_MASK;
    default: return 1;
    }
}

static i32 target_memory_y(const Target *target, i32 y)
{
    return target->bottom_up ? (target->s.h - 1 - y) : y;
}

static int hatch_pixel_color(const DC *dc, const Target *target, i32 x, i32 memory_y,
                             u32 foreground, i32 hatch_style, u32 *color_out)
{
    i32 logical_y = target_memory_y(target, memory_y);
    i32 pattern_x = (x - target->ox) & HATCH_PATTERN_MASK;
    i32 pattern_y = (logical_y - target->oy) & HATCH_PATTERN_MASK;

    if (hatch_pixel_on(hatch_style, pattern_x, pattern_y)) {
        *color_out = foreground;
        return 1;
    }

    if (dc->opaque) {
        *color_out = dc->bk;
        return 1;
    }

    return 0;
}

static void write_hatch_pixel(const DC *dc, const Target *target, u32 *row, i32 x, i32 memory_y,
                              u32 foreground, i32 hatch_style)
{
    u32 pixel_color = 0;
    if (hatch_pixel_color(dc, target, x, memory_y, foreground, hatch_style, &pixel_color)) {
        row[x] = pixel_color;
    }
}

static void draw_target_line(Target *target, i32 x0, i32 y0, i32 x1, i32 y1, i32 width, u32 color)
{
    Rect draw_clip = flip_bu_rect(target, target->clip);
    i32 draw_y0 = target_memory_y(target, y0);
    i32 draw_y1 = target_memory_y(target, y1);
    gfx_line(&target->s, &draw_clip, x0, draw_y0, x1, draw_y1, width, color);
}

static void fill_hatch_rect(const DC *dc, Target *target, const Rect *clip, Rect destination,
                            u32 foreground, i32 hatch_style)
{
    Rect clipped = rect_and(*clip, destination);
    if (rect_empty(clipped)) {
        return;
    }

    for (i32 y = clipped.y0; y < clipped.y1; y++) {
        u32 *row = target->s.px + (i64)y * target->s.pitch;

        for (i32 x = clipped.x0; x < clipped.x1; x++) {
            write_hatch_pixel(dc, target, row, x, y, foreground, hatch_style);
        }
    }
}

static i32 brush_hatch_style(u64 brush_handle)
{
    Obj *brush = obj_get(brush_handle, GOBJ_BRUSH);
    if (!brush) {
        return HATCH_STYLE_NONE;
    }

    return brush->hatch_style;
}

static void fill_rect_with_hatch(const DC *dc, Target *target, Rect destination, u32 color,
                                 i32 hatch_style)
{
    Rect draw_rect = flip_bu_rect(target, destination);
    Rect draw_clip = flip_bu_rect(target, target->clip);

    if (is_hatch_style(hatch_style)) {
        fill_hatch_rect(dc, target, &draw_clip, draw_rect, color, hatch_style);
    } else {
        gfx_fill(&target->s, &draw_clip, draw_rect, color);
    }
}

void gdi_fill_brush_rect(const DC *dc, Target *target, Rect destination, u64 brush_handle,
                         u32 fallback_color)
{
    u32 color = fallback_color;
    i32 hatch_style = HATCH_STYLE_NONE;

    if (brush_handle && brush_of(brush_handle, &color)) {
        hatch_style = brush_hatch_style(brush_handle);
    }

    fill_rect_with_hatch(dc, target, destination, color, hatch_style);
}

/* FillRect(hdc, rect, brush) and FrameRect(hdc, rect, brush) */
static u64 fill_rect(u64 *a, int frame)
{
    Target t;
    DC *dc;
    Rect r;
    u32 c;

    if (!(dc = draw_dc(a[0], &t)) || !get_rect(a[1], &r) || !brush_of(a[2], &c)) {
        return 0;
    }

    r = trect_of(dc, &t, r);

    if (t.bpp == BITS_PER_PIXEL_8) {
        if (frame) {
            return 0;
        }

        fill_target_8(&t, r, c);
        damage(&t, r);
        return 1;
    }

    if (frame) {
        Rect frame_rect = flip_bu_rect(&t, r);
        Rect dc_clip = flip_bu_rect(&t, t.clip);
        gfx_frame(&t.s, &dc_clip, frame_rect, c);
    } else {
        fill_rect_with_hatch(dc, &t, r, c, brush_hatch_style(a[2]));
        text_log_erase(dc, &t, r);
    }

    damage(&t, r);
    return 1;
}

u64 FillRect(u64 *a) { return fill_rect(a, 0); }

u64 FrameRect(u64 *a) { return fill_rect(a, 1); }

/* The raster operations that need no source. */
static u64 pat_blt(u64 hdc, i32 x, i32 y, i32 w, i32 h, u32 rop)
{
    Target t;
    DC *dc = draw_dc(hdc, &t);
    u32 c = rop == WHITENESS ? 0xFFFFFF : 0;

    if (!dc || (rop != PATCOPY && rop != BLACKNESS && rop != WHITENESS)) {
        return 0;
    }

    if (rop == PATCOPY && !brush_of(dc->brush, &c)) {
        return 1;
    }

    Rect r = trect_of(dc, &t, sorted(x, y, x + w, y + h));

    if (t.bpp == BITS_PER_PIXEL_8) {
        fill_target_8(&t, r, c);
        damage(&t, r);
        return 1;
    }

    i32 hatch_style = (rop == PATCOPY) ? brush_hatch_style(dc->brush) : HATCH_STYLE_NONE;
    fill_rect_with_hatch(dc, &t, r, c, hatch_style);

    text_log_erase(dc, &t, r);
    damage(&t, r);
    return 1;
}

/* PatBlt(hdc, x, y, w, h, rop) */
u64 PatBlt(u64 *a) { return pat_blt(a[0], A32(1), A32(2), A32(3), A32(4), (u32)a[5]); }

/* BitBlt(dst, x, y, w, h, src, sx, sy, rop): SRCCOPY between any two DCs,
   also within one surface (gfx_blit copes with the overlap). */
u64 BitBlt(u64 *a)
{
    Target d, s;
    DC *ddc, *sdc;
    i32 x = A32(1), y = A32(2), w = A32(3), h = A32(4), sx = A32(6), sy = A32(7);

    if (((u32)a[8] & 0x00FFFFFFu) != SRCCOPY) {
        return pat_blt(a[0], x, y, w, h, (u32)a[8]);
    }

    if (!(ddc = draw_dc(a[0], &d)) || !(sdc = read_dc(a[5], &s)) || w <= 0 || h <= 0) {
        return 0;
    }

    x = tx_of(ddc, &d, x);
    y = ty_of(ddc, &d, y);
    sx = tx_of(sdc, &s, sx);
    sy = ty_of(sdc, &s, sy);

    if (s.bpp == 8 || d.bpp == 8) {
        Rect c = rect_and(rect_wh(x, y, w, h), d.clip);

        i32 x0 = c.x0, x1 = c.x1;
        if (sx + (x0 - x) < 0) {
            x0 = x - sx;
        }

        if (sx + (x1 - x) > s.s.w) {
            x1 = x + s.s.w - sx;
        }

        if (x0 < x1) {
            i32 sx0 = sx + (x0 - x);
            i32 cnt = x1 - x0;
            for (i32 dy = c.y0; dy < c.y1; dy++) {
                i32 src_y = sy + (dy - y);

                if (s.bottom_up) {
                    src_y = s.s.h - 1 - src_y;
                }

                if (src_y < 0 || src_y >= s.s.h) {
                    continue;
                }

                i32 dst_y = d.bottom_up ? d.s.h - 1 - dy : dy;

                if (s.bpp == 8 && d.bpp == 8) {
                    memcpy((u8 *)d.s.px + (i64)dst_y * d.stride + x0,
                           (const u8 *)s.s.px + (i64)src_y * s.stride + sx0, (usize)cnt);
                } else if (s.bpp == 8) {
                    const u8 *sr = (const u8 *)s.s.px + (i64)src_y * s.stride + sx0;
                    u32 *dr = d.s.px + (i64)dst_y * d.s.pitch + x0;
                    for (i32 k = 0; k < cnt; k++) {
                        u32 v = sr[k];
                        dr[k] = bitmap_pack_rgb(v, v, v);
                    }
                } else {
                    const u32 *sr = s.s.px + (i64)src_y * s.s.pitch + sx0;
                    u8 *dr = (u8 *)d.s.px + (i64)dst_y * d.stride + x0;
                    for (i32 k = 0; k < cnt; k++) {
                        dr[k] = rgb_luma(sr[k]);
                    }
                }
            }
        }
    } else if (s.bottom_up || d.bottom_up) {
        Rect c = rect_and(rect_wh(x, y, w, h), d.clip);

        i32 x0 = c.x0, x1 = c.x1;
        if (sx + (x0 - x) < 0) {
            x0 = x - sx;
        }

        if (sx + (x1 - x) > s.s.w) {
            x1 = x + s.s.w - sx;
        }

        if (x0 < x1) {
            usize cnt = (usize)(x1 - x0);
            i32 sx0 = sx + (x0 - x);
            for (i32 dy = c.y0; dy < c.y1; dy++) {
                i32 src_y = sy + (dy - y);

                if (s.bottom_up) {
                    src_y = s.s.h - 1 - src_y;
                }

                if (src_y < 0 || src_y >= s.s.h) {
                    continue;
                }

                i32 dst_y = d.bottom_up ? d.s.h - 1 - dy : dy;
                __movsd((unsigned long *)(d.s.px + (i64)dst_y * d.s.pitch + x0),
                        (const unsigned long *)(s.s.px + (i64)src_y * s.s.pitch + sx0), cnt);
            }
        }
    } else {
        gfx_blit(&d.s, &d.clip, x, y, &s.s, rect_wh(sx, sy, w, h));
    }

    text_log_blit(ddc, &d, x, y, w, h, sdc, sx, sy);
    damage(&d, rect_wh(x, y, w, h));
    return 1;
}

/* StretchBlt(dst, dx, dy, dw, dh, src, sx, sy, sw, sh, rop) */
u64 StretchBlt(u64 *a)
{
    Target d, s;
    DC *ddc, *sdc;
    i32 dx = A32(1), dy = A32(2), dw = A32(3), dh = A32(4);
    i32 sx = A32(6), sy = A32(7), sw = A32(8), sh = A32(9);

    if (dw == sw && dh == sh) {
        u64 b[9] = {a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[10]};
        return BitBlt(b);
    }

    if (!(ddc = draw_dc(a[0], &d)) || !(sdc = read_dc(a[5], &s)) || dw <= 0 || dh <= 0 || sw <= 0 ||
        sh <= 0) {
        return 0;
    }

    if (d.bpp == 8 || s.bpp == 8) {
        return 0;
    }

    dx = tx_of(ddc, &d, dx);
    dy = ty_of(ddc, &d, dy);
    sx = tx_of(sdc, &s, sx);
    sy = ty_of(sdc, &s, sy);

    Rect c = rect_and(rect_wh(dx, dy, dw, dh), d.clip);
    if (!rect_empty(c)) {
        u64 fx = ((u64)sw << 16) / (u64)dw, fy = ((u64)sh << 16) / (u64)dh;

        i32 x0 = c.x0, x1 = c.x1;
        if (x1 - x0 <= MAX_BITMAP) {
            u64 ax = (u64)(x0 - dx) * fx;
            i32 vx0 = x1, vx1 = x0;
            for (i32 x = x0; x < x1; x++, ax += fx) {
                i32 u = sx + (i32)(ax >> 16);
                s_xmap[x - x0] = u;

                if (u >= 0 && u < s.s.w) {
                    if (vx0 == x1) {
                        vx0 = x;
                    }

                    vx1 = x + 1;
                }
            }
            for (i32 y = c.y0; y < c.y1; y++) {
                i32 v = sy + (i32)(((u64)(y - dy) * fy) >> 16);

                if (s.bottom_up) {
                    v = s.s.h - 1 - v;
                }

                if (v < 0 || v >= s.s.h) {
                    continue;
                }

                const u32 *sr = s.s.px + (i64)v * s.s.pitch;
                i32 dst_y = d.bottom_up ? d.s.h - 1 - y : y;
                u32 *dr = d.s.px + (i64)dst_y * d.s.pitch;
                for (i32 x = vx0; x < vx1; x++) {
                    dr[x] = sr[s_xmap[x - x0]];
                }
            }
        } else {
            for (i32 y = c.y0; y < c.y1; y++) {
                i32 v = sy + (i32)(((u64)(y - dy) * fy) >> 16);

                if (s.bottom_up) {
                    v = s.s.h - 1 - v;
                }

                if (v < 0 || v >= s.s.h) {
                    continue;
                }

                const u32 *sr = s.s.px + (i64)v * s.s.pitch;
                i32 dst_y = d.bottom_up ? d.s.h - 1 - y : y;
                u32 *dr = d.s.px + (i64)dst_y * d.s.pitch;
                u64 ax = (u64)(x0 - dx) * fx;
                for (i32 x = x0; x < x1; x++, ax += fx) {
                    i32 u = sx + (i32)(ax >> 16);
                    if (u >= 0 && u < s.s.w) {
                        dr[x] = sr[u];
                    }
                }
            }
        }
    }

    damage(&d, c);
    return 1;
}

static inline u32 gradient_pack_pixel(i32 start_red, i32 end_red, i32 start_green, i32 end_green,
                                      i32 start_blue, i32 end_blue, i32 start_alpha, i32 end_alpha,
                                      i32 step, i32 span)
{
    u32 red = (u32)(start_red + (end_red - start_red) * step / span);
    u32 green = (u32)(start_green + (end_green - start_green) * step / span);
    u32 blue = (u32)(start_blue + (end_blue - start_blue) * step / span);
    u32 alpha = (u32)(start_alpha + (end_alpha - start_alpha) * step / span);
    return (alpha << BITMAP_ALPHA_SHIFT) | bitmap_pack_rgb(red, green, blue);
}

/* GradientFill(hdc, pVertex, nVertex, pMesh, nMesh, ulMode) -> msimg32.dll */
u64 GradientFill(u64 *a)
{
    Target t;
    DC *dc = draw_dc(a[0], &t);

    u32 nv = (u32)a[2], nm = (u32)a[4], mode = (u32)a[5];
    if (!dc || t.bpp == 8 || !nv || !nm || nv > 4096 || nm > 4096) {
        return 0;
    }

    if (mode != GRADIENT_FILL_RECT_H && mode != GRADIENT_FILL_RECT_V) {
        return 0;
    }

    if (!a[1] || !a[3] || !uok(a[1], (u64)nv * sizeof(WinTriVertex), 0) ||
        !uok(a[3], (u64)nm * sizeof(WinGradientRect), 0)) {
        return 0;
    }

    const WinTriVertex *vertices = (const WinTriVertex *)a[1];
    const WinGradientRect *mesh = (const WinGradientRect *)a[3];
    enum { GRADIENT_CHANNEL_SHIFT = 8 };

    for (u32 mesh_index = 0; mesh_index < nm; mesh_index++) {
        u32 index0 = mesh[mesh_index].upper_left;
        u32 index1 = mesh[mesh_index].lower_right;

        if (index0 >= nv || index1 >= nv) {
            continue;
        }

        const WinTriVertex *vertex0 = &vertices[index0];
        const WinTriVertex *vertex1 = &vertices[index1];
        i32 x0 = tx_of(dc, &t, vertex0->x);
        i32 y0 = ty_of(dc, &t, vertex0->y);
        i32 x1 = tx_of(dc, &t, vertex1->x);
        i32 y1 = ty_of(dc, &t, vertex1->y);
        i32 start_red = vertex0->red >> GRADIENT_CHANNEL_SHIFT;
        i32 start_green = vertex0->green >> GRADIENT_CHANNEL_SHIFT;
        i32 start_blue = vertex0->blue >> GRADIENT_CHANNEL_SHIFT;
        i32 start_alpha = vertex0->alpha >> GRADIENT_CHANNEL_SHIFT;
        i32 end_red = vertex1->red >> GRADIENT_CHANNEL_SHIFT;
        i32 end_green = vertex1->green >> GRADIENT_CHANNEL_SHIFT;
        i32 end_blue = vertex1->blue >> GRADIENT_CHANNEL_SHIFT;
        i32 end_alpha = vertex1->alpha >> GRADIENT_CHANNEL_SHIFT;
        Rect rc = sorted(x0, y0, x1, y1);

        Rect c = rect_and(rc, t.clip);
        if (rect_empty(c)) {
            continue;
        }

        i32 span = (mode == GRADIENT_FILL_RECT_H) ? (rc.x1 - rc.x0) : (rc.y1 - rc.y0);
        if (span < 1) {
            span = 1;
        }

        for (i32 y = c.y0; y < c.y1; y++) {
            i32 dst_y = t.bottom_up ? t.s.h - 1 - y : y;
            u32 *dr = t.s.px + (i64)dst_y * t.s.pitch;

            if (mode == GRADIENT_FILL_RECT_V) {
                u32 pixel =
                    gradient_pack_pixel(start_red, end_red, start_green, end_green, start_blue,
                                        end_blue, start_alpha, end_alpha, y - rc.y0, span);

                for (i32 x = c.x0; x < c.x1; x++) {
                    dr[x] = pixel;
                }
            } else {
                for (i32 x = c.x0; x < c.x1; x++) {
                    dr[x] =
                        gradient_pack_pixel(start_red, end_red, start_green, end_green, start_blue,
                                            end_blue, start_alpha, end_alpha, x - rc.x0, span);
                }
            }
        }
        damage(&t, c);
    }
    return 1;
}

/* AlphaBlend(dst, dx, dy, dw, dh, src, sx, sy, sw, sh, blendfn) -> msimg32.dll */
u64 AlphaBlend(u64 *a)
{
    Target d, s;
    DC *ddc, *sdc;
    i32 dx = A32(1), dy = A32(2), dw = A32(3), dh = A32(4);
    i32 sx = A32(6), sy = A32(7), sw = A32(8), sh = A32(9);
    u32 bf = (u32)a[10];
    u32 sca = (bf >> 16) & 0xFFu;

    u32 has_sa = (bf >> 24) & AC_SRC_ALPHA; /* premultiplied */
    if (!has_sa && sca == 255u) {
        u64 b[11] = {a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], SRCCOPY};
        return StretchBlt(b);
    }

    if (!(ddc = draw_dc(a[0], &d)) || !(sdc = read_dc(a[5], &s)) || dw <= 0 || dh <= 0 || sw <= 0 ||
        sh <= 0) {
        return 0;
    }

    if (d.bpp == 8 || s.bpp == 8) {
        return 0;
    }

    dx = tx_of(ddc, &d, dx);
    dy = ty_of(ddc, &d, dy);
    sx = tx_of(sdc, &s, sx);
    sy = ty_of(sdc, &s, sy);

    Rect c = rect_and(rect_wh(dx, dy, dw, dh), d.clip);
    if (!rect_empty(c) && sca > 0) {
        u64 fx = ((u64)sw << 16) / (u64)dw, fy = ((u64)sh << 16) / (u64)dh;
        for (i32 y = c.y0; y < c.y1; y++) {
            i32 v = sy + (i32)(((u64)(y - dy) * fy) >> 16);

            if (s.bottom_up) {
                v = s.s.h - 1 - v;
            }

            if (v < 0 || v >= s.s.h) {
                continue;
            }

            const u32 *sr = s.s.px + (i64)v * s.s.pitch;
            i32 dst_y = d.bottom_up ? d.s.h - 1 - y : y;
            u32 *dr = d.s.px + (i64)dst_y * d.s.pitch;
            u64 ax = (u64)(c.x0 - dx) * fx;
            for (i32 x = c.x0; x < c.x1; x++, ax += fx) {
                i32 u = sx + (i32)(ax >> 16);
                if (u < 0 || u >= s.s.w) {
                    continue;
                }

                u32 sp = sr[u], dp = dr[x];
                u32 sr_ = (sp >> 16) & 0xFFu, sg = (sp >> 8) & 0xFFu, sb = sp & 0xFFu;
                u32 dr_ = (dp >> 16) & 0xFFu, dg = (dp >> 8) & 0xFFu, db = dp & 0xFFu;
                u32 r_, g_, b_, a_;

                if (has_sa) {
                    u32 sa = (sp >> 24) & 0xFFu;
                    u32 eff = (sa * sca + 127u) / 255u;
                    u32 inv = 255u - eff;
                    r_ = (sr_ * sca + dr_ * inv + 127u) / 255u;
                    g_ = (sg * sca + dg * inv + 127u) / 255u;
                    b_ = (sb * sca + db * inv + 127u) / 255u;
                    a_ = (sa * sca + ((dp >> 24) & 0xFFu) * inv + 127u) / 255u;
                } else {
                    u32 inverse_alpha = BITMAP_CHANNEL_MAX - sca;
                    u32 src_alpha = (sp >> BITMAP_ALPHA_SHIFT) & BITMAP_CHANNEL_MAX;
                    u32 dest_alpha = (dp >> BITMAP_ALPHA_SHIFT) & BITMAP_CHANNEL_MAX;
                    r_ = (sr_ * sca + dr_ * inverse_alpha + BITMAP_BLEND_ROUND_HALF) /
                         BITMAP_CHANNEL_MAX;
                    g_ = (sg * sca + dg * inverse_alpha + BITMAP_BLEND_ROUND_HALF) /
                         BITMAP_CHANNEL_MAX;
                    b_ = (sb * sca + db * inverse_alpha + BITMAP_BLEND_ROUND_HALF) /
                         BITMAP_CHANNEL_MAX;
                    a_ = (src_alpha * sca + dest_alpha * inverse_alpha + BITMAP_BLEND_ROUND_HALF) /
                         BITMAP_CHANNEL_MAX;
                }

                if (r_ > 255u) {
                    r_ = 255u;
                }

                if (g_ > 255u) {
                    g_ = 255u;
                }

                if (b_ > 255u) {
                    b_ = 255u;
                }

                if (a_ > 255u) {
                    a_ = 255u;
                }

                dr[x] = (a_ << 24) | (r_ << 16) | (g_ << 8) | b_;
            }
        }
    }

    damage(&d, c);
    return 1;
}

static void fill_ellipse_with_hatch(const DC *dc, Target *target, Rect bounds, u32 foreground,
                                    i32 hatch_style)
{
    Rect clipped = rect_and(bounds, target->clip);
    i32 width = bounds.x1 - bounds.x0;
    i32 height = bounds.y1 - bounds.y0;

    if (rect_empty(clipped) || width <= 0 || height <= 0) {
        return;
    }

    i64 center_x2 = (i64)bounds.x0 + bounds.x1;
    i64 center_y2 = (i64)bounds.y0 + bounds.y1;
    i64 width_squared = (i64)width * width;
    i64 height_squared = (i64)height * height;
    i64 limit = width_squared * height_squared;

    for (i32 y = clipped.y0; y < clipped.y1; y++) {
        i64 doubled_delta_y = 2 * (i64)y + 1 - center_y2;
        i32 memory_y = target_memory_y(target, y);
        u32 *row = target->s.px + (i64)memory_y * target->s.pitch;

        for (i32 x = clipped.x0; x < clipped.x1; x++) {
            i64 doubled_delta_x = 2 * (i64)x + 1 - center_x2;
            if (doubled_delta_x * doubled_delta_x * height_squared +
                    doubled_delta_y * doubled_delta_y * width_squared >
                limit) {
                continue;
            }

            write_hatch_pixel(dc, target, row, x, memory_y, foreground, hatch_style);
        }
    }
}

/* Rectangle/Ellipse(hdc, left, top, right, bottom): filled with the brush,
   outlined with the pen, which is drawn inside the rectangle. */
static u64 shape(u64 *a, int ellipse)
{
    Target t;
    DC *dc = draw_dc(a[0], &t);
    u32 fill = 0, line = 0;
    i32 lw = 0;

    if (!dc || t.bpp == BITS_PER_PIXEL_8) {
        return 0;
    }

    Rect r = trect_of(dc, &t, sorted(A32(1), A32(2), A32(3), A32(4)));
    int do_fill = brush_of(dc->brush, &fill);
    i32 hatch_style = do_fill ? brush_hatch_style(dc->brush) : HATCH_STYLE_NONE;

    if (!pen_of(dc->pen, &line, &lw)) {
        lw = 0;
    }

    Rect draw_rect = flip_bu_rect(&t, r);
    Rect draw_clip = flip_bu_rect(&t, t.clip);

    if (ellipse) {
        if (do_fill && is_hatch_style(hatch_style)) {
            fill_ellipse_with_hatch(dc, &t, r, fill, hatch_style);

            if (lw > 0) {
                gfx_ellipse(&t.s, &draw_clip, draw_rect, fill, 0, line, lw);
            }
        } else {
            gfx_ellipse(&t.s, &draw_clip, draw_rect, fill, do_fill, line, lw);
        }
    } else {
        if (do_fill) {
            fill_rect_with_hatch(dc, &t, r, fill, hatch_style);
        }

        for (i32 i = 0; i < lw && !rect_empty(rect_grow(draw_rect, -i)); i++) {
            gfx_frame(&t.s, &draw_clip, rect_grow(draw_rect, -i), line);
        }
    }

    damage(&t, r);
    return 1;
}

u64 Rectangle(u64 *a) { return shape(a, 0); }

u64 Ellipse(u64 *a) { return shape(a, 1); }

/* MoveToEx(hdc, x, y, old) */
u64 MoveToEx(u64 *a)
{
    DC *dc = dc_get(a[0]);

    i32 *old = (i32 *)a[3];
    if (!dc || (old && !uok(a[3], 8, 1))) {
        return 0;
    }

    if (old) {
        old[0] = dc->x, old[1] = dc->y;
    }

    dc->x = A32(1);
    dc->y = A32(2);
    return 1;
}

u64 LineTo(u64 *a)
{
    Target t;
    DC *dc = draw_dc(a[0], &t);
    i32 x = A32(1), y = A32(2), lw;
    u32 c;

    if (!dc || t.bpp == 8) {
        return 0;
    }

    if (pen_of(dc->pen, &c, &lw)) {
        i32 x0 = tx_of(dc, &t, dc->x), y0 = ty_of(dc, &t, dc->y);
        i32 x1 = tx_of(dc, &t, x), y1 = ty_of(dc, &t, y);
        Rect box = sorted(x0, y0, x1, y1);
        gfx_line(&t.s, &t.clip, x0, y0, x1, y1, lw, c);
        damage(&t, rect(box.x0 - lw, box.y0 - lw, box.x1 + lw + 1, box.y1 + lw + 1));
    }

    dc->x = x;
    dc->y = y;
    return 1;
}

/* SetPixel(hdc, x, y, color) */
u64 SetPixel(u64 *a)
{
    Target t;

    DC *dc = draw_dc(a[0], &t);
    if (!dc || t.bpp == 8) {
        return CLR_INVALID;
    }

    i32 x = tx_of(dc, &t, A32(1)), y = ty_of(dc, &t, A32(2));
    if (!rect_has(t.clip, x, y)) {
        return CLR_INVALID;
    }

    i32 py = t.bottom_up ? t.s.h - 1 - y : y;
    t.s.px[(i64)py * t.s.pitch + x] = rgb(a[3]);
    damage(&t, rect_wh(x, y, 1, 1));
    return a[3] & 0xFFFFFF;
}

u64 SetPixelV(u64 *a)
{
    Target t;

    DC *dc = draw_dc(a[0], &t);
    if (!dc || t.bpp == 8) {
        return 0;
    }

    i32 x = tx_of(dc, &t, A32(1)), y = ty_of(dc, &t, A32(2));
    if (rect_has(t.clip, x, y)) {
        i32 py = t.bottom_up ? t.s.h - 1 - y : y;
        t.s.px[(i64)py * t.s.pitch + x] = rgb(a[3]);
        damage(&t, rect_wh(x, y, 1, 1));
    }

    return 1;
}

u64 GetPixel(u64 *a)
{
    Target t;

    DC *dc = read_dc(a[0], &t);
    if (!dc || t.bpp == 8) {
        return CLR_INVALID;
    }

    i32 x = tx_of(dc, &t, A32(1)), y = ty_of(dc, &t, A32(2));
    if (!rect_has(rect(0, 0, t.s.w, t.s.h), x, y)) {
        return CLR_INVALID;
    }

    i32 py = t.bottom_up ? t.s.h - 1 - y : y;
    return rgb(t.s.px[(i64)py * t.s.pitch + x]);
}

/* --------------------------------------------------------- gdi32: DIBs */
/* A packed-RGB bitmap in user memory: 24 or 32 bits per pixel, BI_RGB,
   bottom-up (biHeight > 0) or top-down. `bits` holds memory rows
   [scan0, scan0 + nscan) of it; all of that range has been validated. */
typedef struct Dib {
    const u8 *bits;
    i32 w, h, bpp, top_down, scan0, nscan;
    u64 stride; /* bytes per row */
} Dib;

/* BITMAPINFOHEADER: biSize 0, biWidth 4, biHeight 8, biBitCount 14, biCompression 16. */
static int dib_open(Dib *d, u64 bmi, u64 bits, i64 scan0,
                    i64 nscan) /* nscan < 0: the whole bitmap */
{
    const WinBitmapInfoHeader *h = (const WinBitmapInfoHeader *)bmi;
    if (!uok(bmi, sizeof(WinBitmapInfoHeader), 0) || h->size < sizeof(WinBitmapInfoHeader) ||
        h->compression != BI_RGB) {
        return 0;
    }

    d->w = h->width;
    d->h = h->height < 0 ? -h->height : h->height;
    d->top_down = h->height < 0;

    d->bpp = h->bit_count;
    if (d->w <= 0 || d->h <= 0 || d->w > 32768 || d->h > 32768 || (d->bpp != 24 && d->bpp != 32)) {
        return 0;
    }

    d->stride = d->bpp == 32 ? (u64)d->w * 4 : ((u64)d->w * 3 + 3) & ~3ull;

    if (nscan < 0) {
        scan0 = 0, nscan = d->h;
    }

    if (scan0 >= d->h) {
        return 0;
    }

    if (nscan > d->h - scan0) {
        nscan = d->h - scan0;
    }

    d->scan0 = (i32)scan0;
    d->nscan = (i32)nscan;
    d->bits = (const u8 *)bits;
    return uok(bits, d->stride * (u64)nscan, 0);
}

/* Draw the sw x sh pixels at (sx, sy) of the bitmap into dst. As in GDI, sy
   counts from the bottom row of a bottom-up bitmap. Unscaled 32-bit data is
   one row copy per line; everything else is sampled pixel by pixel. */
static int dib_draw(u64 hdc, const Dib *d, Rect dst, i32 sx, i32 sy, i32 sw, i32 sh)
{
    Target t;
    DC *dc = draw_dc(hdc, &t);

    i32 dw = dst.x1 - dst.x0, dh = dst.y1 - dst.y0;
    if (!dc || t.bpp == 8 || dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) {
        return 0;
    }

    dst = rect_move(dst, t.ox + dc->vp_ox - dc->win_ox, t.oy + dc->vp_oy - dc->win_oy);

    if (!d->top_down) {
        sy = d->h - sy - sh; /* now the top row as displayed */
    }

    Rect c = rect_and(dst, t.clip);

    if (dw == sw && dh == sh && d->bpp == 32) {
        c = rect_and(
            c, rect_wh(dst.x0 - sx, dst.y0 - sy, d->w, d->h)); /* where there are source pixels */
        if (rect_empty(c)) {
            return 1;
        }

        const u8 *col = d->bits + (i64)(sx + c.x0 - dst.x0) * 4;
        for (i32 y = c.y0; y < c.y1; y++) {
            i32 v = sy + y - dst.y0, m = (d->top_down ? v : d->h - 1 - v) - d->scan0;

            if (m >= 0 && m < d->nscan) {
                i32 dst_y = t.bottom_up ? t.s.h - 1 - y : y;
                u32 *dp = t.s.px + (i64)dst_y * t.s.pitch + c.x0;
                __movsd((unsigned long *)dp, (const unsigned long *)(col + m * d->stride),
                        (usize)(c.x1 - c.x0));
            }
        }
    } else if (!rect_empty(c)) {
        u64 fx = ((u64)sw << 16) / (u64)dw, fy = ((u64)sh << 16) / (u64)dh; /* 16.16 source steps */

        i32 x0 = c.x0, x1 = c.x1;
        if (x1 - x0 <= MAX_BITMAP) {
            u64 ax = (u64)(x0 - dst.x0) * fx;
            i32 vx0 = x1, vx1 = x0;
            for (i32 x = x0; x < x1; x++, ax += fx) {
                i32 u = sx + (i32)(ax >> 16);
                s_xmap[x - x0] = u;

                if ((u32)u < (u32)d->w) {
                    if (vx0 == x1) {
                        vx0 = x;
                    }

                    vx1 = x + 1;
                }
            }

            if (d->bpp == 32) {
                for (i32 y = c.y0; y < c.y1; y++) {
                    i32 v = sy + (i32)(((u64)(y - dst.y0) * fy) >> 16),
                        m = (d->top_down ? v : d->h - 1 - v) - d->scan0;
                    if (v < 0 || v >= d->h || m < 0 || m >= d->nscan) {
                        continue;
                    }

                    const u32 *row = (const u32 *)(d->bits + m * d->stride);
                    i32 dst_y = t.bottom_up ? t.s.h - 1 - y : y;
                    u32 *dp = t.s.px + (i64)dst_y * t.s.pitch;
                    for (i32 x = vx0; x < vx1; x++) {
                        dp[x] = row[s_xmap[x - x0]];
                    }
                }
            } else {
                for (i32 y = c.y0; y < c.y1; y++) {
                    i32 v = sy + (i32)(((u64)(y - dst.y0) * fy) >> 16),
                        m = (d->top_down ? v : d->h - 1 - v) - d->scan0;
                    if (v < 0 || v >= d->h || m < 0 || m >= d->nscan) {
                        continue;
                    }

                    const u8 *row = d->bits + m * d->stride;
                    i32 dst_y = t.bottom_up ? t.s.h - 1 - y : y;
                    u32 *dp = t.s.px + (i64)dst_y * t.s.pitch;
                    for (i32 x = vx0; x < vx1; x++) {
                        const u8 *p = row + (u64)s_xmap[x - x0] * 3;
                        dp[x] = (u32)(p[0] | p[1] << 8 | p[2] << 16);
                    }
                }
            }
        } else {
            for (i32 y = c.y0; y < c.y1; y++) {
                i32 v = sy + (i32)(((u64)(y - dst.y0) * fy) >> 16),
                    m = (d->top_down ? v : d->h - 1 - v) - d->scan0;
                if (v < 0 || v >= d->h || m < 0 || m >= d->nscan) {
                    continue;
                }

                const u8 *row = d->bits + m * d->stride;
                i32 dst_y = t.bottom_up ? t.s.h - 1 - y : y;
                u32 *dp = t.s.px + (i64)dst_y * t.s.pitch;
                u64 ax = (u64)(c.x0 - dst.x0) * fx;
                for (i32 x = c.x0; x < c.x1; x++, ax += fx) {
                    u32 u = (u32)(sx + (i32)(ax >> 16));
                    const u8 *p = row + (u64)u * (d->bpp >> 3);

                    if (u >= (u32)d->w) {
                        continue;
                    }

                    dp[x] = d->bpp == 32 ? *(const u32 *)p : (u32)(p[0] | p[1] << 8 | p[2] << 16);
                }
            }
        }
    }

    damage(&t, c);
    return 1;
}

/* StretchDIBits(hdc, xd, yd, wd, hd, xs, ys, ws, hs, bits, bmi, usage, rop).
   rop is the 13th argument, which the system call does not carry: SRCCOPY. */
u64 StretchDIBits(u64 *a)
{
    Dib d;

    if (!dib_open(&d, a[10], a[9], 0, -1)) {
        return 0;
    }

    if (!dib_draw(a[0], &d, rect_wh(A32(1), A32(2), A32(3), A32(4)), A32(5), A32(6), A32(7),
                  A32(8))) {
        return 0;
    }

    return (u64)A32(8);
}

/* SetDIBitsToDevice(hdc, xd, yd, w, h, xs, ys, first scan, scans, bits, bmi, usage) */
u64 SetDIBitsToDevice(u64 *a)
{
    Dib d;
    i32 w = A32(3), h = A32(4);

    if (!dib_open(&d, a[10], a[9], (u32)a[7], (u32)a[8])) {
        return 0;
    }

    if (!dib_draw(a[0], &d, rect_wh(A32(1), A32(2), w, h), A32(5), A32(6), w, h)) {
        return 0;
    }

    return (u64)d.nscan;
}

/* --- GDI32 extensions --- */

u64 ExtCreatePen(u64 *a)
{
    u64 h = 0;

    Obj *o = obj_alloc(GOBJ_PEN, &h);
    if (!o) {
        return 0;
    }

    o->null = ((u32)a[0] & PS_STYLE_MASK) == PS_NULL;
    i32 w = (i32)a[1];
    o->width = w < 1 ? 1 : w > 64 ? 64 : w;

    if (a[2] && uok(a[2], WIN_OFF(WinLogBrush, hatch) + 4, 0)) {
        o->color = rgb(*(const u32 *)(a[2] + WIN_OFF(WinLogBrush, color)));
    } else {
        o->color = 0;
    }

    return h;
}

static u64 create_font_indirect(u64 p, int wide)
{
    if (!uok(p, WIN_OFF(WinLogFontW, face_name), 0)) {
        return fail(ERROR_NOACCESS);
    }

    i32 height = *(const i32 *)(p + 0);
    i32 weight = *(const i32 *)(p + 16);
    u32 pitch = *(const u8 *)(p + 27);
    u64 h = 0;

    Obj *o = obj_alloc(GOBJ_FONT, &h);
    if (!o) {
        return 0;
    }

    if (w32_ucopy(p + WIN_OFF(WinLogFontW, face_name), wide, o->face, sizeof o->face) <= 0) {
        o->face[0] = 0;
    }

    o->font = pick_font(height, weight, pitch, o->face);

    if (!o->face[0]) {
        kstrlcpy(o->face, "JetBrains Mono", sizeof o->face);
    }

    return h;
}

u64 CreateFontIndirectA(u64 *a) { return create_font_indirect(a[0], 0); }

u64 CreateFontIndirectW(u64 *a) { return create_font_indirect(a[0], 1); }

u64 GetBkMode(u64 *a)
{
    DC *dc = dc_get(a[0]);
    return dc ? (dc->opaque ? OPAQUE : TRANSPARENT) : 0;
}

static void fill_text_background(const DC *dc, Target *target, Rect clip_rect)
{
    Rect destination_rect = trect_of(dc, target, clip_rect);

    if (target->bpp == BITS_PER_PIXEL_8) {
        fill_target_8(target, destination_rect, dc->bk);
    } else {
        fill_rect_with_hatch(dc, target, destination_rect, dc->bk, HATCH_STYLE_NONE);
    }

    damage(target, destination_rect);
}

static u64 ext_text_out(u64 *a, int wide)
{
    /* ExtTextOutA/W(hdc, x, y, options, lprc, lpString, c, lpDx) */
    Target target_surface;
    DC *dc = draw_dc(a[0], &target_surface);

    if (!dc) {
        return 0;
    }

    u32 options = (u32)a[3];
    Rect clip_rect;
    int has_rect = (a[4] && get_rect(a[4], &clip_rect));

    if ((options & ETO_OPAQUE) && has_rect) {
        fill_text_background(dc, &target_surface, clip_rect);
    }

    if (a[5] && (i32)a[6] > 0) {
        return text_out_ex(a[0], A32(1), A32(2), a[5], (i32)a[6], wide,
                           ((options & ETO_CLIPPED) && has_rect) ? &clip_rect : NULL, a[7],
                           options);
    }

    return 1;
}

u64 ExtTextOutA(u64 *a) { return ext_text_out(a, 0); }

u64 ExtTextOutW(u64 *a) { return ext_text_out(a, 1); }

u64 GetTextExtentPoint32W(u64 *a) { return text_extent(a, 1); }

u64 GetTextMetricsW(u64 *a)
{
    DC *dc = dc_get(a[0]);
    if (!dc || !uok(a[1], sizeof(WinTextMetricW), 1)) {
        return 0;
    }

    const Font *f = font_of(dc->font);
    u8 *p = (u8 *)a[1];
    memset(p, 0, sizeof(WinTextMetricW));
    *(i32 *)(p + 0) = f->height;
    *(i32 *)(p + 4) = f->ascent;
    *(i32 *)(p + 8) = f->height - f->ascent;
    *(i32 *)(p + 20) = f->advance;
    *(i32 *)(p + 24) = gfx_char_w(f, 'W');
    *(i32 *)(p + 28) = font_weight_of(f);
    *(i32 *)(p + 36) = USER_DEFAULT_SCREEN_DPI; /* tmDigitizedAspectX */
    *(i32 *)(p + 40) = USER_DEFAULT_SCREEN_DPI; /* tmDigitizedAspectY */
    *(u16 *)(p + 44) = 0x20;                    /* tmFirstChar */
    *(u16 *)(p + 46) = 0x7E;                    /* tmLastChar */
    *(u16 *)(p + 48) = '?';                     /* tmDefaultChar */
    *(u16 *)(p + 50) = ' ';                     /* tmBreakChar */
    p[55] = 0x31;                               /* tmPitchAndFamily */
    p[WIN_OFF(WinTextMetricW, char_set)] = ANSI_CHARSET;
    return 1;
}

u64 GetOutlineTextMetricsW(u64 *a)
{
    /* OUTLINETEXTMETRICW is 232 bytes on x64; if lpotm==NULL return required size. */
    DC *dc = dc_get(a[0]);
    if (!dc) {
        return 0;
    }

    u32 cb = (u32)a[1];

    if (!a[2]) {
        return 232;
    }

    if (cb < 232 || !uok(a[2], 232, 1)) {
        return 0;
    }

    const Font *f = font_of(dc->font);
    u8 *p = (u8 *)a[2];
    memset(p, 0, 232);
    *(u32 *)(p + 0) = 232;
    u64 tma[2] = {a[0], a[2] + 4};
    GetTextMetricsW(tma);
    *(u32 *)(p + 100) = 2048;      /* otmEMSquare */
    *(i32 *)(p + 104) = f->ascent; /* otmAscent */
    *(i32 *)(p + 108) = -(f->height - f->ascent);
    *(u32 *)(p + 128) = (u32)f->height; /* otmsCapEmHeight */
    *(u32 *)(p + 132) = (u32)(f->ascent * 2 / 3);
    *(i32 *)(p + 176) = -2; /* otmsUnderscorePosition */
    *(i32 *)(p + 180) = 1;  /* otmsUnderscoreSize */
    return 232;
}

static u64 get_text_face(u64 *a, int wide)
{
    DC *dc = dc_get(a[0]);
    Obj *o = dc ? obj_get(dc->font, GOBJ_FONT) : NULL;
    const char *nm = (o && o->face[0]) ? o->face : "Consolas";
    i32 cap = (i32)a[1];
    i32 n = (i32)kstrlen(nm) + 1;

    if (!a[2]) {
        return (u64)n;
    }

    if (cap <= 0 || !uok(a[2], (u64)cap << wide, 1)) {
        return 0;
    }

    if (n > cap) {
        n = cap;
    }

    if (wide) {
        for (i32 i = 0; i < n - 1; i++) {
            ((u16 *)a[2])[i] = (u8)nm[i];
        }
        ((u16 *)a[2])[n - 1] = 0;
    } else {
        memcpy((void *)a[2], nm, (usize)(n - 1));
        ((char *)a[2])[n - 1] = 0;
    }

    return (u64)n;
}

u64 GetTextFaceA(u64 *a) { return get_text_face(a, 0); }

u64 GetTextFaceW(u64 *a) { return get_text_face(a, 1); }

static u64 enum_fonts_impl(u64 cb, u64 lparam, int wide)
{
    if (!cb) {
        return 0;
    }

    u64 buf = w32_valloc(4096);
    if (!buf) {
        return 0;
    }

    u64 lf_va = buf;
    u64 tm_va = buf + 256;

    if (wide) {
        fill_logfontw((u8 *)lf_va, -14, FW_NORMAL);
    } else {
        memset((void *)lf_va, 0, sizeof(WinLogFontA));
        *(i32 *)(lf_va + 0) = -14;
        *(i32 *)(lf_va + 16) = FW_NORMAL;
        *(u8 *)(lf_va + 23) = DEFAULT_CHARSET;
        *(u8 *)(lf_va + 27) = FIXED_PITCH | FF_MODERN;
        kstrlcpy((char *)(lf_va + WIN_OFF(WinLogFontA, face_name)), "Consolas", 32);
    }

    memset((void *)tm_va, 0, 128);
    *(i32 *)(tm_va + 0) = font_mono.height;
    *(i32 *)(tm_va + 4) = font_mono.ascent;
    *(i32 *)(tm_va + 8) = font_mono.height - font_mono.ascent;
    *(i32 *)(tm_va + 20) = font_mono.advance;
    *(i32 *)(tm_va + 24) = font_mono.advance;
    *(i32 *)(tm_va + 28) = FW_NORMAL;
    u64 r = call_user(cb, lf_va, tm_va, TRUETYPE_FONTTYPE, lparam);
    w32_vfree(buf);
    return r;
}

u64 EnumFontFamiliesExA(u64 *a) { return enum_fonts_impl(a[2], a[3], 0); }

u64 EnumFontFamiliesExW(u64 *a) { return enum_fonts_impl(a[2], a[3], 1); }

u64 EnumFontsA(u64 *a) { return enum_fonts_impl(a[2], a[3], 0); }

u64 EnumFontsW(u64 *a) { return enum_fonts_impl(a[2], a[3], 1); }

u64 GetCharABCWidthsW(u64 *a)
{
    DC *dc = dc_get(a[0]);

    u32 first = (u32)a[1], last = (u32)a[2];
    if (!dc || last < first || last - first > 65536) {
        return 0;
    }

    u32 cnt = last - first + 1;
    if (!uok(a[3], (u64)cnt * 12, 1)) {
        return fail(ERROR_NOACCESS);
    }

    const Font *f = font_of(dc->font);
    u32 *p = (u32 *)a[3];
    for (u32 i = 0; i < cnt; i++, p += 3) {
        u32 ch = first + i;
        u32 adv = (u32)gfx_cp_w(f, ch);
        p[0] = 0;
        p[1] = adv;
        p[2] = 0;
    }
    return 1;
}

u64 GetCharABCWidthsI(u64 *a)
{
    DC *dc = dc_get(a[0]);
    u32 first = (u32)a[1], cnt = (u32)a[2];

    if (!dc || cnt > 65536 || !uok(a[4], (u64)cnt * 12, 1)) {
        return 0;
    }

    if (a[3] && !uok(a[3], (u64)cnt * 2, 0)) {
        return 0;
    }

    const Font *f = font_of(dc->font);
    const u16 *pgi = (const u16 *)a[3];
    u32 *p = (u32 *)a[4];
    for (u32 i = 0; i < cnt; i++, p += 3) {
        u32 ch = pgi ? pgi[i] : first + i;
        u32 adv = (u32)gfx_cp_w(f, ch);
        p[0] = 0;
        p[1] = adv;
        p[2] = 0;
    }
    return 1;
}

u64 GetCharABCWidthsFloatW(u64 *a)
{
    DC *dc = dc_get(a[0]);

    u32 first = (u32)a[1], last = (u32)a[2];
    if (!dc || last < first || last - first > 65536) {
        return 0;
    }

    u32 cnt = last - first + 1;
    if (!uok(a[3], (u64)cnt * 12, 1)) {
        return fail(ERROR_NOACCESS);
    }

    const Font *f = font_of(dc->font);
    u32 *p = (u32 *)a[3];
    for (u32 i = 0; i < cnt; i++, p += 3) {
        u32 ch = first + i;
        u32 adv_f = u32_to_f32_bits_gui((u32)gfx_cp_w(f, ch));
        p[0] = 0;
        p[1] = adv_f;
        p[2] = 0;
    }
    return 1;
}

u64 GetGlyphOutlineW(u64 *a)
{
    /* Return GGO_METRICS cleanly (with or without GGO_GLYPH_INDEX/GGO_UNHINTED);
       for outline/bitmap queries return GDI_ERROR so callers use ExtTextOutW. */
    DC *dc = dc_get(a[0]);
    if (!dc) {
        return GDI_ERROR;
    }

    const Font *f = font_of(dc->font);
    u32 ch = (u32)a[1];
    i32 adv = gfx_cp_w(f, ch);

    if (a[3] && uok(a[3], sizeof(WinGlyphMetrics), 1)) {
        u8 *gm = (u8 *)a[3];
        memset(gm, 0, sizeof(WinGlyphMetrics));
        *(u32 *)(gm + 0) = (u32)adv;       /* gmBlackBoxX */
        *(u32 *)(gm + 4) = (u32)f->height; /* gmBlackBoxY */
        *(i32 *)(gm + 8) = 0;              /* gmptGlyphOrigin.x */
        *(i32 *)(gm + 12) = f->ascent;     /* gmptGlyphOrigin.y */
        *(i16 *)(gm + 16) = (i16)adv;      /* gmCellIncX */
        *(i16 *)(gm + 18) = 0;
    }

    if (((u32)a[2] & 0x7Fu) == 0u) {
        return 0; /* GGO_METRICS (incl. GGO_GLYPH_INDEX) */
    }

    return GDI_ERROR; /* caller falls back to ExtTextOutW */
}

u64 GetFontData(u64 *a)
{
    (void)a;
    return GDI_ERROR;
}

u64 AddFontMemResourceEx(u64 *a)
{
    (void)a;
    return 0x70010ull;
}

u64 RemoveFontMemResourceEx(u64 *a)
{
    (void)a;
    return 1;
}

/* Fonts of a program cannot be added: 0 fonts added. The program uses the system font. */
u64 AddFontResourceExW(u64 *a)
{
    (void)a;
    return 0;
}

u64 RemoveFontResourceExW(u64 *a)
{
    (void)a;
    return 0;
}

u64 GetObjectW(u64 *a)
{
    Obj *o = obj_get(a[0], 0);
    if (!o) {
        if (handle_type(a[0]) == GOBJ_FONT) {
            if (!a[2]) {
                return sizeof(WinLogFontW);
            }

            u32 cb = (u32)a[1];
            if (cb > (u32)sizeof(WinLogFontW)) {
                cb = (u32)sizeof(WinLogFontW);
            }

            if (!uok(a[2], cb, 1)) {
                return fail(ERROR_NOACCESS);
            }

            u8 lf[sizeof(WinLogFontW)];
            fill_logfontw(lf, -14, FW_NORMAL);
            memcpy((void *)a[2], lf, cb);
            return cb;
        }

        return 0;
    }

    if (o->type == GOBJ_FONT) {
        if (!a[2]) {
            return sizeof(WinLogFontW);
        }

        u32 cb = (u32)a[1];
        if (cb > (u32)sizeof(WinLogFontW)) {
            cb = (u32)sizeof(WinLogFontW);
        }

        if (!uok(a[2], cb, 1)) {
            return fail(ERROR_NOACCESS);
        }

        u8 lf[sizeof(WinLogFontW)];
        const Font *f = o->font ? o->font : &font_mono;
        fill_logfontw(lf, -f->height, f == &font_bold ? FW_BOLD : FW_NORMAL);
        memcpy((void *)a[2], lf, cb);
        return cb;
    }

    if (o->type == GOBJ_BITMAP) {
        return GetObjectA(a);
    }

    return 0;
}

u64 GetDIBits(u64 *a)
{
    /* GetDIBits(hdc, hbm, start, cLines, lpvBits, lpbmi, usage) */
    Obj *o = obj_get(a[1], GOBJ_BITMAP);
    if (!o || !uok(a[5], sizeof(WinBitmapInfoHeader), 1)) {
        return 0;
    }

    u8 *bmi = (u8 *)a[5];
    u16 src_bpp = (o->dib_uva && o->dib_bpp) ? o->dib_bpp : 32u;
    i32 src_stride = (o->dib_uva && o->dib_stride) ? o->dib_stride : o->surf.w * 4;

    if (!a[4]) {
        *(i32 *)(bmi + 4) = o->surf.w;
        *(i32 *)(bmi + 8) = o->dib_top_down ? -o->surf.h : o->surf.h;
        *(u16 *)(bmi + 12) = 1;
        *(u16 *)(bmi + 14) = src_bpp;
        *(u32 *)(bmi + 16) = 0;
        *(u32 *)(bmi + 20) = (u32)((u64)src_stride * (u64)o->surf.h);
        return 1;
    }

    u32 start = (u32)a[2], lines = (u32)a[3];
    if (start >= (u32)o->surf.h) {
        return 0;
    }

    if (lines > (u32)o->surf.h - start) {
        lines = (u32)o->surf.h - start;
    }

    u16 dst_bpp = *(const u16 *)(bmi + 14);
    if (dst_bpp != 8u) {
        dst_bpp = 32u;
    }

    i32 dst_stride = (dst_bpp == 8u) ? ((o->surf.w + 3) & ~3) : o->surf.w * 4;

    u64 bytes = (u64)lines * (u64)dst_stride;
    if (!uok(a[4], bytes, 1)) {
        return 0;
    }

    i32 dst_h = *(const i32 *)(bmi + 8);
    int dst_td = dst_h < 0;
    for (u32 i = 0; i < lines; i++) {
        i32 sy = dst_td ? (i32)(start + i) : (o->surf.h - 1 - (i32)(start + i));

        if (o->dib_uva && !o->dib_top_down) {
            sy = o->surf.h - 1 - sy;
        }

        if (sy < 0 || sy >= o->surf.h) {
            continue;
        }

        if (src_bpp == 8u && dst_bpp == 8u) {
            memcpy((u8 *)a[4] + (u64)i * (u64)dst_stride,
                   (const u8 *)o->surf.px + (i64)sy * src_stride, (usize)dst_stride);
        } else if (src_bpp == 8u) {
            const u8 *sr = (const u8 *)o->surf.px + (i64)sy * src_stride;
            u32 *dr = (u32 *)a[4] + (u64)i * (u64)o->surf.w;
            for (i32 x = 0; x < o->surf.w; x++) {
                u32 v = sr[x];
                dr[x] = bitmap_pack_rgb(v, v, v);
            }
        } else if (dst_bpp == 8u) {
            const u32 *sr = o->surf.px + (i64)sy * o->surf.pitch;
            u8 *dr = (u8 *)a[4] + (u64)i * (u64)dst_stride;
            for (i32 x = 0; x < o->surf.w; x++) {
                dr[x] = rgb_luma(sr[x]);
            }
        } else {
            __movsd((unsigned long *)((u32 *)a[4] + (u64)i * (u64)o->surf.w),
                    (const unsigned long *)(o->surf.px + (i64)sy * o->surf.pitch),
                    (usize)o->surf.w);
        }
    }
    return lines;
}

u64 GetBitmapBits(u64 *a)
{
    Obj *o = obj_get(a[0], GOBJ_BITMAP);
    if (!o || !uok(a[2], (u32)a[1], 1)) {
        return 0;
    }

    u64 maxb = o->dib_bytes ? o->dib_bytes : (u64)o->surf.w * (u64)o->surf.h * 4ull;
    u64 n = (u32)a[1] < maxb ? (u32)a[1] : maxb;
    memcpy((void *)a[2], o->surf.px, (usize)n);
    return n;
}

u64 CreateDCW(u64 *a)
{
    (void)a;
    u64 b[1] = {0};
    return CreateCompatibleDC(b);
}

u64 ResetDCW(u64 *a) { return a[0]; }

/* --- Drawing Primitives: Polyline, PolyPolyline, Polygon, RoundRect, Arc, Chord, Pie --- */
#define MAX_POLY_PTS 256
static i32 s_poly_x[MAX_POLY_PTS];
static i32 s_poly_y[MAX_POLY_PTS];
static i32 s_poly_ix[MAX_POLY_PTS];

u64 Polyline(u64 *a)
{
    Target t;
    DC *dc = draw_dc(a[0], &t);
    i32 n = (i32)a[2], lw = 0;
    u32 col = 0;

    if (!dc || t.bpp == 8 || n < 2 || n > 65536 || !uok(a[1], (u64)n * 8, 0)) {
        return 0;
    }

    if (!pen_of(dc->pen, &col, &lw)) {
        return 1;
    }

    const i32 *pts = (const i32 *)a[1];
    Rect box = {0, 0, 0, 0};
    i32 px = tx_of(dc, &t, crd(pts[0])), py = ty_of(dc, &t, crd(pts[1]));
    for (i32 i = 1; i < n; i++) {
        i32 nx = tx_of(dc, &t, crd(pts[2 * i])), ny = ty_of(dc, &t, crd(pts[2 * i + 1]));
        gfx_line(&t.s, &t.clip, px, py, nx, ny, lw, col);
        box = rect_or(box, sorted(px, py, nx, ny));
        px = nx;
        py = ny;
    }
    damage(&t, rect_grow(box, lw + 1));
    return 1;
}

u64 PolyPolyline(u64 *a)
{
    u32 cnt = (u32)a[3];
    if (!dc_get(a[0]) || !cnt || cnt > 4096 || !uok(a[2], (u64)cnt * 4, 0)) {
        return 0;
    }

    const u32 *counts = (const u32 *)a[2];
    u64 p = a[1];
    for (u32 i = 0; i < cnt; i++) {
        u32 n = counts[i];
        if (n >= 2) {
            u64 b[3] = {a[0], p, n};

            if (!Polyline(b)) {
                return 0;
            }
        }

        p += (u64)n * 8;
    }
    return 1;
}

static void fill_polygon_span(const DC *dc, Target *target, i32 memory_y, i32 x_start, i32 x_end,
                              u32 fill, i32 hatch_style)
{
    u32 *row = target->s.px + (i64)memory_y * target->s.pitch;

    if (is_hatch_style(hatch_style)) {
        for (i32 x = x_start; x < x_end; x++) {
            write_hatch_pixel(dc, target, row, x, memory_y, fill, hatch_style);
        }
    } else {
        __stosd((unsigned long *)(row + x_start), fill, (usize)(x_end - x_start));
    }
}

u64 Polygon(u64 *a)
{
    Target t;
    DC *dc = draw_dc(a[0], &t);

    i32 n = (i32)a[2];
    if (!dc || t.bpp == 8 || n < 2 || n > 65536 || !uok(a[1], (u64)n * 8, 0)) {
        return 0;
    }

    if (n > MAX_POLY_PTS) {
        n = MAX_POLY_PTS;
    }

    const i32 *pts = (const i32 *)a[1];
    i32 min_x = 0x7FFFFFFF, max_x = -0x7FFFFFFF, min_y = 0x7FFFFFFF, max_y = -0x7FFFFFFF;
    for (i32 i = 0; i < n; i++) {
        i32 x = tx_of(dc, &t, crd(pts[2 * i])), y = ty_of(dc, &t, crd(pts[2 * i + 1]));
        s_poly_x[i] = x;
        s_poly_y[i] = y;

        if (x < min_x) {
            min_x = x;
        }

        if (x > max_x) {
            max_x = x;
        }

        if (y < min_y) {
            min_y = y;
        }

        if (y > max_y) {
            max_y = y;
        }
    }
    u32 fill = 0, line = 0;
    i32 lw = 0;

    if (n >= 3 && brush_of(dc->brush, &fill)) {
        i32 hatch_style = brush_hatch_style(dc->brush);
        i32 y0 = min_y > t.clip.y0 ? min_y : t.clip.y0;
        i32 y1 = (max_y + 1) < t.clip.y1 ? (max_y + 1) : t.clip.y1;
        for (i32 y = y0; y < y1; y++) {
            i32 ni = 0;
            for (i32 i = 0, j = n - 1; i < n; j = i++) {
                i32 yi = s_poly_y[i], yj = s_poly_y[j];
                if ((yi <= y && yj > y) || (yj <= y && yi > y)) {
                    i32 xi = s_poly_x[i], xj = s_poly_x[j];
                    i32 ix = xi + (i32)((i64)(y - yi) * (xj - xi) / (yj - yi));

                    if (ni < MAX_POLY_PTS) {
                        s_poly_ix[ni++] = ix;
                    }
                }
            }
            /* Insertion sort scanline intersections. */
            for (i32 i = 1; i < ni; i++) {
                i32 v = s_poly_ix[i], k = i - 1;
                while (k >= 0 && s_poly_ix[k] > v) {
                    s_poly_ix[k + 1] = s_poly_ix[k];
                    k--;
                }
                s_poly_ix[k + 1] = v;
            }

            i32 memory_y = target_memory_y(&t, y);
            for (i32 i = 0; i + 1 < ni; i += 2) {
                i32 xa = s_poly_ix[i] > t.clip.x0 ? s_poly_ix[i] : t.clip.x0;
                i32 xb = s_poly_ix[i + 1] < t.clip.x1 ? s_poly_ix[i + 1] : t.clip.x1;

                if (xa < xb) {
                    fill_polygon_span(dc, &t, memory_y, xa, xb, fill, hatch_style);
                }
            }
        }
    }

    if (pen_of(dc->pen, &line, &lw)) {
        for (i32 i = 0; i < n; i++) {
            i32 j = (i + 1) % n;
            draw_target_line(&t, s_poly_x[i], s_poly_y[i], s_poly_x[j], s_poly_y[j], lw, line);
        }
    }

    damage(&t, rect(min_x - lw, min_y - lw, max_x + lw + 1, max_y + lw + 1));
    return 1;
}

static void fill_round_rect_with_hatch(const DC *dc, Target *target, Rect bounds, i32 radius,
                                       u32 foreground, i32 hatch_style)
{
    Rect clipped = rect_and(bounds, target->clip);
    if (rect_empty(clipped)) {
        return;
    }

    i32 max_radius = (bounds.x1 - bounds.x0) < (bounds.y1 - bounds.y0)
                         ? (bounds.x1 - bounds.x0) / 2
                         : (bounds.y1 - bounds.y0) / 2;
    if (radius > max_radius) {
        radius = max_radius;
    }

    if (radius <= 0) {
        fill_rect_with_hatch(dc, target, bounds, foreground, hatch_style);
        return;
    }

    i64 radius_squared = (i64)radius * radius;

    for (i32 y = clipped.y0; y < clipped.y1; y++) {
        i32 delta_y = 0;

        if (y < bounds.y0 + radius) {
            delta_y = (bounds.y0 + radius) - y - 1;
        } else if (y >= bounds.y1 - radius) {
            delta_y = y - (bounds.y1 - radius);
        }

        i32 memory_y = target_memory_y(target, y);
        u32 *row = target->s.px + (i64)memory_y * target->s.pitch;

        for (i32 x = clipped.x0; x < clipped.x1; x++) {
            i32 delta_x = 0;

            if (x < bounds.x0 + radius) {
                delta_x = (bounds.x0 + radius) - x - 1;
            } else if (x >= bounds.x1 - radius) {
                delta_x = x - (bounds.x1 - radius);
            }

            if (delta_x > 0 && delta_y > 0 &&
                (i64)delta_x * delta_x + (i64)delta_y * delta_y > radius_squared) {
                continue;
            }

            write_hatch_pixel(dc, target, row, x, memory_y, foreground, hatch_style);
        }
    }
}

u64 RoundRect(u64 *a)
{
    Target t;

    DC *dc = draw_dc(a[0], &t);
    if (!dc || t.bpp == BITS_PER_PIXEL_8) {
        return 0;
    }

    Rect r = trect_of(dc, &t, sorted(A32(1), A32(2), A32(3), A32(4)));
    i32 rw = A32(5), rh = A32(6);

    i32 rad = (rw < rh ? rw : rh) / 2;
    if (rad < 0) {
        rad = 0;
    }

    u32 fill = 0, line = 0;
    i32 lw = 0;
    int do_fill = brush_of(dc->brush, &fill);
    i32 hatch_style = do_fill ? brush_hatch_style(dc->brush) : HATCH_STYLE_NONE;

    if (!pen_of(dc->pen, &line, &lw)) {
        lw = 0;
    }

    Rect draw_rect = flip_bu_rect(&t, r);
    Rect draw_clip = flip_bu_rect(&t, t.clip);

    if (do_fill && is_hatch_style(hatch_style)) {
        Rect inner = lw > 0 ? rect_grow(r, -lw) : r;
        i32 inner_radius = rad > lw ? rad - lw : 0;

        if (!rect_empty(inner)) {
            fill_round_rect_with_hatch(dc, &t, inner, inner_radius, fill, hatch_style);
        }

        if (lw > 0) {
            gfx_round_frame(&t.s, &draw_clip, draw_rect, rad, line);
        }
    } else if (do_fill && lw > 0) {
        gfx_round(&t.s, &draw_clip, draw_rect, rad, line);

        Rect in = rect_grow(draw_rect, -lw);
        if (!rect_empty(in)) {
            gfx_round(&t.s, &draw_clip, in, rad > lw ? rad - lw : 0, fill);
        }
    } else if (do_fill) {
        gfx_round(&t.s, &draw_clip, draw_rect, rad, fill);
    } else if (lw > 0) {
        for (i32 i = 0; i < lw && !rect_empty(rect_grow(draw_rect, -i)); i++) {
            gfx_frame(&t.s, &draw_clip, rect_grow(draw_rect, -i), line);
        }
    }

    if (do_fill) {
        text_log_erase(dc, &t, r);
    }

    damage(&t, r);
    return 1;
}

static i64 ccw_cross(i64 ax, i64 ay, i64 bx, i64 by) { return ay * bx - ax * by; }

static int in_ccw_sweep(i64 px, i64 py, i64 v1x, i64 v1y, i64 v2x, i64 v2y)
{
    if ((v1x == 0 && v1y == 0) || (v2x == 0 && v2y == 0)) {
        return 1;
    }

    i64 c12 = ccw_cross(v1x, v1y, v2x, v2y);
    i64 c1p = ccw_cross(v1x, v1y, px, py);
    i64 cp2 = ccw_cross(px, py, v2x, v2y);

    if (c12 == 0 && (v1x * v2x + v1y * v2y) > 0) {
        return 1; /* full ellipse */
    }

    return c12 >= 0 ? (c1p >= 0 && cp2 >= 0) : (c1p >= 0 || cp2 >= 0);
}

/* mode: 0 = Arc, 1 = Chord, 2 = Pie */
static u64 draw_arc_shape(u64 *a, int mode)
{
    Target t;

    DC *dc = draw_dc(a[0], &t);
    if (!dc || t.bpp == 8) {
        return 0;
    }

    Rect r = trect_of(dc, &t, sorted(A32(1), A32(2), A32(3), A32(4)));

    i32 rx = (r.x1 - r.x0) / 2, ry = (r.y1 - r.y0) / 2;
    if (rx <= 0 || ry <= 0) {
        return 1;
    }

    i32 cx = r.x0 + rx, cy = r.y0 + ry;
    i64 v1x = (i64)tx_of(dc, &t, A32(5)) - cx, v1y = (i64)ty_of(dc, &t, A32(6)) - cy;
    i64 v2x = (i64)tx_of(dc, &t, A32(7)) - cx, v2y = (i64)ty_of(dc, &t, A32(8)) - cy;
    u32 fill = 0, line = 0;
    i32 lw = 0;
    int do_fill = (mode != 0) && brush_of(dc->brush, &fill);
    i32 hatch_style = do_fill ? brush_hatch_style(dc->brush) : HATCH_STYLE_NONE;

    if (!pen_of(dc->pen, &line, &lw)) {
        lw = 0;
    }

    Rect c = rect_and(r, t.clip);
    i64 rx2 = (i64)rx * rx, ry2 = (i64)ry * ry, rhs = rx2 * ry2;
    i64 in_rx = rx > lw ? rx - lw : 0, in_ry = ry > lw ? ry - lw : 0;
    i64 irx2 = in_rx * in_rx, iry2 = in_ry * in_ry, irhs = irx2 * iry2;
    for (i32 y = c.y0; y < c.y1; y++) {
        i64 dy = (i64)y - cy;
        i32 memory_y = target_memory_y(&t, y);
        u32 *row = t.s.px + (i64)memory_y * t.s.pitch;
        for (i32 x = c.x0; x < c.x1; x++) {
            i64 dx = (i64)x - cx;
            if (dx * dx * ry2 + dy * dy * rx2 > rhs) {
                continue;
            }

            if (!in_ccw_sweep(dx, dy, v1x, v1y, v2x, v2y)) {
                continue;
            }

            int on_edge = (lw > 0) && (!irhs || dx * dx * iry2 + dy * dy * irx2 >= irhs);
            if (on_edge) {
                row[x] = line;
            } else if (do_fill) {
                if (is_hatch_style(hatch_style)) {
                    write_hatch_pixel(dc, &t, row, x, memory_y, fill, hatch_style);
                } else {
                    row[x] = fill;
                }
            }
        }
    }

    if (mode == 2 && lw > 0) { /* Pie radii */
        draw_target_line(&t, cx, cy, tx_of(dc, &t, A32(5)), ty_of(dc, &t, A32(6)), lw, line);
        draw_target_line(&t, cx, cy, tx_of(dc, &t, A32(7)), ty_of(dc, &t, A32(8)), lw, line);
    } else if (mode == 1 && lw > 0) { /* Chord closing line */
        draw_target_line(&t, tx_of(dc, &t, A32(5)), ty_of(dc, &t, A32(6)), tx_of(dc, &t, A32(7)),
                         ty_of(dc, &t, A32(8)), lw, line);
    }

    damage(&t, c);
    return 1;
}

u64 Arc(u64 *a) { return draw_arc_shape(a, 0); }

u64 Chord(u64 *a) { return draw_arc_shape(a, 1); }

u64 Pie(u64 *a) { return draw_arc_shape(a, 2); }

u64 CreatePatternBrush(u64 *a)
{
    u64 h = 0;

    Obj *o = obj_alloc(GOBJ_BRUSH, &h);
    if (!o) {
        return 0;
    }

    o->color = 0x808080;
    o->hatch_style = HATCH_STYLE_NONE;

    Obj *bm = obj_get(a[0], GOBJ_BITMAP);
    if (bm && bm->surf.px && bm->surf.w > 0 && bm->surf.h > 0) {
        if (bm->dib_uva && bm->dib_bpp == 8) {
            if (uok(bm->dib_uva, 1, 0)) {
                u32 v = *(const u8 *)bm->dib_uva;
                o->color = (v << 16) | (v << 8) | v;
            }
        } else if (!bm->dib_uva || uok(bm->dib_uva, 4, 0)) {
            o->color = bm->surf.px[0] & 0xFFFFFFu;
        }
    }

    return h;
}

u64 CreateDIBitmap(u64 *a)
{
    /* (hdc, lpbmih, fdwInit, lpbInit, lpbmi, fuUsage) */
    if (!uok(a[1], sizeof(WinBitmapInfoHeader), 0)) {
        return fail(ERROR_NOACCESS);
    }

    i32 w = *(const i32 *)(a[1] + 4), raw_h = *(const i32 *)(a[1] + 8);

    i32 h = raw_h < 0 ? -raw_h : raw_h;
    if (w <= 0 || h <= 0 || w > MAX_BITMAP || h > MAX_BITMAP) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u64 hb = 0;

    Obj *o = obj_alloc(GOBJ_BITMAP, &hb);
    if (!o) {
        return 0;
    }

    if (!gfx_alloc(&o->surf, w, h)) {
        o->type = GOBJ_FREE;
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    gfx_fill(&o->surf, NULL, rect(0, 0, w, h), 0);
    o->source_bit_count = BITMAP_BPP_32;

    if (((u32)a[2] & 4u) && a[3] && a[4]) { /* CBM_INIT */
        Dib d;

        if (dib_open(&d, a[4], a[3], 0, -1)) {
            o->source_bit_count = (u8)d.bpp;
            i32 ch = h < d.h ? h : d.h, cw = w < d.w ? w : d.w;
            for (i32 y = 0; y < ch; y++) {
                i32 m = (d.top_down ? y : d.h - 1 - y) - d.scan0;
                if (m < 0 || m >= d.nscan) {
                    continue;
                }

                const u8 *src = d.bits + (u64)m * d.stride;
                u32 *dst = o->surf.px + (i64)y * o->surf.pitch;
                for (i32 x = 0; x < cw; x++) {
                    const u8 *p = src + (u64)x * (d.bpp >> 3);
                    dst[x] = d.bpp == 32 ? *(const u32 *)p : (u32)(p[0] | p[1] << 8 | p[2] << 16);
                }
            }
        }
    }

    return hb;
}

u64 CreatePalette(u64 *a)
{
    u64 h = 0;

    Obj *o = obj_alloc(GOBJ_PALETTE, &h);
    if (o && a[0] && uok(a[0], 4, 0)) {
        o->width = (i32) * (const u16 *)(a[0] + 2);
    }

    return h;
}

u64 SelectPalette(u64 *a)
{
    DC *dc = dc_get(a[0]);
    if (!dc) {
        return 0;
    }

    u64 old = dc->palette;

    if (handle_type(a[1]) == GOBJ_PALETTE) {
        dc->palette = a[1];
    }

    return old;
}

u64 RealizePalette(u64 *a)
{
    (void)a;
    return 0;
}

u64 GetSystemPaletteEntries(u64 *a)
{
    u32 start = (u32)a[1], cnt = (u32)a[2];
    if (!dc_get(a[0]) || start >= 256) {
        return 0;
    }

    if (cnt > 256 - start) {
        cnt = 256 - start;
    }

    if (!a[3]) {
        return cnt;
    }

    if (!uok(a[3], (u64)cnt * 4, 1)) {
        return 0;
    }

    u8 *pe = (u8 *)a[3];
    for (u32 i = 0; i < cnt; i++) {
        u8 v = (u8)(start + i);
        pe[4 * i + 0] = v;
        pe[4 * i + 1] = v;
        pe[4 * i + 2] = v;
        pe[4 * i + 3] = 0;
    }
    return cnt;
}

/* Paths are not implemented. */
u64 PolyBezierTo(u64 *a)
{
    (void)a;
    return fail(ERROR_CALL_NOT_IMPLEMENTED);
}

u64 BeginPath(u64 *a)
{
    (void)a;
    return fail(ERROR_CALL_NOT_IMPLEMENTED);
}

u64 EndPath(u64 *a)
{
    (void)a;
    return fail(ERROR_CALL_NOT_IMPLEMENTED);
}

u64 CloseFigure(u64 *a)
{
    (void)a;
    return fail(ERROR_CALL_NOT_IMPLEMENTED);
}

u64 FillPath(u64 *a)
{
    (void)a;
    return fail(ERROR_CALL_NOT_IMPLEMENTED);
}

u64 StrokePath(u64 *a)
{
    (void)a;
    return fail(ERROR_CALL_NOT_IMPLEMENTED);
}

u64 SelectClipPath(u64 *a)
{
    (void)a;
    return fail(ERROR_CALL_NOT_IMPLEMENTED);
}

/* There is no OpenGL. */
u64 ChoosePixelFormat(u64 *a)
{
    (void)a;
    return fail(ERROR_CALL_NOT_IMPLEMENTED);
}

u64 DescribePixelFormat(u64 *a)
{
    (void)a;
    return fail(ERROR_CALL_NOT_IMPLEMENTED);
}

u64 GetPixelFormat(u64 *a)
{
    (void)a;
    return fail(ERROR_CALL_NOT_IMPLEMENTED);
}

u64 SetPixelFormat(u64 *a)
{
    (void)a;
    return fail(ERROR_CALL_NOT_IMPLEMENTED);
}

u64 SwapBuffers(u64 *a)
{
    (void)a;
    return fail(ERROR_CALL_NOT_IMPLEMENTED);
}

#define SP_ERROR ((u64)(u32) - 1)

/* There are no printers. */
u64 SetAbortProc(u64 *a)
{
    (void)a;
    fail(ERROR_CALL_NOT_IMPLEMENTED);
    return SP_ERROR;
}

u64 StartDocW(u64 *a)
{
    (void)a;
    fail(ERROR_CALL_NOT_IMPLEMENTED);
    return SP_ERROR;
}

u64 EndDoc(u64 *a)
{
    (void)a;
    fail(ERROR_CALL_NOT_IMPLEMENTED);
    return SP_ERROR;
}

u64 StartPage(u64 *a)
{
    (void)a;
    fail(ERROR_CALL_NOT_IMPLEMENTED);
    return SP_ERROR;
}

u64 EndPage(u64 *a)
{
    (void)a;
    fail(ERROR_CALL_NOT_IMPLEMENTED);
    return SP_ERROR;
}

u64 AbortDoc(u64 *a)
{
    (void)a;
    fail(ERROR_CALL_NOT_IMPLEMENTED);
    return SP_ERROR;
}

u64 ExtEscape(u64 *a)
{
    (void)a;
    return 0;
}

/* --- printing, metafiles --- */

u64 EnumFontFamiliesA(u64 *a) { return EnumFontsA(a); }

u64 EnumFontFamiliesW(u64 *a) { return EnumFontsW(a); }

static u64 get_char_width(u64 *a)
{
    DC *dc = dc_get(a[0]);

    u32 first = (u32)a[1], last = (u32)a[2];
    if (!dc || last < first || last - first > 65536) {
        return 0;
    }

    u32 cnt = last - first + 1;
    if (!uok(a[3], (u64)cnt * 4, 1)) {
        return fail(ERROR_NOACCESS);
    }

    const Font *f = font_of(dc->font);
    i32 *p = (i32 *)a[3];
    for (u32 i = 0; i < cnt; i++) {
        u32 ch = first + i;
        p[i] = gfx_cp_w(f, ch);
    }
    return 1;
}

u64 GetCharWidthA(u64 *a) { return get_char_width(a); }

u64 GetCharWidthW(u64 *a) { return get_char_width(a); }

u64 GetCharWidth32A(u64 *a) { return get_char_width(a); }

u64 GetCharWidth32W(u64 *a) { return get_char_width(a); }

u64 GetTextExtentPointA(u64 *a) { return GetTextExtentPoint32A(a); }

u64 GetTextExtentPointW(u64 *a) { return GetTextExtentPoint32W(a); }

u64 GetTextCharset(u64 *a)
{
    (void)a;
    return 0;
}

u64 GetNearestColor(u64 *a) { return dc_get(a[0]) ? (a[1] & 0xFFFFFFull) : CLR_INVALID; }

u64 GetNearestPaletteIndex(u64 *a)
{
    (void)a;
    return 0;
}

u64 GetPaletteEntries(u64 *a)
{
    if (handle_type(a[0]) != GOBJ_PALETTE) {
        return 0;
    }

    u32 start = (u32)a[1], cnt = (u32)a[2];

    if (!a[3]) {
        Obj *o = obj_get(a[0], GOBJ_PALETTE);
        return (o && o->width > 0) ? (u32)o->width : 20u;
    }

    if (start >= 256) {
        return 0;
    }

    if (cnt > 256 - start) {
        cnt = 256 - start;
    }

    if (!cnt) {
        return 0;
    }

    if (!uok(a[3], (u64)cnt * 4, 1)) {
        return fail(ERROR_NOACCESS);
    }

    static const u8 def20[20][3] = {
        {0x00, 0x00, 0x00}, {0x80, 0x00, 0x00}, {0x00, 0x80, 0x00}, {0x80, 0x80, 0x00},
        {0x00, 0x00, 0x80}, {0x80, 0x00, 0x80}, {0x00, 0x80, 0x80}, {0xC0, 0xC0, 0xC0},
        {0xC0, 0xDC, 0xC0}, {0xA6, 0xCA, 0xF0}, {0xFF, 0xFB, 0xF0}, {0xA0, 0xA0, 0xA4},
        {0x80, 0x80, 0x80}, {0xFF, 0x00, 0x00}, {0x00, 0xFF, 0x00}, {0xFF, 0xFF, 0x00},
        {0x00, 0x00, 0xFF}, {0xFF, 0x00, 0xFF}, {0x00, 0xFF, 0xFF}, {0xFF, 0xFF, 0xFF},
    };
    u8 *pe = (u8 *)a[3];
    for (u32 i = 0; i < cnt; i++) {
        u32 idx = start + i;
        if (idx < 20) {
            pe[4 * i + 0] = def20[idx][0];
            pe[4 * i + 1] = def20[idx][1];
            pe[4 * i + 2] = def20[idx][2];
        } else if (idx < 236) {
            u32 k = idx - 20;
            pe[4 * i + 0] = (u8)((k / 36) * 51);
            pe[4 * i + 1] = (u8)(((k / 6) % 6) * 51);
            pe[4 * i + 2] = (u8)((k % 6) * 51);
        } else {
            u8 g = (u8)((idx - 236) * 12);
            pe[4 * i + 0] = g;
            pe[4 * i + 1] = g;
            pe[4 * i + 2] = g;
        }

        pe[4 * i + 3] = 0;
    }
    return cnt;
}

u64 SetPaletteEntries(u64 *a) { return (u32)a[2]; }

u64 ResizePalette(u64 *a)
{
    Obj *o = obj_get(a[0], GOBJ_PALETTE);
    if (o) {
        o->width = (i32)(u32)a[1];
    }

    return 1;
}

/* No effect on a screen without a palette, as documented. */
u64 UpdateColors(u64 *a)
{
    (void)a;
    return 1;
}

u64 OffsetClipRgn(u64 *a)
{
    DC *dc = dc_get(a[0]);
    if (!dc) {
        return 0;
    }

    if (!dc->has_user_clip) {
        return SIMPLEREGION;
    }

    if (!rect_empty(dc->user_clip)) {
        dc->user_clip = rect_move(dc->user_clip, A32(1), A32(2));
    }

    return rect_empty(dc->user_clip) ? NULLREGION : SIMPLEREGION;
}

u64 RectInRegion(u64 *a)
{
    Obj *o = obj_get(a[0], GOBJ_RGN);
    Rect r;

    if (!o || o->rgn_empty || !get_rect(a[1], &r)) {
        return 0;
    }

    r = sorted(r.x0, r.y0, r.x1, r.y1);
    if (rect_empty(rect_and(o->rgn, r))) {
        return 0;
    }

    if (!o->rgn_rects) {
        return 1;
    }

    for (u32 i = 0; i < o->rgn_cnt; i++) {
        if (!rect_empty(rect_and(o->rgn_rects[i], r))) {
            return 1;
        }
    }
    return 0;
}

u64 SetBrushOrgEx(u64 *a)
{
    if (!dc_get(a[0])) {
        return 0;
    }

    if (a[3]) {
        if (!uok(a[3], 8, 1)) {
            return fail(ERROR_NOACCESS);
        }

        ((i32 *)a[3])[0] = 0;
        ((i32 *)a[3])[1] = 0;
    }

    return 1;
}

u64 SetROP2(u64 *a)
{
    DC *dc = dc_get(a[0]);
    i32 mode = (i32)a[1];

    if (!dc || mode < R2_BLACK || mode > R2_WHITE) {
        return 0;
    }

    i32 previous = dc->rop2;
    dc->rop2 = mode;
    return (u64)previous;
}

u64 GetROP2(u64 *a)
{
    DC *dc = dc_get(a[0]);
    return dc ? (u64)dc->rop2 : 0;
}

u64 StrokeAndFillPath(u64 *a)
{
    (void)a;
    return fail(ERROR_CALL_NOT_IMPLEMENTED);
}

u64 TranslateCharsetInfo(u64 *a)
{
    if (!uok(a[1], sizeof(WinCharsetInfo), 1)) {
        return fail(ERROR_NOACCESS);
    }

    u32 *cs = (u32 *)a[1];
    memset(cs, 0, sizeof(WinCharsetInfo));
    cs[0] = ANSI_CHARSET;
    cs[1] = 1252;      /* Windows-1252 ACP */
    cs[6] = FS_LATIN1; /* fsCsb[0]: CP 1252 */
    return 1;
}

/* --- GDI32 --- */

u64 GetCurrentObject(u64 *a)
{
    DC *dc = dc_get(a[0]);
    if (!dc) {
        return 0;
    }

    switch ((u32)a[1]) {
    case OBJ_PEN: return dc->pen;
    case OBJ_BRUSH: return dc->brush;
    case OBJ_PAL: return dc->palette;
    case OBJ_FONT: return dc->font;
    case OBJ_BITMAP: return dc->bitmap;
    default: return 0;
    }
}

u64 SetStretchBltMode(u64 *a) { return dc_get(a[0]) ? COLORONCOLOR : 0; }

u64 GetGraphicsMode(u64 *a) { return dc_get(a[0]) ? GM_COMPATIBLE : 0; }

u64 UnrealizeObject(u64 *a)
{
    (void)a;
    return 1;
}

u64 SetMiterLimit(u64 *a) { return dc_get(a[0]) ? 1 : 0; }

u64 WidenPath(u64 *a)
{
    (void)a;
    return 0;
}

u64 CreateICW(u64 *a) { return CreateDCW(a); }

u64 GetICMProfileW(u64 *a)
{
    (void)a;
    return fail(ERROR_FILE_NOT_FOUND);
}

u64 GetWorldTransform(u64 *a) /* XFORM = 6 floats (24 bytes) */
{
    if (!dc_get(a[0]) || !a[1] || !uok(a[1], sizeof(WinXform), 1)) {
        return 0;
    }

    u32 xf[6] = {0x3F800000u, 0, 0, 0x3F800000u, 0, 0}; /* identity: 1,0,0,1,0,0 */
    memcpy((void *)a[1], xf, sizeof xf);
    return 1;
}

u64 ModifyWorldTransform(u64 *a) { return dc_get(a[0]) ? 1 : 0; }

u64 GetClipRgn(u64 *a)
{
    DC *dc = dc_get(a[0]);

    Obj *o = obj_get(a[1], GOBJ_RGN);
    if (!dc || !o) {
        return (u64)(i64)-1;
    }

    if (!dc->has_user_clip) {
        return 0;
    }

    rgn_set_rect(o, dc->user_clip);
    return 1;
}

u64 ExtSelectClipRgn(u64 *a)
{
    DC *dc = dc_get(a[0]);
    if (!dc) {
        return 0;
    }

    u32 mode = (u32)a[2];
    if (mode == RGN_COPY) {
        return SelectClipRgn(a);
    }

    Obj *o = obj_get(a[1], GOBJ_RGN);
    if (!o) {
        return 0;
    }

    Rect nr = o->rgn_empty ? rect(0, 0, 0, 0) : o->rgn;

    if (!dc->has_user_clip) {
        dc->has_user_clip = 1;
        dc->user_clip = nr;
    } else {
        switch (mode) {
        case RGN_AND: dc->user_clip = rect_and(dc->user_clip, nr); break;
        case RGN_OR: dc->user_clip = rect_or(dc->user_clip, nr); break;
        case RGN_XOR:
            dc->user_clip = (memcmp(&dc->user_clip, &nr, 16) == 0) ? rect(0, 0, 0, 0)
                                                                   : rect_or(dc->user_clip, nr);
            break;
        case RGN_DIFF: dc->user_clip = rect_diff_box(dc->user_clip, nr); break;
        default: return 0;
        }
    }

    return rect_empty(dc->user_clip) ? NULLREGION : SIMPLEREGION;
}

u64 GetRandomRgn(u64 *a)
{
    DC *dc = dc_get(a[0]);

    Obj *o = obj_get(a[1], GOBJ_RGN);
    if (!dc || !o) {
        return (u64)(i64)-1;
    }

    u32 num = (u32)a[2];
    if (num == 1) {
        return GetClipRgn(a); /* CLIPRGN */
    }

    if (num == SYSRGN) { /* screen coordinates on WinXP+ */
        Rect r;

        Win *w = dc_win(dc);
        if (w && w->wm) {
            r = wm_client_rect(w->wm);
        } else {
            r = rect(0, 0, g_scr_w, g_scr_h);
        }

        rgn_set_rect(o, r);
        return 1;
    }

    return 0;
}

u64 GetRegionData(u64 *a) /* RGNDATAHEADER (32 B) + N RECTs */
{
    Obj *o = obj_get(a[0], GOBJ_RGN);
    if (!o) {
        return 0;
    }

    const Rect *rs = NULL;
    u32 cnt = rgn_rects_of(o, &rs);
    u32 need = (u32)sizeof(WinRgnDataHeader) + cnt * (u32)sizeof(WinRect);

    if (!a[2]) {
        return need;
    }

    if ((u32)a[1] < need || !uok(a[2], need, 1)) {
        return 0;
    }

    u8 hdr[sizeof(WinRgnDataHeader)];
    memset(hdr, 0, sizeof hdr);
    *(u32 *)(hdr + 0) = (u32)sizeof(WinRgnDataHeader); /* dwSize */
    *(u32 *)(hdr + 4) = RDH_RECTANGLES;                /* iType */
    *(u32 *)(hdr + 8) = cnt;                           /* nCount */
    *(u32 *)(hdr + 12) = cnt * (u32)sizeof(WinRect);   /* nRgnSize */

    if (cnt) {
        memcpy(hdr + 16, &o->rgn, sizeof(WinRect)); /* rcBound */
    }

    memcpy((void *)a[2], hdr, sizeof(WinRgnDataHeader));

    if (cnt) {
        memcpy((void *)(a[2] + sizeof(WinRgnDataHeader)), rs, (size_t)cnt * sizeof(WinRect));
    }

    return need;
}

u64 ExtCreateRegion(u64 *a) /* (lpXform, nCount, lpRgnData) */
{
    u32 cb = (u32)a[1];
    if (cb < (u32)sizeof(WinRgnDataHeader) || !a[2] || !uok(a[2], sizeof(WinRgnDataHeader), 0)) {
        return 0;
    }

    u32 nrect = *(const u32 *)(a[2] + 8);
    if (!nrect) {
        return rgn_alloc_rect(rect(0, 0, 0, 0));
    }

    if (nrect <= MAX_RGN_RECTS &&
        nrect <= (cb - (u32)sizeof(WinRgnDataHeader)) / (u32)sizeof(WinRect) &&
        uok(a[2] + sizeof(WinRgnDataHeader), (u64)nrect * sizeof(WinRect), 0)) {
        return rgn_alloc_rects((const Rect *)(a[2] + sizeof(WinRgnDataHeader)), nrect);
    }

    Rect r;
    memcpy(&r, (const void *)(a[2] + 16), 16); /* rcBound fallback for >256 rects */
    return rgn_alloc_rect(r);
}

static int font_has_cp(const Font *f, u32 cp)
{
    if (cp >= 32u && cp < 127u) {
        return 1;
    }

    if (cp >= 160u && cp <= 255u) {
        return 1;
    }

    if (cp >= 0x100u && f->ext && f->ext_count) {
        u32 lo = 0, hi = f->ext_count;
        while (lo < hi) {
            u32 mid = lo + ((hi - lo) >> 1);

            u32 mcp = f->ext[mid].cp;
            if (mcp == cp) {
                return 1;
            }

            if (mcp < cp) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
    }

    return 0;
}

u64 GetGlyphIndicesW(u64 *a) /* (hdc, lpstr, c, pgi, fl) */
{
    DC *dc = dc_get(a[0]);
    if (!dc) {
        return GDI_ERROR;
    }

    i32 c = (i32)a[2];
    if (c < 0 || !a[1] || !a[3]) {
        return GDI_ERROR;
    }

    if (c == 0) {
        return 0;
    }

    if (c > 65536) {
        c = 65536;
    }

    if (!uok(a[1], (u64)c * 2, 0) || !uok(a[3], (u64)c * 2, 1)) {
        return GDI_ERROR;
    }

    const Font *f = font_of(dc->font);
    const u16 *src = (const u16 *)a[1];
    u16 *dst = (u16 *)a[3];
    u16 missing = ((u32)a[4] & 1u) ? 0xFFFFu : 0u; /* GGI_MARK_NONEXISTING_GLYPHS */
    for (i32 i = 0; i < c; i++) {
        u16 ch = src[i];
        dst[i] = font_has_cp(f, ch) ? ch : missing;
    }
    return (u64)(u32)c;
}

u64 GetTextExtentPointI(u64 *a) /* (hdc, pgiIn, cgi, psize) */
{
    DC *dc = dc_get(a[0]);

    i32 c = (i32)a[2];
    if (!dc || c < 0 || c > 65536 || !a[3] || !uok(a[3], 8, 1)) {
        return 0;
    }

    if (c > 0 && (!a[1] || !uok(a[1], (u64)c * 2, 0))) {
        return 0;
    }

    const Font *f = font_of(dc->font);
    i32 w = 0;
    const u16 *gi = (const u16 *)a[1];
    for (i32 i = 0; i < c; i++) {
        u32 ch = gi[i];
        w += gfx_cp_w(f, ch >= 0x20u ? ch : (u32)' ');
    }
    ((i32 *)a[3])[0] = w;
    ((i32 *)a[3])[1] = f->height;
    return 1;
}

u64 GetCharWidthI(u64 *a) /* (hdc, giFirst, cgi, pgi, piWidths) */
{
    DC *dc = dc_get(a[0]);
    u32 first = (u32)a[1], cnt = (u32)a[2];

    if (!dc || !cnt || cnt > 65536 || !a[4] || !uok(a[4], (u64)cnt * 4, 1)) {
        return 0;
    }

    if (a[3] && !uok(a[3], (u64)cnt * 2, 0)) {
        return 0;
    }

    const Font *f = font_of(dc->font);
    const u16 *gi = (const u16 *)a[3];
    i32 *out = (i32 *)a[4];
    for (u32 i = 0; i < cnt; i++) {
        u32 ch = gi ? gi[i] : first + i;
        out[i] = gfx_cp_w(f, ch >= 0x20u ? ch : (u32)' ');
    }
    return 1;
}

u64 GetFontUnicodeRanges(u64 *a) /* GLYPHSET (16 B header + cRanges * WCRANGE 4 B) */
{
    DC *dc = dc_get(a[0]);
    if (!dc) {
        return 0;
    }

    const Font *f = font_of(dc->font);
    u32 nranges = 2u; /* 0x0020..0x007E (95), 0x00A0..0x00FF (96) */
    u32 nglyphs = 95u + 96u;
    for (u32 i = 0; i < f->ext_count;) {
        u32 start = f->ext[i].cp;
        if (start > 0xFFFFu) {
            break;
        }

        u32 end = start + 1u;
        i++;
        while (i < f->ext_count && f->ext[i].cp == end && end <= 0xFFFFu) {
            end++;
            i++;
        }
        nranges++;
        nglyphs += end - start;
    }
    u32 need = (u32)WIN_OFF(WinGlyphSet, ranges) + nranges * (u32)sizeof(WinWcRange);

    if (!a[1]) {
        return need;
    }

    if (!uok(a[1], need, 1)) {
        return 0;
    }

    u32 *g = (u32 *)a[1];
    g[0] = need;    /* cbThis */
    g[1] = 0;       /* flAccel */
    g[2] = nglyphs; /* cGlyphsSupported */
    g[3] = nranges; /* cRanges */
    u16 *wr = (u16 *)(a[1] + WIN_OFF(WinGlyphSet, ranges));
    u32 r = 0;
    wr[r * 2 + 0] = 0x0020u;
    wr[r * 2 + 1] = 95u;
    r++;
    wr[r * 2 + 0] = 0x00A0u;
    wr[r * 2 + 1] = 96u;
    r++;
    for (u32 i = 0; i < f->ext_count;) {
        u32 start = f->ext[i].cp;
        if (start > 0xFFFFu) {
            break;
        }

        u32 end = start + 1u;
        i++;
        while (i < f->ext_count && f->ext[i].cp == end && end <= 0xFFFFu) {
            end++;
            i++;
        }
        wr[r * 2 + 0] = (u16)start;
        wr[r * 2 + 1] = (u16)(end - start);
        r++;
    }
    return need;
}

u64 GetOutlineTextMetricsA(u64 *a) /* OUTLINETEXTMETRICA = 224 bytes on x64 */
{
    DC *dc = dc_get(a[0]);
    if (!dc) {
        return 0;
    }

    u32 cb = (u32)a[1];

    if (!a[2]) {
        return 224;
    }

    if (cb < 224 || !uok(a[2], 224, 1)) {
        return 0;
    }

    const Font *f = font_of(dc->font);
    u8 *p = (u8 *)a[2];
    memset(p, 0, 224);
    *(u32 *)(p + 0) = 224;
    u64 tma[2] = {a[0], a[2] + 4};
    GetTextMetricsA(tma);
    *(u32 *)(p + 96) = 2048; /* otmEMSquare */
    *(i32 *)(p + 100) = f->ascent;
    *(i32 *)(p + 104) = -(f->height - f->ascent);
    *(u32 *)(p + 124) = (u32)f->height;
    return 224;
}

/* gdi32_dc.c -- gdi32.dll: objects, device contexts, coordinate transforms, clipping regions.
 *
 * Known gaps:
 *   - CreateBitmap with 4 bpp or 8 bpp pixel data (lpBits != NULL) is not implemented
 *     and fails with ERROR_NOT_SUPPORTED.
 */
#include "gui32_int.h"
#include "gpudev.h"
#include "file32.h"

#define STOCK_BITMAP STOCK(20) /* what a new memory DC holds: nothing to draw on */
#define STOCK_RGN    STOCK(21)
#define STOCK_PAL    STOCK(15) /* DEFAULT_PALETTE */

/* -------------------------------------------------------- GDI objects */

Obj *obj_alloc(int type, u64 *h)
{
    GuiProc *gp = gp_get();
    for (int i = 0; gp && i < MAX_OBJ; i++) {
        Obj *o = &gp->objs[i];
        if (o->type) {
            continue;
        }

        memset(o, 0, sizeof *o);
        o->type = type;
        *h = HOBJ_BASE + 4 * (u64)i;
        limit_used(g_proc, LIM_GDI, (u32)i + 1, MAX_OBJ);
        return o;
    }

    if (gp) {
        limit_full(g_proc, LIM_GDI, MAX_OBJ);
    }

    w32_set_err(ERROR_NOT_ENOUGH_MEMORY);
    return NULL;
}

int handle_type(u64 h)
{
    Obj *o = obj_get(h, 0);
    if (o) {
        return o->type;
    }

    if ((h >= 1 && h <= 31) || (h >= STOCK(WHITE_BRUSH) && h <= STOCK(NULL_BRUSH))) {
        return GOBJ_BRUSH;
    }

    if (h >= STOCK(WHITE_PEN) && h <= STOCK(NULL_PEN)) {
        return GOBJ_PEN;
    }

    if (h == STOCK_PAL) {
        return GOBJ_PALETTE;
    }

    if (h >= STOCK(OEM_FIXED_FONT) && h <= STOCK(DEFAULT_GUI_FONT)) {
        return GOBJ_FONT;
    }

    if (h == STOCK_RGN) {
        return GOBJ_RGN;
    }

    return h == STOCK_BITMAP ? GOBJ_BITMAP : GOBJ_FREE;
}

/* 0 = no brush (NULL_BRUSH, or a handle that is not or no longer a brush).
   1..31 is a system colour index + 1, as in WNDCLASS.hbrBackground. */
int brush_of(u64 h, u32 *color)
{
    static const u32 stock[5] = {0xFFFFFF, 0xC0C0C0, 0x808080, 0x404040, 0x000000};

    Obj *o = obj_get(h, GOBJ_BRUSH);
    if (o) {
        *color = o->color;
    } else if (h >= 1 && h <= 31) {
        *color = g_syscolor[h - 1];
    } else if (h >= STOCK(WHITE_BRUSH) && h <= STOCK(BLACK_BRUSH)) {
        *color = stock[h - STOCK(WHITE_BRUSH)];
    } else {
        return 0;
    }

    return 1;
}

/* ----------------------------------------------------- device contexts */

u64 dc_alloc(int kind, Win *w, DC **out)
{
    GuiProc *gp = gp_get();
    for (int i = 0; gp && i < MAX_DC; i++) {
        DC *dc = &gp->dcs[i];
        if (dc->kind) {
            continue;
        }

        memset(dc, 0, sizeof *dc);
        dc->kind = kind;
        dc->win = w;
        dc->win_serial = w ? w->serial : 0;
        dc->bk = 0xFFFFFF;
        dc->opaque = 1;
        dc->map_mode = MM_TEXT;
        dc->poly_fill_mode = ALTERNATE;
        dc->rop2 = R2_COPYPEN;
        dc->vp_ex = dc->vp_ey = 1;
        dc->win_ex = dc->win_ey = 1;
        dc->pen = STOCK(BLACK_PEN);
        dc->brush = STOCK(WHITE_BRUSH);
        dc->font = STOCK(SYSTEM_FONT);
        dc->bitmap = STOCK_BITMAP;
        dc->palette = STOCK_PAL;

        if (out) {
            *out = dc;
        }

        limit_used(g_proc, LIM_DCS, (u32)i + 1, MAX_DC);
        return HDC_BASE + 4 * (u64)i;
    }

    if (gp) {
        limit_full(g_proc, LIM_DCS, MAX_DC);
    }

    return fail(ERROR_NOT_ENOUGH_MEMORY);
}

u64 dc_release(u64 hdc, int memory) /* window and screen DCs, or memory DCs */
{
    DC *dc = dc_get(hdc);
    if (!dc || (dc->kind == DC_MEMORY) != memory) {
        return 0;
    }

    if (dc->in_paint && dc->batch_wm && !rect_empty(dc->batch_dmg)) {
        wm_damage(dc->batch_wm, dc->batch_dmg);
    }

    dc->kind = DC_FREE;
    return 1;
}

static i32 dc_dp2lp_x(const DC *dc, i32 x)
{
    if (dc->map_mode == MM_TEXT || !dc->vp_ex) {
        return crd(x - dc->vp_ox + dc->win_ox);
    }

    return crd((i32)((i64)(x - dc->vp_ox) * dc->win_ex / dc->vp_ex) + dc->win_ox);
}

static i32 dc_dp2lp_y(const DC *dc, i32 y)
{
    if (dc->map_mode == MM_TEXT || !dc->vp_ey) {
        return crd(y - dc->vp_oy + dc->win_oy);
    }

    return crd((i32)((i64)(y - dc->vp_oy) * dc->win_ey / dc->vp_ey) + dc->win_oy);
}

int target_ex(DC *dc, Target *t, int write)
{
    Obj *o;
    t->wm = NULL;
    t->dc = dc;
    t->ox = t->oy = 0;
    t->bottom_up = 0;
    t->stride = 0;
    t->bpp = 32;

    Win *w = dc_win(dc);
    if (w) {
        Rect wclip;

        Win *root = win_in_root(w, &t->ox, &t->oy, &wclip);
        if (!root || !root->wm) {
            return 0;
        }

        t->wm = root->wm;
        t->s = wm_client(t->wm);
        t->clip = rect_and(rect(0, 0, t->s.w, t->s.h), wclip);
    } else if (dc->kind == DC_MEMORY && (o = obj_get(dc->bitmap, GOBJ_BITMAP)) != NULL) {
        if (write && o->dib_ro) {
            return 0;
        }

        u64 need = o->dib_bytes ? o->dib_bytes : (u64)o->surf.w * (u64)o->surf.h * 4ull;
        if (o->dib_uva && o->dib_pin <= 0 && !uok(o->dib_uva, need, write ? 1 : 0)) {
            return 0;
        }

        t->s = o->surf;
        t->bottom_up = o->dib_uva && !o->dib_top_down;
        t->bpp = (o->dib_uva && o->dib_bpp) ? o->dib_bpp : 32;
        t->stride = (o->dib_uva && o->dib_stride) ? o->dib_stride : o->surf.pitch * 4;
        t->clip = rect(0, 0, t->s.w, t->s.h);
    } else {
        return 0;
    }

    if (dc->has_clip) {
        t->clip = rect_and(t->clip, rect_move(dc->clip, t->ox, t->oy));
    }

    if (dc->has_user_clip) {
        t->clip = rect_and(t->clip, rect_move(dc->user_clip, t->ox, t->oy));
    }

    return 1;
}

int target(DC *dc, Target *t) { return target_ex(dc, t, 1); }

void damage(const Target *t, Rect r) /* r in target surface coords: get it on the screen */
{
    r = rect_and(r, t->clip);
    if (!t->wm || rect_empty(r)) {
        return;
    }

    if (t->dc && t->dc->in_paint) {
        t->dc->batch_dmg = rect_or(t->dc->batch_dmg, r);
        t->dc->batch_wm = t->wm;
        return;
    }

    wm_damage(t->wm, r);
}

/* -------------------------------------------------- gdi32: objects, DCs */

u64 GetStockObject(u64 *a)
{
    u32 n = (u32)a[0];
    return n <= DEFAULT_GUI_FONT && n != 9 ? STOCK(n) : 0;
}

u64 CreateSolidBrush(u64 *a)
{
    u64 handle = 0;
    Obj *obj = obj_alloc(GOBJ_BRUSH, &handle);

    if (obj) {
        obj->color = rgb(a[0]);
        obj->hatch_style = HATCH_STYLE_NONE;
    }

    return handle;
}

u64 CreateHatchBrush(u64 *a)
{
    i32 hatch_style = (i32)a[0];

    if (hatch_style < HS_HORIZONTAL || hatch_style > HS_DIAGCROSS) {
        return 0;
    }

    u64 handle = 0;
    Obj *obj = obj_alloc(GOBJ_BRUSH, &handle);

    if (!obj) {
        return 0;
    }

    obj->color = rgb(a[1]);
    obj->hatch_style = hatch_style;
    return handle;
}

/* CreatePen(style, width, color): every style but PS_NULL (5) is solid */
u64 CreatePen(u64 *a)
{
    u64 h = 0;
    Obj *o = obj_alloc(GOBJ_PEN, &h);
    i32 w = (i32)a[1];

    if (!o) {
        return 0;
    }

    o->null = (u32)a[0] == PS_NULL;
    o->width = w < 1 ? 1 : w > 64 ? 64 : w;
    o->color = rgb(a[2]);
    return h;
}

static int is_mono_face(const char *face)
{
    if (!face || !*face) {
        return 0;
    }

    return kstrnicmp(face, "Consolas", 8) == 0 || kstrnicmp(face, "Courier", 7) == 0 ||
           kstrnicmp(face, "Cascadia", 8) == 0 || kstrnicmp(face, "JetBrains", 9) == 0 ||
           kstrnicmp(face, "Fixedsys", 8) == 0 || kstrnicmp(face, "Terminal", 8) == 0 ||
           kstrnicmp(face, "Lucida Console", 14) == 0;
}

const Font *pick_font(i32 height, i32 weight, u32 pitch, const char *face)
{
    i32 ah = height < 0 ? -height : height;

    int mono = ((pitch & 3u) == FIXED_PITCH) || is_mono_face(face);
    if (!mono && ((pitch & 3u) == VARIABLE_PITCH || (face && *face))) {
        if (ah >= 20) {
            return &font_ui_lg;
        }

        if (ah > 0 && ah <= 12) {
            return &font_ui_sm;
        }

        return weight >= (i32)FW_SEMIBOLD ? &font_ui_bold : &font_ui;
    }

    return ah >= 20 ? &font_large : weight >= (i32)FW_SEMIBOLD ? &font_bold : &font_mono;
}

/* CreateFontA/W(height, ..., weight, ..., pitch[12], face[13]) */
static u64 create_font_impl(u64 *a, int wide)
{
    u64 h = 0;
    Obj *o = obj_alloc(GOBJ_FONT, &h);
    i32 height = (i32)a[0], weight = (i32)a[4];
    u32 pitch = 0;
    char face[32];
    face[0] = 0;

    if (!o) {
        return 0;
    }

    /* Args 12 (pitch) and 13 (face) sit above the first 12 copied syscall args on x64,
       or directly in a[12..13] for WoW64 INT 0x80 calls. */
    if (IS_WOW64) {
        pitch = (u32)a[12];

        if (a[13]) {
            w32_ucopy(a[13], wide, face, sizeof face);
        }
    } else if (g_thread && uok(g_thread->user_rsp + 0x68, 16, 0)) {
        pitch = (u32)(*(const u64 *)(g_thread->user_rsp + 0x68));

        u64 fp = *(const u64 *)(g_thread->user_rsp + 0x70);
        if (fp) {
            w32_ucopy(fp, wide, face, sizeof face);
        }
    }

    o->font = pick_font(height, weight, pitch, face);
    kstrlcpy(o->face, face[0] ? face : "JetBrains Mono", sizeof o->face);
    return h;
}

u64 CreateFontA(u64 *a) { return create_font_impl(a, 0); }

u64 CreateFontW(u64 *a) { return create_font_impl(a, 1); }

/* CreateCompatibleBitmap(hdc, w, h): 32-bit, black */
u64 CreateCompatibleBitmap(u64 *a)
{
    i32 w = (i32)a[1], h = (i32)a[2];
    u64 hb = 0;
    Obj *o;

    if (!dc_get(a[0]) || w < 0 || h < 0 || w > MAX_BITMAP || h > MAX_BITMAP) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (!(o = obj_alloc(GOBJ_BITMAP, &hb))) {
        return 0;
    }

    if (!gfx_alloc(&o->surf, w ? w : 1, h ? h : 1)) {
        o->type = GOBJ_FREE;
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    gfx_fill(&o->surf, NULL, rect(0, 0, o->surf.w, o->surf.h), 0); /* the pages are not zeroed */
    o->source_bit_count = BITMAP_BPP_32;
    return hb;
}

u64 CreateBitmap(u64 *a) /* (w, h, planes, bpp, bits) */
{
    i32 width = (i32)a[0];
    i32 height = (i32)a[1];
    u32 bit_count = (u32)a[3];
    u64 bits_va = a[4];
    u64 handle = 0;
    Obj *bitmap_obj;

    if (width < 0 || height < 0 || width > MAX_BITMAP || height > MAX_BITMAP) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (bits_va && width > 0 && height > 0 && bit_count != BITMAP_BPP_1 &&
        bit_count != BITMAP_BPP_16 && bit_count != BITMAP_BPP_24 && bit_count != BITMAP_BPP_32) {
        return fail(ERROR_NOT_SUPPORTED);
    }

    if (!(bitmap_obj = obj_alloc(GOBJ_BITMAP, &handle))) {
        return 0;
    }

    if (!gfx_alloc(&bitmap_obj->surf, width ? width : 1, height ? height : 1)) {
        bitmap_obj->type = GOBJ_FREE;
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    gfx_fill(&bitmap_obj->surf, NULL, rect(0, 0, bitmap_obj->surf.w, bitmap_obj->surf.h), 0);
    bitmap_obj->source_bit_count = (u8)bit_count;

    if (bits_va && width > 0 && height > 0) {
        u64 stride = bitmap_word_stride(width, bit_count);
        u64 total_bytes = stride * (u64)(u32)height;

        if (!uok(bits_va, total_bytes, 0)) {
            gfx_free(&bitmap_obj->surf);
            bitmap_obj->type = GOBJ_FREE;
            return fail(ERROR_NOACCESS);
        }

        const u8 *src = (const u8 *)bits_va;

        for (i32 y = 0; y < height; y++) {
            const u8 *src_row = src + (u64)(u32)y * stride;
            u32 *dest_row = bitmap_obj->surf.px + (u64)(u32)y * (u64)(u32)bitmap_obj->surf.pitch;
            (void)bitmap_decode_word_row(src_row, bit_count, width, dest_row);
        }
    }

    return handle;
}

u64 SetBitmapBits(u64 *a)
{
    Obj *o = obj_get(a[0], GOBJ_BITMAP);
    if (!o) {
        return 0;
    }

    return (u32)a[1];
}

u64 GetDeviceCaps(u64 *a) /* (hdc, index) */
{
    switch ((i32)a[1]) {
    case TECHNOLOGY: return DT_RASDISPLAY;
    case HORZSIZE: return (u64)(g_scr_w * 254 / 960);
    case VERTSIZE: return (u64)(g_scr_h * 254 / 960);
    case HORZRES: return (u64)g_scr_w;
    case VERTRES: return (u64)g_scr_h;
    case BITSPIXEL: return 32;
    case PLANES: return 1;
    case RASTERCAPS:
        return RC_BITBLT | RC_BITMAP64 | RC_GDI20_OUTPUT | RC_DI_BITMAP | RC_DIBTODEV | RC_BIGFONT |
               RC_STRETCHBLT | RC_FLOODFILL | RC_STRETCHDIB | RC_OP_DX_OUTPUT;
    case LOGPIXELSX: return USER_DEFAULT_SCREEN_DPI;
    case LOGPIXELSY: return USER_DEFAULT_SCREEN_DPI;
    case VREFRESH: return (u64)gpudev_display()->hz();
    case DESKTOPVERTRES: return (u64)g_scr_h;
    case DESKTOPHORZRES: return (u64)g_scr_w;
    case SHADEBLENDCAPS: return SB_CONST_ALPHA | SB_PIXEL_ALPHA;
    }
    return 0;
}

/* Multi-rect region helpers (1 page = 256 Rects max for complex regions). */
static Rect s_rgn_tmp1[MAX_RGN_RECTS];
static Rect s_rgn_tmp2[MAX_RGN_RECTS];
static Rect s_rgn_out[MAX_RGN_RECTS];
static Rect s_rgn_clean[MAX_RGN_RECTS];

void rgn_free_buf(Obj *o)
{
    if (o && o->rgn_rects) {
        pages_free(o->rgn_rects, 1);
        o->rgn_rects = NULL;
    }
}

u32 rgn_rects_of(const Obj *o, const Rect **out)
{
    if (!o || o->rgn_empty || !o->rgn_cnt) {
        *out = NULL;
        return 0;
    }

    if (o->rgn_rects && o->rgn_cnt > 1) {
        *out = o->rgn_rects;
        return o->rgn_cnt;
    }

    *out = &o->rgn;
    return 1;
}

u32 rgn_type_of(const Obj *o)
{
    if (!o || o->rgn_empty || !o->rgn_cnt) {
        return NULLREGION;
    }

    return o->rgn_cnt > 1 ? COMPLEXREGION : SIMPLEREGION;
}

static int rgn_less_h(Rect a, Rect b)
{
    if (a.y0 != b.y0) {
        return a.y0 < b.y0;
    }

    if (a.y1 != b.y1) {
        return a.y1 < b.y1;
    }

    if (a.x0 != b.x0) {
        return a.x0 < b.x0;
    }

    return a.x1 < b.x1;
}

static int rgn_less_v(Rect a, Rect b)
{
    if (a.x0 != b.x0) {
        return a.x0 < b.x0;
    }

    if (a.x1 != b.x1) {
        return a.x1 < b.x1;
    }

    if (a.y0 != b.y0) {
        return a.y0 < b.y0;
    }

    return a.y1 < b.y1;
}

static int rgn_less_yx(Rect a, Rect b)
{
    if (a.y0 != b.y0) {
        return a.y0 < b.y0;
    }

    if (a.x0 != b.x0) {
        return a.x0 < b.x0;
    }

    if (a.y1 != b.y1) {
        return a.y1 < b.y1;
    }

    return a.x1 < b.x1;
}

static void rgn_shell_sort(Rect *rs, u32 n, int (*less)(Rect, Rect))
{
    static const u32 gaps[] = {132u, 57u, 23u, 10u, 4u, 1u};
    for (u32 g = 0; g < (u32)(sizeof(gaps) / sizeof(gaps[0])); g++) {
        u32 gap = gaps[g];
        for (u32 i = gap; i < n; i++) {
            Rect key = rs[i];
            u32 j = i;
            while (j >= gap && less(key, rs[j - gap])) {
                rs[j] = rs[j - gap];
                j -= gap;
            }
            rs[j] = key;
        }
    }
}

static u32 rgn_coalesce(Rect *rs, u32 n)
{
    if (n <= 1u) {
        return n;
    }

    for (int pass = 0; pass < 4 && n > 1u; pass++) {
        u32 prev = n;
        rgn_shell_sort(rs, n, rgn_less_h);
        u32 out = 0;
        for (u32 i = 0; i < n; i++) {
            if (out > 0 && rs[out - 1].y0 == rs[i].y0 && rs[out - 1].y1 == rs[i].y1 &&
                rs[out - 1].x1 >= rs[i].x0) {
                if (rs[i].x1 > rs[out - 1].x1) {
                    rs[out - 1].x1 = rs[i].x1;
                }
            } else {
                rs[out++] = rs[i];
            }
        }

        n = out;
        if (n <= 1u) {
            break;
        }

        rgn_shell_sort(rs, n, rgn_less_v);
        out = 0;
        for (u32 i = 0; i < n; i++) {
            if (out > 0 && rs[out - 1].x0 == rs[i].x0 && rs[out - 1].x1 == rs[i].x1 &&
                rs[out - 1].y1 >= rs[i].y0) {
                if (rs[i].y1 > rs[out - 1].y1) {
                    rs[out - 1].y1 = rs[i].y1;
                }
            } else {
                rs[out++] = rs[i];
            }
        }

        n = out;
        if (n == prev) {
            break;
        }
    }

    if (n > 1u) {
        rgn_shell_sort(rs, n, rgn_less_yx);
    }

    return n;
}

void rgn_set_rect(Obj *o, Rect r)
{
    r = sorted(r.x0, r.y0, r.x1, r.y1);
    rgn_free_buf(o);
    o->rgn = r;
    o->rgn_empty = rect_empty(r);
    o->rgn_cnt = o->rgn_empty ? 0u : 1u;
}

static void rgn_set_rects(Obj *o, const Rect *rs, u32 n)
{
    Rect bb = rect(0, 0, 0, 0);
    u32 cnt = 0;
    int overflow = 0;
    for (u32 i = 0; i < n; i++) {
        Rect r = sorted(rs[i].x0, rs[i].y0, rs[i].x1, rs[i].y1);
        if (rect_empty(r)) {
            continue;
        }

        bb = rect_or(bb, r);

        if (cnt < MAX_RGN_RECTS) {
            s_rgn_clean[cnt++] = r;
        } else {
            overflow = 1;
        }
    }

    if (overflow) {
        rgn_set_rect(o, bb);
        return;
    }

    cnt = rgn_coalesce(s_rgn_clean, cnt);
    if (!cnt) {
        rgn_free_buf(o);
        o->rgn = rect(0, 0, 0, 0);
        o->rgn_cnt = 0;
        o->rgn_empty = 1;
        return;
    }

    bb = s_rgn_clean[0];
    for (u32 i = 1; i < cnt; i++) {
        bb = rect_or(bb, s_rgn_clean[i]);
    }

    if (cnt == 1) {
        rgn_free_buf(o);
        o->rgn = s_rgn_clean[0];
        o->rgn_cnt = 1;
        o->rgn_empty = 0;
        return;
    }

    if (!o->rgn_rects) {
        o->rgn_rects = (Rect *)pages_alloc(1, 0);
        if (!o->rgn_rects) {
            o->rgn = bb;
            o->rgn_cnt = 1;
            o->rgn_empty = 0;
            return;
        }
    }

    memcpy(o->rgn_rects, s_rgn_clean, (size_t)cnt * sizeof(Rect));
    o->rgn = bb;
    o->rgn_cnt = cnt;
    o->rgn_empty = 0;
}

u64 rgn_alloc_rect(Rect r)
{
    u64 h = 0;

    Obj *o = obj_alloc(GOBJ_RGN, &h);
    if (!o) {
        return 0;
    }

    rgn_set_rect(o, r);
    return h;
}

u64 rgn_alloc_rects(const Rect *rs, u32 n)
{
    u64 h = 0;

    Obj *o = obj_alloc(GOBJ_RGN, &h);
    if (!o) {
        return 0;
    }

    rgn_set_rects(o, rs, n);
    return h;
}

u64 CreateRectRgn(u64 *a) { return rgn_alloc_rect(rect(A32(0), A32(1), A32(2), A32(3))); }

/* CreateDIBSection(hdc, pbmi, usage, ppvBits, hSection, offset): 8-bit or 32-bit user-backed DIB */
u64 CreateDIBSection(u64 *a)
{
    u64 bmi = a[1], ppv = a[3], hsec = a[4];
    u32 sec_off = (u32)a[5];

    if (!uok(bmi, sizeof(WinBitmapInfoHeader), 0)) {
        return fail(ERROR_NOACCESS);
    }

    if (ppv && !uok(ppv, 8, 1)) {
        return fail(ERROR_NOACCESS);
    }

    i32 w = *(const i32 *)(bmi + 4), raw_h = *(const i32 *)(bmi + 8);
    i32 h = raw_h < 0 ? -raw_h : raw_h;
    u16 req_bpp = *(const u16 *)(bmi + 14);

    if (w <= 0 || h <= 0 || w > MAX_BITMAP || h > MAX_BITMAP) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u64 hb = 0;

    Obj *o = obj_alloc(GOBJ_BITMAP, &hb);
    if (!o) {
        return 0;
    }

    u8 bpp = (req_bpp == 8u) ? 8u : 32u;
    i32 stride = (bpp == 8u) ? ((w + 3) & ~3) : (w * 4);
    u64 bytes = (u64)stride * (u64)h;
    u64 uva = 0, view_base = 0;
    u8 ro = 0;

    if (hsec) {
        uva = file32_map_dib_section(hsec, sec_off, bytes, &view_base, &ro);
        if (!uva) {
            o->type = GOBJ_FREE;
            return fail(ERROR_INVALID_PARAMETER);
        }
    } else {
        uva = w32_valloc(bytes);
        if (!uva) {
            o->type = GOBJ_FREE;
            return fail(ERROR_NOT_ENOUGH_MEMORY);
        }
    }

    o->surf.px = (u32 *)uva;
    o->surf.w = w;
    o->surf.h = h;
    o->surf.pitch = (bpp == 8u) ? stride : w;
    o->dib_uva = uva;
    o->dib_view_base = view_base;
    o->dib_sec_h = hsec;
    o->dib_sec_off = sec_off;
    o->dib_bytes = bytes;
    o->dib_stride = stride;
    o->dib_bpp = bpp;
    o->source_bit_count = bpp;
    o->dib_ro = ro;
    o->dib_pin = view_base ? 0 : vm_pin(uva, (bytes + PAGE_SIZE - 1) / PAGE_SIZE, 1);
    o->dib_top_down = raw_h < 0;

    if (ppv) {
        *(u64 *)ppv = uva;
    }

    return hb;
}

/* GetObjectA(hObj, cb, lpv): supports BITMAP (32 B) and DIBSECTION (104 B on x64). */
u64 GetObjectA(u64 *a)
{
    Obj *o = obj_get(a[0], GOBJ_BITMAP);
    if (!o) {
        return 0;
    }

    if (!a[2]) {
        return sizeof(WinBitmap);
    }

    u32 cb = (u32)a[1];

    u32 want = (o->dib_uva && cb >= (u32)sizeof(WinDibSection))
                   ? (u32)sizeof(WinDibSection)
                   : (cb > (u32)sizeof(WinBitmap) ? (u32)sizeof(WinBitmap) : cb);
    if (!uok(a[2], want, 1)) {
        return fail(ERROR_NOACCESS);
    }

    u16 bpp = (o->dib_uva && o->dib_bpp) ? o->dib_bpp : 32u;
    i32 stride = (o->dib_uva && o->dib_stride) ? o->dib_stride : o->surf.w * 4;
    u8 buf[sizeof(WinDibSection)];
    memset(buf, 0, sizeof buf);
    *(i32 *)(buf + 4) = o->surf.w;
    *(i32 *)(buf + 8) = o->surf.h;
    *(i32 *)(buf + 12) = stride;
    *(u16 *)(buf + 16) = 1;          /* bmPlanes */
    *(u16 *)(buf + 18) = bpp;        /* bmBitsPixel */
    *(u64 *)(buf + 24) = o->dib_uva; /* bmBits */

    if (want == (u32)sizeof(WinDibSection)) {
        *(u32 *)(buf + 32) = sizeof(WinBitmapInfoHeader); /* dsBmih.biSize */
        *(i32 *)(buf + 36) = o->surf.w;                   /* dsBmih.biWidth */
        *(i32 *)(buf + 40) = o->dib_top_down ? -o->surf.h : o->surf.h;
        *(u16 *)(buf + 44) = 1;              /* dsBmih.biPlanes */
        *(u16 *)(buf + 46) = bpp;            /* dsBmih.biBitCount */
        *(u64 *)(buf + 88) = o->dib_sec_h;   /* dshSection */
        *(u32 *)(buf + 96) = o->dib_sec_off; /* dsOffset */
        *(u32 *)(buf + 48) = BI_RGB;         /* dsBmih.biCompression */
        *(u32 *)(buf + 52) = (u32)((u64)stride * (u64)o->surf.h);

        if (bpp == 32u) {
            *(u32 *)(buf + 72) = 0x00FF0000u; /* dsBitfields[0..2] */
            *(u32 *)(buf + 76) = 0x0000FF00u;
            *(u32 *)(buf + 80) = 0x000000FFu;
        }
    }

    memcpy((void *)a[2], buf, want);
    return want;
}

u64 SelectObject(u64 *a)
{
    DC *dc = dc_get(a[0]);
    u64 *slot, old;

    if (!dc) {
        return 0;
    }

    switch (handle_type(a[1])) {
    case GOBJ_PEN: slot = &dc->pen; break;
    case GOBJ_BRUSH: slot = &dc->brush; break;
    case GOBJ_FONT: slot = &dc->font; break;
    case GOBJ_RGN: return SelectClipRgn(a);
    case GOBJ_BITMAP:
        if (dc->kind == DC_MEMORY) {
            slot = &dc->bitmap;
            break;
        }

        /* fall through: bitmaps go into memory DCs only */
    default: return 0;
    }
    old = *slot;
    *slot = a[1];
    return old;
}

/* A DC that still has the object selected falls back to the default (or, for
   a bitmap, to drawing nowhere). Stock objects and system colour brushes are
   never deleted. */
u64 DeleteObject(u64 *a)
{
    if (a[0] == STOCK_RGN) {
        return 1;
    }

    Obj *o = obj_get(a[0], 0);
    if (!o) {
        return handle_type(a[0]) != GOBJ_FREE;
    }

    if (o->type == GOBJ_BITMAP) {
        text_log_drop_bitmap(gp_get(), a[0]);

        if (o->dib_pin > 0) {
            vm_unpin(o->dib_pin);
            o->dib_pin = 0;
        }

        if (o->dib_view_base) {
            file32_unmap_dib_section(o->dib_view_base);
            o->dib_view_base = 0;
        } else if (o->dib_uva) {
            w32_vfree(o->dib_uva);
        } else {
            gfx_free(&o->surf);
        }
    } else if (o->type == GOBJ_RGN) {
        rgn_free_buf(o);
    }

    o->type = GOBJ_FREE;
    return 1;
}

u64 GetObjectType(u64 *a)
{
    DC *dc = dc_get(a[0]);
    if (dc) {
        return dc->kind == DC_MEMORY ? OBJ_MEMDC : OBJ_DC;
    }

    switch (handle_type(a[0])) {
    case GOBJ_PEN: return OBJ_PEN;
    case GOBJ_BRUSH: return OBJ_BRUSH;
    case GOBJ_PALETTE: return OBJ_PAL;
    case GOBJ_FONT: return OBJ_FONT;
    case GOBJ_BITMAP: return OBJ_BITMAP;
    case GOBJ_RGN: return OBJ_REGION;
    default: return 0u;
    }
}

u64 SetTextColor(u64 *a)
{
    DC *dc = dc_get(a[0]);
    u32 old;

    if (!dc) {
        return CLR_INVALID;
    }

    old = dc->text;
    dc->text = rgb(a[1]);
    return rgb(old);
}

u64 SetBkColor(u64 *a)
{
    DC *dc = dc_get(a[0]);
    u32 old;

    if (!dc) {
        return CLR_INVALID;
    }

    old = dc->bk;
    dc->bk = rgb(a[1]);
    return rgb(old);
}

u64 GetBkColor(u64 *a)
{
    DC *dc = dc_get(a[0]);
    return dc ? rgb(dc->bk) : CLR_INVALID;
}

u64 SetBkMode(u64 *a) /* TRANSPARENT 1, OPAQUE 2 */
{
    DC *dc = dc_get(a[0]);
    u32 mode = (u32)a[1];
    int old;

    if (!dc || mode < TRANSPARENT || mode > OPAQUE) {
        return 0;
    }

    old = dc->opaque;
    dc->opaque = mode == OPAQUE;
    return old ? OPAQUE : TRANSPARENT;
}

/* --- SaveDC / RestoreDC --- */

u64 SaveDC(u64 *a)
{
    DC *dc = dc_get(a[0]);
    if (!dc || dc->save_depth >= MAX_DC_SAVE) {
        return 0;
    }

    DCState *st = &dc->saves[dc->save_depth++];
    st->pen = dc->pen;
    st->brush = dc->brush;
    st->font = dc->font;
    st->text = dc->text;
    st->bk = dc->bk;
    st->text_align = dc->text_align;
    st->poly_fill_mode = dc->poly_fill_mode;
    st->opaque = dc->opaque;
    st->map_mode = dc->map_mode;
    st->rop2 = dc->rop2;
    st->x = dc->x;
    st->y = dc->y;
    st->vp_ox = dc->vp_ox;
    st->vp_oy = dc->vp_oy;
    st->vp_ex = dc->vp_ex;
    st->vp_ey = dc->vp_ey;
    st->win_ox = dc->win_ox;
    st->win_oy = dc->win_oy;
    st->win_ex = dc->win_ex;
    st->win_ey = dc->win_ey;
    st->has_user_clip = dc->has_user_clip;
    st->user_clip = dc->user_clip;
    return (u64)dc->save_depth;
}

u64 RestoreDC(u64 *a)
{
    DC *dc = dc_get(a[0]);

    i32 n = (i32)a[1];
    if (!dc || !n || !dc->save_depth) {
        return 0;
    }

    i32 idx = n < 0 ? dc->save_depth + n : n - 1;
    if (idx < 0 || idx >= dc->save_depth) {
        return 0;
    }

    DCState *st = &dc->saves[idx];
    dc->pen = st->pen;
    dc->brush = st->brush;
    dc->font = st->font;
    dc->text = st->text;
    dc->bk = st->bk;
    dc->text_align = st->text_align;
    dc->poly_fill_mode = st->poly_fill_mode;
    dc->opaque = st->opaque;
    dc->map_mode = st->map_mode;
    dc->rop2 = st->rop2;
    dc->x = st->x;
    dc->y = st->y;
    dc->vp_ox = st->vp_ox;
    dc->vp_oy = st->vp_oy;
    dc->vp_ex = st->vp_ex;
    dc->vp_ey = st->vp_ey;
    dc->win_ox = st->win_ox;
    dc->win_oy = st->win_oy;
    dc->win_ex = st->win_ex;
    dc->win_ey = st->win_ey;
    dc->has_user_clip = st->has_user_clip;
    dc->user_clip = st->user_clip;
    dc->save_depth = idx;
    return 1;
}

u64 GdiFlush(u64 *a)
{
    (void)a;
    GuiProc *gp = gp_cur();
    for (int i = 0; gp && i < MAX_DC; i++) {
        DC *dc = &gp->dcs[i];
        if (dc->kind == DC_WINDOW && dc->in_paint && dc->batch_wm && !rect_empty(dc->batch_dmg)) {
            wm_damage(dc->batch_wm, dc->batch_dmg);
            dc->batch_dmg = rect(0, 0, 0, 0);
        }
    }
    return 1;
}

u64 SetTextAlign(u64 *a)
{
    DC *dc = dc_get(a[0]);
    if (!dc) {
        return GDI_ERROR;
    }

    u32 old = dc->text_align;
    dc->text_align = (u32)a[1];
    return old;
}

u64 SetGraphicsMode(u64 *a)
{
    (void)a;
    return GM_COMPATIBLE;
}

u64 SetLayout(u64 *a)
{
    (void)a;
    return 0;
}

u64 SetPolyFillMode(u64 *a)
{
    DC *dc = dc_get(a[0]);
    if (!dc) {
        return 0;
    }

    u32 old = dc->poly_fill_mode;

    if ((u32)a[1] == ALTERNATE || (u32)a[1] == WINDING) {
        dc->poly_fill_mode = (u32)a[1];
    }

    return old;
}

/* Not applied: text is drawn without the rotation or scale. Imported by Pale Moon and DB Browser
   for SQLite. */
u64 SetWorldTransform(u64 *a)
{
    (void)a;
    return 1;
}

/* --- Map Mode & Viewport/Window Transforms --- */

u64 SetMapMode(u64 *a)
{
    DC *dc = dc_get(a[0]);

    i32 m = (i32)a[1];
    if (!dc || m < MM_TEXT || m > MM_ANISOTROPIC) {
        return 0;
    }

    i32 old = dc->map_mode;
    dc->map_mode = m;

    if (m == MM_TEXT) {
        dc->vp_ex = dc->vp_ey = dc->win_ex = dc->win_ey = 1;
    }

    return (u64)old;
}

u64 GetMapMode(u64 *a)
{
    DC *dc = dc_get(a[0]);
    return dc ? (u64)dc->map_mode : 0;
}

static u64 set_pair(u64 hdc, i32 *px, i32 *py, i32 nx, i32 ny, u64 old_p, int non_zero)
{
    if (!dc_get(hdc)) {
        return 0;
    }

    if (non_zero && (!nx || !ny)) {
        return 0;
    }

    if (old_p) {
        if (!uok(old_p, 8, 1)) {
            return 0;
        }

        ((i32 *)old_p)[0] = *px;
        ((i32 *)old_p)[1] = *py;
    }

    *px = nx;
    *py = ny;
    return 1;
}

static u64 get_pair(u64 hdc, i32 x, i32 y, u64 out_p)
{
    if (!dc_get(hdc) || !uok(out_p, 8, 1)) {
        return 0;
    }

    ((i32 *)out_p)[0] = x;
    ((i32 *)out_p)[1] = y;
    return 1;
}

u64 SetViewportOrgEx(u64 *a)
{
    DC *dc = dc_get(a[0]);
    return dc ? set_pair(a[0], &dc->vp_ox, &dc->vp_oy, A32(1), A32(2), a[3], 0) : 0;
}

u64 OffsetViewportOrgEx(u64 *a)
{
    DC *dc = dc_get(a[0]);
    return dc ? set_pair(a[0], &dc->vp_ox, &dc->vp_oy, dc->vp_ox + A32(1), dc->vp_oy + A32(2), a[3],
                         0)
              : 0;
}

u64 GetDeviceGammaRamp(u64 *a)
{
    if (!a[1] || !uok(a[1], 3 * 256 * 2, 1)) {
        return 0;
    }

    u16 *ramp = (u16 *)a[1];
    for (u32 c = 0; c < 3; c++) {
        for (u32 i = 0; i < 256; i++) {
            ramp[c * 256 + i] = (u16)(i * 257u);
        }
    }
    return 1;
}

u64 SetDeviceGammaRamp(u64 *a)
{
    (void)a;
    return 1;
}

u64 FillRgn(u64 *a)
{
    (void)a;
    return 1;
}

u64 GetViewportOrgEx(u64 *a)
{
    DC *dc = dc_get(a[0]);
    return dc ? get_pair(a[0], dc->vp_ox, dc->vp_oy, a[1]) : 0;
}

u64 SetViewportExtEx(u64 *a)
{
    DC *dc = dc_get(a[0]);
    return dc ? set_pair(a[0], &dc->vp_ex, &dc->vp_ey, A32(1), A32(2), a[3], 1) : 0;
}

u64 GetViewportExtEx(u64 *a)
{
    DC *dc = dc_get(a[0]);
    return dc ? get_pair(a[0], dc->vp_ex, dc->vp_ey, a[1]) : 0;
}

u64 SetWindowOrgEx(u64 *a)
{
    DC *dc = dc_get(a[0]);
    return dc ? set_pair(a[0], &dc->win_ox, &dc->win_oy, A32(1), A32(2), a[3], 0) : 0;
}

u64 OffsetWindowOrgEx(u64 *a)
{
    DC *dc = dc_get(a[0]);
    return dc ? set_pair(a[0], &dc->win_ox, &dc->win_oy, dc->win_ox + A32(1), dc->win_oy + A32(2),
                         a[3], 0)
              : 0;
}

u64 GetWindowOrgEx(u64 *a)
{
    DC *dc = dc_get(a[0]);
    return dc ? get_pair(a[0], dc->win_ox, dc->win_oy, a[1]) : 0;
}

u64 SetWindowExtEx(u64 *a)
{
    DC *dc = dc_get(a[0]);
    return dc ? set_pair(a[0], &dc->win_ex, &dc->win_ey, A32(1), A32(2), a[3], 1) : 0;
}

u64 GetWindowExtEx(u64 *a)
{
    DC *dc = dc_get(a[0]);
    return dc ? get_pair(a[0], dc->win_ex, dc->win_ey, a[1]) : 0;
}

u64 LPtoDP(u64 *a)
{
    DC *dc = dc_get(a[0]);

    i32 n = (i32)a[2];
    if (!dc || n < 0 || n > 65536 || !uok(a[1], (u64)n * 8, 1)) {
        return 0;
    }

    i32 *p = (i32 *)a[1];
    for (i32 i = 0; i < n; i++) {
        p[2 * i] = dc_lp2dp_x(dc, p[2 * i]);
        p[2 * i + 1] = dc_lp2dp_y(dc, p[2 * i + 1]);
    }
    return 1;
}

u64 DPtoLP(u64 *a)
{
    DC *dc = dc_get(a[0]);

    i32 n = (i32)a[2];
    if (!dc || n < 0 || n > 65536 || !uok(a[1], (u64)n * 8, 1)) {
        return 0;
    }

    i32 *p = (i32 *)a[1];
    for (i32 i = 0; i < n; i++) {
        p[2 * i] = dc_dp2lp_x(dc, p[2 * i]);
        p[2 * i + 1] = dc_dp2lp_y(dc, p[2 * i + 1]);
    }
    return 1;
}

/* --- Real Clipping Regions --- */

Rect rect_diff_box(Rect a, Rect b) /* bounding box of a \ b */
{
    if (rect_empty(a)) {
        return rect(0, 0, 0, 0);
    }

    Rect o = rect_and(a, b);
    if (rect_empty(o)) {
        return a;
    }

    if (o.x0 <= a.x0 && o.x1 >= a.x1 && o.y0 <= a.y0 && o.y1 >= a.y1) {
        return rect(0, 0, 0, 0);
    }

    if (o.x0 <= a.x0 && o.x1 >= a.x1) {
        if (o.y0 <= a.y0) {
            a.y0 = o.y1;
        } else if (o.y1 >= a.y1) {
            a.y1 = o.y0;
        }
    } else if (o.y0 <= a.y0 && o.y1 >= a.y1) {
        if (o.x0 <= a.x0) {
            a.x0 = o.x1;
        } else if (o.x1 >= a.x1) {
            a.x1 = o.x0;
        }
    }

    return a;
}

u64 CreateRectRgnIndirect(u64 *a)
{
    Rect r;

    if (!get_rect(a[0], &r)) {
        return 0;
    }

    return rgn_alloc_rect(r);
}

u64 SetRectRgn(u64 *a)
{
    Obj *o = obj_get(a[0], GOBJ_RGN);
    if (!o) {
        return 0;
    }

    rgn_set_rect(o, rect(A32(1), A32(2), A32(3), A32(4)));
    return 1;
}

u64 SelectClipRgn(u64 *a)
{
    DC *dc = dc_get(a[0]);
    if (!dc) {
        return 0; /* ERROR */
    }

    if (!a[1]) {
        dc->has_user_clip = 0;
        return SIMPLEREGION;
    }

    Obj *o = obj_get(a[1], GOBJ_RGN);
    if (!o) {
        return 0;
    }

    dc->has_user_clip = 1;
    dc->user_clip = o->rgn_empty ? rect(0, 0, 0, 0) : o->rgn;
    return rgn_type_of(o);
}

static u32 rgn_sub_rect(Rect a, Rect b, Rect out[4])
{
    Rect o = rect_and(a, b);
    if (rect_empty(o)) {
        out[0] = a;
        return 1;
    }

    u32 n = 0;

    if (o.y0 > a.y0) {
        out[n++] = rect(a.x0, a.y0, a.x1, o.y0);
    }

    if (o.y1 < a.y1) {
        out[n++] = rect(a.x0, o.y1, a.x1, a.y1);
    }

    if (o.x0 > a.x0) {
        out[n++] = rect(a.x0, o.y0, o.x0, o.y1);
    }

    if (o.x1 < a.x1) {
        out[n++] = rect(o.x1, o.y0, a.x1, o.y1);
    }

    return n;
}

static u32 rgn_diff_lists(const Rect *a, u32 na, const Rect *b, u32 nb, Rect *out, u32 cap,
                          int *overflow_out)
{
    if (!na) {
        return 0;
    }

    if (na > MAX_RGN_RECTS) {
        if (overflow_out) {
            *overflow_out = 1;
        }

        return 0;
    }

    Rect *cur = s_rgn_tmp1, *nxt = s_rgn_tmp2;
    u32 nc = na;
    memcpy(cur, a, (size_t)na * sizeof(Rect));
    /* FIXDISP-7 / DISP-4: coalesce on overflow at most once per b[j] pass within a
       bounded total budget (32), plus end-of-pass coalescing when the list grows large,
       so complex region differences stay exact without cubic inner-loop BKL stalls. */
    int coal_count = 0;
    for (u32 j = 0; j < nb && nc > 0; j++) {
        u32 nn = 0;
        int split_any = 0;
        int coal_this_j = 0;
        for (u32 i = 0; i < nc; i++) {
            Rect parts[4];

            u32 np = rgn_sub_rect(cur[i], b[j], parts);
            if (np > 1u) {
                split_any = 1;
            }

            if (nn + np > MAX_RGN_RECTS) {
                if (!coal_this_j && coal_count < 32 && nn > 1u) {
                    nn = rgn_coalesce(nxt, nn);
                    coal_this_j = 1;
                    coal_count++;
                }

                if (nn + np > MAX_RGN_RECTS) {
                    if (overflow_out) {
                        *overflow_out = 1;
                    }

                    return 0;
                }
            }

            for (u32 k = 0; k < np; k++) {
                nxt[nn++] = parts[k];
            }
        }

        if (split_any && !coal_this_j && nn > 64u && coal_count < 32) {
            nn = rgn_coalesce(nxt, nn);
            coal_count++;
        }

        Rect *sw = cur;
        cur = nxt;
        nxt = sw;
        nc = nn;
    }

    if (nc > cap) {
        nc = rgn_coalesce(cur, nc);
        if (nc > cap) {
            if (overflow_out) {
                *overflow_out = 1;
            }

            return 0;
        }
    }

    if (nc) {
        memcpy(out, cur, (size_t)nc * sizeof(Rect));
    }

    return nc;
}

u64 CombineRgn(u64 *a)
{
    Obj *dst = obj_get(a[0], GOBJ_RGN);
    Obj *s1 = obj_get(a[1], GOBJ_RGN);
    Obj *s2 = obj_get(a[2], GOBJ_RGN);

    u32 mode = (u32)a[3];
    if (!dst || !s1 || (mode != RGN_COPY && !s2)) {
        return 0;
    }

    const Rect *r1 = NULL, *r2 = NULL;
    u32 n1 = rgn_rects_of(s1, &r1);
    u32 n2 = (mode != RGN_COPY && s2) ? rgn_rects_of(s2, &r2) : 0;
    Rect bb1 = (n1 && !s1->rgn_empty) ? s1->rgn : rect(0, 0, 0, 0);
    Rect bb2 = (n2 && s2 && !s2->rgn_empty) ? s2->rgn : rect(0, 0, 0, 0);
    u32 nout = 0;
    int overflow = 0;
    Rect fall_bb = rect(0, 0, 0, 0);
    switch (mode) {
    case RGN_AND:
        for (u32 i = 0; i < n1; i++) {
            for (u32 j = 0; j < n2; j++) {
                Rect inter = rect_and(r1[i], r2[j]);
                if (rect_empty(inter)) {
                    continue;
                }

                fall_bb = rect_or(fall_bb, inter);

                if (nout < MAX_RGN_RECTS) {
                    s_rgn_out[nout++] = inter;
                } else {
                    overflow = 1;
                }
            }
        }
        break;
    case RGN_OR: /* s1 U (s2 \ s1) */
        fall_bb = rect_or(bb1, bb2);

        if (n1 > MAX_RGN_RECTS) {
            overflow = 1;
        } else {
            if (n1) {
                memcpy(s_rgn_out, r1, (size_t)n1 * sizeof(Rect));
                nout = n1;
            }

            if (n2) {
                nout += rgn_diff_lists(r2, n2, r1, n1, s_rgn_out + nout, MAX_RGN_RECTS - nout,
                                       &overflow);
            }
        }

        break;
    case RGN_XOR: /* (s1 \ s2) U (s2 \ s1) */
        fall_bb = rect_or(bb1, bb2);
        nout = rgn_diff_lists(r1, n1, r2, n2, s_rgn_out, MAX_RGN_RECTS, &overflow);

        if (!overflow && n2) {
            nout +=
                rgn_diff_lists(r2, n2, r1, n1, s_rgn_out + nout, MAX_RGN_RECTS - nout, &overflow);
        }

        break;
    case RGN_DIFF: /* s1 \ s2 */
        fall_bb = (n2 == 1u) ? rect_diff_box(bb1, r2[0]) : bb1;
        nout = rgn_diff_lists(r1, n1, r2, n2, s_rgn_out, MAX_RGN_RECTS, &overflow);
        break;
    case RGN_COPY:
        fall_bb = bb1;

        if (n1 > MAX_RGN_RECTS) {
            overflow = 1;
        } else if (n1) {
            nout = n1;
            memcpy(s_rgn_out, r1, (size_t)nout * sizeof(Rect));
        }

        break;
    default: return 0;
    }

    if (overflow) {
        rgn_set_rect(dst, fall_bb);
    } else {
        rgn_set_rects(dst, s_rgn_out, nout);
    }

    return rgn_type_of(dst);
}

u64 IntersectClipRect(u64 *a)
{
    DC *dc = dc_get(a[0]);
    if (!dc) {
        return 0;
    }

    Rect dr = dc_rect_lp2dp(dc, sorted(A32(1), A32(2), A32(3), A32(4)));

    if (dc->has_user_clip) {
        dc->user_clip = rect_and(dc->user_clip, dr);
    } else {
        dc->has_user_clip = 1;
        dc->user_clip = dr;
    }

    return rect_empty(dc->user_clip) ? NULLREGION : SIMPLEREGION;
}

u64 ExcludeClipRect(u64 *a)
{
    DC *dc = dc_get(a[0]);
    if (!dc) {
        return 0;
    }

    Rect ex = dc_rect_lp2dp(dc, sorted(A32(1), A32(2), A32(3), A32(4)));

    if (!dc->has_user_clip) {
        Target t;

        if (!target_ex(dc, &t, 0)) {
            return 0;
        }

        dc->has_user_clip = 1;
        dc->user_clip = rect_move(t.clip, -t.ox, -t.oy);
    }

    dc->user_clip = rect_diff_box(dc->user_clip, ex);
    return rect_empty(dc->user_clip) ? NULLREGION : SIMPLEREGION;
}

u64 GetClipBox(u64 *a)
{
    Target t;

    DC *dc = read_dc(a[0], &t);
    if (!dc) {
        return 0;
    }

    Rect d = rect_move(t.clip, -t.ox, -t.oy);
    if (rect_empty(d)) {
        if (!put_rect(a[1], rect(0, 0, 0, 0))) {
            return 0;
        }

        return NULLREGION;
    }

    Rect l = sorted(dc_dp2lp_x(dc, d.x0), dc_dp2lp_y(dc, d.y0), dc_dp2lp_x(dc, d.x1),
                    dc_dp2lp_y(dc, d.y1));
    if (!put_rect(a[1], l)) {
        return 0;
    }

    return SIMPLEREGION;
}

u64 OffsetRgn(u64 *a)
{
    Obj *o = obj_get(a[0], GOBJ_RGN);
    if (!o) {
        return 0;
    }

    if (!o->rgn_empty) {
        i32 dx = A32(1), dy = A32(2);
        o->rgn = rect_move(o->rgn, dx, dy);

        if (o->rgn_rects) {
            for (u32 i = 0; i < o->rgn_cnt; i++) {
                o->rgn_rects[i] = rect_move(o->rgn_rects[i], dx, dy);
            }
        }
    }

    return rgn_type_of(o);
}

u64 PtInRegion(u64 *a)
{
    Obj *o = obj_get(a[0], GOBJ_RGN);
    if (!o || o->rgn_empty) {
        return 0;
    }

    i32 x = A32(1), y = A32(2);
    if (!rect_has(o->rgn, x, y)) {
        return 0;
    }

    if (!o->rgn_rects) {
        return 1;
    }

    for (u32 i = 0; i < o->rgn_cnt; i++) {
        if (rect_has(o->rgn_rects[i], x, y)) {
            return 1;
        }
    }
    return 0;
}

u64 EqualRgn(u64 *a)
{
    Obj *o1 = obj_get(a[0], GOBJ_RGN), *o2 = obj_get(a[1], GOBJ_RGN);
    if (!o1 || !o2) {
        return 0;
    }

    if (o1->rgn_empty && o2->rgn_empty) {
        return 1;
    }

    if (o1->rgn_empty != o2->rgn_empty) {
        return 0;
    }

    if (memcmp(&o1->rgn, &o2->rgn, sizeof(Rect)) != 0) {
        return 0;
    }

    if (!o1->rgn_rects && !o2->rgn_rects) {
        return 1;
    }

    const Rect *r1 = NULL, *r2 = NULL;
    u32 n1 = rgn_rects_of(o1, &r1);
    u32 n2 = rgn_rects_of(o2, &r2);

    int ov1 = 0, ov2 = 0;
    if (rgn_diff_lists(r1, n1, r2, n2, s_rgn_out, MAX_RGN_RECTS, &ov1) != 0 || ov1) {
        return 0;
    }

    if (rgn_diff_lists(r2, n2, r1, n1, s_rgn_out, MAX_RGN_RECTS, &ov2) != 0 || ov2) {
        return 0;
    }

    return 1;
}

u64 GetRgnBox(u64 *a)
{
    Obj *o = obj_get(a[0], GOBJ_RGN);
    if (!o) {
        return 0;
    }

    if (!put_rect(a[1], o->rgn_empty ? rect(0, 0, 0, 0) : o->rgn)) {
        return 0;
    }

    return rgn_type_of(o);
}

u64 GetTextColor(u64 *a)
{
    DC *dc = dc_get(a[0]);
    return dc ? rgb(dc->text) : CLR_INVALID;
}

u64 CreateBrushIndirect(u64 *a)
{
    if (!a[0] || !uok(a[0], 16, 0)) {
        return 0;
    }

    u32 style = *(const u32 *)a[0];
    if (style == 1u) {   /* BS_NULL */
        u64 sa[1] = {5}; /* NULL_BRUSH */
        return GetStockObject(sa);
    }

    u64 ca[1] = {*(const u32 *)(a[0] + 4)};
    return CreateSolidBrush(ca);
}

u64 ScaleWindowExtEx(u64 *a)
{
    (void)a;
    return 1;
}

u64 ScaleViewportExtEx(u64 *a)
{
    (void)a;
    return 1;
}

u64 RectVisible(u64 *a)
{
    (void)a;
    return 1;
}

u64 PtVisible(u64 *a)
{
    (void)a;
    return 1;
}

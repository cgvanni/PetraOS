/* files_draw.c -- the file manager: layout, icons, thumbnails, painting.
 */
#define MINI_PART
#include "files_int.h"
#include "imgdec.h"
#include "imgpng.h"
#include "imgjpeg.h"

#define CHECK_A      0x262736u
#define CHECK_B      0x343649u
#define IMG_MAX_FILE (24u << 20)
#define THUMB_MAX_W  248
#define THUMB_MAX_H  196
HFONT g_font, g_font_bold;
int g_cw = 980, g_ch = 620;
int g_char_w = 8, g_char_h = 16;
DriveInfo g_drives[MAX_DRIVES];
int g_ndrives;

/* Interactive hit regions rebuilt during layout */
UiBtn g_hdr_btns[32];
int g_nhdr_btns, g_hover_hdr = -1;
RECT g_path_pill, g_search_pill;
int g_crumbs_right;
char g_crumb_paths[MAX_CRUMBS][300];
int g_ncrumbs;

UiBtn g_side_btns[32];
int g_nside_btns, g_hover_side = -1;

RECT g_col_name, g_col_type, g_col_size;
int g_hover_col = -1;

UiBtn g_insp_btns[8];
int g_ninsp_btns, g_hover_insp = -1;

/* Resizable preview pane width */
int g_prev_w = 300;
int g_split_drag, g_hover_split;

static U32 *g_thumb_px;
static int g_thumb_w, g_thumb_h;
static int g_thumb_src_w, g_thumb_src_h;
static char g_thumb_fmt[16];
static int g_prev_is_img;
static char g_thumb_err[80];
RECT g_dlg_card, g_dlg_input;
UiBtn g_dlg_btns[12];
RECT g_pick_list_r;

/* Backbuffer */
HDC g_bb_dc;
HBITMAP g_bb_bmp;
HGDIOBJ g_bb_old_bmp, g_bb_old_font;
int g_bb_w, g_bb_h;

/* --------------------------------------------------------------- geometry */

int list_right_edge(void)
{
    int sw = sidebar_w();
    if (g_cw - sw < 480) {
        return g_cw;
    }

    int pw = g_prev_w;
    if (pw < 210) {
        pw = 210;
    }

    if (pw > g_cw - sw - 250) {
        pw = g_cw - sw - 250;
    }

    return g_cw - pw;
}

/* -------------------------------------------------------- image thumbnail */

void thumb_free(void)
{
    if (g_thumb_px) {
        img_release(g_thumb_px);
        g_thumb_px = NULL;
    }

    g_thumb_w = g_thumb_h = g_thumb_src_w = g_thumb_src_h = 0;
    g_thumb_fmt[0] = 0;
    g_thumb_err[0] = 0;
    g_prev_is_img = 0;
}

static U32 over_checker(U32 p, int dx, int dy)
{
    U32 a = p >> 24, c = ((dx >> 3) ^ (dy >> 3)) & 1 ? CHECK_B : CHECK_A, na = 255 - a;
    U32 r = (((p >> 16) & 255) * a + ((c >> 16) & 255) * na + 127) / 255;
    U32 g = (((p >> 8) & 255) * a + ((c >> 8) & 255) * na + 127) / 255;
    U32 b = ((p & 255) * a + (c & 255) * na + 127) / 255;
    return IMG_RGB(r, g, b);
}

void load_image_thumb(const char *path)
{
    g_prev_is_img = 1;

    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) {
        scpy(g_thumb_err, "Cannot open image", sizeof g_thumb_err);
        return;
    }

    DWORD hi = 0, sz = GetFileSize(f, &hi);
    if (hi || sz == 0 || sz > IMG_MAX_FILE) {
        CloseHandle(f);
        scpy(g_thumb_err, sz == 0 ? "Empty file" : "Image too large for preview",
             sizeof g_thumb_err);
        return;
    }

    U8 *raw = (U8 *)img_alloc(sz);
    if (!raw) {
        CloseHandle(f);
        scpy(g_thumb_err, "Out of memory", sizeof g_thumb_err);
        return;
    }

    DWORD done = 0, got = 0;
    while (done < sz && ReadFile(f, raw + done, sz - done, &got, NULL) && got) {
        done += got;
    }
    CloseHandle(f);

    Image im;
    memset(&im, 0, sizeof im);
    const char *err = (done == sz) ? img_decode(raw, sz, &im) : "Read error";
    img_release(raw);

    if (err || !im.px) {
        scpy(g_thumb_err, err ? err : "Unsupported image", sizeof g_thumb_err);
        img_free(&im);
        return;
    }

    g_thumb_src_w = im.w;
    g_thumb_src_h = im.h;
    scpy(g_thumb_fmt, im.fmt ? im.fmt : "IMG", sizeof g_thumb_fmt);

    /* Compute aspect-preserving thumbnail size (upscale tiny icons up to 2x max) */
    int tw = im.w, th = im.h;
    if (tw > THUMB_MAX_W || th > THUMB_MAX_H) {
        if ((I64)tw * THUMB_MAX_H >= (I64)th * THUMB_MAX_W) {
            tw = THUMB_MAX_W;
            th = (int)((I64)im.h * THUMB_MAX_W / im.w);
        } else {
            th = THUMB_MAX_H;
            tw = (int)((I64)im.w * THUMB_MAX_H / im.h);
        }
    }

    if (tw < 1) {
        tw = 1;
    }

    if (th < 1) {
        th = 1;
    }

    U32 *out = (U32 *)img_alloc((size_t)tw * (size_t)th * 4);
    if (!out) {
        img_free(&im);
        scpy(g_thumb_err, "Out of memory", sizeof g_thumb_err);
        return;
    }

    /* Box-filter downscale (or 1:1 copy) composited onto subtle checkerboard */
    for (int j = 0; j < th; j++) {
        int y0 = (int)((I64)j * im.h / th), y1 = (int)((I64)(j + 1) * im.h / th);
        if (y1 <= y0) {
            y1 = y0 + 1;
        }

        if (y1 > im.h) {
            y1 = im.h;
        }

        U32 *dst = out + (size_t)j * tw;
        for (int i = 0; i < tw; i++) {
            int x0 = (int)((I64)i * im.w / tw), x1 = (int)((I64)(i + 1) * im.w / tw);
            if (x1 <= x0) {
                x1 = x0 + 1;
            }

            if (x1 > im.w) {
                x1 = im.w;
            }

            U64 sa = 0, sr = 0, sg = 0, sb = 0, cnt = 0;
            for (int y = y0; y < y1; y++) {
                const U32 *row = im.px + (size_t)y * im.w;
                for (int x = x0; x < x1; x++) {
                    U32 p = row[x], a = im.alpha ? (p >> 24) : 255;
                    sa += a;
                    sr += ((p >> 16) & 255) * a;
                    sg += ((p >> 8) & 255) * a;
                    sb += (p & 255) * a;
                    cnt++;
                }
            }
            U32 px;

            if (!im.alpha) {
                U64 d = cnt * 255;
                px = IMG_RGB((U32)(sr / d), (U32)(sg / d), (U32)(sb / d));
            } else if (!sa) {
                px = over_checker(0, i, j);
            } else {
                U32 a = (U32)(sa / cnt);
                px = (a << 24) | ((U32)(sr / sa) << 16) | ((U32)(sg / sa) << 8) | (U32)(sb / sa);

                if (a < 255) {
                    px = over_checker(px, i, j);
                }
            }

            dst[i] = px;
        }
    }
    img_free(&im);
    g_thumb_px = out;
    g_thumb_w = tw;
    g_thumb_h = th;
}

/* ----------------------------------------------------------- vector icons */

static void draw_line(HDC dc, int x0, int y0, int x1, int y1, COLORREF col, int w)
{
    HPEN pen = CreatePen(PS_SOLID, w, col);
    HGDIOBJ old = SelectObject(dc, pen);
    MoveToEx(dc, x0, y0, NULL);
    LineTo(dc, x1, y1);
    SelectObject(dc, old);
    DeleteObject(pen);
}

static void draw_chevron(HDC dc, int cx, int cy, int dir, COLORREF col)
{
    /* dir: -1 left, +1 right, 2 up */
    if (dir == -1) {
        draw_line(dc, cx + 2, cy - 4, cx - 2, cy, col, 2);
        draw_line(dc, cx - 2, cy, cx + 2, cy + 4, col, 2);
    } else if (dir == 1) {
        draw_line(dc, cx - 2, cy - 4, cx + 2, cy, col, 2);
        draw_line(dc, cx + 2, cy, cx - 2, cy + 4, col, 2);
    } else {
        draw_line(dc, cx, cy - 4, cx, cy + 5, col, 2);
        draw_line(dc, cx - 4, cy, cx, cy - 4, col, 2);
        draw_line(dc, cx + 4, cy, cx, cy - 4, col, 2);
    }
}

static void draw_search_icon(HDC dc, int cx, int cy, COLORREF col)
{
    HPEN pen = CreatePen(PS_SOLID, 2, col);
    HGDIOBJ op = SelectObject(dc, pen);
    HGDIOBJ ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
    Ellipse(dc, cx - 5, cy - 5, cx + 3, cy + 3);
    MoveToEx(dc, cx + 2, cy + 2, NULL);
    LineTo(dc, cx + 6, cy + 6);
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(pen);
}

static void draw_refresh_icon(HDC dc, int cx, int cy, COLORREF col)
{
    HPEN pen = CreatePen(PS_SOLID, 1, col);
    HGDIOBJ op = SelectObject(dc, pen);
    HGDIOBJ ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
    Ellipse(dc, cx - 4, cy - 4, cx + 5, cy + 5);
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(pen);
    fill_r(dc, cx + 2, cy - 5, cx + 6, cy - 1, C_CRUST);
    draw_line(dc, cx + 1, cy - 5, cx + 4, cy - 2, col, 1);
}

static void draw_sort_arrow(HDC dc, int x, int cy, int desc, COLORREF col)
{
    for (int i = 0; i < 4; i++) {
        int y = desc ? (cy - 1 + i) : (cy + 2 - i);
        int hw = 3 - i;
        fill_r(dc, x - hw, y, x + hw + 1, y + 1, col);
    }
}

static void draw_drive_icon(HDC dc, int x, int y, COLORREF col)
{
    round_r(dc, x, y + 2, x + 15, y + 12, 3, C_SURFACE0, col);
    fill_r(dc, x + 2, y + 8, x + 13, y + 9, C_SURFACE1);
    fill_r(dc, x + 10, y + 5, x + 12, y + 7, col);
}

static void draw_folder_icon(HDC dc, int x, int y)
{
    fill_r(dc, x, y + 1, x + 7, y + 4, C_PEACH);
    round_fill(dc, x, y + 3, x + 16, y + 14, 2, C_YELLOW);
    fill_r(dc, x + 1, y + 5, x + 15, y + 13, C_PEACH);
}

static void draw_file_icon(HDC dc, int x, int y, const char *name)
{
    int k = file_kind(name, 0);
    COLORREF col = kind_color(k);

    if (k == FK_IMG) {
        round_r(dc, x + 1, y + 2, x + 15, y + 14, 2, C_TEAL_DIM, C_TEAL);
        fill_r(dc, x + 4, y + 4, x + 6, y + 6, C_YELLOW);
        fill_r(dc, x + 3, y + 9, x + 13, y + 12, C_TEAL);
    } else if (is_exe_name(name)) {
        round_r(dc, x + 1, y + 2, x + 15, y + 14, 2, C_GREEN_DIM, C_GREEN);
        fill_r(dc, x + 2, y + 3, x + 14, y + 5, C_GREEN);
        fill_r(dc, x + 4, y + 8, x + 10, y + 10, C_TEXT);
    } else {
        round_r(dc, x + 2, y + 1, x + 14, y + 14, 2, C_SURFACE0, col);
        fill_r(dc, x + 4, y + 5, x + 11, y + 6, col);
        fill_r(dc, x + 4, y + 8, x + 11, y + 9, col);
        fill_r(dc, x + 4, y + 11, x + 9, y + 12, col);
    }
}

static void draw_text_input(HDC dc, const RECT *r, int focused, COLORREF bg)
{
    g_edit.bg = bg;
    ui_edit_draw(dc, g_font, g_char_h, &g_edit, r, focused, NULL, 0);
}

/* --------------------------------------------------------- layout & paint */

static void build_header_layout(HDC dc)
{
    g_nhdr_btns = 0;
    g_ncrumbs = 0;
    int y = 9, bh = 30;
    int x = 12;

    ui_btn_add(g_hdr_btns, &g_nhdr_btns, 32, x, y, 28, bh, ID_BACK, "", g_hist_pos > 0, 0);
    x += 30;
    ui_btn_add(g_hdr_btns, &g_nhdr_btns, 32, x, y, 28, bh, ID_FWD, "", g_hist_pos + 1 < g_hist_len,
               0);
    x += 30;
    ui_btn_add(g_hdr_btns, &g_nhdr_btns, 32, x, y, 28, bh, ID_UP, "", !is_root_dir(g_dir), 0);
    x += 36;

    /* Right side: + New, optional Paste, Search pill */
    int rx = g_cw - 12;
    int new_w = ui_text_w(dc, "+ New", g_char_w) + 22;
    rx -= new_w;
    ui_btn_add(g_hdr_btns, &g_nhdr_btns, 32, rx, y, new_w, bh, ID_NEW_MENU, "+ New", 1, 1);
    rx -= 8;

    if (g_clip_count > 0) {
        char plbl[24];

        if (g_clip_count == 1) {
            scpy(plbl, "Paste", sizeof plbl);
        } else {
            sfmt(plbl, sizeof plbl, "Paste (%d)", g_clip_count);
        }

        int pw = ui_text_w(dc, plbl, g_char_w) + 20;
        rx -= pw;
        ui_btn_add(g_hdr_btns, &g_nhdr_btns, 32, rx, y, pw, bh, ID_PASTE_TOP, plbl, 1, 0);
        rx -= 8;
    }

    int sw = g_cw >= 780 ? 176 : (g_cw >= 600 ? 132 : 0);
    if (sw > 0) {
        g_search_pill.left = rx - sw;
        g_search_pill.top = y;
        g_search_pill.right = rx;
        g_search_pill.bottom = y + bh;

        if (g_filter[0] && g_inline_mode != INLINE_SEARCH) {
            ui_btn_add(g_hdr_btns, &g_nhdr_btns, 32, rx - 24, y + 3, 20, bh - 6, ID_SEARCH_CLR, "x",
                       1, 0);
        }

        rx -= sw + 10;
    } else {
        memset(&g_search_pill, 0, sizeof g_search_pill);
    }

    /* Center recessed breadcrumb / path pill */
    g_path_pill.left = x;
    g_path_pill.top = y;
    g_path_pill.right = rx > x + 80 ? rx : x + 80;
    g_path_pill.bottom = y + bh;

    int ref_x = g_path_pill.right - 26;

    if (g_inline_mode != INLINE_PATH && g_path_pill.right - g_path_pill.left > 60) {
        ui_btn_add(g_hdr_btns, &g_nhdr_btns, 32, ref_x, y + 3, 22, bh - 6, ID_REFRESH, "", 1, 0);
    }

    g_crumbs_right = g_path_pill.left + 6;

    if (g_inline_mode == INLINE_PATH) {
        return;
    }

    int cx = g_path_pill.left + 6;
    const char *p = g_dir;
    char accum[300];
    accum[0] = 0;
    while (*p && g_ncrumbs < MAX_CRUMBS) {
        char seg[260];
        int sn = 0;

        if (g_ncrumbs == 0 && p[1] == ':') {
            seg[0] = p[0];
            seg[1] = ':';
            seg[2] = '\\';
            seg[3] = 0;
            sn = 3;
            p += 2;
            while (*p == '\\') {
                p++;
            }
            scpy(accum, seg, sizeof accum);
        } else {
            while (*p && *p != '\\' && sn < (int)sizeof(seg) - 1) {
                seg[sn++] = *p++;
            }
            seg[sn] = 0;
            while (*p == '\\') {
                p++;
            }

            if (!sn) {
                break;
            }

            join_path(accum, sizeof accum, accum, seg);
        }

        scpy(g_crumb_paths[g_ncrumbs], accum, sizeof g_crumb_paths[0]);
        char disp[32];
        scpy(disp, seg, sizeof disp);

        int cw = ui_text_w(dc, disp, g_char_w) + 14;
        if (cw > 130) {
            cw = 130;
        }

        if (cx + cw > ref_x - 8) {
            break;
        }

        ui_btn_add(g_hdr_btns, &g_nhdr_btns, 32, cx, y + 3, cw, bh - 6, ID_CRUMB0 + g_ncrumbs, disp,
                   1, 0);
        cx += cw + 12;
        g_crumbs_right = cx;
        g_ncrumbs++;
    }
}

static void draw_header(HDC dc)
{
    build_header_layout(dc);
    fill_r(dc, 0, 0, g_cw, HEADER_H, C_MANTLE);
    fill_r(dc, 0, HEADER_H - 1, g_cw, HEADER_H, C_SURFACE0);

    /* Path pill */
    if (g_inline_mode == INLINE_PATH) {
        draw_text_input(dc, &g_path_pill, 1, C_CRUST);
    } else {
        round_r(dc, g_path_pill.left, g_path_pill.top, g_path_pill.right, g_path_pill.bottom, 6,
                C_CRUST, C_SURFACE0);
    }

    /* Search pill */
    if (g_search_pill.right > g_search_pill.left) {
        if (g_inline_mode == INLINE_SEARCH) {
            draw_text_input(dc, &g_search_pill, 1, C_CRUST);
        } else {
            int active = g_filter[0] != 0;
            round_r(dc, g_search_pill.left, g_search_pill.top, g_search_pill.right,
                    g_search_pill.bottom, 6, C_CRUST, active ? C_BLUE : C_SURFACE0);
            draw_search_icon(dc, g_search_pill.left + 14,
                             (g_search_pill.top + g_search_pill.bottom) / 2,
                             active ? C_BLUE : C_OVERLAY1);
            int ty =
                g_search_pill.top + ((g_search_pill.bottom - g_search_pill.top) - g_char_h) / 2;
            int max_w = (g_search_pill.right - g_search_pill.left) - (active ? 50 : 32);
            ui_draw_ellipsis(dc, g_search_pill.left + 28, ty, max_w, active ? g_filter : "Search",
                             active ? C_TEXT : C_OVERLAY0);
        }
    }

    /* Buttons (frameless ghost nav, crumb pills, primary + New) */
    for (int i = 0; i < g_nhdr_btns; i++) {
        const UiBtn *b = &g_hdr_btns[i];
        int hov = (i == g_hover_hdr) && b->enabled;
        int cx = (b->r.left + b->r.right) / 2, cy = (b->r.top + b->r.bottom) / 2;

        if (b->id == ID_BACK || b->id == ID_FWD || b->id == ID_UP) {
            if (hov) {
                round_fill(dc, b->r.left, b->r.top, b->r.right, b->r.bottom, 6, C_SURFACE0);
            }

            COLORREF ic = !b->enabled ? C_SURFACE1 : (hov ? C_TEXT : C_SUBTEXT);
            draw_chevron(dc, cx, cy, b->id == ID_BACK ? -1 : (b->id == ID_FWD ? 1 : 2), ic);
        } else if (b->id == ID_REFRESH) {
            if (hov) {
                round_fill(dc, b->r.left, b->r.top, b->r.right, b->r.bottom, 4, C_SURFACE0);
            }

            draw_refresh_icon(dc, cx, cy, hov ? C_TEXT : C_OVERLAY1);
        } else if (b->id == ID_SEARCH_CLR) {
            if (hov) {
                round_fill(dc, b->r.left, b->r.top, b->r.right, b->r.bottom, 4, C_SURFACE1);
            }

            ui_draw_center(dc, &b->r, g_char_h, "x", hov ? C_TEXT : C_OVERLAY1);
        } else if (b->id == ID_NEW_MENU) {
            round_fill(dc, b->r.left, b->r.top, b->r.right, b->r.bottom, 6,
                       hov ? C_LAVENDER : C_BLUE);
            SelectObject(dc, g_font_bold);
            ui_draw_center(dc, &b->r, g_char_h, b->label, C_CRUST);
            SelectObject(dc, g_font);
        } else if (b->id == ID_PASTE_TOP) {
            round_r(dc, b->r.left, b->r.top, b->r.right, b->r.bottom, 6,
                    hov ? C_SURFACE1 : C_SURFACE0, C_PEACH);
            ui_draw_center(dc, &b->r, g_char_h, b->label, C_PEACH);
        } else if (b->id >= ID_CRUMB0) {
            int is_last = (b->id - ID_CRUMB0) == g_ncrumbs - 1;

            if (hov) {
                round_fill(dc, b->r.left, b->r.top, b->r.right, b->r.bottom, 4, C_SURFACE0);
            }

            if (is_last) {
                SelectObject(dc, g_font_bold);
            }

            ui_draw_center(dc, &b->r, g_char_h, b->label, is_last ? C_TEXT : C_SUBTEXT);

            if (is_last) {
                SelectObject(dc, g_font);
            }

            if (!is_last) {
                draw_chevron(dc, b->r.right + 6, cy, 1, C_SURFACE2);
            }
        }
    }
}

static void draw_sidebar(HDC dc)
{
    int sw = sidebar_w();
    g_nside_btns = 0;

    if (sw <= 0) {
        return;
    }

    int y0 = HEADER_H, y1 = list_bottom();
    fill_r(dc, 0, y0, sw, y1, C_MANTLE);
    fill_r(dc, sw - 1, y0, sw, y1, C_SURFACE0);

    int y = y0 + 12;

    if (g_nplaces > 0) {
        SetTextColor(dc, C_OVERLAY0);
        TextOutA(dc, 14, y, "PLACES", 6);
        y += g_char_h + 6;
        for (int i = 0; i < g_nplaces; i++) {
            int act = sicmp(g_dir, g_places[i].path) == 0;
            ui_btn_add(g_side_btns, &g_nside_btns, 32, 8, y, sw - 17, 28, ID_PLACE0 + i,
                       g_places[i].label, 1, act);
            int idx = g_nside_btns - 1;

            int hov = (idx == g_hover_side);
            if (act || hov) {
                round_fill(dc, 8, y, sw - 9, y + 28, 6, act ? C_SURFACE1 : C_SURFACE0);
            }

            if (act) {
                round_fill(dc, 8, y + 5, 11, y + 23, 1, C_BLUE);
            }

            draw_folder_icon(dc, 16, y + 7);
            ui_draw_ellipsis(dc, 38, y + (28 - g_char_h) / 2, sw - 52, g_places[i].label,
                             act ? C_TEXT : C_SUBTEXT);
            y += 30;
        }
        y += 10;
    }

    SetTextColor(dc, C_OVERLAY0);
    TextOutA(dc, 14, y, "DRIVES", 6);
    y += g_char_h + 6;

    for (int i = 0; i < g_ndrives && y + 36 < y1; i++) {
        const DriveInfo *d = &g_drives[i];
        int act = ch_up(g_dir[0]) == ch_up(d->letter);
        int show_bar = d->has_space && d->freeb > 0;
        int rh = show_bar ? 38 : 30;
        char lbl[16];
        sfmt(lbl, sizeof lbl, "Drive %c:", d->letter);
        ui_btn_add(g_side_btns, &g_nside_btns, 32, 8, y, sw - 17, rh, ID_DRIVE0 + i, lbl, 1, act);
        int idx = g_nside_btns - 1;

        int hov = (idx == g_hover_side);
        if (act || hov) {
            round_fill(dc, 8, y, sw - 9, y + rh, 6, act ? C_SURFACE1 : C_SURFACE0);
        }

        if (act) {
            round_fill(dc, 8, y + 6, 11, y + rh - 6, 1, C_BLUE);
        }

        draw_drive_icon(dc, 16, y + 7, act ? C_BLUE : C_OVERLAY1);

        if (act) {
            SelectObject(dc, g_font_bold);
        }

        ui_draw_ellipsis(dc, 38, y + 5, sw - 50, lbl, act ? C_TEXT : C_SUBTEXT);

        if (act) {
            SelectObject(dc, g_font);
        }

        if (show_bar) {
            int bx0 = 38, bx1 = sw - 16, by = y + 26;
            U64 used = d->total > d->freeb ? d->total - d->freeb : 0;
            int pct = (int)(used * 100 / d->total);
            fill_r(dc, bx0, by, bx1, by + 3, C_CRUST);

            int fw = (bx1 - bx0) * pct / 100;
            if (pct > 0 && fw < 3) {
                fw = 3;
            }

            if (fw > 0) {
                fill_r(dc, bx0, by, bx0 + fw, by + 3,
                       pct >= 85 ? C_RED : (pct >= 70 ? C_YELLOW : C_TEAL));
            }
        }

        y += rh + 4;
    }

    if (!(g_ntfs_status & PETRA_NTFS_STATUS_MOUNTED) &&
        (g_ntfs_status & PETRA_NTFS_STATUS_CANDIDATE) && y + 52 <= y1) {
        int card_h = (y + 58 <= y1) ? 58 : (y1 - y);
        round_fill(dc, 8, y, sw - 9, y + card_h, 6, C_BASE);
        draw_drive_icon(dc, 14, y + 6, C_OVERLAY0);
        ui_draw_ellipsis(dc, 34, y + 5, sw - 46, "Windows drive (off)", C_OVERLAY1);
        int bx = 14, by = y + card_h - 26, bw = sw - 28, bh = 22;
        ui_btn_add(g_side_btns, &g_nside_btns, 32, bx, by, bw, bh, ID_WIN_DRIVE_ON, "Turn on", 1,
                   0);
        int idx = g_nside_btns - 1;
        int hov = (idx == g_hover_side);
        round_fill(dc, bx, by, bx + bw, by + bh, 5, hov ? C_BLUE : C_BLUE_DIM);
        int tw = 7 * g_char_w;
        SetTextColor(dc, hov ? C_CRUST : C_TEXT);
        TextOutA(dc, bx + (bw - tw) / 2, by + (bh - g_char_h) / 2, "Turn on", 7);
    }
}

static void draw_file_list(HDC dc)
{
    int lx = sidebar_w(), rx = list_right_edge();
    int ltop = list_top(), lbot = list_bottom();
    int vis = visible_rows();
    int need_sb = g_nvis > vis;
    int list_r = rx - (need_sb ? SCROLL_W : 0);
    int col_size = list_r - 86;

    int col_type = list_r - 152;
    if (col_type < lx + 170) {
        col_type = list_r;
    }

    if (col_size < lx + 120) {
        col_size = list_r;
    }

    /* Column header */
    fill_r(dc, lx, HEADER_H, rx, ltop, C_BASE);
    fill_r(dc, lx, ltop - 1, rx, ltop, C_SURFACE0);
    g_col_name.left = lx;
    g_col_name.top = HEADER_H;
    g_col_name.right = col_type;
    g_col_name.bottom = ltop;
    g_col_type.left = col_type;
    g_col_type.top = HEADER_H;
    g_col_type.right = col_size;
    g_col_type.bottom = ltop;
    g_col_size.left = col_size;
    g_col_size.top = HEADER_H;
    g_col_size.right = list_r;
    g_col_size.bottom = ltop;

    int chy = HEADER_H + (COL_HDR_H - g_char_h) / 2;
    SetTextColor(dc, g_sort_col == SORT_NAME ? C_BLUE
                                             : (g_hover_col == SORT_NAME ? C_TEXT : C_OVERLAY1));
    TextOutA(dc, lx + 38, chy, "Name", 4);

    if (g_sort_col == SORT_NAME) {
        draw_sort_arrow(dc, lx + 38 + ui_text_w(dc, "Name", g_char_w) + 8, HEADER_H + COL_HDR_H / 2,
                        g_sort_desc, C_BLUE);
    }

    if (col_type < list_r) {
        SetTextColor(dc, g_sort_col == SORT_TYPE
                             ? C_BLUE
                             : (g_hover_col == SORT_TYPE ? C_TEXT : C_OVERLAY1));
        TextOutA(dc, col_type, chy, "Type", 4);

        if (g_sort_col == SORT_TYPE) {
            draw_sort_arrow(dc, col_type + ui_text_w(dc, "Type", g_char_w) + 8,
                            HEADER_H + COL_HDR_H / 2, g_sort_desc, C_BLUE);
        }
    }

    if (col_size < list_r) {
        int sx = list_r - 14 - (g_sort_col == SORT_SIZE ? 12 : 0);
        ui_draw_right(dc, sx, chy, col_size, "Size",
                      g_sort_col == SORT_SIZE ? C_BLUE
                                              : (g_hover_col == SORT_SIZE ? C_TEXT : C_OVERLAY1));

        if (g_sort_col == SORT_SIZE) {
            draw_sort_arrow(dc, list_r - 18, HEADER_H + COL_HDR_H / 2, g_sort_desc, C_BLUE);
        }
    }

    /* Rows */
    fill_r(dc, lx, ltop, list_r, lbot, C_BASE);

    if (g_nvis == 0) {
        const char *msg = g_filter[0] ? "No matching items" : "Empty folder";
        RECT er = {lx, ltop + 28, list_r, ltop + 56};
        ui_draw_center(dc, &er, g_char_h, msg, C_OVERLAY0);
    } else {
        for (int r = 0; r < vis && g_scroll + r < g_nvis; r++) {
            int vidx = g_scroll + r;
            const Entry *e = &g_entries[g_vis_idx[vidx]];
            int y = ltop + r * ROW_H;
            int ty = y + (ROW_H - g_char_h) / 2;
            int cut = is_clip_cut_name(e->name);

            if (is_row_selected(vidx)) {
                round_fill(dc, lx + 6, y + 2, list_r - 6, y + ROW_H - 2, 6, C_SURFACE1);
                round_fill(dc, lx + 6, y + 6, lx + 9, y + ROW_H - 6, 1,
                           vidx == g_sel ? C_BLUE : C_LAVENDER);
            } else if (vidx == g_hover_row) {
                round_fill(dc, lx + 6, y + 2, list_r - 6, y + ROW_H - 2, 6, C_SURFACE0);
            }

            if (e->is_dir) {
                draw_folder_icon(dc, lx + 16, y + 8);
            } else {
                draw_file_icon(dc, lx + 16, y + 8, e->name);
            }

            int name_r = (col_type < list_r ? col_type : list_r) - 10;
            COLORREF nc = cut ? C_OVERLAY0 : (e->is_dir ? C_YELLOW : C_TEXT);
            ui_draw_ellipsis(dc, lx + 38, ty, name_r - (lx + 38), e->name, nc);

            if (col_type < list_r) {
                char tl[16];
                entry_type_label(e, tl);
                ui_draw_ellipsis(dc, col_type, ty,
                                 (col_size < list_r ? col_size : list_r) - col_type - 8, tl,
                                 cut ? C_OVERLAY0 : C_OVERLAY1);
            }

            if (col_size < list_r && !e->is_dir) {
                ui_draw_right(dc, list_r - 14, ty, col_size, e->size_s,
                              cut ? C_OVERLAY0 : C_SUBTEXT);
            }
        }
    }

    if (need_sb) {
        RECT tr = {list_r, ltop + 2, rx, lbot - 2};
        fill_r(dc, list_r, ltop, rx, lbot, C_BASE);
        ui_draw_scrollbar(dc, &tr, g_nvis, vis, g_scroll, g_sb_drag, NULL);
    }
}

static void draw_preview(HDC dc)
{
    int x0 = list_right_edge(), x1 = g_cw, y0 = HEADER_H, y1 = list_bottom();
    g_ninsp_btns = 0;

    if (x0 >= x1) {
        return;
    }

    fill_r(dc, x0, y0, x1, y1, C_MANTLE);
    fill_r(dc, x0, y0, x0 + (g_split_drag || g_hover_split ? 2 : 1), y1,
           g_split_drag ? C_BLUE : (g_hover_split ? C_SURFACE2 : C_SURFACE0));

    int px = x0 + 16, py = y0 + 14, pw = (x1 - x0) - 32;

    if (pw < 120) {
        return;
    }

    int sc = sel_count();
    if (sc > 1) {
        int sd = 0, sf = 0;
        U64 sbytes = 0;
        for (int i = 0; i < g_nvis; i++) {
            if (!g_sel_flags[i]) {
                continue;
            }

            const Entry *se = &g_entries[g_vis_idx[i]];
            if (se->is_dir) {
                sd++;
            } else {
                sf++;
                sbytes += se->size;
            }
        }
        char hdr[48], meta[96], sz[32];
        sfmt(hdr, sizeof hdr, "%d items selected", sc);
        SelectObject(dc, g_font_bold);
        ui_draw_ellipsis(dc, px, py, pw, hdr, C_TEXT);
        SelectObject(dc, g_font);
        py += g_char_h + 8;

        if (sf > 0) {
            fmt_size(sbytes, sz, sizeof sz);
            sfmt(meta, sizeof meta, "%d folder%s, %d file%s (%s)", sd, sd == 1 ? "" : "s", sf,
                 sf == 1 ? "" : "s", sz);
        } else {
            sfmt(meta, sizeof meta, "%d folder%s", sd, sd == 1 ? "" : "s");
        }

        ui_draw_ellipsis(dc, px, py, pw, meta, C_SUBTEXT);
        py += g_char_h + 14;

        int bx = px;
        int cw = ui_text_w(dc, "Copy", g_char_w) + 16;
        ui_btn_add(g_insp_btns, &g_ninsp_btns, 8, bx, py, cw, 28, ID_COPY, "Copy", 1, 1);
        bx += cw + 6;

        int xw = ui_text_w(dc, "Cut", g_char_w) + 16;
        if (bx + xw <= px + pw) {
            ui_btn_add(g_insp_btns, &g_ninsp_btns, 8, bx, py, xw, 28, ID_CUT, "Cut", 1, 0);
            bx += xw + 6;
        }

        py += 34;
        bx = px;
        int mw = ui_text_w(dc, "Move", g_char_w) + 16;
        ui_btn_add(g_insp_btns, &g_ninsp_btns, 8, bx, py, mw, 26, ID_MOVE_TO, "Move", 1, 0);
        bx += mw + 6;

        int ctw = ui_text_w(dc, "Copy to", g_char_w) + 16;
        if (bx + ctw <= px + pw) {
            ui_btn_add(g_insp_btns, &g_ninsp_btns, 8, bx, py, ctw, 26, ID_COPY_TO, "Copy to", 1, 0);
            bx += ctw + 6;
        }

        int dw = ui_text_w(dc, "Delete", g_char_w) + 16;
        if (bx + dw <= px + pw) {
            ui_btn_add(g_insp_btns, &g_ninsp_btns, 8, bx, py, dw, 26, ID_DELETE, "Delete", 1, 0);
        }

        for (int i = 0; i < g_ninsp_btns; i++) {
            const UiBtn *b = &g_insp_btns[i];
            int hov = (i == g_hover_insp);

            if (b->active) {
                round_fill(dc, b->r.left, b->r.top, b->r.right, b->r.bottom, 6,
                           hov ? C_LAVENDER : C_BLUE);
                SelectObject(dc, g_font_bold);
                ui_draw_center(dc, &b->r, g_char_h, b->label, C_CRUST);
                SelectObject(dc, g_font);
            } else if (b->id == ID_DELETE) {
                round_fill(dc, b->r.left, b->r.top, b->r.right, b->r.bottom, 6,
                           hov ? C_RED : C_SURFACE0);
                ui_draw_center(dc, &b->r, g_char_h, b->label, hov ? C_CRUST : C_RED);
            } else {
                round_fill(dc, b->r.left, b->r.top, b->r.right, b->r.bottom, 6,
                           hov ? C_SURFACE1 : C_SURFACE0);
                ui_draw_center(dc, &b->r, g_char_h, b->label, C_TEXT);
            }
        }
        return;
    }

    const Entry *e = sel_entry();
    if (!e) {
        RECT er = {px, y0 + 40, x1 - 16, y0 + 68};
        ui_draw_center(dc, &er, g_char_h, "No selection", C_OVERLAY0);
        return;
    }

    /* 1. Visual preview frame at top (images, folder card, or text/hex) */
    int frame_h = 0;

    if (g_prev_is_img) {
        frame_h = (y1 - y0) > 420 ? 220 : 150;
        if (frame_h > y1 - py - 170) {
            frame_h = y1 - py - 170;
        }

        if (frame_h >= 72) {
            round_r(dc, px, py, px + pw, py + frame_h, 8, C_CRUST, C_SURFACE0);

            if (g_thumb_px && g_thumb_w > 0 && g_thumb_h > 0) {
                int dw = g_thumb_w, dh = g_thumb_h;

                int avail_w = pw - 16, avail_h = frame_h - 16;
                if (dw > avail_w || dh > avail_h) {
                    /* Clip-center if pane narrower than thumbnail */
                    if (dw > avail_w) {
                        dw = avail_w;
                    }

                    if (dh > avail_h) {
                        dh = avail_h;
                    }
                }

                int dx = px + (pw - dw) / 2;
                int dy = py + (frame_h - dh) / 2;
                int sx = (g_thumb_w - dw) / 2;
                int sy = (g_thumb_h - dh) / 2;
                BITMAPINFO bmi;
                memset(&bmi, 0, sizeof bmi);
                bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bmi.bmiHeader.biWidth = g_thumb_w;
                bmi.bmiHeader.biHeight = -g_thumb_h;
                bmi.bmiHeader.biPlanes = 1;
                bmi.bmiHeader.biBitCount = 32;
                bmi.bmiHeader.biCompression = BI_RGB;
                SetDIBitsToDevice(dc, dx, dy, (DWORD)dw, (DWORD)dh, sx, sy, 0, (UINT)g_thumb_h,
                                  g_thumb_px, &bmi, DIB_RGB_COLORS);
            } else {
                RECT tr = {px + 8, py, px + pw - 8, py + frame_h};
                ui_draw_center(dc, &tr, g_char_h, g_thumb_err[0] ? g_thumb_err : "No preview",
                               C_OVERLAY1);
            }

            py += frame_h + 14;
        }
    } else if (e->is_dir) {
        frame_h = 92;
        round_r(dc, px, py, px + pw, py + frame_h, 8, C_CRUST, C_SURFACE0);
        int fx = px + pw / 2 - 22, fy = py + 24;
        round_fill(dc, fx, fy, fx + 18, fy + 10, 3, C_PEACH);
        round_fill(dc, fx, fy + 6, fx + 44, fy + 38, 5, C_YELLOW);
        round_fill(dc, fx + 2, fy + 12, fx + 42, fy + 36, 4, C_PEACH);
        py += frame_h + 14;
    }

    /* 2. Identity: bold filename + type pill */
    int fk = file_kind(e->name, e->is_dir);
    COLORREF tc = kind_color(fk), td = kind_dim(fk);
    char tlbl[16];
    entry_type_label(e, tlbl);

    int pill_w = ui_text_w(dc, tlbl, g_char_w) + 14;
    if (pill_w < 38) {
        pill_w = 38;
    }

    RECT pr = {px + pw - pill_w, py - 2, px + pw, py + g_char_h + 4};
    round_r(dc, pr.left, pr.top, pr.right, pr.bottom, 5, td, tc);
    ui_draw_center(dc, &pr, g_char_h, tlbl, tc);

    SelectObject(dc, g_font_bold);
    ui_draw_ellipsis(dc, px, py, pr.left - px - 8, e->name, e->is_dir ? C_YELLOW : C_TEXT);
    SelectObject(dc, g_font);
    py += g_char_h + 10;

    /* 3. Clean metadata */
    char info[96], sz[32];

    if (e->is_dir) {
        sfmt(info, sizeof info, "%d folder%s, %d file%s%s", g_prev_dir_dirs,
             g_prev_dir_dirs == 1 ? "" : "s", g_prev_dir_files, g_prev_dir_files == 1 ? "" : "s",
             g_prev_dir_capped ? "+" : "");
        ui_draw_ellipsis(dc, px, py, pw, info, C_SUBTEXT);
        py += g_char_h + 4;
    } else {
        fmt_size(e->size, sz, sizeof sz);

        if (g_prev_is_img && g_thumb_src_w > 0) {
            sfmt(info, sizeof info, "%s  -  %d x %d", sz, g_thumb_src_w, g_thumb_src_h);
        } else {
            scpy(info, sz, sizeof info);
        }

        ui_draw_ellipsis(dc, px, py, pw, info, C_SUBTEXT);
        py += g_char_h + 4;
    }

    /* 4. Clean contextual action bar */
    py += 6;
    int bx = px, bh = 28;
    const char *open_lbl =
        e->is_dir ? "Open"
                  : (is_exe_name(e->name)
                         ? "Run"
                         : (is_image_name(e->name) ? "View"
                                                   : (is_video_name(e->name) ? "Play" : "Open")));
    int ow = ui_text_w(dc, open_lbl, g_char_w) + 22;
    ui_btn_add(g_insp_btns, &g_ninsp_btns, 8, bx, py, ow, bh, ID_OPEN, open_lbl, 1, 1);
    bx += ow + 6;

    if (!e->is_dir && (is_exe_name(e->name) || is_image_name(e->name) || is_video_name(e->name))) {
        int ew = ui_text_w(dc, "Edit", g_char_w) + 16;
        if (bx + ew <= px + pw) {
            ui_btn_add(g_insp_btns, &g_ninsp_btns, 8, bx, py, ew, bh, ID_EDIT, "Edit", 1, 0);
            bx += ew + 6;
        }
    }

    int rw = ui_text_w(dc, "Rename", g_char_w) + 16;
    if (bx + rw <= px + pw) {
        ui_btn_add(g_insp_btns, &g_ninsp_btns, 8, bx, py, rw, bh, ID_RENAME, "Rename", 1, 0);
        bx += rw + 6;
    }

    py += bh + 6;

    bx = px;
    int mw = ui_text_w(dc, "Move", g_char_w) + 16;
    ui_btn_add(g_insp_btns, &g_ninsp_btns, 8, bx, py, mw, 26, ID_MOVE_TO, "Move", 1, 0);
    bx += mw + 6;

    int cw = ui_text_w(dc, "Copy", g_char_w) + 16;
    if (bx + cw <= px + pw) {
        ui_btn_add(g_insp_btns, &g_ninsp_btns, 8, bx, py, cw, 26, ID_COPY_TO, "Copy", 1, 0);
        bx += cw + 6;
    }

    int dw = ui_text_w(dc, "Delete", g_char_w) + 16;
    if (bx + dw <= px + pw) {
        ui_btn_add(g_insp_btns, &g_ninsp_btns, 8, bx, py, dw, 26, ID_DELETE, "Delete", 1, 0);
    }

    for (int i = 0; i < g_ninsp_btns; i++) {
        const UiBtn *b = &g_insp_btns[i];
        int hov = (i == g_hover_insp);

        if (b->active) {
            COLORREF bg = is_exe_name(e->name) ? C_GREEN : (hov ? C_LAVENDER : C_BLUE);
            round_fill(dc, b->r.left, b->r.top, b->r.right, b->r.bottom, 6, bg);
            SelectObject(dc, g_font_bold);
            ui_draw_center(dc, &b->r, g_char_h, b->label, C_CRUST);
            SelectObject(dc, g_font);
        } else if (b->id == ID_DELETE) {
            COLORREF bg = hov ? C_RED : C_SURFACE0;
            round_fill(dc, b->r.left, b->r.top, b->r.right, b->r.bottom, 6, bg);
            ui_draw_center(dc, &b->r, g_char_h, b->label, hov ? C_CRUST : C_RED);
        } else {
            round_fill(dc, b->r.left, b->r.top, b->r.right, b->r.bottom, 6,
                       hov ? C_SURFACE1 : C_SURFACE0);
            ui_draw_center(dc, &b->r, g_char_h, b->label, C_TEXT);
        }
    }
    py += 36;

    /* 5. Text / Hex preview box for non-image files */
    if (e->is_dir || g_prev_is_img) {
        return;
    }

    int box_y1 = y1 - 12;
    if (box_y1 - py < 48) {
        return;
    }

    round_r(dc, px, py, px + pw, box_y1, 8, C_CRUST, C_SURFACE0);

    if (g_prev_err || g_prev_len == 0) {
        RECT tr = {px + 8, py, px + pw - 8, box_y1};
        ui_draw_center(dc, &tr, g_char_h, g_prev_err ? "Cannot read file" : "Empty file",
                       C_OVERLAY1);
        return;
    }

    int tx = px + 8, ty = py + 8, text_w = pw - 16;

    if (g_prev_binary) {
        static const char hx[] = "0123456789ABCDEF";
        int bpr = text_w >= 320 ? 8 : 4;

        DWORD off0 = (DWORD)g_prev_scroll * (DWORD)bpr;
        if (off0 >= g_prev_len) {
            g_prev_scroll = (int)((g_prev_len - 1) / (DWORD)bpr);
            off0 = (DWORD)g_prev_scroll * (DWORD)bpr;
        }

        for (DWORD off = off0; off < g_prev_len && ty + g_char_h <= box_y1 - 6; off += (DWORD)bpr) {
            char line[80];
            int k = wsprintfA(line, "%04X  ", (unsigned)off);
            for (int i = 0; i < bpr; i++) {
                if (off + (DWORD)i < g_prev_len) {
                    BYTE b = g_prev_buf[off + i];
                    line[k++] = hx[b >> 4];
                    line[k++] = hx[b & 15];
                } else {
                    line[k++] = ' ';
                    line[k++] = ' ';
                }

                line[k++] = ' ';
            }
            line[k++] = ' ';
            for (int i = 0; i < bpr && off + (DWORD)i < g_prev_len; i++) {
                BYTE b = g_prev_buf[off + i];
                line[k++] = (b >= 32 && b < 127) ? (char)b : '.';
            }
            line[k] = 0;
            ui_draw_ellipsis(dc, tx, ty, text_w, line, C_SUBTEXT);
            ty += g_char_h + 1;
        }
    } else {
        DWORD i = 0;
        int lno = 1;
        while (i < g_prev_len && lno <= g_prev_scroll) {
            if (g_prev_buf[i++] == '\n') {
                lno++;
            }
        }

        if (i >= g_prev_len && g_prev_scroll > 0) {
            g_prev_scroll = lno > 1 ? lno - 2 : 0;
            i = 0;
            lno = 1;
            while (i < g_prev_len && lno <= g_prev_scroll) {
                if (g_prev_buf[i++] == '\n') {
                    lno++;
                }
            }
        }

        int gw = 26;
        while (i < g_prev_len && ty + g_char_h <= box_y1 - 6) {
            char line[160], lnum[12];
            int k = 0;
            while (i < g_prev_len && k < (int)sizeof(line) - 1) {
                char c = (char)g_prev_buf[i++];
                if (c == '\r') {
                    continue;
                }

                if (c == '\n') {
                    break;
                }

                if (c == '\t') {
                    int sp = 4 - (k & 3);
                    while (sp-- && k < (int)sizeof(line) - 1) {
                        line[k++] = ' ';
                    }
                } else {
                    line[k++] = (c >= 32 && c < 127) ? c : '.';
                }
            }
            while (i < g_prev_len && k == (int)sizeof(line) - 1) {
                if (g_prev_buf[i++] == '\n') {
                    break;
                }
            }
            line[k] = 0;
            wsprintfA(lnum, "%d", lno++);
            ui_draw_right(dc, tx + gw - 6, ty, tx, lnum, C_OVERLAY0);
            ui_draw_ellipsis(dc, tx + gw, ty, text_w - gw, line, C_TEXT);
            ty += g_char_h + 1;
        }
    }
}

static void draw_status_bar(HDC dc)
{
    int sy = list_bottom();
    fill_r(dc, 0, sy, g_cw, g_ch, C_MANTLE);
    fill_r(dc, 0, sy, g_cw, sy + 1, C_SURFACE0);
    int ty = sy + (STATUS_H - g_char_h) / 2;

    int rlimit = g_cw - 14;

    if (g_has_disk_info && g_disk_total > 0) {
        char fsz[32], sright[64];
        fmt_size(g_disk_free, fsz, sizeof fsz);
        sfmt(sright, sizeof sright, "%s free", fsz);
        int rw = ui_text_w(dc, sright, g_char_w);
        ui_draw_right(dc, g_cw - 14, ty, g_cw - 14 - rw - 4, sright, C_OVERLAY1);
        rlimit = g_cw - 14 - rw - 16;
    }

    char sleft[200];
    int sc = sel_count();

    if (g_filter[0]) {
        sfmt(sleft, sizeof sleft, "%d of %d items", g_nvis, g_nentries);
    } else {
        sfmt(sleft, sizeof sleft, "%d folder%s, %d file%s", g_ndirs, g_ndirs == 1 ? "" : "s",
             g_nfiles, g_nfiles == 1 ? "" : "s");
    }

    if (sc > 1) {
        char sb[32];
        sfmt(sb, sizeof sb, " (%d selected)", sc);
        scat(sleft, sb, sizeof sleft);
    }

    if (g_status_msg[0]) {
        scat(sleft, "   -   ", sizeof sleft);
        scat(sleft, g_status_msg, sizeof sleft);
    }

    ui_draw_ellipsis(dc, 14, ty, rlimit - 14, sleft, C_SUBTEXT);
}

static void draw_menu(HDC dc)
{
    if (!g_menu_open || g_nmenu_items <= 0) {
        return;
    }

    round_fill(dc, g_menu_x + 3, g_menu_y + 3, g_menu_x + g_menu_w + 3, g_menu_y + g_menu_h + 3, 8,
               C_CRUST);
    round_r(dc, g_menu_x, g_menu_y, g_menu_x + g_menu_w, g_menu_y + g_menu_h, 8, C_MANTLE,
            C_SURFACE2);
    for (int i = 0; i < g_nmenu_items; i++) {
        const MenuItem *it = &g_menu_items[i];
        int iy = g_menu_y + 5 + i * 26;

        int hov = (i == g_menu_hover) && it->enabled;
        if (hov) {
            round_fill(dc, g_menu_x + 5, iy, g_menu_x + g_menu_w - 5, iy + 24, 5,
                       it->danger ? C_RED : C_SURFACE1);
        }

        COLORREF fg = !it->enabled ? C_OVERLAY0
                                   : (hov && it->danger ? C_CRUST : (it->danger ? C_RED : C_TEXT));
        ui_draw_ellipsis(dc, g_menu_x + 14, iy + (24 - g_char_h) / 2, g_menu_w - 28, it->label, fg);
    }
}

static void draw_dialog(HDC dc)
{
    g_ndlg_btns = 0;

    if (g_dlg_mode == DLG_NONE) {
        return;
    }

    int dw = (g_dlg_mode == DLG_PICK) ? 430 : 390;
    int dh = (g_dlg_mode == DLG_PICK) ? 350 : (g_dlg_mode == DLG_DELETE ? 136 : 154);

    if (dw > g_cw - 24) {
        dw = g_cw - 24;
    }

    if (dh > g_ch - 24) {
        dh = g_ch - 24;
    }

    int x0 = (g_cw - dw) / 2, y0 = (g_ch - dh) / 2;
    g_dlg_card.left = x0;
    g_dlg_card.top = y0;
    g_dlg_card.right = x0 + dw;
    g_dlg_card.bottom = y0 + dh;

    /* Shadow + elevated modal card */
    round_fill(dc, x0 + 6, y0 + 8, x0 + dw + 6, y0 + dh + 8, 10, C_CRUST);
    round_r(dc, x0, y0, x0 + dw, y0 + dh, 10, C_MANTLE, C_SURFACE2);

    int px = x0 + 20, py = y0 + 18, pw = dw - 40;
    char title[96], sub[320];

    if (g_dlg_mode == DLG_NEWDIR) {
        scpy(title, "New Folder", sizeof title);
        sfmt(sub, sizeof sub, "In %s", g_dir);
    } else if (g_dlg_mode == DLG_NEWFILE) {
        scpy(title, "New File", sizeof title);
        sfmt(sub, sizeof sub, "In %s", g_dir);
    } else if (g_dlg_mode == DLG_RENAME) {
        scpy(title, "Rename", sizeof title);
        sfmt(sub, sizeof sub, "Current: %s", g_edit_orig);
    } else if (g_dlg_mode == DLG_DELETE) {
        int sc = sel_count();
        if (sc > 1) {
            int sd = 0, sf = 0;
            for (int i = 0; i < g_nvis; i++) {
                if (!g_sel_flags[i]) {
                    continue;
                }

                if (g_entries[g_vis_idx[i]].is_dir) {
                    sd++;
                } else {
                    sf++;
                }
            }
            sfmt(title, sizeof title, "Delete %d items?", sc);
            sfmt(sub, sizeof sub, "%d folder%s, %d file%s (including folder contents)", sd,
                 sd == 1 ? "" : "s", sf, sf == 1 ? "" : "s");
        } else {
            const Entry *e = sel_entry();
            sfmt(title, sizeof title, "Delete %s?", (e && e->is_dir) ? "Folder" : "File");
            scpy(sub, e ? e->name : "", sizeof sub);
        }
    } else {
        if (g_pick_count > 1) {
            sfmt(title, sizeof title, "%s %d items", g_pick_move ? "Move" : "Copy", g_pick_count);
        } else {
            sfmt(title, sizeof title, "%s \"%s\"", g_pick_move ? "Move" : "Copy", g_pick_names[0]);
        }

        scpy(sub, g_pick_dir, sizeof sub);
    }

    SelectObject(dc, g_font_bold);
    ui_draw_ellipsis(dc, px, py, pw, title, C_TEXT);
    SelectObject(dc, g_font);
    py += g_char_h + 6;
    ui_draw_ellipsis(dc, px, py, pw, sub, C_OVERLAY1);
    py += g_char_h + 12;

    if (g_dlg_mode == DLG_NEWDIR || g_dlg_mode == DLG_NEWFILE || g_dlg_mode == DLG_RENAME) {
        g_dlg_input.left = px;
        g_dlg_input.top = py;
        g_dlg_input.right = px + pw;
        g_dlg_input.bottom = py + 32;
        draw_text_input(dc, &g_dlg_input, 1, C_CRUST);
    } else if (g_dlg_mode == DLG_PICK) {
        /* Drive switcher + Up button */
        int dx = px;
        for (int i = 0; i < g_ndrives && i < 6; i++) {
            char dl[4] = {g_drives[i].letter, ':', 0, 0};
            int act = ch_up(g_pick_dir[0]) == ch_up(g_drives[i].letter);
            ui_btn_add(g_dlg_btns, &g_ndlg_btns, 12, dx, py, 36, 24, ID_PICK_DRV0 + i, dl, 1, act);
            dx += 40;
        }
        int up_w = 42;
        ui_btn_add(g_dlg_btns, &g_ndlg_btns, 12, px + pw - up_w, py, up_w, 24, ID_PICK_UP, "Up",
                   !is_root_dir(g_pick_dir), 0);
        py += 32;

        /* Folder list box */
        int list_bot = y0 + dh - 56;
        g_pick_list_r.left = px;
        g_pick_list_r.top = py;
        g_pick_list_r.right = px + pw;
        g_pick_list_r.bottom = list_bot;
        round_r(dc, px, py, px + pw, list_bot, 6, C_CRUST, C_SURFACE0);

        int pvis = (list_bot - py - 8) / 26;
        if (pvis < 1) {
            pvis = 1;
        }

        if (g_pick_scroll > g_npick_dirs - pvis) {
            g_pick_scroll = g_npick_dirs - pvis;
        }

        if (g_pick_scroll < 0) {
            g_pick_scroll = 0;
        }

        if (g_npick_dirs == 0) {
            RECT er = {px + 8, py, px + pw - 8, list_bot};
            ui_draw_center(dc, &er, g_char_h, "No subfolders", C_OVERLAY0);
        } else {
            for (int r = 0; r < pvis && g_pick_scroll + r < g_npick_dirs; r++) {
                int idx = g_pick_scroll + r;
                int ry = py + 4 + r * 26;

                if (idx == g_pick_sel) {
                    round_fill(dc, px + 4, ry, px + pw - 4, ry + 24, 5, C_SURFACE1);
                } else if (idx == g_pick_hover) {
                    round_fill(dc, px + 4, ry, px + pw - 4, ry + 24, 5, C_SURFACE0);
                }

                draw_folder_icon(dc, px + 10, ry + 5);
                ui_draw_ellipsis(dc, px + 32, ry + (24 - g_char_h) / 2, pw - 44, g_pick_dirs[idx],
                                 C_YELLOW);
            }
        }
    }

    /* Footer Cancel + Primary OK button */
    const char *ok_lbl = g_dlg_mode == DLG_DELETE   ? "Delete"
                         : g_dlg_mode == DLG_RENAME ? "Rename"
                         : g_dlg_mode == DLG_PICK   ? (g_pick_move ? "Move Here" : "Copy Here")
                                                    : "Create";
    int ok_w = ui_text_w(dc, ok_lbl, g_char_w) + 26;
    int can_w = ui_text_w(dc, "Cancel", g_char_w) + 22;
    int by = y0 + dh - 44;
    ui_btn_add(g_dlg_btns, &g_ndlg_btns, 12, x0 + dw - 20 - ok_w, by, ok_w, 28, ID_DLG_OK, ok_lbl,
               1, 1);
    ui_btn_add(g_dlg_btns, &g_ndlg_btns, 12, x0 + dw - 28 - ok_w - can_w, by, can_w, 28,
               ID_DLG_CANCEL, "Cancel", 1, 0);

    for (int i = 0; i < g_ndlg_btns; i++) {
        const UiBtn *b = &g_dlg_btns[i];
        int hov = (i == g_hover_dlg) && b->enabled;

        if (b->id == ID_DLG_OK) {
            COLORREF bg = (g_dlg_mode == DLG_DELETE) ? C_RED : (hov ? C_LAVENDER : C_BLUE);
            round_fill(dc, b->r.left, b->r.top, b->r.right, b->r.bottom, 6, bg);
            SelectObject(dc, g_font_bold);
            ui_draw_center(dc, &b->r, g_char_h, b->label, C_CRUST);
            SelectObject(dc, g_font);
        } else {
            COLORREF bg = b->active ? C_BLUE : (hov ? C_SURFACE1 : C_SURFACE0);
            COLORREF fg = !b->enabled ? C_OVERLAY0 : (b->active ? C_CRUST : C_TEXT);
            round_fill(dc, b->r.left, b->r.top, b->r.right, b->r.bottom, 6, bg);
            ui_draw_center(dc, &b->r, g_char_h, b->label, fg);
        }
    }
}

static HDC bb_get(HDC ref)
{
    if (g_bb_dc && g_bb_w == g_cw && g_bb_h == g_ch) {
        return g_bb_dc;
    }

    bb_free();

    if (g_cw <= 0 || g_ch <= 0 || !(g_bb_dc = CreateCompatibleDC(ref))) {
        return NULL;
    }

    if (!(g_bb_bmp = CreateCompatibleBitmap(ref, g_cw, g_ch))) {
        DeleteDC(g_bb_dc);
        g_bb_dc = NULL;
        return NULL;
    }

    g_bb_old_bmp = SelectObject(g_bb_dc, g_bb_bmp);
    g_bb_old_font = SelectObject(g_bb_dc, g_font);
    SetBkMode(g_bb_dc, TRANSPARENT);
    g_bb_w = g_cw;
    g_bb_h = g_ch;
    return g_bb_dc;
}

void paint(HDC dst, const RECT *rc)
{
    HDC dc = bb_get(dst);
    if (!dc) {
        return;
    }

    clamp_scroll();
    fill_r(dc, 0, 0, g_cw, g_ch, C_BASE);
    draw_header(dc);
    draw_sidebar(dc);
    draw_file_list(dc);
    draw_preview(dc);
    draw_status_bar(dc);

    if (g_menu_open) {
        draw_menu(dc);
    }

    if (g_dlg_mode != DLG_NONE) {
        draw_dialog(dc);
    }

    int bx0 = rc && rc->left > 0 ? rc->left : 0;
    int by0 = rc && rc->top > 0 ? rc->top : 0;
    int bx1 = rc && rc->right < g_cw ? rc->right : g_cw;

    int by1 = rc && rc->bottom < g_ch ? rc->bottom : g_ch;
    if (bx1 > bx0 && by1 > by0) {
        BitBlt(dst, bx0, by0, bx1 - bx0, by1 - by0, dc, bx0, by0, SRCCOPY);
    }
}

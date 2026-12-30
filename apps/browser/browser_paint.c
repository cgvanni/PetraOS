/* browser_paint.c -- drawing: toolbar, tabs, page, status line.
 */
#include "browser_int.h"

#define C_SKY       RGB(137, 220, 235)
#define C_AMBER     RGB(249, 226, 175)
#define C_ACCENT    C_BLUE
#define C_BG        C_BASE
#define C_L_BG      RGB(247, 248, 251)
#define C_L_TEXT    RGB(30, 32, 48)
#define C_L_SUB     RGB(92, 95, 119)
#define C_L_LINK    RGB(30, 102, 245)
#define C_L_SURFACE RGB(230, 233, 239)
#define C_L_BORDER  RGB(204, 208, 218)

static __inline void set_rc(RECT *r, int l, int t, int ri, int b)
{
    r->left = l;
    r->top = t;
    r->right = ri;
    r->bottom = b;
}

static __inline void fill_rc(HDC dc, const RECT *r, COLORREF col)
{
    fill_r(dc, r->left, r->top, r->right, r->bottom, col);
}

static __inline void frame_rc(HDC dc, const RECT *r, COLORREF col)
{
    frame_r(dc, r->left, r->top, r->right, r->bottom, col);
}

static __inline void round_rc(HDC dc, const RECT *r, int rad, COLORREF fill, COLORREF border)
{
    round_r(dc, r->left, r->top, r->right, r->bottom, rad, fill, border);
}

DocFonts g_fonts;
int g_cw = 920, g_ch = 620;

/* ------------------------------------------------------------------ font setup */

void create_fonts(void)
{
    if (g_fonts.body) {
        DeleteObject(g_fonts.body);
    }

    if (g_fonts.bold) {
        DeleteObject(g_fonts.bold);
    }

    if (g_fonts.h1) {
        DeleteObject(g_fonts.h1);
    }

    if (g_fonts.h2) {
        DeleteObject(g_fonts.h2);
    }

    if (g_fonts.mono) {
        DeleteObject(g_fonts.mono);
    }

    if (g_fonts.small_f) {
        DeleteObject(g_fonts.small_f);
    }

    int bsz = g_zoom > 0 ? -20 : (g_zoom < 0 ? -12 : -15);
    int h1sz = g_zoom < 0 ? -18 : -24;
    int h2sz = g_zoom > 0 ? -22 : -18;
    int msz = g_zoom > 0 ? -18 : -14;
    int ssz = -12;

    g_fonts.body =
        CreateFontA(bsz, 0, 0, 0, FW_NORMAL, 0, 0, 0, 0, 0, 0, 0, VARIABLE_PITCH, "Segoe UI");
    g_fonts.bold =
        CreateFontA(bsz, 0, 0, 0, FW_BOLD, 0, 0, 0, 0, 0, 0, 0, VARIABLE_PITCH, "Segoe UI");
    g_fonts.h1 =
        CreateFontA(h1sz, 0, 0, 0, FW_BOLD, 0, 0, 0, 0, 0, 0, 0, VARIABLE_PITCH, "Segoe UI");
    g_fonts.h2 =
        CreateFontA(h2sz, 0, 0, 0, FW_BOLD, 0, 0, 0, 0, 0, 0, 0, VARIABLE_PITCH, "Segoe UI");
    g_fonts.mono =
        CreateFontA(msz, 0, 0, 0, FW_NORMAL, 0, 0, 0, 0, 0, 0, 0, FIXED_PITCH, "Consolas");
    g_fonts.small_f =
        CreateFontA(ssz, 0, 0, 0, FW_NORMAL, 0, 0, 0, 0, 0, 0, 0, VARIABLE_PITCH, "Segoe UI");

    bdoc_widths_reset();
    g_fonts.body_h = 18;
    g_fonts.h1_h = 26;
    g_fonts.h2_h = 22;
    g_fonts.mono_h = 17;
    g_fonts.small_h = 15;

    HDC dc = g_hwnd ? GetDC(g_hwnd) : CreateCompatibleDC(NULL);
    if (dc) {
        TEXTMETRICA tm;
        HGDIOBJ old = SelectObject(dc, g_fonts.body);

        if (GetTextMetricsA(dc, &tm) && tm.tmHeight > 0) {
            g_fonts.body_h = tm.tmHeight;
        }

        SelectObject(dc, g_fonts.h1);

        if (GetTextMetricsA(dc, &tm) && tm.tmHeight > 0) {
            g_fonts.h1_h = tm.tmHeight;
        }

        SelectObject(dc, g_fonts.h2);

        if (GetTextMetricsA(dc, &tm) && tm.tmHeight > 0) {
            g_fonts.h2_h = tm.tmHeight;
        }

        SelectObject(dc, g_fonts.mono);

        if (GetTextMetricsA(dc, &tm) && tm.tmHeight > 0) {
            g_fonts.mono_h = tm.tmHeight;
        }

        SelectObject(dc, g_fonts.small_f);

        if (GetTextMetricsA(dc, &tm) && tm.tmHeight > 0) {
            g_fonts.small_h = tm.tmHeight;
        }

        SelectObject(dc, old);

        if (g_hwnd) {
            ReleaseDC(g_hwnd, dc);
        } else {
            DeleteDC(dc);
        }
    }
}

/* ------------------------------------------------------------------ back buffer (32-bit DIB) */

void bb_free(void)
{
    if (g_bb_dc) {
        if (g_bb_old) {
            SelectObject(g_bb_dc, g_bb_old);
        }

        if (g_bb_bmp) {
            DeleteObject(g_bb_bmp);
        }

        DeleteDC(g_bb_dc);
    }

    g_bb_dc = NULL;
    g_bb_bmp = NULL;
    g_bb_old = NULL;
    g_bb_px = NULL;
    g_bb_w = g_bb_h = 0;
}

static HDC bb_get(HDC ref, int w, int h)
{
    if (w < 1 || h < 1) {
        return NULL;
    }

    if (g_bb_dc && g_bb_w == w && g_bb_h == h) {
        return g_bb_dc;
    }

    bb_free();

    g_bb_dc = CreateCompatibleDC(ref);
    if (!g_bb_dc) {
        return NULL;
    }

    BITMAPINFO bmi;
    memset(&bmi, 0, sizeof bmi);
    bmi.bmiHeader.biSize = sizeof bmi.bmiHeader;
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h; /* top-down 32-bit BGRX */
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void *bits = NULL;

    g_bb_bmp = CreateDIBSection(g_bb_dc, &bmi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!g_bb_bmp || !bits) {
        bb_free();
        return NULL;
    }

    g_bb_old = (HBITMAP)SelectObject(g_bb_dc, g_bb_bmp);
    g_bb_px = (unsigned int *)bits;
    g_bb_w = w;
    g_bb_h = h;
    g_dirty = DIRTY_ALL;
    return g_bb_dc;
}

/* Software bilinear downscale + alpha blend of 0xAARRGGBB image onto g_bb_px. */
static void blit_image_to_bb(const DocImage *im, int dx, int dy, int dw, int dh, int clip_y0,
                             int clip_y1)
{
    if (!g_bb_px || !im->px || im->w <= 0 || im->h <= 0 || dw <= 0 || dh <= 0) {
        return;
    }

    int x0 = dx < 0 ? 0 : dx;
    int x1 = dx + dw > g_bb_w ? g_bb_w : dx + dw;
    int y0 = dy < clip_y0 ? clip_y0 : dy;
    int y1 = dy + dh > clip_y1 ? clip_y1 : dy + dh;

    if (y0 < 0) {
        y0 = 0;
    }

    if (y1 > g_bb_h) {
        y1 = g_bb_h;
    }

    if (x0 >= x1 || y0 >= y1) {
        return;
    }

    unsigned int fx = (unsigned int)(((unsigned __int64)im->w << 16) / (unsigned __int64)dw);
    unsigned int fy = (unsigned int)(((unsigned __int64)im->h << 16) / (unsigned __int64)dh);

    for (int y = y0; y < y1; y++) {
        unsigned int sy16 = (unsigned int)(y - dy) * fy;
        int sy0 = (int)(sy16 >> 16);
        int sy1 = sy0 + 1 < im->h ? sy0 + 1 : im->h - 1;
        unsigned int wy = (sy16 >> 8) & 0xFF;

        if (sy0 >= im->h) {
            sy0 = im->h - 1;
        }

        const unsigned int *row0 = im->px + (size_t)sy0 * (size_t)im->w;
        const unsigned int *row1 = im->px + (size_t)sy1 * (size_t)im->w;
        unsigned int *dst = g_bb_px + (size_t)y * (size_t)g_bb_w;

        for (int x = x0; x < x1; x++) {
            unsigned int sx16 = (unsigned int)(x - dx) * fx;
            int sx0 = (int)(sx16 >> 16);
            int sx1 = sx0 + 1 < im->w ? sx0 + 1 : im->w - 1;
            unsigned int wx = (sx16 >> 8) & 0xFF;

            if (sx0 >= im->w) {
                sx0 = im->w - 1;
            }

            unsigned int p00 = row0[sx0], p10 = row0[sx1], p01 = row1[sx0], p11 = row1[sx1];
            unsigned int w00 = (256 - wx) * (256 - wy);
            unsigned int w10 = wx * (256 - wy);
            unsigned int w01 = (256 - wx) * wy;
            unsigned int w11 = wx * wy;
            unsigned int a = ((((p00 >> 24) & 0xFF) * w00 + ((p10 >> 24) & 0xFF) * w10 +
                               ((p01 >> 24) & 0xFF) * w01 + ((p11 >> 24) & 0xFF) * w11) >>
                              16);
            unsigned int r = ((((p00 >> 16) & 0xFF) * w00 + ((p10 >> 16) & 0xFF) * w10 +
                               ((p01 >> 16) & 0xFF) * w01 + ((p11 >> 16) & 0xFF) * w11) >>
                              16);
            unsigned int g = ((((p00 >> 8) & 0xFF) * w00 + ((p10 >> 8) & 0xFF) * w10 +
                               ((p01 >> 8) & 0xFF) * w01 + ((p11 >> 8) & 0xFF) * w11) >>
                              16);
            unsigned int b = (((p00 & 0xFF) * w00 + (p10 & 0xFF) * w10 + (p01 & 0xFF) * w01 +
                               (p11 & 0xFF) * w11) >>
                              16);

            if (!im->alpha || a >= 254) {
                dst[x] = (r << 16) | (g << 8) | b;
            } else if (a > 0) {
                unsigned int d = dst[x];
                unsigned int dr = (d >> 16) & 0xFF, dg = (d >> 8) & 0xFF, db = d & 0xFF;
                unsigned int ia = 255 - a;
                r = (r * a + dr * ia + 127) / 255;
                g = (g * a + dg * ia + 127) / 255;
                b = (b * a + db * ia + 127) / 255;
                dst[x] = (r << 16) | (g << 8) | b;
            }
        }
    }
}

/* ------------------------------------------------------------------ toolbar & UI layout */

static void layout_toolbar(void)
{
    BrowserTab *t = cur_tab();
    int y_off = (g_ntabs > 1) ? TABBAR_H : 0;
    int x = 8, y = y_off + 7, h = 30;
    g_nbtns = 0;

    static const struct {
        int id;
        const char *lbl;
        int w;
    } left_b[] = {{ID_BACK, "<", 28}, {ID_FWD, ">", 28}, {ID_RELOAD, "R", 28}, {ID_HOME, "H", 28}};
    for (int i = 0; i < 4; i++) {
        ToolBtn *b = &g_btns[g_nbtns++];
        b->id = left_b[i].id;
        set_rc(&b->r, x, y, x + left_b[i].w, y + h);
        scpy(b->label, left_b[i].lbl, sizeof b->label);
        b->active = 0;
        b->enabled = 1;

        if (b->id == ID_BACK) {
            b->enabled = (t && t->hist_pos > 0);
        }

        if (b->id == ID_FWD) {
            b->enabled = (t && t->hist_pos + 1 < t->hist_len);
        }

        if (b->id == ID_RELOAD && t && t->loading) {
            scpy(b->label, "X", sizeof b->label);
        }

        x += left_b[i].w + 4;
    }

    int right_w = 34 + 4 + 34 + 4 + 28 + 8; /* Go + Src + Theme */

    int rx = g_cw - right_w + 4;
    if (rx < x + 120) {
        rx = x + 120;
    }

    /* Security badge pill inside left of URL box */
    set_rc(&g_sec_rect, x + 2, y + 3, x + 56, y + h - 3);
    set_rc(&g_url_rect, x, y, rx - 6, y + h);

    ToolBtn *bgo = &g_btns[g_nbtns++];
    bgo->id = ID_GO;
    set_rc(&bgo->r, rx, y, rx + 34, y + h);
    scpy(bgo->label, "Go", sizeof bgo->label);
    bgo->enabled = 1;
    bgo->active = 0;
    rx += 38;

    ToolBtn *bsrc = &g_btns[g_nbtns++];
    bsrc->id = ID_SRC;
    set_rc(&bsrc->r, rx, y, rx + 34, y + h);
    scpy(bsrc->label, "Src", sizeof bsrc->label);
    bsrc->enabled = 1;
    bsrc->active = (t && t->view_src);
    rx += 38;

    ToolBtn *bth = &g_btns[g_nbtns++];
    bth->id = ID_THEME;
    set_rc(&bth->r, rx, y, rx + 28, y + h);
    scpy(bth->label, g_light_page ? "L" : "D", sizeof bth->label);
    bth->enabled = 1;
    bth->active = g_light_page;
}

/* ------------------------------------------------------------------ rendering */

static void draw_tabbar(HDC dc)
{
    if (g_ntabs <= 1) {
        return;
    }

    RECT bar = {0, 0, g_cw, TABBAR_H};
    fill_rc(dc, &bar, C_CRUST);

    int tw = (g_cw - 36) / g_ntabs;
    if (tw > 200) {
        tw = 200;
    }

    if (tw < 70) {
        tw = 70;
    }

    HGDIOBJ old = SelectObject(dc, g_fonts.small_f);
    SetBkMode(dc, TRANSPARENT);
    for (int i = 0; i < g_ntabs; i++) {
        RECT tr = {4 + i * tw, 3, 4 + (i + 1) * tw - 2, TABBAR_H};
        int act = (i == g_cur_tab);
        round_rc(dc, &tr, 5, act ? C_MANTLE : C_SURFACE0, act ? C_ACCENT : C_SURFACE1);
        SetTextColor(dc, act ? C_TEXT : C_SUBTEXT);
        const char *pt = tab_title(g_tabs[i]);
        const char *ttl =
            (pt && pt[0]) ? pt : (g_tabs[i]->cur_url[0] ? g_tabs[i]->cur_url : "New Tab");
        RECT lr = {tr.left + 7, tr.top + 3, tr.right - 20, tr.bottom - 2};
        DrawTextA(dc, ttl, -1, &lr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        RECT xr = {tr.right - 18, tr.top + 3, tr.right - 4, tr.bottom - 2};
        SetTextColor(dc, C_OVERLAY);
        DrawTextA(dc, "x", 1, &xr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }

    RECT plus = {4 + g_ntabs * tw + 2, 4, 4 + g_ntabs * tw + 26, TABBAR_H - 2};
    if (g_ntabs < MAX_TABS && plus.right < g_cw) {
        round_rc(dc, &plus, 5, C_SURFACE0, C_SURFACE1);
        SetTextColor(dc, C_TEXT);
        DrawTextA(dc, "+", 1, &plus, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }

    SelectObject(dc, old);
}

static void draw_toolbar(HDC dc)
{
    BrowserTab *t = cur_tab();
    draw_tabbar(dc);
    int y0 = (g_ntabs > 1) ? TABBAR_H : 0;
    RECT bar = {0, y0, g_cw, y0 + TOOLBAR_H};
    fill_rc(dc, &bar, C_MANTLE);
    RECT sep = {0, y0 + TOOLBAR_H - 1, g_cw, y0 + TOOLBAR_H};
    fill_rc(dc, &sep, C_SURFACE0);

    HGDIOBJ old = SelectObject(dc, g_fonts.bold);
    SetBkMode(dc, TRANSPARENT);
    for (int i = 0; i < g_nbtns; i++) {
        ToolBtn *b = &g_btns[i];
        COLORREF bg =
            b->active ? C_ACCENT : (i == g_hover_btn && b->enabled ? C_SURFACE1 : C_SURFACE0);
        COLORREF fg = !b->enabled ? C_OVERLAY : (b->active ? C_CRUST : C_TEXT);
        round_rc(dc, &b->r, 6, bg, b->active ? C_ACCENT : C_SURFACE1);
        SetTextColor(dc, fg);
        DrawTextA(dc, b->label, -1, &b->r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }

    /* Address bar */
    round_rc(dc, &g_url_rect, 6, C_CRUST, g_url_focus ? C_ACCENT : C_SURFACE1);

    /* Security badge */
    if (t) {
        const char *slbl = "HTTP";
        COLORREF sbg = C_SURFACE0, sfg = C_SUBTEXT;

        if (bnet_str_iprefix(t->cur_url, "about:")) {
            slbl = "ABOUT";
            sbg = RGB(45, 56, 84);
            sfg = C_ACCENT;
        } else if (t->is_https) {
            if (t->tls_info.verify_status == TLS_VERIFIED) {
                slbl = "HTTPS";
                sbg = RGB(36, 68, 48);
                sfg = C_GREEN;
            } else {
                slbl = "TLS";
                sbg = RGB(74, 62, 34);
                sfg = C_AMBER;
            }
        }

        round_rc(dc, &g_sec_rect, 4, sbg, sbg);
        SelectObject(dc, g_fonts.small_f);
        SetTextColor(dc, sfg);
        DrawTextA(dc, slbl, -1, &g_sec_rect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }

    if (t) {
        SelectObject(dc, g_fonts.body);
        int tx0 = g_sec_rect.right + 8;
        int tx_w = g_url_rect.right - tx0 - 8;
        int ty = g_url_rect.top + (g_url_rect.bottom - g_url_rect.top - g_fonts.body_h) / 2;

        /* Horizontal scroll of URL edit if longer than box */
        int cur_px = bdoc_measure_text(dc, g_fonts.body, t->url_edit, t->url_cur);
        int scroll_px = (cur_px > tx_w - 16) ? (cur_px - tx_w + 16) : 0;

        int sa = t->url_sel_a < t->url_sel_b ? t->url_sel_a : t->url_sel_b;

        int sb = t->url_sel_a < t->url_sel_b ? t->url_sel_b : t->url_sel_a;
        if (g_url_focus && sb > sa) {
            int x0 = tx0 + bdoc_measure_text(dc, g_fonts.body, t->url_edit, sa) - scroll_px;
            int x1 = tx0 + bdoc_measure_text(dc, g_fonts.body, t->url_edit, sb) - scroll_px;

            if (x0 < tx0) {
                x0 = tx0;
            }

            if (x1 > g_url_rect.right - 6) {
                x1 = g_url_rect.right - 6;
            }

            if (x1 > x0) {
                RECT sr = {x0, g_url_rect.top + 4, x1, g_url_rect.bottom - 4};
                fill_rc(dc, &sr, RGB(60, 82, 130));
            }
        }

        int sv = SaveDC(dc);
        IntersectClipRect(dc, tx0, g_url_rect.top + 2, g_url_rect.right - 6, g_url_rect.bottom - 2);
        SetTextColor(dc, C_TEXT);
        TextOutA(dc, tx0 - scroll_px, ty, t->url_edit, t->url_len);

        if (g_url_focus && sa == sb) {
            int cx = tx0 + cur_px - scroll_px;
            RECT cr = {cx, g_url_rect.top + 5, cx + 2, g_url_rect.bottom - 5};
            fill_rc(dc, &cr, C_ACCENT);
        }

        RestoreDC(dc, sv);
    }

    /* Loading progress bar */
    if (t && t->loading) {
        int pw = (g_cw * (t->load_pct > 5 ? t->load_pct : 15)) / 100;
        RECT pr = {0, y0 + TOOLBAR_H - 2, pw, y0 + TOOLBAR_H};
        fill_rc(dc, &pr, C_ACCENT);
    }

    SelectObject(dc, old);
}

static void draw_find_bar(HDC dc, int top_y)
{
    if (!g_find_open) {
        return;
    }

    int bw = 310, bh = 32;
    RECT r = {g_cw - BDOC_SCROLL_W - bw - 10, top_y + 8, g_cw - BDOC_SCROLL_W - 10, top_y + 8 + bh};
    round_rc(dc, &r, 6, C_MANTLE, C_ACCENT);
    HGDIOBJ old = SelectObject(dc, g_fonts.body);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, C_SUBTEXT);
    TextOutA(dc, r.left + 8, r.top + 7, "Find:", 5);
    RECT inp = {r.left + 48, r.top + 4, r.right - 78, r.bottom - 4};
    g_find_edit.bg = C_CRUST;
    ui_edit_draw(dc, g_fonts.body, 16, &g_find_edit, &inp, !g_url_focus, "Find...", 0);
    SelectObject(dc, g_fonts.body);
    char cnt[24];

    if (g_find_nhits > 0) {
        snprintf(cnt, sizeof cnt, "%d/%d", g_find_cur + 1, g_find_nhits);
    } else {
        scpy(cnt, g_find_edit.len ? "0/0" : "", sizeof cnt);
    }

    RECT cr = {r.right - 74, r.top + 4, r.right - 6, r.bottom - 4};
    SetTextColor(dc, g_find_nhits > 0 ? C_GREEN : C_RED);
    DrawTextA(dc, cnt, -1, &cr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(dc, old);
}

static void draw_page(HDC dc)
{
    BrowserTab *t = cur_tab();
    int top_y = chrome_top_h();

    int view_h = g_ch - top_y - STATUS_H;
    if (view_h <= 0 || !t) {
        return;
    }

    if (tab_use_lh(t)) {
        blh_paint(t->lh, dc, g_bb_px, g_bb_w, g_bb_h, top_y, view_h, 0, t->scroll_y,
                  g_url_focus ? -1 : t->focus_ctrl,
                  g_find_open && g_find_edit.len > 0 ? g_find_q : NULL, g_find_cur);
        draw_find_bar(dc, top_y);
        int dh = blh_doc_height(t->lh);
        RECT sb = {g_cw - BDOC_SCROLL_W, top_y, g_cw, top_y + view_h};
        fill_rc(dc, &sb, C_MANTLE);

        if (dh > view_h) {
            int th = (view_h * view_h) / dh;
            if (th < 24) {
                th = 24;
            }

            int max_s = dh - view_h;
            int ty = top_y + (int)(((long long)t->scroll_y * (view_h - th)) / (max_s ? max_s : 1));
            RECT thumb = {sb.left + 2, ty + 2, sb.right - 2, ty + th - 2};
            round_rc(dc, &thumb, 4, g_sb_drag ? C_ACCENT : C_SURFACE1,
                     g_sb_drag ? C_ACCENT : C_SURFACE1);
        }

        return;
    }

    COLORREF pbg = g_light_page ? C_L_BG : C_BG;

    if (t->doc.has_page_bg) {
        pbg = bdoc_adapt_bg(t->doc.page_bg, pbg, g_light_page);
    }

    COLORREF ptext = g_light_page ? C_L_TEXT : C_TEXT;
    COLORREF psub = g_light_page ? C_L_SUB : C_SUBTEXT;
    COLORREF plink = g_light_page ? C_L_LINK : C_ACCENT;
    COLORREF psurf = g_light_page ? C_L_SURFACE : C_MANTLE;
    COLORREF pbord = g_light_page ? C_L_BORDER : C_SURFACE1;

    RECT vp = {0, top_y, g_cw - BDOC_SCROLL_W, top_y + view_h};
    fill_rc(dc, &vp, pbg);

    int sv = SaveDC(dc);
    IntersectClipRect(dc, 0, top_y, g_cw - BDOC_SCROLL_W, top_y + view_h);
    SetBkMode(dc, TRANSPARENT);
    HGDIOBJ old = SelectObject(dc, g_fonts.body);
    HFONT cur_f = g_fonts.body;

    int sel_lo = t->sel_r0 < t->sel_r1 ? t->sel_r0 : t->sel_r1;
    int sel_hi = t->sel_r0 < t->sel_r1 ? t->sel_r1 : t->sel_r0;
    int active_hit = (g_find_open && g_find_cur >= 0 && g_find_cur < g_find_nhits)
                         ? g_find_hits[g_find_cur]
                         : -1;

    for (int i = 0; i < t->doc.nruns; i++) {
        const Run *r = &t->doc.runs[i];

        int sy = top_y + r->y - t->scroll_y;
        if (sy + r->h < top_y || sy > top_y + view_h) {
            continue;
        }

        if (r->style == ST_PRE_BG) {
            RECT rr = {r->x, sy, r->x + r->w, sy + r->h};
            round_rc(dc, &rr, 6, psurf, pbord);
            continue;
        }

        if (r->style == ST_BOX_BG) {
            RECT rr = {r->x, sy, r->x + r->w, sy + r->h};
            fill_rc(dc, &rr, psurf);
            continue;
        }

        if (r->style == ST_BOX_BORDER) {
            RECT rr = {r->x, sy, r->x + r->w, sy + r->h};
            frame_rc(dc, &rr, pbord);
            continue;
        }

        if (r->style == ST_HR) {
            RECT rr = {r->x, sy, r->x + r->w, sy + r->h};
            fill_rc(dc, &rr, pbord);
            continue;
        }

        if (r->style == ST_QUOTE_BAR) {
            RECT rr = {r->x, sy, r->x + r->w, sy + r->h};
            fill_rc(dc, &rr, plink);
            continue;
        }

        if (r->style == ST_IMAGE) {
            RECT ir = {r->x, sy, r->x + r->w, sy + r->h};

            if (r->img_idx >= 0 && r->img_idx < t->doc.nimgs &&
                t->doc.imgs[r->img_idx].state == IMG_READY) {
                blit_image_to_bb(&t->doc.imgs[r->img_idx], r->x, sy, r->w, r->h, top_y,
                                 top_y + view_h);

                if (r->link_idx >= 0 && r->link_idx == t->hover_link) {
                    frame_rc(dc, &ir, plink);
                }
            } else {
                round_rc(dc, &ir, 4, psurf, pbord);

                if (r->len > 0) {
                    SelectObject(dc, g_fonts.small_f);
                    cur_f = g_fonts.small_f;
                    SetTextColor(dc, psub);
                    DrawTextA(dc, bdoc_run_text(&t->doc, r), r->len, &ir,
                              DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                }
            }

            continue;
        }

        if (r->style == ST_INPUT) {
            int foc = (r->ctrl_idx == t->focus_ctrl && !g_url_focus);
            RECT ir = {r->x, sy, r->x + r->w, sy + r->h};
            round_rc(dc, &ir, 5, g_light_page ? RGB(255, 255, 255) : C_CRUST, foc ? plink : pbord);

            if (r->ctrl_idx >= 0 && r->ctrl_idx < t->doc.nctrls) {
                FormCtrl *fc = &t->doc.ctrls[r->ctrl_idx];

                if (cur_f != g_fonts.body) {
                    SelectObject(dc, g_fonts.body);
                    cur_f = g_fonts.body;
                }

                int tx = ir.left + 8;
                int ty = ir.top + (ir.bottom - ir.top - g_fonts.body_h) / 2;
                int inner_w = ir.right - ir.left - 16;
                char disp[512];
                const char *show = fc->value;

                if (fc->kind == FC_PASSWORD && fc->val_len > 0) {
                    int n = fc->val_len < 511 ? fc->val_len : 511;
                    memset(disp, '*', (size_t)n);
                    disp[n] = 0;
                    show = disp;
                }

                int sv2 = SaveDC(dc);
                IntersectClipRect(dc, ir.left + 4, ir.top + 2, ir.right - 4, ir.bottom - 2);

                if (fc->val_len > 0) {
                    int cur_px = bdoc_measure_text(dc, g_fonts.body, show, fc->val_cur);
                    int scx = (cur_px > inner_w - 8) ? (cur_px - inner_w + 8) : 0;
                    SetTextColor(dc, ptext);
                    TextOutA(dc, tx - scx, ty, show, fc->val_len);

                    if (foc) {
                        RECT car = {tx + cur_px - scx, ir.top + 4, tx + cur_px - scx + 2,
                                    ir.bottom - 4};
                        fill_rc(dc, &car, plink);
                    }
                } else {
                    const char *ph = fc->placeholder[0] ? fc->placeholder : "Type here...";
                    SetTextColor(dc, psub);
                    TextOutA(dc, tx, ty, ph, (int)strlen(ph));

                    if (foc) {
                        RECT car = {tx, ir.top + 4, tx + 2, ir.bottom - 4};
                        fill_rc(dc, &car, plink);
                    }
                }

                RestoreDC(dc, sv2);
            }

            continue;
        }

        if (r->style == ST_CHECKBOX) {
            RECT cr = {r->x, sy, r->x + r->w, sy + r->h};
            int chk = (r->ctrl_idx >= 0 && r->ctrl_idx < t->doc.nctrls)
                          ? t->doc.ctrls[r->ctrl_idx].checked
                          : 0;
            round_rc(dc, &cr, 3, chk ? plink : psurf, chk ? plink : pbord);

            if (chk) {
                SelectObject(dc, g_fonts.small_f);
                cur_f = g_fonts.small_f;
                SetTextColor(dc, C_CRUST);
                DrawTextA(dc, "x", 1, &cr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            }

            continue;
        }

        if (r->style == ST_SUBMIT) {
            RECT br = {r->x, sy, r->x + r->w, sy + r->h};
            round_rc(dc, &br, 5, plink, plink);

            if (cur_f != g_fonts.bold) {
                SelectObject(dc, g_fonts.bold);
                cur_f = g_fonts.bold;
            }

            SetTextColor(dc, g_light_page ? RGB(255, 255, 255) : C_CRUST);
            DrawTextA(dc, bdoc_run_text(&t->doc, r), r->len, &br,
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            continue;
        }

        /* Text runs */
        HFONT f = bdoc_font_for_style(&g_fonts, r->style);
        if (f != cur_f) {
            SelectObject(dc, f);
            cur_f = f;
        }

        COLORREF bg = pbg;
        int has_bg = 0;

        if (r->flags & RF_HAS_BG) {
            bg = bdoc_adapt_bg(r->bg, pbg, g_light_page);
            has_bg = 1;
        } else if (r->flags & RF_MARK) {
            bg = g_light_page ? RGB(255, 243, 176) : RGB(84, 74, 38);
            has_bg = 1;
        } else if (r->style == ST_CODE) {
            bg = psurf;
            has_bg = 1;
        }

        if (t->sel_active && i >= sel_lo && i <= sel_hi) {
            bg = g_light_page ? RGB(180, 210, 255) : RGB(60, 82, 130);
            has_bg = 1;
        } else if (i == active_hit) {
            bg = C_YELLOW;
            has_bg = 1;
        } else if (g_find_open && g_find_nhits > 0) {
            for (int k = 0; k < g_find_nhits; k++) {
                if (g_find_hits[k] == i) {
                    bg = g_light_page ? RGB(255, 238, 170) : RGB(88, 76, 44);
                    has_bg = 1;
                    break;
                }
            }
        }

        if (has_bg) {
            RECT br = {r->x - 1, sy, r->x + r->w + 1, sy + r->h - 2};
            fill_rc(dc, &br, bg);
        }

        COLORREF col = ptext;
        switch (r->style) {
        case ST_H1: col = g_light_page ? RGB(24, 30, 52) : C_TEXT; break;
        case ST_H2: col = g_light_page ? RGB(40, 72, 140) : C_SKY; break;
        case ST_H3: col = g_light_page ? RGB(30, 96, 160) : C_ACCENT; break;
        case ST_ITALIC: col = psub; break;
        case ST_SMALL: col = psub; break;
        case ST_CODE:
        case ST_PRE: col = g_light_page ? RGB(46, 125, 50) : C_GREEN; break;
        case ST_LINK:
            col =
                (r->link_idx == t->hover_link) ? (g_light_page ? RGB(210, 15, 57) : C_SKY) : plink;
            break;
        default: col = ptext; break;
        }

        if ((r->flags & RF_HAS_FG) && r->style != ST_LINK) {
            col = bdoc_adapt_fg(r->fg, bg);
        }

        if (i == active_hit) {
            col = RGB(20, 20, 30);
        }

        SetTextColor(dc, col);
        TextOutA(dc, r->x, sy, bdoc_run_text(&t->doc, r), r->len);

        if ((r->style == ST_LINK && (r->link_idx == t->hover_link || g_light_page)) ||
            (r->flags & RF_UNDERLINE)) {
            RECT ul = {r->x, sy + r->h - 4, r->x + r->w, sy + r->h - 3};
            fill_rc(dc, &ul, col);
        }

        if (r->flags & RF_STRIKE) {
            RECT sl = {r->x, sy + r->h / 2 - 1, r->x + r->w, sy + r->h / 2};
            fill_rc(dc, &sl, col);
        }
    }

    draw_find_bar(dc, top_y);
    SelectObject(dc, old);
    RestoreDC(dc, sv);

    /* Scrollbar */
    RECT sb = {g_cw - BDOC_SCROLL_W, top_y, g_cw, top_y + view_h};
    fill_rc(dc, &sb, C_MANTLE);

    if (t->doc.doc_h > view_h) {
        int th = (view_h * view_h) / t->doc.doc_h;
        if (th < 24) {
            th = 24;
        }

        int max_s = t->doc.doc_h - view_h;
        int ty = top_y + (int)(((long long)t->scroll_y * (view_h - th)) / (max_s ? max_s : 1));
        RECT thumb = {sb.left + 2, ty + 2, sb.right - 2, ty + th - 2};
        round_rc(dc, &thumb, 4, g_sb_drag ? C_ACCENT : C_SURFACE1,
                 g_sb_drag ? C_ACCENT : C_SURFACE1);
    }
}

static void draw_status(HDC dc)
{
    BrowserTab *t = cur_tab();
    RECT sr = {0, g_ch - STATUS_H, g_cw, g_ch};
    fill_rc(dc, &sr, C_CRUST);
    RECT sep = {0, g_ch - STATUS_H, g_cw, g_ch - STATUS_H + 1};
    fill_rc(dc, &sep, C_SURFACE0);

    if (!t) {
        return;
    }

    HGDIOBJ old = SelectObject(dc, g_fonts.small_f);
    SetBkMode(dc, TRANSPARENT);
    char right[64];
    int view_h = g_ch - chrome_top_h() - STATUS_H;
    int max_s = tab_doc_h(t) - view_h;
    int pct = (max_s > 0) ? (int)((long long)t->scroll_y * 100 / max_s) : 100;
    snprintf(right, sizeof right, "%s%s%d%%", t->view_src ? "[SRC] " : "",
             g_zoom != 0 ? (g_zoom > 0 ? "[+] " : "[-] ") : "", pct);

    RECT rr = {g_cw - 130, sr.top + 3, g_cw - 10, sr.bottom - 2};
    SetTextColor(dc, C_OVERLAY);
    DrawTextA(dc, right, -1, &rr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

    const char *msg = t->status_text;
    int has_hover = 0;

    if (tab_use_lh(t) && t->hover_url[0]) {
        msg = t->hover_url;
        has_hover = 1;
    } else if (t->building && !t->build_new_html) {
        msg = "Applying the zoom and theme...";
    } else if (t->hover_link >= 0 && t->hover_link < t->doc.nlinks) {
        msg = t->doc.links[t->hover_link].url;
        has_hover = 1;
    }

    RECT lr = {10, sr.top + 3, g_cw - 138, sr.bottom - 2};
    SetTextColor(dc, has_hover ? C_SKY : C_SUBTEXT);
    DrawTextA(dc, msg, -1, &lr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dc, old);
}

void paint(HWND hwnd)
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(hwnd, &ps);
    layout_toolbar();
    HDC bb = bb_get(dc, g_cw, g_ch);
    HDC out = bb ? bb : dc;

    unsigned d = bb ? g_dirty : DIRTY_ALL;
    if (d & DIRTY_TOOLBAR) {
        draw_toolbar(out);
    }

    if (d & DIRTY_PAGE) {
        draw_page(out);
    }

    if (d & DIRTY_STATUS) {
        draw_status(out);
    }

    if (bb) {
        g_dirty = 0;
        BitBlt(dc, 0, 0, g_cw, g_ch, bb, 0, 0, SRCCOPY);
    }

    EndPaint(hwnd, &ps);
}

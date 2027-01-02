/* ui.h - shared Catppuccin Mocha palette and CRT-free helpers for PetraOS GUI apps. */
#pragma once

/* Catppuccin Mocha palette (COLORREF = 0x00BBGGRR) */
#define C_CRUST    RGB(17, 17, 27)
#define C_MANTLE   RGB(24, 24, 37)
#define C_BASE     RGB(30, 30, 46)
#define C_SURFACE0 RGB(49, 50, 68)
#define C_SURFACE1 RGB(69, 71, 90)
#define C_SURFACE2 RGB(88, 91, 112)
#define C_OVERLAY0 RGB(108, 112, 134)
#define C_OVERLAY1 RGB(127, 132, 156)
#define C_OVERLAY  C_OVERLAY0
#define C_SUBTEXT  RGB(166, 173, 200)
#define C_TEXT     RGB(205, 214, 244)
#define C_BLUE     RGB(137, 180, 250)
#define C_LAVENDER RGB(180, 190, 254)
#define C_GREEN    RGB(166, 227, 161)
#define C_YELLOW   RGB(249, 226, 175)
#define C_PEACH    RGB(250, 179, 135)
#define C_RED      RGB(243, 139, 168)
#define C_MAUVE    RGB(203, 166, 247)
#define C_TEAL     RGB(148, 226, 213)

#ifndef UI_COLORS_ONLY
#include "mini.h"

#ifndef WM_MOUSELEAVE
#define WM_MOUSELEAVE 0x02A3
#endif

typedef unsigned __int64 U64;
typedef __int64 I64;

/* ----------------------------------------------------------- string utils */

static __inline char ch_up(char c) { return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c; }

static __inline void scpy(char *dst, const char *src, int cap)
{
    int i = 0;

    if (cap <= 0) {
        return;
    }

    while (src[i] && i + 1 < cap) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}

static __inline void scat(char *dst, const char *src, int cap)
{
    int n;

    if (cap <= 0) {
        return;
    }

    n = mlen(dst);
    if (n < cap) {
        scpy(dst + n, src, cap - n);
    }
}

static __inline int sicmp(const char *a, const char *b)
{
    for (;; a++, b++) {
        char ca = ch_up(*a), cb = ch_up(*b);
        if (ca != cb) {
            return (unsigned char)ca - (unsigned char)cb;
        }

        if (!ca) {
            return 0;
        }
    }
}

/* Bounded formatting via user32!wvsprintfA (truncates safely with NUL terminator). */
static __inline int sfmt(char *dst, int cap, const char *fmt, ...)
{
    char tmp[1056];
    int n;
    va_list ap;

    if (cap <= 0) {
        return 0;
    }

    va_start(ap, fmt);
    n = wvsprintfA(tmp, fmt, ap);
    va_end(ap);

    if (n < 0) {
        n = 0;
    }

    if (n >= cap) {
        n = cap - 1;
    }

    if (n > 0) {
        memcpy(dst, tmp, (size_t)n);
    }

    dst[n] = 0;
    return n;
}

/* ---------------------------------------------------------- drawing/rect */

static __inline int pt_in(const RECT *r, int x, int y)
{
    return x >= r->left && x < r->right && y >= r->top && y < r->bottom;
}

/* Solid brushes and solid pens, by colour (and pen width), created on first use
   and kept: each GDI call is a system call, and a fill with a new brush costs
   three (create, fill, delete) instead of one. UI_GDI_CACHE entries per kind;
   when the table is full, the oldest entry is deleted and its slot reused. The
   helpers below select a cached object only for the duration of one call, so
   no DC still holds an entry when it is replaced. The kernel deletes the GDI
   objects of a process when it exits. */
#define UI_GDI_CACHE 32

typedef struct UiGdiCache {
    HGDIOBJ obj[UI_GDI_CACHE];
    COLORREF col[UI_GDI_CACHE];
    int width[UI_GDI_CACHE];
    int n, next;
} UiGdiCache;

/* A program with several files defines UI_STATE as __declspec(selectany) before this file is
   included: then all its files use the same two caches. */
#ifndef UI_STATE
#define UI_STATE static
#endif
UI_STATE UiGdiCache ui_brush_cache = {0}, ui_pen_cache = {0};

/* width 0: a brush; otherwise a PS_SOLID pen of that width. NULL if it cannot be created. */
static HGDIOBJ ui_gdi_get(UiGdiCache *c, COLORREF col, int width)
{
    HGDIOBJ o;
    int i;
    for (i = 0; i < c->n; i++) {
        if (c->col[i] == col && c->width[i] == width) {
            return c->obj[i];
        }
    }

    o = width ? (HGDIOBJ)CreatePen(PS_SOLID, width, col) : (HGDIOBJ)CreateSolidBrush(col);
    if (!o) {
        return NULL;
    }

    if (c->n < UI_GDI_CACHE) {
        i = c->n++;
    } else {
        i = c->next;
        c->next = (c->next + 1) % UI_GDI_CACHE;
        DeleteObject(c->obj[i]);
    }

    c->obj[i] = o;
    c->col[i] = col;
    c->width[i] = width;
    return o;
}

static __inline HBRUSH ui_brush(COLORREF col)
{
    return (HBRUSH)ui_gdi_get(&ui_brush_cache, col, 0);
}

static __inline HPEN ui_pen(COLORREF col, int width)
{
    return (HPEN)ui_gdi_get(&ui_pen_cache, col, width < 1 ? 1 : width);
}

static __inline void fill_r(HDC dc, int x0, int y0, int x1, int y1, COLORREF col)
{
    RECT r;

    if (x1 <= x0 || y1 <= y0) {
        return;
    }

    r.left = x0;
    r.top = y0;
    r.right = x1;
    r.bottom = y1;
    FillRect(dc, &r, ui_brush(col));
}

static __inline void frame_r(HDC dc, int x0, int y0, int x1, int y1, COLORREF col)
{
    RECT r;

    if (x1 <= x0 || y1 <= y0) {
        return;
    }

    r.left = x0;
    r.top = y0;
    r.right = x1;
    r.bottom = y1;
    FrameRect(dc, &r, ui_brush(col));
}

static __inline void round_fill(HDC dc, int x0, int y0, int x1, int y1, int rad, COLORREF fill)
{
    static HGDIOBJ null_pen;
    HGDIOBJ ob, op;

    if (x1 <= x0 || y1 <= y0) {
        return;
    }

    if (!null_pen) {
        null_pen = GetStockObject(NULL_PEN);
    }

    ob = SelectObject(dc, ui_brush(fill));
    op = SelectObject(dc, null_pen);
    RoundRect(dc, x0, y0, x1, y1, rad * 2, rad * 2);
    SelectObject(dc, op);
    SelectObject(dc, ob);
}

static __inline void round_r(HDC dc, int x0, int y0, int x1, int y1, int rad, COLORREF fill,
                             COLORREF border)
{
    HGDIOBJ ob, op;

    if (x1 <= x0 || y1 <= y0) {
        return;
    }

    ob = SelectObject(dc, ui_brush(fill));
    op = SelectObject(dc, ui_pen(border, 1));
    RoundRect(dc, x0, y0, x1, y1, rad * 2, rad * 2);
    SelectObject(dc, op);
    SelectObject(dc, ob);
}

static __inline int ui_text_wn(HDC dc, const char *s, int n, int fallback_cell)
{
    SIZE sz;

    if (n <= 0) {
        return 0;
    }

    if (GetTextExtentPoint32A(dc, s, n, &sz)) {
        return sz.cx;
    }

    return n * fallback_cell;
}

static __inline int ui_text_w(HDC dc, const char *s, int fallback_cell)
{
    return ui_text_wn(dc, s, mlen(s), fallback_cell);
}

/* Draw up to `max_w` pixels of `s`, appending "..." when truncated. */
static __inline void ui_draw_ellipsis(HDC dc, int x, int y, int max_w, const char *s, COLORREF col)
{
    int n, w, dots_w, lo, hi;

    if (!s || max_w <= 0) {
        return;
    }

    n = mlen(s);
    if (n <= 0) {
        return;
    }

    SetTextColor(dc, col);

    w = ui_text_wn(dc, s, n, 8);
    if (w <= max_w) {
        TextOutA(dc, x, y, s, n);
        return;
    }

    dots_w = ui_text_wn(dc, "...", 3, 8);
    if (dots_w >= max_w) {
        if (ui_text_wn(dc, ".", 1, 8) <= max_w) {
            TextOutA(dc, x, y, ".", 1);
        }

        return;
    }

    lo = 0;
    hi = n;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        if (ui_text_wn(dc, s, mid, 8) + dots_w <= max_w) {
            lo = mid;
        } else {
            hi = mid - 1;
        }
    }

    if (lo > 0) {
        TextOutA(dc, x, y, s, lo);
    }

    TextOutA(dc, x + ui_text_wn(dc, s, lo, 8), y, "...", 3);
}

/* Right-align `s` to `x_right`, clamping left edge to `min_x` with ellipsis. */
static __inline void ui_draw_right(HDC dc, int x_right, int y, int min_x, const char *s,
                                   COLORREF col)
{
    int w;

    if (!s || x_right <= min_x) {
        return;
    }

    w = ui_text_w(dc, s, 8);
    if (x_right - w >= min_x) {
        SetTextColor(dc, col);
        TextOutA(dc, x_right - w, y, s, mlen(s));
    } else {
        ui_draw_ellipsis(dc, min_x, y, x_right - min_x, s, col);
    }
}

/* Center `s` inside `r`, truncating with ellipsis if wider than `r`. */
static __inline void ui_draw_center(HDC dc, const RECT *r, int font_h, const char *s, COLORREF col)
{
    int rw = r->right - r->left;
    int rh = r->bottom - r->top;
    int ty = r->top + (rh - font_h) / 2;
    int tw;

    if (rw <= 4 || !s) {
        return;
    }

    tw = ui_text_w(dc, s, 8);
    if (tw <= rw - 4) {
        SetTextColor(dc, col);
        TextOutA(dc, r->left + (rw - tw) / 2, ty, s, mlen(s));
    } else {
        ui_draw_ellipsis(dc, r->left + 3, ty, rw - 6, s, col);
    }
}

static __inline int ui_font_h(HDC dc, int fallback)
{
    TEXTMETRICA tm;

    if (GetTextMetricsA(dc, &tm) && tm.tmHeight > 0) {
        return tm.tmHeight;
    }

    return fallback;
}

static __inline void ui_measure_font(HWND hw, HFONT font, int *char_w, int *char_h)
{
    HDC dc = GetDC(hw);
    if (dc) {
        HGDIOBJ old = SelectObject(dc, font);
        SIZE sz;

        if (GetTextExtentPoint32A(dc, "M", 1, &sz) && sz.cx > 0 && sz.cy > 0) {
            *char_w = sz.cx;
            *char_h = sz.cy;
        }

        SelectObject(dc, old);
        ReleaseDC(hw, dc);
    }
}

/* --------------------------------------------------------- toolbar buttons */

typedef struct UiBtn {
    RECT r;
    int id;
    char label[32];
    int enabled;
    int active;
} UiBtn;

static __inline void ui_btn_add(UiBtn *btns, int *nbtns, int cap, int x, int y, int w, int h,
                                int id, const char *label, int enabled, int active)
{
    UiBtn *b;

    if (*nbtns >= cap) {
        return;
    }

    b = &btns[(*nbtns)++];
    b->r.left = x;
    b->r.top = y;
    b->r.right = x + w;
    b->r.bottom = y + h;
    b->id = id;
    scpy(b->label, label, (int)sizeof b->label);
    b->enabled = enabled;
    b->active = active;
}

static __inline int ui_btn_hit(const UiBtn *btns, int nbtns, int x, int y)
{
    int i;
    for (i = 0; i < nbtns; i++) {
        if (pt_in(&btns[i].r, x, y)) {
            return i;
        }
    }
    return -1;
}

/* ----------------------------------------------------------- OS clipboard */

static __inline int ui_clip_set(HWND hw, const char *s, int n)
{
    HGLOBAL h;
    char *p;

    if (!s || n <= 0) {
        return 0;
    }

    if (!OpenClipboard(hw)) {
        return 0;
    }

    EmptyClipboard();

    h = GlobalAlloc(GMEM_MOVEABLE, (SIZE_T)n + 1);
    if (!h) {
        CloseClipboard();
        return 0;
    }

    p = (char *)GlobalLock(h);
    if (p) {
        memcpy(p, s, (size_t)n);
        p[n] = 0;
        GlobalUnlock(h);
    }

    if (!SetClipboardData(CF_TEXT, h)) {
        GlobalFree(h);
        CloseClipboard();
        return 0;
    }

    CloseClipboard();
    return 1;
}

static __inline int ui_clip_get(HWND hw, char *dst, int cap)
{
    HANDLE h;
    const char *p;
    int n = 0;

    if (!dst || cap <= 1) {
        return 0;
    }

    dst[0] = 0;

    if (!OpenClipboard(hw)) {
        return 0;
    }

    h = GetClipboardData(CF_TEXT);
    if (h) {
        p = (const char *)GlobalLock(h);
        if (p) {
            while (p[n] && n + 1 < cap) {
                dst[n] = p[n];
                n++;
            }
            dst[n] = 0;
            GlobalUnlock(h);
        }
    }

    CloseClipboard();
    return n;
}

static __inline void ui_track_mouse_leave(HWND hwnd, int *tracking_leave)
{
    if (!tracking_leave || *tracking_leave) {
        return;
    }

    TRACKMOUSEEVENT track_event;
    track_event.cbSize = sizeof track_event;
    track_event.dwFlags = TME_LEAVE;
    track_event.hwndTrack = hwnd;
    track_event.dwHoverTime = 0;

    if (TrackMouseEvent(&track_event)) {
        *tracking_leave = 1;
    }
}
#endif /* UI_COLORS_ONLY */

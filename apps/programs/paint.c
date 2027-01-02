/* paint.c - small paint program.  A self-drawn toolbar (15 colours, three brush
   sizes, Clear) above a canvas; drag with the left button to draw, with the right
   button to erase.  Strokes go into a memory bitmap (so WM_PAINT can put them back)
   and the touched part is copied straight to the window.  The bitmap grows with the
   window and never shrinks, so nothing is lost when the window is made smaller.
   Keys: 1/2/3 brush size, C clear. */
#include "ui.h"

#define C_CANVAS C_CRUST /* canvas background = eraser colour */

#define CLIENT_W 640
#define CLIENT_H 480
#define TB_H     44 /* toolbar height; the canvas starts below it */
#define NCOL     15
#define SW       22 /* colour swatch size */
#define SW_STEP  26
#define SW_X     10
#define SW_Y     ((TB_H - 1 - SW) / 2)
#define SZ_X     (SW_X + NCOL * SW_STEP + 10)
#define SZ_W     32
#define SZ_STEP  36
#define BTN_Y    7
#define BTN_H    28
#define CLR_X    (SZ_X + 3 * SZ_STEP + 10)
#define CLR_W    64

/* toolbar item ids: 0..14 colours, then */
#define ID_SIZE  100 /* 100..102 */
#define ID_CLEAR 200

static const COLORREF g_cols[NCOL] = {C_TEXT,     C_SUBTEXT,  C_BLUE,   C_LAVENDER, C_MAUVE,
                                      C_RED,      C_PEACH,    C_YELLOW, C_GREEN,    C_TEAL,
                                      C_SURFACE1, C_SURFACE0, C_BASE,   C_MANTLE,   C_CRUST};
static const int g_widths[3] = {2, 6, 14};

static int g_col = 2, g_size = 1; /* selected colour and brush */
static int g_hover = -1;          /* toolbar item under the pointer */
static HDC g_mem;                 /* the picture, in canvas coordinates */
static HBITMAP g_bmp;
static HGDIOBJ g_oldbmp;
static int g_bw, g_bh; /* bitmap size (>= canvas size) */
static int g_cw, g_ch; /* canvas size = client size minus the toolbar */
static int g_draw;     /* stroke in progress: 1 drawing, 2 erasing */
static int g_lx, g_ly; /* its last point (canvas coordinates) */
static int g_mk_ok;    /* MK_* button flags seen to work in wParam */

/* A filled round dot of diameter d (about) centred on (x, y). */
static void dot(HDC dc, int x, int y, int d, COLORREF c)
{
    if (d <= 2) {
        fill_r(dc, x - d / 2, y - d / 2, x - d / 2 + d, y - d / 2 + d, c);
    } else {
        int r = (d - 1) / 2;
        HGDIOBJ ob = SelectObject(dc, ui_brush(c)), op = SelectObject(dc, ui_pen(c, 1));
        Ellipse(dc, x - r, y - r, x + r + 1, y + r + 1);
        SelectObject(dc, op);
        SelectObject(dc, ob);
    }
}

/* ------------------------------------------------------------------ canvas */

/* Make the bitmap at least w x h, keeping what is in it.  0 = no bitmap at all. */
static int canvas_ensure(HWND hwnd, int w, int h)
{
    HDC wdc, ndc;
    HBITMAP nbmp;
    HGDIOBJ nold;
    int nw, nh;

    if (w <= 0 || h <= 0 || (g_mem && w <= g_bw && h <= g_bh)) {
        return g_mem != NULL;
    }

    nw = w > g_bw ? (w + 127) & ~127 : g_bw; /* grow in steps */
    nh = h > g_bh ? (h + 127) & ~127 : g_bh;

    wdc = GetDC(hwnd);
    if (!wdc) {
        return g_mem != NULL;
    }

    ndc = CreateCompatibleDC(wdc);
    nbmp = ndc ? CreateCompatibleBitmap(wdc, nw, nh) : NULL;
    ReleaseDC(hwnd, wdc);

    if (!nbmp) { /* keep the old (smaller) one */
        if (ndc) {
            DeleteDC(ndc);
        }

        return g_mem != NULL;
    }

    nold = SelectObject(ndc, nbmp);
    fill_r(ndc, 0, 0, nw, nh, C_CANVAS);

    if (g_mem) {
        BitBlt(ndc, 0, 0, g_bw, g_bh, g_mem, 0, 0, SRCCOPY);
        SelectObject(g_mem, g_oldbmp);
        DeleteObject(g_bmp);
        DeleteDC(g_mem);
    }

    g_mem = ndc;
    g_bmp = nbmp;
    g_oldbmp = nold;
    g_bw = nw;
    g_bh = nh;
    return 1;
}

/* Take the canvas size from the client size and make sure the bitmap covers it. */
static void sync_size(HWND hwnd)
{
    RECT rc;

    if (!GetClientRect(hwnd, &rc)) {
        return;
    }

    g_cw = rc.right - rc.left;
    g_ch = rc.bottom - rc.top - TB_H;

    if (g_cw < 0) {
        g_cw = 0;
    }

    if (g_ch < 0) {
        g_ch = 0;
    }

    canvas_ensure(hwnd, g_cw, g_ch);
}

/* Copy a part of the picture (canvas coordinates, clipped here) to the window. */
static void present(HWND hwnd, int x0, int y0, int x1, int y1)
{
    HDC dc;

    if (x0 < 0) {
        x0 = 0;
    }

    if (y0 < 0) {
        y0 = 0;
    }

    if (x1 > g_cw) {
        x1 = g_cw;
    }

    if (y1 > g_ch) {
        y1 = g_ch;
    }

    if (x1 > g_bw) {
        x1 = g_bw;
    }

    if (y1 > g_bh) {
        y1 = g_bh;
    }

    if (!g_mem || x0 >= x1 || y0 >= y1) {
        return;
    }

    dc = GetDC(hwnd);
    if (!dc) {
        return;
    }

    BitBlt(dc, x0, y0 + TB_H, x1 - x0, y1 - y0, g_mem, x0, y0, SRCCOPY);
    ReleaseDC(hwnd, dc);
}

static int stroke_width(void)
{
    int w = g_widths[g_size];

    if (g_draw == 2) {
        w = w * 2 < 10 ? 10 : w * 2; /* the eraser is wider */
    }

    return w;
}

static void stroke_begin(HWND hwnd, int mode, int x, int y)
{
    int w, pad;

    if (!g_mem) {
        return;
    }

    if (!g_draw) {
        SetCapture(hwnd);
    }

    g_draw = mode;
    g_lx = x;
    g_ly = y;
    w = stroke_width();
    pad = w / 2 + 2;
    dot(g_mem, x, y, w, mode == 1 ? g_cols[g_col] : C_CANVAS);
    present(hwnd, x - pad, y - pad, x + pad + 1, y + pad + 1);
}

/* Extend the stroke to (x, y): a line from the last point plus a round dot at the
   new one, so that wide strokes have round joints whatever the line caps are. */
static void stroke_to(HWND hwnd, int x, int y)
{
    COLORREF c = g_draw == 1 ? g_cols[g_col] : C_CANVAS;
    int w = stroke_width(), pad = w / 2 + 2;
    int x0 = x < g_lx ? x : g_lx, x1 = x > g_lx ? x : g_lx;
    int y0 = y < g_ly ? y : g_ly, y1 = y > g_ly ? y : g_ly;
    HGDIOBJ old;

    if (!g_mem || (x == g_lx && y == g_ly)) {
        return;
    }

    old = SelectObject(g_mem, ui_pen(c, w));
    MoveToEx(g_mem, g_lx, g_ly, NULL);
    LineTo(g_mem, x, y);
    SelectObject(g_mem, old);
    dot(g_mem, x, y, w, c);
    present(hwnd, x0 - pad, y0 - pad, x1 + pad + 1, y1 + pad + 1);
    g_lx = x;
    g_ly = y;
}

static void stroke_end(void)
{
    if (g_draw) {
        g_draw = 0;
        ReleaseCapture();
    }
}

static void canvas_clear(HWND hwnd)
{
    if (!g_mem) {
        return;
    }

    fill_r(g_mem, 0, 0, g_bw, g_bh, C_CANVAS);
    present(hwnd, 0, 0, g_cw, g_ch);
}

/* ----------------------------------------------------------------- toolbar */

static int tb_hit(int x, int y)
{
    int i;

    if (y < 0 || y >= TB_H - 1) {
        return -1;
    }

    if (y >= SW_Y - 3 && y < SW_Y + SW + 3 && x >= SW_X - 2 && x < SW_X + NCOL * SW_STEP - 2) {
        i = (x - (SW_X - 2)) / SW_STEP;
        return i < NCOL ? i : -1;
    }

    if (y >= BTN_Y && y < BTN_Y + BTN_H) {
        for (i = 0; i < 3; i++) {
            if (x >= SZ_X + i * SZ_STEP && x < SZ_X + i * SZ_STEP + SZ_W) {
                return ID_SIZE + i;
            }
        }

        if (x >= CLR_X && x < CLR_X + CLR_W) {
            return ID_CLEAR;
        }
    }

    return -1;
}

static void tb_draw(HDC dc, int w)
{
    SIZE sz;
    int i, x;

    fill_r(dc, 0, 0, w, TB_H - 1, C_MANTLE);
    fill_r(dc, 0, TB_H - 1, w, TB_H, C_SURFACE0);

    for (i = 0; i < NCOL; i++) {
        x = SW_X + i * SW_STEP;
        if (i == g_col) { /* selected: a bright rounded ring with a gap */
            round_r(dc, x - 3, SW_Y - 3, x + SW + 3, SW_Y + SW + 3, 6, C_MANTLE, C_TEXT);
            round_r(dc, x - 2, SW_Y - 2, x + SW + 2, SW_Y + SW + 2, 5, C_MANTLE, C_TEXT);
            round_fill(dc, x, SW_Y, x + SW, SW_Y + SW, 4, g_cols[i]);
        } else {
            round_r(dc, x, SW_Y, x + SW, SW_Y + SW, 5, g_cols[i],
                    i == g_hover ? C_SUBTEXT : C_SURFACE1);
        }
    }

    for (i = 0; i < 3; i++) {
        x = SZ_X + i * SZ_STEP;
        round_r(dc, x, BTN_Y, x + SZ_W, BTN_Y + BTN_H, 6,
                i == g_size              ? C_SURFACE1
                : g_hover == ID_SIZE + i ? C_SURFACE1
                                         : C_SURFACE0,
                i == g_size ? C_BLUE : C_SURFACE1);
        dot(dc, x + SZ_W / 2, BTN_Y + BTN_H / 2, g_widths[i], C_TEXT);
    }

    round_r(dc, CLR_X, BTN_Y, CLR_X + CLR_W, BTN_Y + BTN_H, 6,
            g_hover == ID_CLEAR ? C_SURFACE1 : C_SURFACE0,
            g_hover == ID_CLEAR ? C_RED : C_SURFACE1);

    if (!GetTextExtentPoint32A(dc, "Clear", 5, &sz)) {
        sz.cx = 40;
        sz.cy = 17;
    }

    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, g_hover == ID_CLEAR ? C_RED : C_TEXT);
    TextOutA(dc, CLR_X + (CLR_W - sz.cx) / 2, BTN_Y + (BTN_H - sz.cy) / 2, "Clear", 5);
}

static void tb_invalidate(HWND hwnd)
{
    RECT rc;
    GetClientRect(hwnd, &rc);
    rc.bottom = TB_H;
    InvalidateRect(hwnd, &rc, FALSE);
}

static void tb_click(HWND hwnd, int id)
{
    if (id >= 0 && id < NCOL) {
        g_col = id;
    } else if (id >= ID_SIZE && id < ID_SIZE + 3) {
        g_size = id - ID_SIZE;
    } else if (id == ID_CLEAR) {
        canvas_clear(hwnd);
    } else {
        return;
    }

    tb_invalidate(hwnd);
}

static void set_hover(HWND hwnd, int id)
{
    if (id != g_hover) {
        g_hover = id;
        tb_invalidate(hwnd);
    }
}

/* ------------------------------------------------------------------ window */

static void on_paint(HWND hwnd)
{
    PAINTSTRUCT ps;
    HDC dc;
    int w, h;

    sync_size(hwnd); /* before BeginPaint: it may need its own DC */
    dc = BeginPaint(hwnd, &ps);
    tb_draw(dc, g_cw);

    if (g_cw > 0 && g_ch > 0) {
        w = g_cw < g_bw ? g_cw : g_bw;
        h = g_ch < g_bh ? g_ch : g_bh;

        if (g_mem) {
            BitBlt(dc, 0, TB_H, w, h, g_mem, 0, 0, SRCCOPY);
        } else {
            w = h = 0;
        }

        /* whatever the bitmap does not cover (only if it could not be grown) */
        if (w < g_cw) {
            fill_r(dc, w, TB_H, g_cw, TB_H + g_ch, C_CANVAS);
        }

        if (h < g_ch) {
            fill_r(dc, 0, TB_H + h, w, TB_H + g_ch, C_CANVAS);
        }
    }

    EndPaint(hwnd, &ps);
}

static int g_tracking_leave = 0;

static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    int x = (short)LOWORD(lp), y = (short)HIWORD(lp);

    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: on_paint(hwnd); return 0;
    case WM_SIZE:
        if (wp != SIZE_MINIMIZED) {
            sync_size(hwnd);
        }

        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    case WM_LBUTTONDOWN:
        stroke_end();
        g_mk_ok |= (int)(wp & MK_LBUTTON);

        if (y >= TB_H) {
            stroke_begin(hwnd, 1, x, y - TB_H);
        } else {
            tb_click(hwnd, tb_hit(x, y));
        }

        return 0;
    case WM_RBUTTONDOWN:
        stroke_end();
        g_mk_ok |= (int)(wp & MK_RBUTTON);

        if (y >= TB_H) {
            stroke_begin(hwnd, 2, x, y - TB_H);
        }

        return 0;
    case WM_MOUSEMOVE:
        ui_track_mouse_leave(hwnd, &g_tracking_leave);

        /* A stroke also ends when a move arrives without its button, in case the
           button-up message was lost or (WM_RBUTTONUP) is never delivered.  Only
           trusted once a button-down message has shown the flag set. */
        if (g_draw == 1 && (g_mk_ok & MK_LBUTTON) && !(wp & MK_LBUTTON)) {
            stroke_end();
        }

        if (g_draw == 2 && (g_mk_ok & MK_RBUTTON) && !(wp & MK_RBUTTON)) {
            stroke_end();
        }

        if (g_draw) {
            stroke_to(hwnd, x, y - TB_H);
        } else {
            set_hover(hwnd, tb_hit(x, y));
        }

        return 0;
    case WM_LBUTTONUP:
        if (g_draw == 1) {
            stroke_to(hwnd, x, y - TB_H);
            stroke_end();
        }

        return 0;
    case WM_RBUTTONUP:
        if (g_draw == 2) {
            stroke_to(hwnd, x, y - TB_H);
            stroke_end();
        }

        return 0;
    case WM_MOUSELEAVE:
        g_tracking_leave = 0;

        if (!g_draw) {
            set_hover(hwnd, -1);
        }

        return 0;
    case WM_CHAR:
        if (wp >= '1' && wp <= '3') {
            tb_click(hwnd, ID_SIZE + (int)(wp - '1'));
        } else if (wp == 'c' || wp == 'C') {
            tb_click(hwnd, ID_CLEAR);
        }

        return 0;
    case WM_CLOSE: DestroyWindow(hwnd); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

void entry(void)
{
    static const char cls[] = "PetraPaint";
    HINSTANCE inst = GetModuleHandleA(NULL);
    DWORD style = WS_OVERLAPPEDWINDOW;
    WNDCLASSA wc;
    RECT rc;
    HWND hwnd;
    MSG msg;

    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = wndproc; /* no CS_HREDRAW/VREDRAW: WM_SIZE invalidates */
    wc.hInstance = inst;
    wc.hCursor = LoadCursorA(NULL, (LPCSTR)IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(C_CANVAS);
    wc.lpszClassName = cls;

    if (!RegisterClassA(&wc)) {
        ExitProcess(1);
    }

    rc.left = 0;
    rc.top = 0;
    rc.right = CLIENT_W;
    rc.bottom = CLIENT_H;
    AdjustWindowRect(&rc, style, FALSE);

    hwnd = CreateWindowExA(0, cls, "Paint", style, CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left,
                           rc.bottom - rc.top, NULL, NULL, inst, NULL);
    if (!hwnd) {
        ExitProcess(1);
    }

    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }

    if (g_mem) {
        SelectObject(g_mem, g_oldbmp);
        DeleteObject(g_bmp);
        DeleteDC(g_mem);
    }

    ExitProcess(0);
}

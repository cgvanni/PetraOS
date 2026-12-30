/* gdidemo.c - tour of the PetraOS user32/gdi32 subset and the automated GUI test target.
   Paints shapes, lines and text; left click adds a dot; typed characters go into a
   one-line text buffer (Backspace deletes); Escape closes.
   It also reports what happens as single lines on standard output (ignored if there
   is none):  created / first paint WxH / char 'x' / click X,Y / size WxH / closed. */
#include "ui.h"

#define CLIENT_W  520
#define CLIENT_H  380
#define MARGIN    16
#define TITLE_Y   12
#define SEP_Y     50
#define SHAPE_Y   62
#define SHAPE_H   40
#define LINES_Y   118
#define INFO_Y    176
#define INFO_ROWS 5
#define MAX_DOTS  256
#define MAX_TEXT  60

static const COLORREF g_shape_col[10] = {C_RED,  C_PEACH,    C_YELLOW, C_GREEN, C_TEAL,
                                         C_BLUE, C_LAVENDER, C_MAUVE,  C_RED,   C_PEACH};
static const COLORREF g_dot_col[8] = {C_YELLOW,   C_GREEN, C_TEAL, C_BLUE,
                                      C_LAVENDER, C_MAUVE, C_RED,  C_PEACH};

static HFONT g_big, g_bold;
static int g_chw = 8, g_chh = 17; /* default font cell, measured at paint time */
static int g_mx = -1, g_my = -1;  /* last mouse position */
static int g_vk = -1, g_ch = -1;  /* last key / last character */
static int g_paints, g_painted, g_sized;
static POINT g_dots[MAX_DOTS];
static int g_ndots; /* total clicks; the last MAX_DOTS are kept */
static char g_text[MAX_TEXT + 1];
static int g_tlen;

/* One line to standard output; quietly does nothing when there is no stdout. */
static void say(const char *fmt, ...)
{
    char buf[160];
    DWORD w;
    int n;
    HANDLE h;
    va_list ap;
    va_start(ap, fmt);
    n = wvsprintfA(buf, fmt, ap);
    va_end(ap);

    h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (n > 0 && h != NULL && h != INVALID_HANDLE_VALUE) {
        WriteFile(h, buf, (DWORD)n, &w, NULL);
    }
}

static void line(HDC dc, int x0, int y0, int x1, int y1, int width, COLORREF c)
{
    HGDIOBJ old = SelectObject(dc, ui_pen(c, width));
    MoveToEx(dc, x0, y0, NULL);
    LineTo(dc, x1, y1);
    SelectObject(dc, old);
}

/* Filled rectangle (ell = 0) or ellipse (ell = 1) with a 1-pixel outline. */
static void shape(HDC dc, int ell, int x0, int y0, int x1, int y1, COLORREF fc, COLORREF lc)
{
    HGDIOBJ ob = SelectObject(dc, ui_brush(fc)), op = SelectObject(dc, ui_pen(lc, 1));

    if (ell) {
        Ellipse(dc, x0, y0, x1, y1);
    } else {
        Rectangle(dc, x0, y0, x1, y1);
    }

    SelectObject(dc, op);
    SelectObject(dc, ob);
}

static void text(HDC dc, int x, int y, const char *s, COLORREF c)
{
    SetTextColor(dc, c);
    TextOutA(dc, x, y, s, mlen(s));
}

static void info(HDC dc, int row, const char *label, const char *value)
{
    int y = INFO_Y + row * (g_chh + 4);
    text(dc, MARGIN, y, label, C_SUBTEXT);
    text(dc, MARGIN + 9 * g_chw, y, value, C_TEXT);
}

static int input_top(void) { return INFO_Y + INFO_ROWS * (g_chh + 4) + 8; }

static void draw(HDC dc, int w, int h)
{
    TEXTMETRICA tm;
    SIZE sz;
    HGDIOBJ oldf;
    char buf[128];
    int i, n, x, y, sw, x0, x1, avail, start;

    if (GetTextMetricsA(dc, &tm)) {
        if (tm.tmHeight > 0) {
            g_chh = tm.tmHeight;
        }

        if (tm.tmAveCharWidth > 0) {
            g_chw = tm.tmAveCharWidth;
        }
    }

    fill_r(dc, 0, 0, w, h, C_BASE);
    SetBkMode(dc, TRANSPARENT);

    /* title (large font) + subtitle (bold font) */
    x = MARGIN;
    oldf = g_big ? SelectObject(dc, g_big) : NULL;
    text(dc, x, TITLE_Y, "GDI Demo", C_LAVENDER);

    if (GetTextExtentPoint32A(dc, "GDI Demo", 8, &sz)) {
        x += sz.cx + 14;
    } else {
        x += 8 * 14 + 14;
    }

    if (g_big) {
        SelectObject(dc, oldf);
    }

    oldf = g_bold ? SelectObject(dc, g_bold) : NULL;
    text(dc, x, TITLE_Y + 9, "PetraOS user32 + gdi32 tour", C_SUBTEXT);

    if (g_bold) {
        SelectObject(dc, oldf);
    }

    line(dc, MARGIN, SEP_Y, w - MARGIN, SEP_Y, 1, C_SURFACE1);

    /* a row of rectangles and ellipses, scaled to the client width */
    sw = (w - 2 * MARGIN - 9 * 8) / 10;
    if (sw < 6) {
        sw = 6;
    }

    for (i = 0; i < 10; i++) {
        x = MARGIN + i * (sw + 8);
        shape(dc, i >= 5, x, SHAPE_Y, x + sw, SHAPE_Y + SHAPE_H, g_shape_col[i], g_shape_col[i]);
    }

    /* lines: pen widths 1, 2, 4, 7 on the left, a fan of diagonals on the right */
    x1 = w / 2 - 12;
    line(dc, MARGIN, LINES_Y + 2, x1, LINES_Y + 2, 1, C_BLUE);
    line(dc, MARGIN, LINES_Y + 12, x1, LINES_Y + 12, 2, C_GREEN);
    line(dc, MARGIN, LINES_Y + 24, x1, LINES_Y + 24, 4, C_PEACH);
    line(dc, MARGIN, LINES_Y + 38, x1, LINES_Y + 38, 7, C_MAUVE);
    x0 = w / 2 + 12;
    line(dc, x0, LINES_Y + 40, w - MARGIN, LINES_Y + 2, 1, C_TEAL);
    line(dc, x0, LINES_Y + 40, w - MARGIN, LINES_Y + 14, 2, C_YELLOW);
    line(dc, x0, LINES_Y + 40, w - MARGIN, LINES_Y + 27, 3, C_RED);
    line(dc, x0, LINES_Y + 40, w - MARGIN, LINES_Y + 40, 5, C_LAVENDER);

    /* state */
    if (g_mx < 0) {
        info(dc, 0, "Mouse", "-");
    } else {
        wsprintfA(buf, "%d, %d", g_mx, g_my);
        info(dc, 0, "Mouse", buf);
    }

    if (g_vk < 0) {
        n = wsprintfA(buf, "-");
    } else {
        n = wsprintfA(buf, "VK 0x%02X", g_vk);
    }

    if (g_ch >= 32 && g_ch != 127) {
        wsprintfA(buf + n, "    char '%c' (%d)", g_ch, g_ch);
    } else if (g_ch >= 0) {
        wsprintfA(buf + n, "    char (%d)", g_ch);
    }

    info(dc, 1, "Key", buf);
    wsprintfA(buf, "%d", g_paints);
    info(dc, 2, "Paints", buf);
    wsprintfA(buf, "%d x %d", w, h);
    info(dc, 3, "Client", buf);
    wsprintfA(buf, "%d of %d", g_ndots < MAX_DOTS ? g_ndots : MAX_DOTS, MAX_DOTS);
    info(dc, 4, "Dots", buf);

    /* the text buffer in a box, with a block caret; shows the tail when it is too long */
    y = input_top();
    x0 = MARGIN + 9 * g_chw;

    x1 = w - MARGIN;
    if (x1 < x0 + 6 * g_chw) {
        x1 = x0 + 6 * g_chw;
    }

    text(dc, MARGIN, y + 6, "Text", C_SUBTEXT);
    fill_r(dc, x0, y, x1, y + g_chh + 12, C_MANTLE);
    frame_r(dc, x0, y, x1, y + g_chh + 12, C_SURFACE1);

    avail = (x1 - x0 - 16) / g_chw - 1;
    if (avail < 1) {
        avail = 1;
    }

    start = g_tlen > avail ? g_tlen - avail : 0;
    SetTextColor(dc, C_TEXT);
    TextOutA(dc, x0 + 8, y + 6, g_text + start, g_tlen - start);
    x = x0 + 8 + (g_tlen - start) * g_chw;
    fill_r(dc, x, y + 6, x + 2, y + 6 + g_chh, C_BLUE);

    /* hint line at the bottom */
    i = h - g_chh - 10;
    if (i < y + g_chh + 20) {
        i = y + g_chh + 20;
    }

    text(dc, MARGIN, i, "Click: add a dot    Type: edit text    Esc: close", C_OVERLAY);

    /* the dots, on top of everything */
    n = g_ndots < MAX_DOTS ? g_ndots : MAX_DOTS;
    for (i = 0; i < n; i++) {
        shape(dc, 1, g_dots[i].x - 4, g_dots[i].y - 4, g_dots[i].x + 5, g_dots[i].y + 5,
              g_dot_col[i & 7], C_CRUST);
    }
}

static void on_paint(HWND hwnd)
{
    PAINTSTRUCT ps;
    RECT rc;
    int w, h;
    HDC dc = BeginPaint(hwnd, &ps);

    GetClientRect(hwnd, &rc);
    w = rc.right - rc.left;
    h = rc.bottom - rc.top;
    g_paints++;

    if (!g_painted) {
        g_painted = 1;
        say("gdidemo: first paint %dx%d\r\n", w, h);
    }

    draw(dc, w, h);
    EndPaint(hwnd, &ps);
}

/* Only the state lines and the text box change on mouse moves and key presses. */
static void invalidate_info(HWND hwnd)
{
    RECT rc;
    GetClientRect(hwnd, &rc);
    rc.top = INFO_Y - 2;
    rc.bottom = input_top() + g_chh + 14;
    InvalidateRect(hwnd, &rc, FALSE);
}

static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_ERASEBKGND: return 1; /* WM_PAINT fills everything */
    case WM_PAINT: on_paint(hwnd); return 0;
    case WM_SIZE:
        /* The WM_SIZE that comes with creating/showing the window is not reported. */
        if (g_sized || g_painted) {
            say("gdidemo: size %dx%d\r\n", (int)LOWORD(lp), (int)HIWORD(lp));
        }

        g_sized = 1;
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    case WM_MOUSEMOVE:
        g_mx = (short)LOWORD(lp);
        g_my = (short)HIWORD(lp);
        invalidate_info(hwnd);
        return 0;
    case WM_LBUTTONDOWN:
        g_mx = (short)LOWORD(lp);
        g_my = (short)HIWORD(lp);
        g_dots[g_ndots % MAX_DOTS].x = g_mx;
        g_dots[g_ndots % MAX_DOTS].y = g_my;

        if (++g_ndots >= 2 * MAX_DOTS) {
            g_ndots -= MAX_DOTS;
        }

        say("gdidemo: click %d,%d\r\n", g_mx, g_my);
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    case WM_KEYDOWN:
        g_vk = (int)(wp & 0xFF);

        if (wp == VK_ESCAPE) {
            PostMessageA(hwnd, WM_CLOSE, 0, 0);
            return 0;
        }

        if (wp == VK_BACK && g_tlen > 0) {
            g_text[--g_tlen] = 0;
        }

        invalidate_info(hwnd);
        return 0;
    case WM_CHAR:
        g_ch = (int)(wp & 0xFF);

        if (wp >= 32 && wp < 127) { /* Backspace is handled in WM_KEYDOWN */
            say("gdidemo: char '%c'\r\n", (int)wp);

            if (g_tlen < MAX_TEXT) {
                g_text[g_tlen++] = (char)wp;
                g_text[g_tlen] = 0;
            }
        }

        invalidate_info(hwnd);
        return 0;
    case WM_CLOSE: DestroyWindow(hwnd); return 0;
    case WM_DESTROY:
        say("gdidemo: closed\r\n");
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

void entry(void)
{
    static const char cls[] = "PetraGdiDemo";
    HINSTANCE inst = GetModuleHandleA(NULL);
    DWORD style = WS_OVERLAPPEDWINDOW;
    WNDCLASSA wc;
    RECT rc;
    HWND hwnd;
    MSG msg;

    g_big = CreateFontA(28, 0, 0, 0, FW_BOLD, 0, 0, 0, ANSI_CHARSET, OUT_DEFAULT_PRECIS,
                        CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY, FIXED_PITCH | FF_MODERN, "Consolas");
    g_bold = CreateFontA(17, 0, 0, 0, FW_BOLD, 0, 0, 0, ANSI_CHARSET, OUT_DEFAULT_PRECIS,
                         CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY, FIXED_PITCH | FF_MODERN, "Consolas");

    memset(&wc, 0, sizeof wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = wndproc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorA(NULL, (LPCSTR)IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(C_BASE);
    wc.lpszClassName = cls;

    if (!RegisterClassA(&wc)) {
        ExitProcess(1);
    }

    rc.left = 0;
    rc.top = 0;
    rc.right = CLIENT_W;
    rc.bottom = CLIENT_H;
    AdjustWindowRect(&rc, style, FALSE);

    hwnd = CreateWindowExA(0, cls, "GDI Demo", style, CW_USEDEFAULT, CW_USEDEFAULT,
                           rc.right - rc.left, rc.bottom - rc.top, NULL, NULL, inst, NULL);
    if (!hwnd) {
        ExitProcess(1);
    }

    say("gdidemo: created\r\n");
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }

    if (g_big) {
        DeleteObject(g_big);
    }

    if (g_bold) {
        DeleteObject(g_bold);
    }

    ExitProcess(0);
}

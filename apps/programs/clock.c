/* clock.c - analog clock that scales with its window, with the digital time and the
   date below it.  Integer trigonometry only: a quarter-wave sine table in 0.1 degree
   steps is built at start from the Taylor series in 64-bit fixed point.  Everything is
   drawn into a memory DC and copied to the window in one BitBlt.  Escape closes. */
#include "ui.h"

#define CLIENT_W 300
#define CLIENT_H 320
#define TURN     3600 /* angle units per revolution (0.1 degree) */
#define QUARTER  (TURN / 4)

static const char g_days[7][10] = {"Sunday",   "Monday", "Tuesday", "Wednesday",
                                   "Thursday", "Friday", "Saturday"};
static const char g_months[12][10] = {"January",   "February", "March",    "April",
                                      "May",       "June",     "July",     "August",
                                      "September", "October",  "November", "December"};

static int g_sin[QUARTER + 1]; /* sin(i * 0.1 deg) * 65536 */
static HFONT g_big, g_bold;
typedef struct Buf { /* a memory DC with a bitmap selected */
    HDC dc;
    HBITMAP bmp;
    HGDIOBJ old;
    int w, h;
} Buf;
static Buf g_back; /* back buffer: the whole clock */
static Buf g_face; /* the face without hands and text */
static int g_shown_sec = -1;

/* sin x = x - x^3/3! + x^5/5! - ... (six terms, error < 1e-7 on [0, pi/2]), Q30. */
static void trig_init(void)
{
    int i;
    for (i = 0; i <= QUARTER; i++) {
        LONGLONG x = (LONGLONG)1686629713 * i / QUARTER; /* pi/2 * 2^30 * i / 900 */
        LONGLONG x2 = (x * x) >> 30, t = x, s = x;
        t = -((t * x2) >> 30) / 6;
        s += t;
        t = -((t * x2) >> 30) / 20;
        s += t;
        t = -((t * x2) >> 30) / 42;
        s += t;
        t = -((t * x2) >> 30) / 72;
        s += t;
        t = -((t * x2) >> 30) / 110;
        s += t;
        g_sin[i] = (int)((s + 8192) >> 14);
    }
    g_sin[0] = 0;
    g_sin[QUARTER] = 65536;
}

static int isin(int a)
{
    a %= TURN;

    if (a < 0) {
        a += TURN;
    }

    if (a <= QUARTER) {
        return g_sin[a];
    }

    if (a <= 2 * QUARTER) {
        return g_sin[2 * QUARTER - a];
    }

    if (a <= 3 * QUARTER) {
        return -g_sin[a - 2 * QUARTER];
    }

    return -g_sin[TURN - a];
}

static int icos(int a) { return isin(a + QUARTER); }

/* The point r pixels from (cx, cy) at angle a, measured clockwise from 12 o'clock. */
static void polar(int cx, int cy, int r, int a, int *x, int *y)
{
    *x = cx + ((r * isin(a) + 32768) >> 16);
    *y = cy - ((r * icos(a) + 32768) >> 16);
}

static void disc(HDC dc, int cx, int cy, int r, COLORREF fc, COLORREF lc, int lw)
{
    HGDIOBJ ob = SelectObject(dc, ui_brush(fc)), op = SelectObject(dc, ui_pen(lc, lw));
    Ellipse(dc, cx - r, cy - r, cx + r + 1, cy + r + 1);
    SelectObject(dc, op);
    SelectObject(dc, ob);
}

/* A line between the radii r0 and r1 (r0 may be negative: the other side of the centre). */
static void ray(HDC dc, int cx, int cy, int a, int r0, int r1, int width, COLORREF c)
{
    int x0, y0, x1, y1;
    HGDIOBJ old = SelectObject(dc, ui_pen(c, width));
    polar(cx, cy, r0, a, &x0, &y0);
    polar(cx, cy, r1, a, &x1, &y1);
    MoveToEx(dc, x0, y0, NULL);
    LineTo(dc, x1, y1);
    SelectObject(dc, old);
}

/* Where the parts go in a w x h client area. */
typedef struct Layout {
    int small_h, big_h, fh, r, cx, cy;
} Layout;

static void layout(HDC dc, int w, int h, Layout *L)
{
    HGDIOBJ oldf;
    L->small_h = ui_font_h(dc, 17);
    oldf = g_big ? SelectObject(dc, g_big) : NULL;
    L->big_h = ui_font_h(dc, 28);

    if (g_big) {
        SelectObject(dc, oldf);
    }

    /* the face takes what the text strip at the bottom leaves */
    L->fh = h - (4 + L->big_h + 4 + L->small_h + 12);
    L->r = (w < L->fh ? w : L->fh) / 2 - 10;
    L->cx = w / 2;
    L->cy = L->fh / 2;
}

/* Background, dial and tick marks: they change only with the window size. */
static void draw_face(HDC dc, int w, int h, const Layout *L)
{
    char buf[16];
    HGDIOBJ oldf;
    int r = L->r, cx = L->cx, cy = L->cy, i, x, y;

    fill_r(dc, 0, 0, w, h, C_BASE);
    SetBkMode(dc, TRANSPARENT);

    if (r < 12) {
        return;
    }

    disc(dc, cx, cy, r, C_MANTLE, C_SURFACE1, r >= 60 ? 2 : 1);
    for (i = 0; i < 60; i++) {
        if (i % 5 == 0) {
            ray(dc, cx, cy, i * 60, r * 84 / 100, r * 93 / 100, r >= 80 ? 3 : 2,
                i % 15 == 0 ? C_LAVENDER : C_SUBTEXT);
        } else if (r >= 60) {
            ray(dc, cx, cy, i * 60, r * 90 / 100, r * 93 / 100, 1, C_OVERLAY);
        }
    }

    if (r >= 90) { /* 12, 3, 6, 9 */
        oldf = g_bold ? SelectObject(dc, g_bold) : NULL;
        SetTextColor(dc, C_SUBTEXT);
        for (i = 0; i < 4; i++) {
            wsprintfA(buf, "%d", i ? i * 3 : 12);
            polar(cx, cy, r * 70 / 100, i * QUARTER, &x, &y);
            TextOutA(dc, x - ui_text_w(dc, buf, 8) / 2, y - ui_font_h(dc, 17) / 2, buf, mlen(buf));
        }

        if (g_bold) {
            SelectObject(dc, oldf);
        }
    }
}

/* Hands, digital time and date, over the face. */
static void draw_time(HDC dc, int w, const Layout *L, const SYSTEMTIME *st)
{
    char buf[64];
    HGDIOBJ oldf;
    int r = L->r, cx = L->cx, cy = L->cy, i, y, tw;
    int hr = st->wHour % 12, mi = st->wMinute % 60, se = st->wSecond % 60;

    SetBkMode(dc, TRANSPARENT);

    if (r >= 12) {
        /* hands: hour (moves every 12 s), minute (every second), second */
        i = r / 18;
        ray(dc, cx, cy, hr * 300 + mi * 5 + se / 12, -r * 8 / 100, r * 52 / 100, i < 3 ? 3 : i,
            C_TEXT);
        i = r / 30;
        ray(dc, cx, cy, mi * 60 + se, -r * 10 / 100, r * 76 / 100, i < 2 ? 2 : i, C_BLUE);
        ray(dc, cx, cy, se * 60, -r * 18 / 100, r * 86 / 100, r >= 110 ? 2 : 1, C_RED);
        i = r / 24;
        disc(dc, cx, cy, i < 3 ? 3 : i, C_RED, C_RED, 1);

        if (i >= 4) {
            disc(dc, cx, cy, i / 3, C_MANTLE, C_MANTLE, 1);
        }
    }

    /* digital time and date, centred */
    y = L->fh + 4;
    if (y < 4) {
        y = 4;
    }

    wsprintfA(buf, "%02d:%02d:%02d", (int)st->wHour, mi, se);
    oldf = g_big ? SelectObject(dc, g_big) : NULL;
    tw = ui_text_w(dc, buf, 14);
    SetTextColor(dc, C_TEXT);
    TextOutA(dc, (w - tw) / 2, y, buf, mlen(buf));

    if (g_big) {
        SelectObject(dc, oldf);
    }

    if (st->wMonth >= 1 && st->wMonth <= 12 && st->wDayOfWeek <= 6) {
        wsprintfA(buf, "%s, %d %s %d", g_days[st->wDayOfWeek], (int)st->wDay,
                  g_months[st->wMonth - 1], (int)st->wYear);
    } else {
        wsprintfA(buf, "%04d-%02d-%02d", (int)st->wYear, (int)st->wMonth, (int)st->wDay);
    }

    tw = ui_text_w(dc, buf, 8);
    SetTextColor(dc, C_SUBTEXT);
    TextOutA(dc, (w - tw) / 2, y + L->big_h + 4, buf, mlen(buf));
}

static void buf_free(Buf *b)
{
    if (b->dc) {
        SelectObject(b->dc, b->old);
        DeleteObject(b->bmp);
        DeleteDC(b->dc);
        b->dc = NULL;
        b->bmp = NULL;
    }

    b->w = b->h = 0;
}

/* Make b a w x h memory bitmap. 0 = not available; 2 = new (its content is undefined). */
static int buf_ensure(Buf *b, HDC ref, int w, int h)
{
    if (b->dc && b->w == w && b->h == h) {
        return 1;
    }

    buf_free(b);

    if (w <= 0 || h <= 0) {
        return 0;
    }

    b->dc = CreateCompatibleDC(ref);
    if (!b->dc) {
        return 0;
    }

    b->bmp = CreateCompatibleBitmap(ref, w, h);
    if (!b->bmp) {
        DeleteDC(b->dc);
        b->dc = NULL;
        return 0;
    }

    b->old = SelectObject(b->dc, b->bmp);
    b->w = w;
    b->h = h;
    return 2;
}

/* The face is drawn into g_face once per window size; each second it is copied
   into the back buffer and only the hands and the text are drawn over it (about
   30 GDI calls instead of about 270 for the whole clock at 300x320). */
static void on_paint(HWND hwnd)
{
    PAINTSTRUCT ps;
    RECT rc;
    SYSTEMTIME st;
    Layout L;
    int w, h, face;
    HDC dc = BeginPaint(hwnd, &ps), tgt;

    GetClientRect(hwnd, &rc);
    w = rc.right - rc.left;
    h = rc.bottom - rc.top;
    memset(&st, 0, sizeof st);
    GetLocalTime(&st);
    g_shown_sec = st.wSecond;

    if (w > 0 && h > 0) {
        tgt = buf_ensure(&g_back, dc, w, h) ? g_back.dc : dc;
        face = buf_ensure(&g_face, dc, w, h);
        layout(tgt, w, h, &L);

        if (face == 2) {
            draw_face(g_face.dc, w, h, &L);
        }

        if (face) {
            BitBlt(tgt, 0, 0, w, h, g_face.dc, 0, 0, SRCCOPY);
        } else {
            draw_face(tgt, w, h, &L);
        }

        draw_time(tgt, w, &L, &st);

        if (tgt != dc) {
            BitBlt(dc, 0, 0, w, h, tgt, 0, 0, SRCCOPY);
        }
    }

    EndPaint(hwnd, &ps);
}

static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    SYSTEMTIME st;

    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: on_paint(hwnd); return 0;
    case WM_SIZE: InvalidateRect(hwnd, NULL, FALSE); return 0;
    case WM_TIMER: /* 4 Hz poll; repaint when the second changes and it is shown */
        if (IsIconic(hwnd)) {
            return 0;
        }

        memset(&st, 0, sizeof st);
        GetLocalTime(&st);

        if (st.wSecond != g_shown_sec) {
            InvalidateRect(hwnd, NULL, FALSE);
        }

        return 0;
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) {
            PostMessageA(hwnd, WM_CLOSE, 0, 0);
        }

        return 0;
    case WM_CLOSE: DestroyWindow(hwnd); return 0;
    case WM_DESTROY:
        KillTimer(hwnd, 1);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

void entry(void)
{
    static const char cls[] = "PetraClock";
    HINSTANCE inst = GetModuleHandleA(NULL);
    DWORD style = WS_OVERLAPPEDWINDOW;
    WNDCLASSA wc;
    RECT rc;
    HWND hwnd;
    MSG msg;

    trig_init();
    g_big = CreateFontA(28, 0, 0, 0, FW_NORMAL, 0, 0, 0, ANSI_CHARSET, OUT_DEFAULT_PRECIS,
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

    hwnd = CreateWindowExA(0, cls, "Clock", style, CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left,
                           rc.bottom - rc.top, NULL, NULL, inst, NULL);
    if (!hwnd) {
        ExitProcess(1);
    }

    SetTimer(hwnd, 1, 250, NULL);
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    buf_free(&g_back);
    buf_free(&g_face);

    if (g_big) {
        DeleteObject(g_big);
    }

    if (g_bold) {
        DeleteObject(g_bold);
    }

    ExitProcess(0);
}

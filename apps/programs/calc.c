/* calc.c - four-function calculator with self-drawn buttons (hover and pressed
   states), mouse and keyboard input.
   Numbers are decimal fixed point in 64-bit integers: value * 10^6, at most 12 digits
   before and 6 after the point; anything larger, or a division by zero, shows "Error".
   Keys: 0-9 . + - * / and = or Enter, Backspace, Escape or C = clear. */
#include "ui.h"

#define C_BLUE_DARK RGB(116, 153, 212)

/* ---------------------------------------------------------------- arithmetic */

#define SCALE     1000000               /* 6 fractional digits */
#define INT_MAX12 999999999999ULL       /* largest integer part */
#define MAXV      999999999999999999ULL /* largest magnitude: 999999999999.999999 */

static U64 mag(I64 v) { return v < 0 ? (U64)(-v) : (U64)v; }

static int fx_add(I64 a, I64 b, I64 *r) /* cannot wrap: |a|, |b| <= MAXV < 2^62 */
{
    I64 s = a + b;
    if (mag(s) > MAXV) {
        return 0;
    }

    *r = s;
    return 1;
}

/* a * b / SCALE without a 128-bit product: split both into integer and fraction. */
static int fx_mul(I64 a, I64 b, I64 *r)
{
    U64 ua = mag(a), ub = mag(b);

    U64 ai = ua / SCALE, af = ua % SCALE, bi = ub / SCALE, bf = ub % SCALE, p;
    if (ai && bi > INT_MAX12 / ai) {
        return 0; /* ai * bi alone is too large */
    }

    p = ai * bi * SCALE + ai * bf + af * bi + (af * bf + SCALE / 2) / SCALE; /* < 4e18 */
    if (p > MAXV) {
        return 0;
    }

    *r = ((a < 0) != (b < 0)) ? -(I64)p : (I64)p;
    return 1;
}

/* a * SCALE / b by long division: the integer quotient, then six more digits. */
static int fx_div(I64 a, I64 b, I64 *r)
{
    U64 ua = mag(a), ub = mag(b), q, rem, frac = 0;
    int i;

    if (!ub) {
        return 0;
    }

    q = ua / ub;
    rem = ua % ub;

    if (q > INT_MAX12) {
        return 0;
    }

    for (i = 0; i < 6; i++) {
        rem *= 10; /* rem < ub <= MAXV, so this is < 2^64 */
        frac = frac * 10 + rem / ub;
        rem %= ub;
    }

    if (rem * 2 >= ub) {
        frac++; /* round half up */
    }

    q = q * SCALE + frac;
    if (q > MAXV) {
        return 0;
    }

    *r = ((a < 0) != (b < 0)) ? -(I64)q : (I64)q;
    return 1;
}

/* "-123.45": trailing zeros (and a bare point) are dropped.  At most 20 characters. */
static void fx_format(I64 v, char *out)
{
    U64 u = mag(v), ip = u / SCALE;
    unsigned fp = (unsigned)(u % SCALE);
    char tmp[24];
    int n = 0, i;

    if (v < 0) {
        *out++ = '-';
    }

    do {
        tmp[n++] = (char)('0' + ip % 10);
        ip /= 10;
    } while (ip);
    while (n) {
        *out++ = tmp[--n];
    }

    if (fp) {
        for (i = 5; i >= 0; i--) {
            tmp[i] = (char)('0' + fp % 10);
            fp /= 10;
        }
        n = 6;
        while (tmp[n - 1] == '0') {
            n--;
        }
        *out++ = '.';
        for (i = 0; i < n; i++) {
            *out++ = tmp[i];
        }
    }

    *out = 0;
}

/* ---------------------------------------------------------------- calculator */

static I64 g_acc;            /* left operand while g_op is pending */
static I64 g_cur;            /* the value shown when not typing */
static char g_op;            /* pending '+', '-', '*', '/' or 0 */
static char g_ent[24] = "0"; /* the number being typed (digits and a point) */
static int g_neg;            /* ... and its sign */
static int g_entering;
static int g_err;

static void clear_all(void)
{
    g_acc = g_cur = 0;
    g_op = 0;
    g_ent[0] = '0';
    g_ent[1] = 0;
    g_neg = g_entering = g_err = 0;
}

static I64 entry_value(void)
{
    I64 ip = 0, fp = 0;
    int i = 0, nd = 0;
    for (; g_ent[i] && g_ent[i] != '.'; i++) {
        ip = ip * 10 + (g_ent[i] - '0');
    }

    if (g_ent[i] == '.') {
        for (i++; g_ent[i]; i++, nd++) {
            fp = fp * 10 + (g_ent[i] - '0');
        }
    }

    for (; nd < 6; nd++) {
        fp *= 10;
    }
    ip = ip * SCALE + fp;
    return g_neg ? -ip : ip;
}

static I64 shown_value(void) { return g_entering ? entry_value() : g_cur; }

static int apply(I64 a, char op, I64 b, I64 *r)
{
    switch (op) {
    case '+': return fx_add(a, b, r);
    case '-': return fx_add(a, -b, r);
    case '*': return fx_mul(a, b, r);
    case '/': return fx_div(a, b, r);
    }
    return 0;
}

static void start_entry(void)
{
    if (g_err) {
        clear_all();
    }

    if (!g_entering) {
        g_ent[0] = '0';
        g_ent[1] = 0;
        g_neg = 0;
        g_entering = 1;
    }
}

static void key_digit(int d)
{
    int len, dot = -1, i;
    start_entry();
    len = mlen(g_ent);
    for (i = 0; i < len; i++) {
        if (g_ent[i] == '.') {
            dot = i;
        }
    }

    if (dot < 0) {
        if (len == 1 && g_ent[0] == '0') { /* replace the lone zero */
            g_ent[0] = (char)('0' + d);
            return;
        }

        if (len >= 12) {
            return;
        }
    } else if (len - dot - 1 >= 6) {
        return;
    }

    g_ent[len] = (char)('0' + d);
    g_ent[len + 1] = 0;
}

static void key_point(void)
{
    int len, i;
    start_entry();
    len = mlen(g_ent);
    for (i = 0; i < len; i++) {
        if (g_ent[i] == '.') {
            return;
        }
    }
    g_ent[len] = '.';
    g_ent[len + 1] = 0;
}

static void key_back(void)
{
    int len;

    if (g_err) {
        clear_all();
        return;
    }

    if (!g_entering) {
        return;
    }

    len = mlen(g_ent);
    if (len > 1) {
        g_ent[len - 1] = 0;
    } else {
        g_ent[0] = '0';
        g_neg = 0;
    }
}

static void key_sign(void)
{
    if (g_err) {
        return;
    }

    if (g_entering) {
        g_neg = !g_neg;
    } else {
        g_cur = -g_cur;
    }
}

/* An operator: finish a pending operation if a second operand was typed, then wait
   for the next operand.  Pressing operators in a row just replaces the operator. */
static void key_op(char op)
{
    I64 v, r;

    if (g_err) {
        return;
    }

    v = shown_value();

    if (g_op && g_entering) {
        if (!apply(g_acc, g_op, v, &r)) {
            clear_all();
            g_err = 1;
            return;
        }

        g_acc = r;
    } else {
        g_acc = v;
    }

    g_op = op;
    g_cur = g_acc;
    g_entering = 0;
}

static void key_equals(void)
{
    I64 v, r;

    if (g_err) {
        return;
    }

    v = shown_value();

    if (g_op) {
        if (!apply(g_acc, g_op, v, &r)) {
            clear_all();
            g_err = 1;
            return;
        }

        v = r;
    }

    g_acc = g_cur = v;
    g_op = 0;
    g_entering = 0;
}

/* Key codes: the character itself, 'C' clear, 'B' backspace, 'S' sign. */
static void do_key(char k)
{
    if (k >= '0' && k <= '9') {
        key_digit(k - '0');
    } else if (k == '.') {
        key_point();
    } else if (k == '+' || k == '-' || k == '*' || k == '/') {
        key_op(k);
    } else if (k == '=') {
        key_equals();
    } else if (k == 'C') {
        clear_all();
    } else if (k == 'B') {
        key_back();
    } else if (k == 'S') {
        key_sign();
    }
}

/* ------------------------------------------------------------------- window */

#define PAD      12
#define GAP      8
#define BTN_W    72
#define BTN_H    48
#define DISP_H   68
#define CLIENT_W (2 * PAD + 4 * BTN_W + 3 * GAP)
#define CLIENT_H (PAD + DISP_H + PAD + 5 * BTN_H + 4 * GAP + PAD)
#define NBTN     19
#define T_HOVER  1
#define T_FLASH  2

enum { K_NUM, K_OP, K_FN, K_EQ };

typedef struct Btn {
    char label[4];
    char key, kind, col, row, span;
} Btn;

static const Btn g_btn[NBTN] = {
    {"C", 'C', K_FN, 0, 0, 1},  {"<-", 'B', K_FN, 1, 0, 1}, {"+/-", 'S', K_FN, 2, 0, 1},
    {"/", '/', K_OP, 3, 0, 1},  {"7", '7', K_NUM, 0, 1, 1}, {"8", '8', K_NUM, 1, 1, 1},
    {"9", '9', K_NUM, 2, 1, 1}, {"*", '*', K_OP, 3, 1, 1},  {"4", '4', K_NUM, 0, 2, 1},
    {"5", '5', K_NUM, 1, 2, 1}, {"6", '6', K_NUM, 2, 2, 1}, {"-", '-', K_OP, 3, 2, 1},
    {"1", '1', K_NUM, 0, 3, 1}, {"2", '2', K_NUM, 1, 3, 1}, {"3", '3', K_NUM, 2, 3, 1},
    {"+", '+', K_OP, 3, 3, 1},  {"0", '0', K_NUM, 0, 4, 2}, {".", '.', K_NUM, 2, 4, 1},
    {"=", '=', K_EQ, 3, 4, 1}};

/* background per kind: normal, hover, pressed */
static const COLORREF g_bg[4][3] = {{C_SURFACE0, C_SURFACE1, C_SURFACE2},
                                    {C_SURFACE1, C_SURFACE2, C_OVERLAY},
                                    {C_SURFACE0, C_SURFACE1, C_SURFACE2},
                                    {C_BLUE, C_LAVENDER, C_BLUE_DARK}};

static HFONT g_big;
static HDC g_mem; /* back buffer, CLIENT_W x CLIENT_H */
static HBITMAP g_bmp;
static HGDIOBJ g_oldbmp;
static int g_bw, g_bh;
static int g_hover = -1, g_press = -1, g_flash = -1;
static int g_watch; /* T_HOVER is running */

static void btn_rect(int i, RECT *r)
{
    const Btn *b = &g_btn[i];
    r->left = PAD + b->col * (BTN_W + GAP);
    r->top = PAD + DISP_H + PAD + b->row * (BTN_H + GAP);
    r->right = r->left + b->span * BTN_W + (b->span - 1) * GAP;
    r->bottom = r->top + BTN_H;
}

static int hit(int x, int y)
{
    RECT r;
    int i;
    for (i = 0; i < NBTN; i++) {
        btn_rect(i, &r);

        if (pt_in(&r, x, y)) {
            return i;
        }
    }
    return -1;
}

static void draw(HDC dc, int w, int h)
{
    char buf[40];
    RECT r;
    HGDIOBJ oldf;
    int i, n, tw, th, state, right = w - PAD - 12;

    fill_r(dc, 0, 0, w, h, C_BASE);
    SetBkMode(dc, TRANSPARENT);

    /* display: the pending operation in small text, the number in large text */
    r.left = PAD;
    r.top = PAD;
    r.right = w - PAD;
    r.bottom = PAD + DISP_H;
    round_r(dc, r.left, r.top, r.right, r.bottom, 8, C_MANTLE, C_SURFACE1);

    if (g_op && !g_err) {
        fx_format(g_acc, buf);
        n = mlen(buf);
        buf[n] = ' ';
        buf[n + 1] = g_op;
        buf[n + 2] = 0;
        SetTextColor(dc, C_SUBTEXT);
        TextOutA(dc, right - ui_text_w(dc, buf, 8), PAD + 8, buf, n + 2);
    }

    if (g_err) {
        buf[0] = 'E';
        buf[1] = 'r';
        buf[2] = 'r';
        buf[3] = 'o';
        buf[4] = 'r';
        buf[5] = 0;
    } else if (g_entering) {
        n = 0;

        if (g_neg) {
            buf[n++] = '-';
        }

        for (i = 0; g_ent[i]; i++) {
            buf[n++] = g_ent[i];
        }
        buf[n] = 0;
    } else {
        fx_format(g_cur, buf);
    }

    SetTextColor(dc, g_err ? C_RED : C_TEXT);
    oldf = g_big ? SelectObject(dc, g_big) : NULL;

    tw = ui_text_w(dc, buf, 14);
    if (tw <= w - 2 * PAD - 16) {
        TextOutA(dc, right - tw, PAD + 30, buf, mlen(buf));

        if (g_big) {
            SelectObject(dc, oldf);
        }
    } else { /* does not fit in the large font */
        if (g_big) {
            SelectObject(dc, oldf);
        }

        TextOutA(dc, right - ui_text_w(dc, buf, 8), PAD + 38, buf, mlen(buf));
    }

    /* buttons */
    oldf = g_big ? SelectObject(dc, g_big) : NULL;
    th = ui_font_h(dc, 28);
    for (i = 0; i < NBTN; i++) {
        const Btn *b = &g_btn[i];
        btn_rect(i, &r);
        state = (i == g_flash || (i == g_press && i == g_hover)) ? 2
                : (i == g_hover && g_press < 0)                  ? 1
                                                                 : 0;
        {
            COLORREF bg = g_bg[(int)b->kind][state];
            COLORREF bd = b->kind == K_EQ ? (state == 1 ? C_LAVENDER : C_BLUE_DARK)
                                          : (state == 1 ? C_SURFACE2 : C_SURFACE1);

            if (state != 2) {
                round_fill(dc, r.left, r.top + 2, r.right, r.bottom + 1, 8,
                           b->kind == K_EQ ? C_BLUE_DARK : C_CRUST);
            }

            round_r(dc, r.left, r.top + (state == 2 ? 1 : 0), r.right,
                    r.bottom - (state == 2 ? 0 : 1), 8, bg, bd);
        }
        SetTextColor(dc, b->kind == K_EQ   ? C_CRUST
                         : b->kind == K_OP ? C_BLUE
                         : b->key == 'C'   ? C_RED
                         : b->kind == K_FN ? C_PEACH
                                           : C_TEXT);
        n = mlen(b->label);
        tw = ui_text_w(dc, b->label, 14);
        TextOutA(dc, r.left + (r.right - r.left - tw) / 2,
                 r.top + (BTN_H - th) / 2 + (state == 2 ? 1 : -1), b->label, n);
    }

    if (g_big) {
        SelectObject(dc, oldf);
    }
}

static int back_ensure(HDC ref, int w, int h)
{
    if (g_mem && g_bw == w && g_bh == h) {
        return 1;
    }

    if (g_mem) {
        SelectObject(g_mem, g_oldbmp);
        DeleteObject(g_bmp);
        DeleteDC(g_mem);
        g_mem = NULL;
    }

    if (w <= 0 || h <= 0) {
        return 0;
    }

    g_mem = CreateCompatibleDC(ref);
    if (!g_mem) {
        return 0;
    }

    g_bmp = CreateCompatibleBitmap(ref, w, h);
    if (!g_bmp) {
        DeleteDC(g_mem);
        g_mem = NULL;
        return 0;
    }

    g_oldbmp = SelectObject(g_mem, g_bmp);
    g_bw = w;
    g_bh = h;
    return 1;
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
    if (w > 0 && h > 0) {
        if (back_ensure(dc, w, h)) {
            draw(g_mem, w, h);
            BitBlt(dc, 0, 0, w, h, g_mem, 0, 0, SRCCOPY);
        } else {
            draw(dc, w, h);
        }
    }

    EndPaint(hwnd, &ps);
}

static void redraw(HWND hwnd) { InvalidateRect(hwnd, NULL, FALSE); }

/* A key from the keyboard: act on it and flash its button. */
static void type_key(HWND hwnd, char k)
{
    int i;
    do_key(k);
    for (i = 0; i < NBTN; i++) {
        if (g_btn[i].key == k) {
            g_flash = i;
            SetTimer(hwnd, T_FLASH, 120, NULL);
            break;
        }
    }
    redraw(hwnd);
}

static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    static int s_tracking_leave = 0;
    int x = (short)LOWORD(lp), y = (short)HIWORD(lp), h;
    POINT pt;
    RECT rc;

    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: on_paint(hwnd); return 0;
    case WM_MOUSEMOVE:
        ui_track_mouse_leave(hwnd, &s_tracking_leave);

        h = hit(x, y);
        if (h != g_hover) {
            g_hover = h;
            redraw(hwnd);
        }

        if (h >= 0 && !g_watch) { /* poll for the pointer leaving the window */
            g_watch = 1;
            SetTimer(hwnd, T_HOVER, 100, NULL);
        }

        return 0;
    case WM_MOUSELEAVE:
        s_tracking_leave = 0;

        if (g_press < 0 && g_hover >= 0) {
            g_hover = -1;
            redraw(hwnd);
        }

        return 0;
    case WM_LBUTTONDOWN:
        g_hover = hit(x, y);
        if (g_hover >= 0) {
            g_press = g_hover;
            SetCapture(hwnd);
        }

        redraw(hwnd);
        return 0;
    case WM_LBUTTONUP:
        if (g_press >= 0) {
            h = g_press;
            g_press = -1;
            ReleaseCapture();

            g_hover = hit(x, y);
            if (g_hover == h) {
                do_key(g_btn[h].key);
            }

            redraw(hwnd);
        }

        return 0;
    case WM_TIMER:
        if (wp == T_FLASH) {
            KillTimer(hwnd, T_FLASH);
            g_flash = -1;
            redraw(hwnd);
        } else if (wp == T_HOVER) {
            if (g_press < 0 && g_hover >= 0 && GetCursorPos(&pt) && ScreenToClient(hwnd, &pt) &&
                GetClientRect(hwnd, &rc) &&
                (pt.x < 0 || pt.y < 0 || pt.x >= rc.right || pt.y >= rc.bottom)) {
                g_hover = -1;
                redraw(hwnd);
            }

            if (g_hover < 0 && g_press < 0) {
                KillTimer(hwnd, T_HOVER);
                g_watch = 0;
            }
        }

        return 0;
    case WM_KEYDOWN: /* these three may or may not also arrive as WM_CHAR */
        if (wp == VK_RETURN) {
            type_key(hwnd, '=');
        } else if (wp == VK_BACK) {
            type_key(hwnd, 'B');
        } else if (wp == VK_ESCAPE || wp == VK_DELETE) {
            type_key(hwnd, 'C');
        }

        return 0;
    case WM_CHAR:
        if ((wp >= '0' && wp <= '9') || wp == '+' || wp == '-' || wp == '*' || wp == '/' ||
            wp == '=' || wp == '.') {
            type_key(hwnd, (char)wp);
        } else if (wp == ',') {
            type_key(hwnd, '.');
        } else if (wp == 'c' || wp == 'C') {
            type_key(hwnd, 'C');
        }

        return 0;
    case WM_CLOSE: DestroyWindow(hwnd); return 0;
    case WM_DESTROY:
        KillTimer(hwnd, T_HOVER);
        KillTimer(hwnd, T_FLASH);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

void entry(void)
{
    static const char cls[] = "PetraCalc";
    HINSTANCE inst = GetModuleHandleA(NULL);
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX; /* fixed size */
    WNDCLASSA wc;
    RECT rc;
    HWND hwnd;
    MSG msg;

    g_big = CreateFontA(28, 0, 0, 0, FW_NORMAL, 0, 0, 0, ANSI_CHARSET, OUT_DEFAULT_PRECIS,
                        CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY, FIXED_PITCH | FF_MODERN, "Consolas");

    memset(&wc, 0, sizeof wc);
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

    hwnd = CreateWindowExA(0, cls, "Calculator", style, CW_USEDEFAULT, CW_USEDEFAULT,
                           rc.right - rc.left, rc.bottom - rc.top, NULL, NULL, inst, NULL);
    if (!hwnd) {
        ExitProcess(1);
    }

    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }

    if (g_big) {
        DeleteObject(g_big);
    }

    ExitProcess(0);
}

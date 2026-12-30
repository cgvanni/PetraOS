/* plasma.c - animation demo: a 480x300 plasma computed per pixel into a 32-bpp
   top-down buffer and pushed 1:1 with SetDIBitsToDevice from a PeekMessage loop.
   At most FPS frames per second: the window manager composes the screen at most
   every 1/60 s (FRAME_TICKS in kernel/gui/wm.c), so more frames are never seen and only
   hold the kernel lock. Between frames, and while the window is minimised, the loop
   waits in MsgWaitForMultipleObjectsEx.  Integer math only: each pixel is four table
   lookups and a few adds (two per-frame row/column tables plus two moving ring
   patterns read from one precomputed distance map).  The title shows the frame rate
   twice a second.  Space pauses, Escape quits. */
#include "ui.h"

#define W   480
#define H   300
#define BW  (2 * W) /* the distance map covers every centre position */
#define BH  (2 * H)
#define FPS 60

static int g_s[256];     /* sin(i * 2pi/256) * 127 */
static DWORD g_pal[256]; /* cyclic palette, 0x00RRGGBB */
static DWORD *g_pix;     /* W x H pixels, top-down */
static BYTE *g_dist;     /* BW x BH: 4 * distance from the middle, mod 256 */
static int g_xa[W], g_ya[H];
static BITMAPINFO g_bmi;
static HWND g_hwnd;
static int g_paused;
static int g_use_qpc;
static LONGLONG g_freq = 1000;

/* The palette runs through these and back to the first, 32 steps each. */
static const BYTE g_stops[8][3] = {{30, 30, 46}, {137, 180, 250}, {203, 166, 247}, {243, 139, 168},
                                   {17, 17, 27}, {250, 179, 135}, {249, 226, 175}, {148, 226, 213}};

static unsigned isqrt(unsigned v)
{
    unsigned r = 0, b = 1u << 30;
    while (b > v) {
        b >>= 2;
    }
    while (b) {
        if (v >= r + b) {
            v -= r + b;
            r = (r >> 1) + b;
        } else {
            r >>= 1;
        }

        b >>= 2;
    }
    return r;
}

static int tables_init(void)
{
    int q[65];
    int i, ax, ay;

    /* quarter wave from the Taylor series in Q30, then mirrored to a full period */
    for (i = 0; i <= 64; i++) {
        LONGLONG x = (LONGLONG)1686629713 * i / 64; /* pi/2 * 2^30 * i / 64 */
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
        q[i] = (int)((s * 127 + (1 << 29)) >> 30);
    }
    for (i = 0; i < 64; i++) {
        g_s[i] = q[i];
        g_s[64 + i] = q[64 - i];
        g_s[128 + i] = -q[i];
        g_s[192 + i] = -q[64 - i];
    }

    for (i = 0; i < 256; i++) {
        const BYTE *a = g_stops[i >> 5], *b = g_stops[((i >> 5) + 1) & 7];
        int f = i & 31;
        DWORD r = (DWORD)(a[0] + (b[0] - a[0]) * f / 32);
        DWORD g = (DWORD)(a[1] + (b[1] - a[1]) * f / 32);
        DWORD bl = (DWORD)(a[2] + (b[2] - a[2]) * f / 32);
        g_pal[i] = (r << 16) | (g << 8) | bl;
    }

    g_pix = (DWORD *)VirtualAlloc(NULL, W * H * 4, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);

    g_dist = (BYTE *)VirtualAlloc(NULL, BW * BH, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!g_pix || !g_dist) {
        return 0;
    }

    /* one quadrant computed, mirrored into the other three */
    for (ay = 0; ay <= H; ay++) {
        for (ax = 0; ax <= W; ax++) {
            BYTE d = (BYTE)isqrt((unsigned)(ax * ax + ay * ay) * 16);
            g_dist[(H - ay) * BW + (W - ax)] = d;

            if (ax < W) {
                g_dist[(H - ay) * BW + (W + ax)] = d;
            }

            if (ay < H) {
                g_dist[(H + ay) * BW + (W - ax)] = d;

                if (ax < W) {
                    g_dist[(H + ay) * BW + (W + ax)] = d;
                }
            }
        }
    }

    g_bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    g_bmi.bmiHeader.biWidth = W;
    g_bmi.bmiHeader.biHeight = -H; /* top-down */
    g_bmi.bmiHeader.biPlanes = 1;
    g_bmi.bmiHeader.biBitCount = 32;
    g_bmi.bmiHeader.biCompression = BI_RGB;
    return 1;
}

/* One frame at animation time t (milliseconds). */
static void render(unsigned t)
{
    int x, y;
    int px1 = W / 2 + g_s[(BYTE)(t / 37)] * (W / 2 - 40) / 127;
    int py1 = H / 2 + g_s[(BYTE)(t / 29 + 64)] * (H / 2 - 30) / 127;
    int px2 = W / 2 + g_s[(BYTE)(t / 43 + 100)] * (W / 2 - 40) / 127;
    int py2 = H / 2 + g_s[(BYTE)(t / 53 + 30)] * (H / 2 - 30) / 127;
    unsigned ph1 = 0u - t / 6, ph2 = t / 10;
    int rot = (int)((t / 20) & 255) * 2;
    const BYTE *d1 = g_dist + (H - py1) * BW + (W - px1);
    const BYTE *d2 = g_dist + (H - py2) * BW + (W - px2);
    DWORD *dst = g_pix;

    for (x = 0; x < W; x++) {
        g_xa[x] = g_s[(BYTE)(((unsigned)x * 520 + t * 14) >> 8)] +
                  g_s[(BYTE)(((unsigned)x * 290 - t * 9) >> 8)];
    }
    for (y = 0; y < H; y++) {
        g_ya[y] = g_s[(BYTE)(((unsigned)y * 610 + t * 11) >> 8)] +
                  g_s[(BYTE)(((unsigned)y * 350 - t * 17) >> 8)] + rot;
    }

    for (y = 0; y < H; y++) {
        int yv = g_ya[y];
        for (x = 0; x < W; x++) {
            int v = g_xa[x] + yv + g_s[(BYTE)(d1[x] + ph1)] + g_s[(BYTE)(d2[x] + ph2)];
            dst[x] = g_pal[(BYTE)(v >> 1)];
        }
        dst += W;
        d1 += BW;
        d2 += BW;
    }
}

static void blit(HDC dc)
{
    SetDIBitsToDevice(dc, 0, 0, W, H, 0, 0, 0, H, g_pix, &g_bmi, DIB_RGB_COLORS);
}

static LONGLONG now_ticks(void)
{
    LARGE_INTEGER t;

    if (g_use_qpc && QueryPerformanceCounter(&t)) {
        return t.QuadPart;
    }

    return (LONGLONG)GetTickCount();
}

static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    PAINTSTRUCT ps;
    HDC dc;

    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: /* exposed (or paused): show the last frame */
        dc = BeginPaint(hwnd, &ps);
        blit(dc);
        EndPaint(hwnd, &ps);
        return 0;
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) {
            PostMessageA(hwnd, WM_CLOSE, 0, 0);
        } else if (wp == VK_SPACE) {
            g_paused = !g_paused;
            if (g_paused) {
                SetWindowTextA(hwnd, "Plasma - paused");
            }
        }

        return 0;
    case WM_CLOSE: DestroyWindow(hwnd); return 0;
    case WM_DESTROY:
        g_hwnd = NULL;
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

void entry(void)
{
    static const char cls[] = "PetraPlasma";
    HINSTANCE inst = GetModuleHandleA(NULL);
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    WNDCLASSA wc;
    RECT rc;
    MSG msg;
    LARGE_INTEGER li;
    LONGLONG last, now, anim = 0, fps_t0, next, period;
    int frames = 0, was_paused = 0;
    char title[64];
    HDC dc;

    if (!tables_init()) {
        MessageBoxA(NULL, "Out of memory.", "Plasma", MB_OK);
        ExitProcess(1);
    }

    if (QueryPerformanceFrequency(&li) && li.QuadPart > 0) {
        g_freq = li.QuadPart;
        g_use_qpc = 1;
    }

    render(0);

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
    rc.right = W;
    rc.bottom = H;
    AdjustWindowRect(&rc, style, FALSE);

    g_hwnd = CreateWindowExA(0, cls, "Plasma", style, CW_USEDEFAULT, CW_USEDEFAULT,
                             rc.right - rc.left, rc.bottom - rc.top, NULL, NULL, inst, NULL);
    if (!g_hwnd) {
        ExitProcess(1);
    }

    ShowWindow(g_hwnd, SW_SHOW);
    UpdateWindow(g_hwnd);

    period = g_freq / FPS;
    last = fps_t0 = next = now_ticks();
    for (;;) {
        if (g_paused) { /* nothing to measure: block until something happens */
            if (GetMessageA(&msg, NULL, 0, 0) <= 0) {
                break;
            }

            TranslateMessage(&msg);
            DispatchMessageA(&msg);
            was_paused = 1;
            continue;
        }

        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                goto done;
            }

            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }

        if (!g_hwnd) {
            break;
        }

        if (g_paused) {
            continue;
        }

        if (IsIconic(g_hwnd)) { /* nothing is shown: wake on a message, look again after 250 ms */
            MsgWaitForMultipleObjectsEx(0, NULL, 250, QS_ALLINPUT, 0);
            was_paused = 1;
            continue;
        }

        now = now_ticks();
        if (now < next) { /* the next frame is due at `next` */
            DWORD ms = (DWORD)((next - now) * 1000 / g_freq);
            MsgWaitForMultipleObjectsEx(0, NULL, ms ? ms : 1, QS_ALLINPUT, 0);
            continue;
        }

        next = now - next < period ? next + period : now + period;

        if (was_paused) { /* the pause does not count as animation time */
            was_paused = 0;
            last = fps_t0 = now;
            frames = 0;
        }

        anim += now - last;
        last = now;
        render((unsigned)(anim * 1000 / g_freq));

        dc = GetDC(g_hwnd);
        if (dc) {
            blit(dc);
            ReleaseDC(g_hwnd, dc);
        }

        frames++;

        if (now - fps_t0 >= g_freq / 2 && now > fps_t0) {
            wsprintfA(title, "Plasma - %d fps", (int)(frames * g_freq / (now - fps_t0)));
            SetWindowTextA(g_hwnd, title);
            frames = 0;
            fps_t0 = now;
        }
    }
done:
    ExitProcess(0);
}

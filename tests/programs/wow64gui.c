/* wow64gui.c -- 32-bit (WoW64) Win32 GUI verification program for PetraOS.
 * Exercises RegisterClassExW, CreateWindowExW (CREATESTRUCT32), __stdcall WndProc
 * kernel->user32 callbacks, WM_PAINT/BeginPaint/FillRect/TextOutW/EndPaint,
 * SetTimer/WM_TIMER, GetMessageW/TranslateMessage/DispatchMessageW, PostQuitMessage.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#define MAGIC_LPPARAM ((LPVOID)0x13572468u)
#define TIMER_ID      1u

static int g_saw_nccreate = 0;
static int g_saw_create = 0;
static int g_saw_paint = 0;
static int g_saw_timer = 0;
static int g_param_ok = 0;
static int g_msg_text_ok = 0;

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_NCCREATE: {
        CREATESTRUCTW *cs = (CREATESTRUCTW *)lp;
        g_saw_nccreate = 1;

        if (cs && cs->lpCreateParams == MAGIC_LPPARAM) {
            g_param_ok = 1;
        }

        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    case WM_CREATE: {
        CREATESTRUCTW *cs = (CREATESTRUCTW *)lp;
        g_saw_create = 1;

        if (cs && cs->lpCreateParams != MAGIC_LPPARAM) {
            g_param_ok = 0;
        }

        SetTimer(hwnd, TIMER_ID, 60, NULL);
        return 0;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;

        HDC hdc = BeginPaint(hwnd, &ps);
        if (hdc) {
            RECT rc;
            GetClientRect(hwnd, &rc);
            HBRUSH br = CreateSolidBrush(RGB(28, 34, 46));
            FillRect(hdc, &rc, br);
            DeleteObject(br);
            SetBkMode(hdc, TRANSPARENT);
            SetTextColor(hdc, RGB(120, 230, 160));
            HFONT hf = CreateFontW(-16, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, 0, 0,
                                   L"Inter");
            HGDIOBJ oldf = hf ? SelectObject(hdc, hf) : NULL;
            const WCHAR text[] = L"PetraOS WoW64 32-bit GUI OK";
            TextOutW(hdc, 24, 40, text, (int)(sizeof(text) / sizeof(WCHAR) - 1));

            if (oldf) {
                SelectObject(hdc, oldf);
            }

            if (hf) {
                DeleteObject(hf);
            }

            g_saw_paint = 1;
            EndPaint(hwnd, &ps);
        }

        return 0;
    }
    case WM_TIMER:
        if (wp == TIMER_ID) {
            g_saw_timer = 1;
            KillTimer(hwnd, TIMER_ID);
            DestroyWindow(hwnd);
        }

        return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE hinst, HINSTANCE hprev, LPSTR cmd, int show)
{
    (void)hprev;
    (void)cmd;

    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = hinst;
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = L"PetraWow64GuiClass";

    if (!RegisterClassExW(&wc)) {
        return 10;
    }

    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"WoW64 32-bit GUI Test", WS_OVERLAPPEDWINDOW,
                                120, 120, 380, 180, NULL, NULL, hinst, MAGIC_LPPARAM);
    if (!hwnd) {
        return 11;
    }

    ShowWindow(hwnd, show ? show : SW_SHOW);
    UpdateWindow(hwnd);

    /* Test WM_SETTEXT / WM_GETTEXT 32-bit pointer marshaling through SendMessageW */
    SendMessageW(hwnd, WM_SETTEXT, 0, (LPARAM)L"WoW64TitleOK");
    WCHAR title_buf[64] = {0};

    LRESULT tlen = SendMessageW(hwnd, WM_GETTEXT, 64, (LPARAM)title_buf);
    if (tlen == 12 && title_buf[0] == L'W' && title_buf[11] == L'K') {
        g_msg_text_ok = 1;
    }

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    int ok =
        g_saw_nccreate && g_saw_create && g_param_ok && g_saw_paint && g_saw_timer && g_msg_text_ok;

    /* Write status result to C:\wow64gui.out so console/test harness can inspect it */
    HANDLE hf = CreateFileA("C:\\wow64gui.out", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf != INVALID_HANDLE_VALUE) {
        const char *res = ok ? "WOW64GUI PASS\n" : "WOW64GUI FAIL\n";
        DWORD nw = 0;
        WriteFile(hf, res, 14, &nw, NULL);
        CloseHandle(hf);
    }

    if (!ok) {
        if (!g_saw_nccreate) {
            return 20;
        }

        if (!g_saw_create) {
            return 21;
        }

        if (!g_param_ok) {
            return 22;
        }

        if (!g_saw_paint) {
            return 23;
        }

        if (!g_saw_timer) {
            return 24;
        }

        return 25;
    }

    return 0;
}

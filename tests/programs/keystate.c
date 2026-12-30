/* keystate.c - GetAsyncKeyState, GetKeyState, GetKeyboardState and GetCursorPos:
   the cost of one call, and the rules Windows gives them, checked against input
   that tests/suite/test.py sends through the QEMU monitor while this program runs.

   - GetAsyncKeyState reads the keyboard as it is now: bit 15 = held, bit 0 = pressed
     since the previous GetAsyncKeyState call of this process.
   - GetKeyState and GetKeyboardState read the state of the calling thread, which
     changes only when the thread reads keyboard and mouse-button messages from its
     queue (0xFF80 = held, bit 0 = toggled by each press).
   - GetCursorPos reads the cursor position in screen coordinates.
   Before that it checks that MsgWaitForMultipleObjectsEx ends for an object set by
   another thread, a posted message, a waitable timer and its timeout, and prints
   the time from SetEvent in another thread to its return.

   Usage:   keystate &        then: hold B for 1 s; then click into the window
   Output:  keystate: <function>: <n.nn> ns per call   (one line per function)
            keystate: MsgWaitForMultipleObjectsEx: ... us after SetEvent (median of 15)
            keystate: ready                            (the window has the focus)
            keystate: ... ok                           (one line per rule)
            keystate: click                            (waiting for the click)
            keystate: cursor X,Y ok
            keystate: PASS                             (exit 0; FAIL ... and exit 1 otherwise) */
#define TEST_NAME "keystate"
#include "ptest.h"

typedef unsigned short u16;

#define RUN_US  200000
#define WAIT_MS 30000
#define VK_B    'B'

static volatile u64 sink;

typedef void (*BenchFn)(int n);

static void b_async(int n)
{
    u64 s = 0;
    while (n--) {
        s += (u16)GetAsyncKeyState(VK_SHIFT);
    }
    sink = s;
}
static void b_key(int n)
{
    u64 s = 0;
    while (n--) {
        s += (u16)GetKeyState(VK_SHIFT);
    }
    sink = s;
}
static void b_keyboard(int n)
{
    BYTE k[256];
    u64 s = 0;
    while (n--) {
        GetKeyboardState(k);
        s += k[VK_SHIFT];
    }
    sink = s;
}
static void b_cursor(int n)
{
    POINT p;
    u64 s = 0;
    while (n--) {
        GetCursorPos(&p);
        s += (u64)p.x;
    }
    sink = s;
}

/* Nanoseconds per call of f (n calls per invocation), in hundredths. */
static u64 cost(BenchFn f)
{
    u64 calls = 0, t, t0 = now_us();
    int n = 64;
    do {
        f(n);
        calls += (u64)n;

        if (n < 65536) {
            n *= 2;
        }

        t = now_us() - t0;
    } while (t < RUN_US);
    return t * 100000u / calls;
}

static int g_focus;

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
    if (m == WM_SETFOCUS) {
        g_focus = 1;
    }

    if (m == WM_CLOSE) {
        return 0; /* only the program ends itself */
    }

    if (m == WM_PAINT) {
        PAINTSTRUCT ps;
        BeginPaint(h, &ps);
        EndPaint(h, &ps);
        return 0;
    }

    return DefWindowProcA(h, m, wp, lp);
}

/* MsgWaitForMultipleObjectsEx while a second thread, 20 ms after it starts,
   sets the event (mode 1) or posts WM_USER to the window (mode 2). */
static HANDLE g_ev;
static HWND g_hwnd;
static volatile LONG g_mode;
static volatile u64 g_set_us;

static DWORD WINAPI helper(void *p)
{
    (void)p;
    Sleep(20);
    g_set_us = now_us();

    if (g_mode == 1) {
        SetEvent(g_ev);
    } else {
        PostMessageA(g_hwnd, WM_USER, 0, 0);
    }

    return 0;
}

static void drain(void)
{
    MSG m;
    while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) {
        DispatchMessageA(&m);
    }
}

static DWORD msgwait_with_helper(int mode, u64 *after_us)
{
    HANDLE t;
    DWORD r;
    drain();
    g_mode = mode;
    g_set_us = 0;

    if (!(t = CreateThread(NULL, 0, helper, NULL, 0, NULL))) {
        die("CreateThread error %u", GetLastError());
    }

    r = MsgWaitForMultipleObjectsEx(1, &g_ev, 5000, QS_ALLINPUT, 0);
    *after_us = now_us() - g_set_us;
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
    return r;
}

static void msgwait_checks(void)
{
    u64 lat[15], us, t;
    LARGE_INTEGER due;
    HANDLE tm;
    DWORD r;
    int i, j;

    if (!(g_ev = CreateEventA(NULL, FALSE, FALSE, NULL))) {
        die("CreateEvent error %u", GetLastError());
    }

    for (i = 0; i < 15; i++) {
        if ((r = msgwait_with_helper(1, &lat[i])) != WAIT_OBJECT_0) {
            die("MsgWaitForMultipleObjectsEx = %x after SetEvent", r);
        }

        for (j = i; j > 0 && lat[j - 1] > lat[j]; j--) {
            us = lat[j];
            lat[j] = lat[j - 1];
            lat[j - 1] = us;
        }
    }
    say("MsgWaitForMultipleObjectsEx: %U us after SetEvent in another thread (median of 15)",
        lat[7]);

    if ((r = msgwait_with_helper(2, &us)) != 1) {
        die("MsgWaitForMultipleObjectsEx = %x after PostMessage", r);
    }

    drain();

    if ((r = MsgWaitForMultipleObjectsEx(1, &g_ev, 30, QS_ALLINPUT, 0)) != WAIT_TIMEOUT) {
        die("MsgWaitForMultipleObjectsEx = %x, expected WAIT_TIMEOUT", r);
    }

    if (!(tm = CreateWaitableTimerA(NULL, TRUE, NULL))) {
        die("CreateWaitableTimer error %u", GetLastError());
    }

    due.QuadPart = -200000; /* 20 ms from now */

    if (!SetWaitableTimer(tm, &due, 0, NULL, NULL, FALSE)) {
        die("SetWaitableTimer error %u", GetLastError());
    }

    t = now_us();
    r = MsgWaitForMultipleObjectsEx(1, &tm, 5000, QS_ALLINPUT, 0);

    t = now_us() - t;
    if (r != WAIT_OBJECT_0 || t > 1000000u) {
        die("MsgWaitForMultipleObjectsEx on a 20 ms timer = %x after %U us", r, t);
    }

    CloseHandle(tm);
    say("MsgWaitForMultipleObjectsEx: object, posted message, waitable timer, timeout ok");
}

/* Next message of this thread, removed from the queue; 0 once the time is past end. */
static int next_msg(MSG *msg, u64 end)
{
    while (!PeekMessageA(msg, NULL, 0, 0, PM_REMOVE)) {
        if (now_us() > end) {
            return 0;
        }

        Sleep(5);
    }
    return 1;
}

static int held(SHORT v) { return (v & 0x8000) != 0; }

void entry(void)
{
    WNDCLASSA wc;
    HWND hwnd;
    MSG msg;
    BYTE kb[256];
    POINT p;
    SHORT a, k;
    int t0, down_seen = 0, up_seen = 0, clicked = 0;
    u64 end;

    say("GetAsyncKeyState: %F ns per call", cost(b_async));
    say("GetKeyState: %F ns per call", cost(b_key));
    say("GetKeyboardState: %F ns per call", cost(b_keyboard));
    say("GetCursorPos: %F ns per call", cost(b_cursor));

    if (GetCursorPos(NULL) || GetLastError() != ERROR_NOACCESS) {
        die("GetCursorPos(NULL) did not fail with ERROR_NOACCESS");
    }

    if (GetKeyboardState(NULL) || GetLastError() != ERROR_NOACCESS) {
        die("GetKeyboardState(NULL) did not fail with ERROR_NOACCESS");
    }

    if (GetAsyncKeyState(0x100) || GetKeyState(0x100)) {
        die("a virtual-key code above 255 does not read 0");
    }

    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "keystate";

    if (!RegisterClassA(&wc)) {
        die("RegisterClass error %u", GetLastError());
    }

    hwnd = CreateWindowExA(0, "keystate", "Key State", WS_OVERLAPPEDWINDOW, 200, 150, 320, 200,
                           NULL, NULL, wc.hInstance, NULL);
    if (!hwnd) {
        die("CreateWindowEx error %u", GetLastError());
    }

    ShowWindow(hwnd, SW_SHOW);
    end = now_us() + WAIT_MS * 1000u;
    while (!g_focus) {
        if (!next_msg(&msg, end)) {
            die("the window did not get the focus");
        }

        DispatchMessageA(&msg);
    }
    g_hwnd = hwnd;
    msgwait_checks();

    /* B is up; the first call of the process only sets the reference. */
    if (GetAsyncKeyState(VK_B) || GetKeyState(VK_B) < 0) {
        die("B reads as held before it was pressed");
    }

    t0 = GetKeyState(VK_B) & 1;
    say("ready");

    /* B goes down and up while this thread reads no message. */
    end = now_us() + WAIT_MS * 1000u;
    while (!held(a = GetAsyncKeyState(VK_B))) {
        if (now_us() > end) {
            die("GetAsyncKeyState never saw B held");
        }

        Sleep(1);
    }
    k = GetKeyState(VK_B);

    if (!(a & 1)) {
        die("GetAsyncKeyState(B) = %x: bit 0 (pressed since the last call) is clear", (u16)a);
    }

    if (k < 0) {
        die("GetKeyState(B) = %x: held before the thread read WM_KEYDOWN", (u16)k);
    }

    a = GetAsyncKeyState(VK_B);
    if (!held(a) || (a & 1)) {
        die("second GetAsyncKeyState(B) = %x, expected 8000", (u16)a);
    }

    while (held(GetAsyncKeyState(VK_B))) {
        if (now_us() > end) {
            die("GetAsyncKeyState never saw B released");
        }

        Sleep(1);
    }

    if (GetKeyState(VK_B) != t0) {
        die("GetKeyState(B) changed before the thread read a message");
    }

    say("GetAsyncKeyState ahead of the message queue ok");

    /* The thread reads WM_KEYDOWN and WM_KEYUP of B: GetKeyState follows them. */
    end = now_us() + WAIT_MS * 1000u;
    while (!up_seen) {
        if (!next_msg(&msg, end)) {
            die("WM_KEYUP for B did not arrive");
        }

        if (msg.wParam == VK_B && msg.message == WM_KEYDOWN) {
            k = GetKeyState(VK_B);
            if ((u16)k != (u16)(0xFF80 | (t0 ^ 1))) {
                die("GetKeyState(B) = %x during WM_KEYDOWN", (u16)k);
            }

            if (!GetKeyboardState(kb) || kb[VK_B] != (BYTE)(0x80 | (t0 ^ 1))) {
                die("GetKeyboardState()[B] = %x during WM_KEYDOWN", kb[VK_B]);
            }

            down_seen = 1;
        } else if (msg.wParam == VK_B && msg.message == WM_KEYUP) {
            k = GetKeyState(VK_B);
            if (!down_seen || (u16)k != (u16)(t0 ^ 1)) {
                die("GetKeyState(B) = %x during WM_KEYUP", (u16)k);
            }

            if (!GetKeyboardState(kb) || kb[VK_B] != (BYTE)(t0 ^ 1)) {
                die("GetKeyboardState()[B] = %x during WM_KEYUP", kb[VK_B]);
            }

            up_seen = 1;
        }

        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }

    if (GetAsyncKeyState(VK_B) & 1) {
        die("GetAsyncKeyState(B) reports a second press");
    }

    say("GetKeyState and GetKeyboardState follow the messages read ok");

    /* A click: VK_LBUTTON follows the button messages, GetCursorPos the cursor. */
    say("click");
    end = now_us() + WAIT_MS * 1000u;
    for (;;) {
        if (!next_msg(&msg, end)) {
            die("the click did not arrive");
        }

        if (msg.message == WM_LBUTTONDOWN) {
            POINT c;
            c.x = (short)LOWORD(msg.lParam);
            c.y = (short)HIWORD(msg.lParam);
            ClientToScreen(hwnd, &c);

            if (GetKeyState(VK_LBUTTON) >= 0) {
                die("GetKeyState(VK_LBUTTON) not held during WM_LBUTTONDOWN");
            }

            if (!GetCursorPos(&p) || p.x != c.x || p.y != c.y) {
                die("GetCursorPos %d,%d, the click was at %d,%d", p.x, p.y, c.x, c.y);
            }

            clicked = 1;
        } else if (msg.message == WM_LBUTTONUP) {
            if (!clicked || GetKeyState(VK_LBUTTON) < 0) {
                die("GetKeyState(VK_LBUTTON) held during WM_LBUTTONUP");
            }

            break;
        }

        DispatchMessageA(&msg);
    }
    say("cursor %d,%d ok", p.x, p.y);
    DestroyWindow(hwnd);
    pass();
}

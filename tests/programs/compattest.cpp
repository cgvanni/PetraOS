/* compattest.cpp -- regression test for Win32/NTDLL/MSVCRT/PE/Process/GUI
 * compatibility APIs added for unmodified Windows x64 applications. */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <wininet.h>
#include <sensapi.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "compat_ordinals.h"
#include "devcompat.h"

static int g_fail = 0;

static void check(int cond, const char *name)
{
    if (!cond) {
        printf("compattest: FAIL %s (err=%lu)\n", name, (unsigned long)GetLastError());
        g_fail++;
    }
}

static volatile LONG g_tp_ran = 0;
static VOID CALLBACK tp_cb(PTP_CALLBACK_INSTANCE inst, PVOID ctx, PTP_WORK work)
{
    (void)inst;
    (void)work;
    InterlockedAdd(&g_tp_ran, (LONG)(intptr_t)ctx);
}

static volatile LONG g_uef_ran = 0;
static LONG WINAPI test_uef(EXCEPTION_POINTERS *ep)
{
    (void)ep;
    InterlockedIncrement(&g_uef_ran);
    return 0x1234;
}

static void test_ntdll_and_pe(void)
{
    HMODULE hnt = GetModuleHandleA("ntdll.dll");
    if (!hnt) {
        hnt = LoadLibraryA("ntdll.dll");
    }

    check(hnt != NULL, "load ntdll.dll");

    typedef LONG(WINAPI * RtlGetVersion_t)(OSVERSIONINFOW *);
    RtlGetVersion_t pGetVer = (RtlGetVersion_t)GetProcAddress(hnt, "RtlGetVersion");
    check(pGetVer != NULL, "ntdll!RtlGetVersion");

    if (pGetVer) {
        OSVERSIONINFOW vi;
        memset(&vi, 0, sizeof vi);
        vi.dwOSVersionInfoSize = sizeof vi;
        check(pGetVer(&vi) == 0 && vi.dwMajorVersion == 10 && vi.dwBuildNumber >= 19045,
              "RtlGetVersion values");
    }

    typedef ULONG(WINAPI * RtlNtStatusToDosError_t)(LONG);
    RtlNtStatusToDosError_t pMap =
        (RtlNtStatusToDosError_t)GetProcAddress(hnt, "RtlNtStatusToDosError");
    check(pMap != NULL && pMap(0) == 0 && pMap((LONG)0xC0000005) != 0, "RtlNtStatusToDosError");

    /* PE export forwarder chain: kernel32 -> ntdll -> vcruntime140.__C_specific_handler */
    HMODULE hk32 = GetModuleHandleA("kernel32.dll");
    check(hk32 != NULL, "GetModuleHandleA(kernel32)");
    FARPROC pCsh = GetProcAddress(hk32, "__C_specific_handler");
    check(pCsh != NULL, "kernel32!__C_specific_handler forwarder");

    /* Built-in synthetic PE header at HMODULE base */
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)hk32;
    check(dos->e_magic == 0x5A4D, "builtin synthetic DOS header");

    /* GetModuleHandleEx(FROM_ADDRESS) on built-in thunk */
    FARPROC pGetTick = GetProcAddress(hk32, "GetTickCount64");
    HMODULE hOwner = NULL;
    check(
        pGetTick != NULL &&
            GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCSTR)pGetTick, &hOwner) &&
            hOwner == hk32,
        "GetModuleHandleEx FROM_ADDRESS builtin");

    /* GetModuleFileNameA on built-in & exe */
    char path[MAX_PATH] = {0};
    DWORD n = GetModuleFileNameA(hk32, path, MAX_PATH);
    check(n > 10 && strstr(path, "kernel32.dll") != NULL, "GetModuleFileNameA builtin");

    /* GetProcAddress by ordinal on built-in DLL (ws2_32.dll #9 = htons) */
    HMODULE hws = LoadLibraryA("ws2_32.dll");
    typedef unsigned short(WSAAPI * htons_t)(unsigned short);
    htons_t pHtons = hws ? (htons_t)GetProcAddress(hws, MAKEINTRESOURCEA(9)) : NULL;
    check(pHtons != NULL && pHtons(0x1234) == 0x3412, "GetProcAddress ordinal ws2_32!#9");

    /* Dynamic JIT function table */
    RUNTIME_FUNCTION rf = {0x1000, 0x1100, 0x2000};
    check(RtlAddFunctionTable(&rf, 1, (DWORD64)GetModuleHandleA(NULL)), "RtlAddFunctionTable");
    check(RtlDeleteFunctionTable(&rf), "RtlDeleteFunctionTable");

    /* UnhandledExceptionFilter dispatches SetUnhandledExceptionFilter */
    LPTOP_LEVEL_EXCEPTION_FILTER prev = SetUnhandledExceptionFilter(test_uef);
    LONG ur = UnhandledExceptionFilter(NULL);
    SetUnhandledExceptionFilter(prev);
    check(ur == 0x1234 && g_uef_ran == 1, "UnhandledExceptionFilter dispatch");

    printf("compattest: ntdll/pe/forwarders ok\n");
}

static void test_msvcrt_and_env(void)
{
    HMODULE hmsv = LoadLibraryA("msvcrt.dll");
    check(hmsv != NULL, "LoadLibraryA(msvcrt.dll)");

    if (hmsv) {
        check(GetProcAddress(hmsv, "__iob_func") != NULL, "msvcrt!__iob_func");
        check(GetProcAddress(hmsv, "__initenv") != NULL, "msvcrt!__initenv DATA");
        check(GetProcAddress(hmsv, "_XcptFilter") != NULL, "msvcrt!_XcptFilter");
        check(GetProcAddress(hmsv, "_stricoll") != NULL, "msvcrt!_stricoll");
        typedef int(__cdecl * sprintf_s_t)(char *, size_t, const char *, ...);
        sprintf_s_t pSp = (sprintf_s_t)GetProcAddress(hmsv, "sprintf_s");
        char buf[32] = {0};
        check(pSp != NULL && pSp(buf, sizeof buf, "ok-%d", 42) == 5 && strcmp(buf, "ok-42") == 0,
              "msvcrt!sprintf_s");
    }

    /* Per-drive hidden CWD env var (=C:) required by _chdir/_wchdir */
    check(SetEnvironmentVariableA("=C:", "C:\\work"), "SetEnvironmentVariableA(=C:)");
    char val[64] = {0};
    DWORD n = GetEnvironmentVariableA("=C:", val, sizeof val);
    check(n == 7 && strcmp(val, "C:\\work") == 0, "GetEnvironmentVariableA(=C:)");
    SetEnvironmentVariableA("=C:", NULL);

    /* CSPRNG: BCryptGenRandom, ProcessPrng, CryptGenRandom, SystemFunction036 */
    unsigned char rnd[128] = {0}, rnd2[128] = {0};
    NTSTATUS st = BCryptGenRandom(NULL, rnd, sizeof rnd, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    NTSTATUS st2 = BCryptGenRandom(NULL, rnd2, sizeof rnd2, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    int nz = 0;
    for (int i = 0; i < (int)sizeof rnd; i++) {
        nz |= rnd[i];
    }
    check(st == 0 && st2 == 0 && nz != 0 && memcmp(rnd, rnd2, sizeof rnd) != 0,
          "BCryptGenRandom multi-block");

    HMODULE hAdv = LoadLibraryA("advapi32.dll");
    if (hAdv) {
        typedef BOOLEAN(WINAPI * PFN_RtlGenRandom)(PVOID, ULONG);
        PFN_RtlGenRandom pRtl = (PFN_RtlGenRandom)GetProcAddress(hAdv, "SystemFunction036");
        unsigned char r3[32] = {0}, r4[32] = {0};
        check(pRtl && pRtl(r3, sizeof r3) && pRtl(r4, sizeof r4) && memcmp(r3, r4, sizeof r3) != 0,
              "SystemFunction036 distinct");
    }

    printf("compattest: msvcrt/env/bcrypt ok\n");
}

static void test_registry(void)
{
    /* Pre-seeded HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion */
    HKEY hk = NULL;
    LONG rc = RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion",
                            0, KEY_READ, &hk);
    check(rc == ERROR_SUCCESS && hk != NULL, "RegOpenKeyExW CurrentVersion");

    if (hk) {
        wchar_t prod[64] = {0};
        DWORD cb = sizeof prod, ty = 0;
        rc = RegQueryValueExW(hk, L"ProductName", NULL, &ty, (LPBYTE)prod, &cb);
        check(rc == ERROR_SUCCESS && ty == REG_SZ && prod[0] != 0, "RegQueryValueExW ProductName");
        RegCloseKey(hk);
    }

    /* Create / Set / Query / Delete round-trip */
    HKEY hk2 = NULL;
    DWORD disp = 0;
    rc = RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\PetraCompatTest", 0, NULL, 0,
                         KEY_ALL_ACCESS, NULL, &hk2, &disp);
    check(rc == ERROR_SUCCESS && hk2 != NULL, "RegCreateKeyExW");

    if (hk2) {
        DWORD dval = 0x5150u;
        const wchar_t *sval = L"HelloReg";
        check(RegSetValueExW(hk2, L"Num", 0, REG_DWORD, (const BYTE *)&dval, sizeof dval) ==
                  ERROR_SUCCESS,
              "RegSetValueExW DWORD");
        check(RegSetValueExW(hk2, L"Str", 0, REG_SZ, (const BYTE *)sval,
                             (DWORD)((wcslen(sval) + 1) * 2)) == ERROR_SUCCESS,
              "RegSetValueExW SZ");

        DWORD out_d = 0, cb = sizeof out_d, ty = 0;
        check(RegQueryValueExW(hk2, L"Num", NULL, &ty, (LPBYTE)&out_d, &cb) == ERROR_SUCCESS &&
                  out_d == 0x5150u,
              "RegQueryValueExW DWORD");

        wchar_t out_s[32] = {0};
        cb = sizeof out_s;
        check(RegGetValueW(hk2, NULL, L"Str", RRF_RT_REG_SZ, NULL, out_s, &cb) == ERROR_SUCCESS &&
                  wcscmp(out_s, L"HelloReg") == 0,
              "RegGetValueW SZ");

        check(RegDeleteValueW(hk2, L"Num") == ERROR_SUCCESS, "RegDeleteValueW");
        check(RegDeleteValueW(hk2, L"Str") == ERROR_SUCCESS, "RegDeleteValueW 2");
        RegCloseKey(hk2);
        RegDeleteKeyW(HKEY_CURRENT_USER, L"Software\\PetraCompatTest");
    }

    printf("compattest: registry ok\n");
}

static void test_valloc_tp_iocp(void)
{
    /* Lazy MEM_RESERVE -> MEM_COMMIT -> MEM_RELEASE */
    void *base = VirtualAlloc(NULL, 16 * 1024 * 1024, MEM_RESERVE, PAGE_NOACCESS);
    check(base != NULL, "VirtualAlloc MEM_RESERVE 16MB");

    if (base) {
        void *c = VirtualAlloc((char *)base + 4096 * 4, 8192, MEM_COMMIT, PAGE_READWRITE);
        check(c == (char *)base + 4096 * 4, "VirtualAlloc subrange MEM_COMMIT");

        if (c) {
            *(volatile uint32_t *)c = 0xCAFEBABEu;
            check(*(volatile uint32_t *)c == 0xCAFEBABEu, "VirtualAlloc read/write committed");
        }

        check(VirtualFree(base, 0, MEM_RELEASE), "VirtualFree MEM_RELEASE");
    }

    /* Threadpool work item */
    PTP_WORK w = CreateThreadpoolWork(tp_cb, (PVOID)(intptr_t)37, NULL);
    check(w != NULL, "CreateThreadpoolWork");

    if (w) {
        SubmitThreadpoolWork(w);
        WaitForThreadpoolWorkCallbacks(w, FALSE);
        CloseThreadpoolWork(w);
        check(g_tp_ran == 37, "ThreadpoolWork callback ran");
    }

    /* IOCP post + get */
    HANDLE iocp = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 1);
    check(iocp != NULL, "CreateIoCompletionPort");

    if (iocp) {
        OVERLAPPED ov;
        memset(&ov, 0, sizeof ov);
        check(PostQueuedCompletionStatus(iocp, 123, 0xABCDu, &ov), "PostQueuedCompletionStatus");
        DWORD bytes = 0;
        ULONG_PTR key = 0;
        LPOVERLAPPED out_ov = NULL;
        check(GetQueuedCompletionStatus(iocp, &bytes, &key, &out_ov, 1000) && bytes == 123 &&
                  key == 0xABCDu && out_ov == &ov,
              "GetQueuedCompletionStatus");
        CloseHandle(iocp);
    }

    printf("compattest: valloc/threadpool/iocp ok\n");
}

static void test_process_and_pipe(void)
{
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    HANDLE hRd = NULL, hWr = NULL;
    check(CreatePipe(&hRd, &hWr, &sa, 0), "CreatePipe");

    if (!hRd || !hWr) {
        return;
    }

    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    memset(&pi, 0, sizeof pi);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = hWr;
    si.hStdError = hWr;

    char cmd[] = "C:\\PetraOS\\system\\args.exe alpha beta_compat";
    BOOL ok = CreateProcessA("C:\\PetraOS\\system\\args.exe", cmd, NULL, NULL, TRUE, 0, NULL, NULL,
                             &si, &pi);
    CloseHandle(hWr);
    check(ok && pi.hProcess != NULL, "CreateProcessA with redirected pipe");

    if (ok) {
        char buf[512] = {0};
        DWORD total = 0, got = 0;
        while (total + 1 < sizeof buf &&
               ReadFile(hRd, buf + total, (DWORD)(sizeof buf - 1 - total), &got, NULL) && got > 0) {
            total += got;
        }
        buf[total] = 0;
        DWORD wr = WaitForSingleObject(pi.hProcess, 5000);
        DWORD code = 99;
        check(wr == WAIT_OBJECT_0, "WaitForSingleObject(child hProcess)");
        check(GetExitCodeProcess(pi.hProcess, &code) && code == 3,
              "GetExitCodeProcess == 3 (argc)");
        check(strstr(buf, "beta_compat") != NULL, "cross-process pipe captured stdout");
        CloseHandle(pi.hProcess);

        if (pi.hThread) {
            CloseHandle(pi.hThread);
        }
    }

    CloseHandle(hRd);
    printf("compattest: createprocess/pipe ok\n");
}

static void test_winsock2(void)
{
    WSADATA wd;
    check(WSAStartup(MAKEWORD(2, 2), &wd) == 0, "WSAStartup");
    SOCKET s = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, NULL, 0, 0);
    check(s != INVALID_SOCKET, "WSASocketW");

    if (s != INVALID_SOCKET) {
        u_long netv = 0, hostv = 0;
        check(WSAHtonl(s, 0x01020304u, &netv) == 0 && netv == 0x04030201u, "WSAHtonl");
        check(WSANtohl(s, netv, &hostv) == 0 && hostv == 0x01020304u, "WSANtohl");
        closesocket(s);
    }

    wchar_t hn[64] = {0};
    check(GetHostNameW(hn, 64) == 0 && hn[0] != 0, "GetHostNameW");
    ADDRINFOW hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    check(GetAddrInfoW(L"localhost", L"80", &hints, &res) == 0 && res != NULL,
          "GetAddrInfoW(localhost)");

    if (res) {
        char host[64] = {0}, serv[16] = {0};
        check(getnameinfo(res->ai_addr, (socklen_t)res->ai_addrlen, host, sizeof host, serv,
                          sizeof serv, NI_NUMERICHOST | NI_NUMERICSERV) == 0 &&
                  strcmp(host, "127.0.0.1") == 0 && strcmp(serv, "80") == 0,
              "getnameinfo");
        FreeAddrInfoW(res);
    }

    WSACleanup();
    printf("compattest: winsock2 ok\n");
}

static int g_pos_wpc = 0;
static int g_pos_size = 0;
static WPARAM g_pos_size_wp = 0;
static int g_pos_size_w = 0, g_pos_size_h = 0;

static LRESULT CALLBACK compat_pos_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_WINDOWPOSCHANGED) {
        g_pos_wpc++;
    } else if (msg == WM_SIZE) {
        g_pos_size++;
        g_pos_size_wp = wp;
        g_pos_size_w = LOWORD(lp);
        g_pos_size_h = HIWORD(lp);
    }

    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void test_gui_clipboard_controls(void)
{
    /* Global Clipboard with Unicode -> ANSI conversion */
    check(OpenClipboard(NULL), "OpenClipboard");
    check(EmptyClipboard(), "EmptyClipboard");
    const wchar_t *msg = L"PetraClip42";
    HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, (wcslen(msg) + 1) * sizeof(wchar_t));
    check(hg != NULL, "GlobalAlloc clipboard");

    if (hg) {
        void *p = GlobalLock(hg);
        memcpy(p, msg, (wcslen(msg) + 1) * sizeof(wchar_t));
        GlobalUnlock(hg);
        check(SetClipboardData(CF_UNICODETEXT, hg) != NULL, "SetClipboardData CF_UNICODETEXT");
    }

    check(IsClipboardFormatAvailable(CF_UNICODETEXT), "IsClipboardFormatAvailable UNICODE");
    check(IsClipboardFormatAvailable(CF_TEXT), "IsClipboardFormatAvailable TEXT");
    HANDLE ha = GetClipboardData(CF_TEXT);
    const char *as = ha ? (const char *)GlobalLock(ha) : NULL;
    check(as != NULL && strcmp(as, "PetraClip42") == 0, "GetClipboardData CF_TEXT converted");

    if (ha) {
        GlobalUnlock(ha);
    }

    EmptyClipboard();
    CloseClipboard();

    /* GDI clipping region + SaveDC / RestoreDC + DrawTextW(DT_CALCRECT) */
    HDC hdc = CreateCompatibleDC(NULL);
    check(hdc != NULL, "CreateCompatibleDC");

    if (hdc) {
        HBITMAP hbmp = CreateCompatibleBitmap(hdc, 200, 200);
        HGDIOBJ old_bmp = hbmp ? SelectObject(hdc, hbmp) : NULL;
        int sv = SaveDC(hdc);
        HRGN rgn = CreateRectRgn(10, 20, 110, 120);
        check(rgn != NULL && PtInRegion(rgn, 50, 50) && !PtInRegion(rgn, 5, 5),
              "CreateRectRgn/PtInRegion");
        SelectClipRgn(hdc, rgn);
        IntersectClipRect(hdc, 20, 30, 80, 90);
        RECT box = {0};
        GetClipBox(hdc, &box);
        check(box.left == 20 && box.top == 30 && box.right == 80 && box.bottom == 90,
              "IntersectClipRect/GetClipBox");
        RestoreDC(hdc, sv);
        DeleteObject(rgn);

        RECT tr = {0, 0, 200, 0};
        int h = DrawTextW(hdc, L"Hello PetraOS DrawTextW", -1, &tr, DT_CALCRECT | DT_SINGLELINE);
        check(h > 0 && tr.right > 0 && tr.bottom == h, "DrawTextW DT_CALCRECT");

        if (old_bmp) {
            SelectObject(hdc, old_bmp);
        }

        if (hbmp) {
            DeleteObject(hbmp);
        }

        DeleteDC(hdc);
    }

    /* Hidden parent + WS_CHILD BUTTON and EDIT controls */
    WNDCLASSW wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"CompatTestHost";
    RegisterClassW(&wc);
    HWND hw = CreateWindowExW(0, L"CompatTestHost", L"Host", WS_OVERLAPPEDWINDOW, 0, 0, 320, 200,
                              NULL, NULL, wc.hInstance, NULL);
    check(hw != NULL, "CreateWindowExW host");

    if (hw) {
        HWND hbtn = CreateWindowExW(0, L"BUTTON", L"OK", WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                    10, 10, 80, 24, hw, (HMENU)101, wc.hInstance, NULL);
        HWND hedt = CreateWindowExW(0, L"EDIT", L"Initial", WS_CHILD | WS_VISIBLE, 10, 44, 200, 24,
                                    hw, (HMENU)102, wc.hInstance, NULL);
        check(hbtn != NULL && hedt != NULL, "CreateWindowExW WS_CHILD BUTTON/EDIT");
        check(GetParent(hbtn) == hw && GetDlgItem(hw, 101) == hbtn && GetDlgItem(hw, 102) == hedt,
              "GetParent/GetDlgItem");
        SetDlgItemTextW(hw, 102, L"UpdatedText");
        wchar_t eb[64] = {0};
        GetDlgItemTextW(hw, 102, eb, 64);
        check(wcscmp(eb, L"UpdatedText") == 0, "EDIT SetDlgItemTextW/GetDlgItemTextW");
        CheckDlgButton(hw, 101, BST_CHECKED);
        check(IsDlgButtonChecked(hw, 101) == BST_CHECKED,
              "BUTTON CheckDlgButton/IsDlgButtonChecked");

        /* Regression test: draining PeekMessage while a window is hidden or
           minimized must not suppress WM_PAINT once ShowWindow/SetWindowPos
           makes it visible (previously gp->any_dirty stayed 0). */
        MSG msg;
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
        }
        ShowWindow(hw, SW_SHOWNA);
        int got_paint = 0;
        while (PeekMessageW(&msg, hw, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_PAINT) {
                got_paint = 1;
                ValidateRect(hw, NULL);
                break;
            }
        }
        check(got_paint, "WM_PAINT after hidden PeekMessage + ShowWindow");

        ShowWindow(hw, SW_HIDE);
        InvalidateRect(hw, NULL, TRUE);
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
        }
        SetWindowPos(hw, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        got_paint = 0;
        while (PeekMessageW(&msg, hw, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_PAINT) {
                got_paint = 1;
                ValidateRect(hw, NULL);
                break;
            }
        }
        check(got_paint, "WM_PAINT after hidden InvalidateRect + SetWindowPos(SWP_SHOWWINDOW)");

        ShowWindow(hw, SW_SHOWMINNOACTIVE);
        InvalidateRect(hw, NULL, TRUE);
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
        }
        ShowWindow(hw, SW_SHOWNA);
        got_paint = 0;
        while (PeekMessageW(&msg, hw, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_PAINT) {
                got_paint = 1;
                ValidateRect(hw, NULL);
                break;
            }
        }
        check(got_paint, "WM_PAINT after minimized InvalidateRect + ShowWindow");

        /* Regression tests for resize/maximize messaging, WS_MAXIMIZE sync,
           GetWindowPlacement/SetWindowPlacement, GetRandomRgn(SYSRGN), and
           UpdateLayeredWindow/UpdateLayeredWindowIndirect. */
        SetWindowLongPtrW(hw, GWLP_WNDPROC, (LONG_PTR)compat_pos_wndproc);
        MoveWindow(hw, 80, 60, 320, 200, TRUE);
        g_pos_wpc = g_pos_size = 0;
        g_pos_size_wp = 0;
        g_pos_size_w = g_pos_size_h = 0;
        ShowWindow(hw, SW_MAXIMIZE);
        check(g_pos_wpc >= 1 && g_pos_size >= 1 && g_pos_size_wp == SIZE_MAXIMIZED,
              "ShowWindow(SW_MAXIMIZE) delivers WM_WINDOWPOSCHANGED + WM_SIZE(SIZE_MAXIMIZED)");
        check(IsZoomed(hw) && (GetWindowLongPtrW(hw, GWL_STYLE) & WS_MAXIMIZE) != 0,
              "GetWindowLongPtrW(GWL_STYLE) reflects WS_MAXIMIZE");
        WINDOWPLACEMENT wp;
        memset(&wp, 0, sizeof wp);
        wp.length = sizeof wp;
        check(GetWindowPlacement(hw, &wp) && wp.showCmd == SW_SHOWMAXIMIZED &&
                  wp.rcNormalPosition.left == 80 && wp.rcNormalPosition.top == 60 &&
                  wp.rcNormalPosition.right == 400 && wp.rcNormalPosition.bottom == 260,
              "GetWindowPlacement preserves rcNormalPosition while maximized");

        g_pos_wpc = g_pos_size = 0;
        ShowWindow(hw, SW_RESTORE);
        check(!IsZoomed(hw) && (GetWindowLongPtrW(hw, GWL_STYLE) & WS_MAXIMIZE) == 0 &&
                  g_pos_wpc >= 1 && g_pos_size >= 1 && g_pos_size_wp == SIZE_RESTORED,
              "ShowWindow(SW_RESTORE) unmaximizes and delivers WM_WINDOWPOSCHANGED + WM_SIZE");

        wp.showCmd = SW_SHOWMAXIMIZED;
        check(SetWindowPlacement(hw, &wp) && IsZoomed(hw), "SetWindowPlacement(SW_SHOWMAXIMIZED)");
        wp.showCmd = SW_SHOWNORMAL;
        wp.rcNormalPosition.left = 90;
        wp.rcNormalPosition.top = 70;
        wp.rcNormalPosition.right = 410;
        wp.rcNormalPosition.bottom = 270;
        check(SetWindowPlacement(hw, &wp) && !IsZoomed(hw),
              "SetWindowPlacement(SW_SHOWNORMAL) clears maximized");

        HDC wdc = GetDC(hw);

        HRGN srgn = CreateRectRgn(0, 0, 0, 0);
        if (wdc && srgn) {
            POINT co = {0, 0};
            ClientToScreen(hw, &co);
            RECT sbox = {0};
            int rr = GetRandomRgn(wdc, srgn, SYSRGN);
            GetRgnBox(srgn, &sbox);
            check(rr == 1 && sbox.left == co.x && sbox.top == co.y,
                  "GetRandomRgn(SYSRGN) returns screen client rect without double offset");
        }

        if (srgn) {
            DeleteObject(srgn);
        }

        if (wdc) {
            ReleaseDC(hw, wdc);
        }

        /* UpdateLayeredWindow / UpdateLayeredWindowIndirect */
        HDC ldc = CreateCompatibleDC(NULL);
        BITMAPINFO lbmi;
        memset(&lbmi, 0, sizeof lbmi);
        lbmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        lbmi.bmiHeader.biWidth = 64;
        lbmi.bmiHeader.biHeight = -32;
        lbmi.bmiHeader.biPlanes = 1;
        lbmi.bmiHeader.biBitCount = 32;
        lbmi.bmiHeader.biCompression = BI_RGB;
        void *lbits = NULL;

        HBITMAP lbmp = CreateDIBSection(ldc, &lbmi, DIB_RGB_COLORS, &lbits, NULL, 0);
        if (ldc && lbmp && lbits) {
            HGDIOBJ lold = SelectObject(ldc, lbmp);
            uint32_t *px = (uint32_t *)lbits;
            for (int i = 0; i < 64 * 32; i++) {
                px[i] = 0x80402010u;
            }

            POINT dst_pt = {120, 140}, src_pt = {0, 0};
            SIZE lsz = {64, 32};
            BLENDFUNCTION bf = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
            /* Must fail on a window without WS_EX_LAYERED. */
            check(!UpdateLayeredWindow(hw, NULL, &dst_pt, &lsz, ldc, &src_pt, 0, &bf, ULW_ALPHA),
                  "UpdateLayeredWindow rejects non-WS_EX_LAYERED window");

            HWND hlay = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                                        L"CompatTestHost", L"Layered", WS_POPUP, 10, 10, 32, 16, hw,
                                        NULL, wc.hInstance, NULL);
            check(hlay != NULL, "CreateWindowExW WS_EX_LAYERED popup");

            if (hlay) {
                check(UpdateLayeredWindow(hlay, NULL, &dst_pt, &lsz, ldc, &src_pt, 0, &bf,
                                          ULW_ALPHA) != 0,
                      "UpdateLayeredWindow succeeds on WS_EX_LAYERED window");
                RECT lrc = {0};
                GetWindowRect(hlay, &lrc);
                check(lrc.left == 120 && lrc.top == 140 && lrc.right == 184 && lrc.bottom == 172,
                      "UpdateLayeredWindow updates window position and size");

                RECT drc = {4, 4, 60, 28};
                UPDATELAYEREDWINDOWINFO ulwi;
                memset(&ulwi, 0, sizeof ulwi);
                ulwi.cbSize = sizeof ulwi;
                ulwi.pptDst = &dst_pt;
                ulwi.psize = &lsz;
                ulwi.hdcSrc = ldc;
                ulwi.pptSrc = &src_pt;
                ulwi.pblend = &bf;
                ulwi.dwFlags = ULW_ALPHA;
                ulwi.prcDirty = &drc;
                check(UpdateLayeredWindowIndirect(hlay, &ulwi) != 0,
                      "UpdateLayeredWindowIndirect with prcDirty succeeds");

                ulwi.cbSize = 16;
                check(!UpdateLayeredWindowIndirect(hlay, &ulwi),
                      "UpdateLayeredWindowIndirect rejects invalid cbSize");

                LONG_PTR ex = GetWindowLongPtrW(hlay, GWL_EXSTYLE);
                check((ex & (WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) ==
                          (WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE),
                      "GetWindowLongPtrW(GWL_EXSTYLE) preserves layered/tool/noactivate");
                SetWindowLongPtrW(hlay, GWL_EXSTYLE, ex & ~WS_EX_TOOLWINDOW);
                check((GetWindowLongPtrW(hlay, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) == 0,
                      "SetWindowLongPtrW(GWL_EXSTYLE) clears WS_EX_TOOLWINDOW");
                DestroyWindow(hlay);
            }

            SelectObject(ldc, lold);
        }

        if (lbmp) {
            DeleteObject(lbmp);
        }

        if (ldc) {
            DeleteDC(ldc);
        }

        DestroyWindow(hw);
    }

    printf("compattest: gui/clipboard/controls ok\n");
}

static void test_round2_compat(void)
{
    /* PathCchSkipRoot + PathCchCombineEx (Python 3.14) */
    HMODULE hk32 = GetModuleHandleA("kernel32.dll");
    typedef HRESULT(WINAPI * PathCchSkipRoot_t)(PCWSTR, PCWSTR *);
    typedef HRESULT(WINAPI * PathCchCombineEx_t)(PWSTR, size_t, PCWSTR, PCWSTR, ULONG);
    PathCchSkipRoot_t pSkip = (PathCchSkipRoot_t)GetProcAddress(hk32, "PathCchSkipRoot");
    PathCchCombineEx_t pComb = (PathCchCombineEx_t)GetProcAddress(hk32, "PathCchCombineEx");
    const wchar_t *p0 = L"C:\\py\\Lib\\os.py", *end = NULL;
    check(pSkip != NULL && pSkip(p0, &end) == S_OK && end == p0 + 3, "PathCchSkipRoot");
    wchar_t outp[128] = {0};
    check(pComb != NULL && pComb(outp, 128, L"C:\\py\\Lib", L"..\\python.exe", 0) == S_OK &&
              wcscmp(outp, L"C:\\py\\python.exe") == 0,
          "PathCchCombineEx");

    /* Processor group affinity (AssetRipper / Python 3.14) */
    typedef BOOL(WINAPI * GetProcGrp_t)(HANDLE, PUSHORT, PUSHORT);
    typedef DWORD(WINAPI * GetActCpu_t)(WORD);
    GetProcGrp_t pGrp = (GetProcGrp_t)GetProcAddress(hk32, "GetProcessGroupAffinity");
    GetActCpu_t pAct = (GetActCpu_t)GetProcAddress(hk32, "GetActiveProcessorCount");
    USHORT gcnt = 4, grps[4] = {99, 99, 99, 99};
    check(pGrp != NULL && pGrp(GetCurrentProcess(), &gcnt, grps) && gcnt == 1 && grps[0] == 0,
          "GetProcessGroupAffinity");
    check(pAct != NULL && pAct(0) >= 1, "GetActiveProcessorCount");

    /* WinMM timeBeginPeriod / timeGetTime (MagicaVoxel) */
    HMODULE hwm = LoadLibraryA("winmm.dll");
    typedef UINT(WINAPI * TimePeriod_t)(UINT);
    typedef DWORD(WINAPI * TimeGet_t)(void);
    TimePeriod_t pBeg = hwm ? (TimePeriod_t)GetProcAddress(hwm, "timeBeginPeriod") : NULL;
    TimePeriod_t pEnd = hwm ? (TimePeriod_t)GetProcAddress(hwm, "timeEndPeriod") : NULL;
    TimeGet_t pGet = hwm ? (TimeGet_t)GetProcAddress(hwm, "timeGetTime") : NULL;
    check(pBeg && pBeg(1) == 0 && pEnd && pEnd(1) == 0 && pGet && pGet() > 0,
          "winmm timeBeginPeriod/timeGetTime");

    /* GetIconInfo returning valid 16x16 bitmaps (DB Browser for SQLite Qt5) */
    ICONINFO ii;
    memset(&ii, 0, sizeof ii);
    HICON hico = LoadIconA(NULL, IDI_APPLICATION);
    check(hico != NULL && GetIconInfo(hico, &ii) && ii.fIcon == TRUE && ii.hbmMask != NULL &&
              ii.hbmColor != NULL,
          "GetIconInfo");

    if (ii.hbmMask) {
        DeleteObject(ii.hbmMask);
    }

    if (ii.hbmColor) {
        DeleteObject(ii.hbmColor);
    }

    /* FILE_FLAG_BACKUP_SEMANTICS directory handle (robocopy / Rust / Python) */
    HANDLE hdir = CreateFileW(L"C:\\PetraOS\\system", 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                              OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    check(hdir != INVALID_HANDLE_VALUE, "CreateFileW FILE_FLAG_BACKUP_SEMANTICS dir");

    if (hdir != INVALID_HANDLE_VALUE) {
        BY_HANDLE_FILE_INFORMATION bhfi;
        memset(&bhfi, 0, sizeof bhfi);
        check(GetFileInformationByHandle(hdir, &bhfi) &&
                  (bhfi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY),
              "dir handle FILE_ATTRIBUTE_DIRECTORY");
        CloseHandle(hdir);
    }

    /* ntdll RtlDosPathNameToRelativeNtPathName_U + RtlCreateUnicodeString (robocopy / cl) */
    HMODULE hnt = GetModuleHandleA("ntdll.dll");
    typedef struct {
        USHORT Length, MaximumLength;
        PWSTR Buffer;
    } USTR;
    typedef BOOLEAN(WINAPI * RtlCreateUS_t)(USTR *, PCWSTR);
    typedef VOID(WINAPI * RtlFreeUS_t)(USTR *);
    typedef BOOLEAN(WINAPI * RtlDosToNt_t)(PCWSTR, USTR *, PWSTR *, PVOID);
    RtlCreateUS_t pCus = (RtlCreateUS_t)GetProcAddress(hnt, "RtlCreateUnicodeString");
    RtlFreeUS_t pFus = (RtlFreeUS_t)GetProcAddress(hnt, "RtlFreeUnicodeString");
    RtlDosToNt_t pD2N = (RtlDosToNt_t)GetProcAddress(hnt, "RtlDosPathNameToRelativeNtPathName_U");
    USTR us = {0, 0, NULL};
    check(pCus && pFus && pCus(&us, L"Petra") && us.Length == 10 &&
              wcscmp(us.Buffer, L"Petra") == 0,
          "RtlCreateUnicodeString");

    if (pFus && us.Buffer) {
        pFus(&us);
    }

    USTR ntus = {0, 0, NULL};
    PWSTR fpart = NULL;
    check(pD2N && pD2N(L"C:\\PetraOS\\system\\readme.txt", &ntus, &fpart, NULL) && ntus.Buffer &&
              wcsncmp(ntus.Buffer, L"\\??\\C:\\", 7) == 0 && fpart &&
              wcscmp(fpart, L"readme.txt") == 0,
          "RtlDosPathNameToRelativeNtPathName_U");

    if (pFus && ntus.Buffer) {
        pFus(&ntus);
    }

    printf("compattest: round2/pathcch/icon/dir/ntdll ok\n");
}

static DWORD WINAPI wait_for_event(LPVOID event)
{
    return WaitForSingleObject((HANDLE)event, 10000);
}

/* Functions without an implementation must not report success. Each check holds on Windows too,
   except those marked PetraOS. */
static void test_reported_failures(void)
{
    BYTE ks[256], back[256];
    memset(ks, 0, sizeof ks);
    ks[VK_CAPITAL] = 1;
    ks['Q'] = 0x80;
    check(SetKeyboardState(ks) && GetKeyboardState(back) && back[VK_CAPITAL] == 1 &&
              (back['Q'] & 0x80) && (GetKeyState('Q') & 0x8000),
          "SetKeyboardState");
    ks[VK_CAPITAL] = 0;
    ks['Q'] = 0;
    check(SetKeyboardState(ks) && !(GetKeyState('Q') & 0x8000), "SetKeyboardState (released)");

    HMODULE adv = LoadLibraryA("advapi32.dll");
    typedef BOOL(WINAPI * OpenTok_t)(HANDLE, DWORD, PHANDLE);
    typedef BOOL(WINAPI * Adjust_t)(HANDLE, BOOL, PTOKEN_PRIVILEGES, DWORD, PTOKEN_PRIVILEGES,
                                    PDWORD);
    typedef BOOL(WINAPI * CredDel_t)(LPCWSTR, DWORD, DWORD);
    OpenTok_t open_token = (OpenTok_t)GetProcAddress(adv, "OpenProcessToken");
    Adjust_t adjust = (Adjust_t)GetProcAddress(adv, "AdjustTokenPrivileges");
    CredDel_t cred_delete = (CredDel_t)GetProcAddress(adv, "CredDeleteW");
    HANDLE tok = NULL;
    TOKEN_PRIVILEGES tp;
    memset(&tp, 0, sizeof tp);
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Luid.LowPart = 2; /* SeCreateTokenPrivilege: no user has it */
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;

    if (open_token) {
        open_token(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY,
                   &tok); /* fails on PetraOS */
    }

    check(adjust && adjust(tok, FALSE, &tp, 0, NULL, NULL) &&
              GetLastError() == ERROR_NOT_ALL_ASSIGNED,
          "AdjustTokenPrivileges");

    if (tok) {
        CloseHandle(tok);
    }

    SetLastError(0);
    check(cred_delete && !cred_delete(L"PetraOS-compattest-none", 1, 0) &&
              GetLastError() == ERROR_NOT_FOUND,
          "CredDeleteW");

    wchar_t exe[MAX_PATH] = {0};
    GetModuleFileNameW(NULL, exe, MAX_PATH);
    HANDLE self = CreateFileW(exe, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    SetLastError(0);
    check(self != INVALID_HANDLE_VALUE && !CancelIoEx(self, NULL) &&
              GetLastError() == ERROR_NOT_FOUND,
          "CancelIoEx without a request");

    if (self != INVALID_HANDLE_VALUE) {
        CloseHandle(self);
    }

    HDC dc = CreateCompatibleDC(NULL);
    check(dc && GetPixelFormat(dc) == 0, "GetPixelFormat without a format");
    check(dc && !StrokePath(dc) && !FillPath(dc), "StrokePath without a path");

    if (dc) {
        DeleteDC(dc);
    }

    /* PetraOS */
    HANDLE stop = CreateEventA(NULL, TRUE, FALSE, NULL);
    HANDLE waiter = CreateThread(NULL, 0, wait_for_event, stop, 0, NULL);
    SetLastError(0);
    check(waiter && !TerminateThread(waiter, 0) && GetLastError() == ERROR_CALL_NOT_IMPLEMENTED,
          "TerminateThread");
    SetEvent(stop);

    if (waiter) {
        WaitForSingleObject(waiter, 5000);
        CloseHandle(waiter);
    }

    CloseHandle(stop);
    printf("compattest: reported failures ok\n");
}

/* Helpers of shlwapi, kernel32 (PathCch), user32 and usp10 that run in ring 3
 * (user/ntdll/ntdll_path.c). */
static void test_ring3_helpers(void)
{
    HMODULE sh = LoadLibraryA("shlwapi.dll"), k32 = GetModuleHandleA("kernelbase.dll"),
            usp = LoadLibraryA("usp10.dll");

    if (!k32) {
        k32 = GetModuleHandleA("kernel32.dll");
    }

    BOOL(WINAPI * is_rel)(LPCWSTR) = (BOOL(WINAPI *)(LPCWSTR))GetProcAddress(sh, "PathIsRelativeW");
    LPWSTR(WINAPI * comb)(LPWSTR, LPCWSTR, LPCWSTR) =
        (LPWSTR(WINAPI *)(LPWSTR, LPCWSTR, LPCWSTR))GetProcAddress(sh, "PathCombineW");
    LPSTR(WINAPI * ext)(LPCSTR) = (LPSTR(WINAPI *)(LPCSTR))GetProcAddress(sh, "PathFindExtensionA");
    BOOL(WINAPI * trim)(LPSTR, LPCSTR) =
        (BOOL(WINAPI *)(LPSTR, LPCSTR))GetProcAddress(sh, "StrTrimA");
    LPSTR(WINAPI * stri)(LPCSTR, LPCSTR) =
        (LPSTR(WINAPI *)(LPCSTR, LPCSTR))GetProcAddress(sh, "StrStrIA");
    int(WINAPI * logical)(LPCWSTR, LPCWSTR) =
        (int(WINAPI *)(LPCWSTR, LPCWSTR))GetProcAddress(sh, "StrCmpLogicalW");
    HRESULT(WINAPI * cch)(PWSTR, size_t, PCWSTR, PCWSTR) =
        (HRESULT(WINAPI *)(PWSTR, size_t, PCWSTR, PCWSTR))GetProcAddress(k32, "PathCchCombine");
    HRESULT(WINAPI * spec)(PWSTR, size_t) =
        (HRESULT(WINAPI *)(PWSTR, size_t))GetProcAddress(k32, "PathCchRemoveFileSpec");
    wchar_t w[MAX_PATH];
    char t[32] = "  \tname.tar.gz ";

    check(is_rel && !is_rel(L"C:\\Windows\\System32") && !is_rel(L"\\\\server\\share") &&
              is_rel(L"folder\\file.txt"),
          "PathIsRelativeW");
    check(comb && comb(w, L"C:\\a\\b", L"..\\c.txt") == w && wcscmp(w, L"C:\\a\\c.txt") == 0,
          "PathCombineW");
    check(comb && comb(w, L"C:\\\u0416", L"\u4E2D.txt") &&
              wcscmp(w, L"C:\\\u0416\\\u4E2D.txt") == 0,
          "PathCombineW (not Latin)");
    check(trim && trim(t, " \t") && strcmp(t, "name.tar.gz") == 0, "StrTrimA");
    check(ext && strcmp(ext(t), ".gz") == 0 && stri && stri(t, "TAR") == t + 5,
          "PathFindExtensionA, StrStrIA");
    check(logical && logical(L"file2", L"File10") < 0 && logical(L"a", L"A") == 0,
          "StrCmpLogicalW");
    check(cch && cch(w, MAX_PATH, L"C:\\dir\\.", L"x\\..\\y") == S_OK &&
              wcscmp(w, L"C:\\dir\\y") == 0 &&
              cch(w, 4, L"C:\\dir", L"y") == HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER),
          "PathCchCombine");
    check(spec && spec(wcscpy_s(w, L"C:\\dir\\y") ? NULL : w, MAX_PATH) == S_OK &&
              wcscmp(w, L"C:\\dir") == 0,
          "PathCchRemoveFileSpec");

    RECT a = {0, 0, 10, 10}, b = {5, -5, 20, 4}, r;
    POINT in = {9, 9}, out = {10, 9};
    check(IntersectRect(&r, &a, &b) && r.left == 5 && r.top == 0 && r.right == 10 &&
              r.bottom == 4 && PtInRect(&a, in) && !PtInRect(&a, out),
          "IntersectRect, PtInRect");
    check(usp && GetProcAddress(usp, "ScriptShape") && GetProcAddress(usp, "ScriptFreeCache"),
          "usp10.dll");
    printf("compattest: ring 3 helpers ok\n");
}

static void test_palemoon_compat(void)
{
    /* VirtualQuery on stack address returns stack base/size >= 64 KB */
    volatile int stack_var = 42;
    MEMORY_BASIC_INFORMATION mbi;
    memset(&mbi, 0, sizeof mbi);
    SIZE_T vqr = VirtualQuery((const void *)&stack_var, &mbi, sizeof mbi);
    check(vqr >= sizeof(MEMORY_BASIC_INFORMATION) && mbi.State == MEM_COMMIT &&
              (uintptr_t)mbi.AllocationBase <= (uintptr_t)&stack_var &&
              (uintptr_t)mbi.BaseAddress + mbi.RegionSize > (uintptr_t)&stack_var,
          "VirtualQuery stack AllocationBase");

    /* GetSystemTimeAdjustment, SetProcessDEPPolicy, GetProcessDEPPolicy, LCIDToLocaleName */
    DWORD ta = 0, ti = 0;
    BOOL td = FALSE;
    check(GetSystemTimeAdjustment(&ta, &ti, &td) && ti > 0, "GetSystemTimeAdjustment");

    HMODULE hk32 = GetModuleHandleA("kernel32.dll");
    typedef BOOL(WINAPI * SetDEP_t)(DWORD);
    typedef BOOL(WINAPI * GetDEP_t)(HANDLE, LPDWORD, PBOOL);
    typedef int(WINAPI * Lcid2Loc_t)(LCID, LPWSTR, int, DWORD);
    SetDEP_t pSetDEP = (SetDEP_t)GetProcAddress(hk32, "SetProcessDEPPolicy");
    GetDEP_t pGetDEP = (GetDEP_t)GetProcAddress(hk32, "GetProcessDEPPolicy");
    Lcid2Loc_t pLcid = (Lcid2Loc_t)GetProcAddress(hk32, "LCIDToLocaleName");
    SetLastError(0);
    check(pSetDEP != NULL && !pSetDEP(0) && GetLastError() == ERROR_NOT_SUPPORTED,
          "SetProcessDEPPolicy x64");
    DWORD dep_flags = 0;
    BOOL dep_perm = FALSE;
    check(pGetDEP != NULL && pGetDEP(GetCurrentProcess(), &dep_flags, &dep_perm) && dep_perm,
          "GetProcessDEPPolicy");
    wchar_t loc[32] = {0};
    check(pLcid != NULL && pLcid(0x0409, loc, 32, 0) > 0 && wcscmp(loc, L"en-US") == 0,
          "LCIDToLocaleName");

    /* PathGetDriveNumberW (shlwapi.dll) */
    HMODULE hshlw = LoadLibraryA("shlwapi.dll");
    typedef int(WINAPI * PathDriveW_t)(LPCWSTR);
    PathDriveW_t pDrv = hshlw ? (PathDriveW_t)GetProcAddress(hshlw, "PathGetDriveNumberW") : NULL;
    check(pDrv != NULL && pDrv(L"C:\\test\\file.txt") == 2 && pDrv(L"relative\\path") == -1,
          "PathGetDriveNumberW");

    /* CreateDirectoryW on an existing folder of C:\PetraOS\system reports ERROR_ALREADY_EXISTS. */
    WIN32_FIND_DATAW fd;
    wchar_t xdir[MAX_PATH + 32] = L"C:\\PetraOS\\system\\";
    const size_t xdir_pfx = 18;

    HANDLE hfind = FindFirstFileW(L"C:\\PetraOS\\system\\*", &fd);
    if (hfind != INVALID_HANDLE_VALUE) {
        do {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && fd.cFileName[0] != L'.') {
                memcpy(xdir + xdir_pfx, fd.cFileName, sizeof fd.cFileName);
            }
        } while (!xdir[xdir_pfx] && FindNextFileW(hfind, &fd));
        FindClose(hfind);
    }

    SetLastError(0);

    if (xdir[xdir_pfx]) {
        check(!CreateDirectoryW(xdir, NULL) && GetLastError() == ERROR_ALREADY_EXISTS,
              "CreateDirectoryW on an existing system folder");
    } else {
        printf("compattest: no folder in C:\\PetraOS\\system, CreateDirectoryW not checked\n");
    }

    /* wsock32.dll ordinals #10 (inet_addr) and #12 (ioctlsocket) vs ws2_32.dll */
    HMODULE hwsock = LoadLibraryA("wsock32.dll");

    HMODULE hws2 = GetModuleHandleA("ws2_32.dll");
    if (!hws2) {
        hws2 = LoadLibraryA("ws2_32.dll");
    }

    typedef unsigned long(WSAAPI * InetAddr_t)(const char *);
    typedef int(WSAAPI * IoctlSock_t)(SOCKET, long, u_long *);
    InetAddr_t wsock_inet_addr = hwsock ? (InetAddr_t)GetProcAddress(hwsock, (LPCSTR)10) : NULL;
    IoctlSock_t wsock_ioctl = hwsock ? (IoctlSock_t)GetProcAddress(hwsock, (LPCSTR)12) : NULL;
    IoctlSock_t ws2_ioctl = hws2 ? (IoctlSock_t)GetProcAddress(hws2, (LPCSTR)10) : NULL;
    InetAddr_t ws2_inet_addr = hws2 ? (InetAddr_t)GetProcAddress(hws2, (LPCSTR)11) : NULL;
    check(wsock_inet_addr && wsock_inet_addr("127.0.0.1") == htonl(0x7F000001u),
          "wsock32 #10 inet_addr");
    check(ws2_inet_addr && ws2_inet_addr("127.0.0.1") == htonl(0x7F000001u),
          "ws2_32 #11 inet_addr");
    /* test_winsock2 has ended with WSACleanup. */
    SOCKET sk = socket(AF_INET, SOCK_STREAM, 0);
    check(sk == INVALID_SOCKET && WSAGetLastError() == WSANOTINITIALISED,
          "socket after WSACleanup");
    WSADATA wd;
    check(WSAStartup(MAKEWORD(2, 2), &wd) == 0, "WSAStartup again");
    sk = socket(AF_INET, SOCK_STREAM, 0);
    check(sk != INVALID_SOCKET, "wsock32 test socket");

    if (sk != INVALID_SOCKET) {
        u_long nb = 1;
        check(wsock_ioctl && wsock_ioctl(sk, FIONBIO, &nb) == 0, "wsock32 #12 ioctlsocket");
        nb = 0;
        check(ws2_ioctl && ws2_ioctl(sk, FIONBIO, &nb) == 0, "ws2_32 #10 ioctlsocket");
        closesocket(sk);
    }

    WSACleanup();

    /* User32 rect helpers */
    RECT r1, r2;
    check(SetRect(&r1, 10, 20, 50, 60) && SetRect(&r2, 10, 20, 50, 60) && EqualRect(&r1, &r2),
          "SetRect/EqualRect");
    check(InflateRect(&r1, 5, 10) && r1.left == 5 && r1.top == 10 && r1.right == 55 &&
              r1.bottom == 70,
          "InflateRect");
    check(SetRectEmpty(&r1) && r1.left == 0 && r1.right == 0 && r1.top == 0 && r1.bottom == 0,
          "SetRectEmpty");

    /* GDI32: GetDeviceCaps, 8-bpp DIBSection + GetObject DIBSECTION + ETO_PDY + GetGlyphOutlineW */
    HDC hdc = CreateCompatibleDC(NULL);
    check(hdc != NULL && GetDeviceCaps(hdc, TECHNOLOGY) == DT_RASDISPLAY,
          "GetDeviceCaps TECHNOLOGY");

    if (hdc) {
        struct {
            BITMAPINFOHEADER h;
            RGBQUAD pal[256];
        } bmi8;
        memset(&bmi8, 0, sizeof bmi8);
        bmi8.h.biSize = sizeof(BITMAPINFOHEADER);
        bmi8.h.biWidth = 37;
        bmi8.h.biHeight = -24;
        bmi8.h.biPlanes = 1;
        bmi8.h.biBitCount = 8;
        bmi8.h.biCompression = BI_RGB;
        void *bits8 = NULL;
        HBITMAP hbm8 =
            CreateDIBSection(hdc, (const BITMAPINFO *)&bmi8, DIB_RGB_COLORS, &bits8, NULL, 0);
        check(hbm8 != NULL && bits8 != NULL, "CreateDIBSection 8-bpp");

        if (hbm8 && bits8) {
            DIBSECTION ds;
            memset(&ds, 0, sizeof ds);
            int gr = GetObjectA(hbm8, sizeof ds, &ds);
            check(gr == (int)sizeof(DIBSECTION) && ds.dsBm.bmBitsPixel == 8 &&
                      ds.dsBm.bmWidthBytes == 40 && ds.dsBmih.biBitCount == 8,
                  "GetObjectA 8-bpp DIBSECTION");
            HGDIOBJ old = SelectObject(hdc, hbm8);
            memset(bits8, 0, 40 * 24);
            SetTextColor(hdc, RGB(255, 255, 255));
            SetBkMode(hdc, TRANSPARENT);
            const wchar_t txt[2] = {L'A', L'B'};
            const INT pdy[4] = {16, 0, 16, 0};
            check(ExtTextOutW(hdc, 2, 2, ETO_PDY, NULL, txt, 2, pdy) != 0,
                  "ExtTextOutW ETO_PDY 8-bpp");
            const unsigned char *b = (const unsigned char *)bits8;
            int left_nz = 0, right_nz = 0;
            for (int y = 0; y < 24; y++) {
                for (int x = 0; x < 16; x++) {
                    if (b[y * 40 + x]) {
                        left_nz++;
                    }
                }
                for (int x = 16; x < 36; x++) {
                    if (b[y * 40 + x]) {
                        right_nz++;
                    }
                }
            }
            check(left_nz > 0 && right_nz > 0, "ETO_PDY advances second glyph in 8-bpp DIB");

            GLYPHMETRICS gm;
            MAT2 mat = {{0, 1}, {0, 0}, {0, 0}, {0, 1}};
            memset(&gm, 0, sizeof gm);
            DWORD gor =
                GetGlyphOutlineW(hdc, 'A', GGO_METRICS | GGO_GLYPH_INDEX, &gm, 0, NULL, &mat);
            check(gor != GDI_ERROR && gm.gmCellIncX > 0, "GetGlyphOutlineW GGO_GLYPH_INDEX");
            SelectObject(hdc, old);
            DeleteObject(hbm8);
        }

        /* msimg32.dll AlphaBlend + GradientFill */
        HMODULE hmsi = LoadLibraryA("msimg32.dll");
        typedef BOOL(WINAPI * AlphaBlend_t)(HDC, int, int, int, int, HDC, int, int, int, int,
                                            BLENDFUNCTION);
        typedef BOOL(WINAPI * GradFill_t)(HDC, PTRIVERTEX, ULONG, PVOID, ULONG, ULONG);
        AlphaBlend_t pAB = hmsi ? (AlphaBlend_t)GetProcAddress(hmsi, "AlphaBlend") : NULL;
        GradFill_t pGF = hmsi ? (GradFill_t)GetProcAddress(hmsi, "GradientFill") : NULL;
        BITMAPINFO bmi32;
        memset(&bmi32, 0, sizeof bmi32);
        bmi32.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi32.bmiHeader.biWidth = 8;
        bmi32.bmiHeader.biHeight = -8;
        bmi32.bmiHeader.biPlanes = 1;
        bmi32.bmiHeader.biBitCount = 32;
        void *dbits = NULL, *sbits = NULL;
        HBITMAP hdbm = CreateDIBSection(hdc, &bmi32, DIB_RGB_COLORS, &dbits, NULL, 0);
        HBITMAP hsbm = CreateDIBSection(hdc, &bmi32, DIB_RGB_COLORS, &sbits, NULL, 0);

        HDC sdc = CreateCompatibleDC(NULL);
        if (hdbm && hsbm && sdc && dbits && sbits && pAB && pGF) {
            HGDIOBJ od = SelectObject(hdc, hdbm);
            HGDIOBJ os = SelectObject(sdc, hsbm);
            TRIVERTEX tv[2] = {{0, 0, 0x0000, 0x0000, 0x0000, 0xFF00},
                               {8, 8, 0xFF00, 0x0000, 0x0000, 0xFF00}};
            GRADIENT_RECT gr = {0, 1};
            check(pGF(hdc, tv, 2, &gr, 1, GRADIENT_FILL_RECT_H) &&
                      (((uint32_t *)dbits)[7] & 0x00FF0000u) >
                          (((uint32_t *)dbits)[0] & 0x00FF0000u),
                  "msimg32 GradientFill");
            for (int i = 0; i < 64; i++) {
                ((uint32_t *)sbits)[i] = 0xFF00FF00u;
            }
            BLENDFUNCTION bf = {AC_SRC_OVER, 0, 128, 0};
            check(pAB(hdc, 0, 0, 8, 8, sdc, 0, 0, 8, 8, bf) &&
                      (((uint32_t *)dbits)[0] & 0x0000FF00u) > 0,
                  "msimg32 AlphaBlend");
            SelectObject(hdc, od);
            SelectObject(sdc, os);
        } else {
            check(0, "msimg32 setup");
        }

        if (sdc) {
            DeleteDC(sdc);
        }

        if (hdbm) {
            DeleteObject(hdbm);
        }

        if (hsbm) {
            DeleteObject(hsbm);
        }

        DeleteDC(hdc);
    }

    /* GetThreadContext on current thread */
    CONTEXT ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.ContextFlags = CONTEXT_CONTROL;
    check(GetThreadContext(GetCurrentThread(), &ctx) && ctx.Rip != 0 && ctx.Rsp != 0,
          "GetThreadContext");

    printf("compattest: palemoon/wsock32/dib8/pdy/msimg32 ok\n");
}

static void test_aseprite_compat(void)
{
    /* Global atom table */
    ATOM a1 = GlobalAddAtomA("PetraAsepriteAtom");
    ATOM a2 = GlobalAddAtomW(L"petraasepriteatom");
    check(a1 >= 0xC000 && a1 == a2, "GlobalAddAtomA/W case-insensitive match");
    char abuf[64] = {0};
    WCHAR wbuf[64] = {0};
    check(GlobalGetAtomNameA(a1, abuf, 64) == 17 && strcmp(abuf, "PetraAsepriteAtom") == 0,
          "GlobalGetAtomNameA");
    check(GlobalGetAtomNameW(a1, wbuf, 64) == 17 && wcscmp(wbuf, L"PetraAsepriteAtom") == 0,
          "GlobalGetAtomNameW");
    check(GlobalDeleteAtom(a1) == 0 && GlobalDeleteAtom(a2) == 0, "GlobalDeleteAtom refcount");
    check(GlobalGetAtomNameA(a1, abuf, 64) == 0, "GlobalGetAtomNameA after delete");

    /* QueryFullProcessImageNameW */
    WCHAR img[MAX_PATH] = {0};
    DWORD imglen = MAX_PATH;
    check(QueryFullProcessImageNameW(GetCurrentProcess(), 0, img, &imglen) && imglen > 0,
          "QueryFullProcessImageNameW");

    /* RegDeleteTreeW (recursive delete) */
    HKEY hk = NULL, hksub = NULL;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\PetraTestTree", 0, NULL, 0, KEY_ALL_ACCESS,
                        NULL, &hk, NULL) == ERROR_SUCCESS &&
        RegCreateKeyExW(hk, L"Child\\Grandchild", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &hksub, NULL) ==
            ERROR_SUCCESS) {
        DWORD v = 77;
        RegSetValueExW(hksub, L"Val", 0, REG_DWORD, (const BYTE *)&v, sizeof v);
        RegCloseKey(hksub);
        typedef LSTATUS(WINAPI * RegDeleteTreeW_t)(HKEY, LPCWSTR);

        HMODULE hadv = GetModuleHandleA("advapi32.dll");
        if (!hadv) {
            hadv = LoadLibraryA("advapi32.dll");
        }

        RegDeleteTreeW_t pDelTree =
            hadv ? (RegDeleteTreeW_t)GetProcAddress(hadv, "RegDeleteTreeW") : NULL;
        check(pDelTree && pDelTree(HKEY_CURRENT_USER, L"Software\\PetraTestTree") == ERROR_SUCCESS,
              "RegDeleteTreeW recursive");
        RegCloseKey(hk);
        HKEY hcheck = NULL;
        check(RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\PetraTestTree\\Child", 0, KEY_READ,
                            &hcheck) != ERROR_SUCCESS,
              "RegDeleteTreeW removed descendants");

        if (hcheck) {
            RegCloseKey(hcheck);
        }
    } else {
        check(0, "RegDeleteTreeW setup");

        if (hksub) {
            RegCloseKey(hksub);
        }

        if (hk) {
            RegCloseKey(hk);
        }
    }

    /* DDE lParam helpers + GetClassInfoExW */
    HMODULE hu32 = GetModuleHandleA("user32.dll");
    typedef LPARAM(WINAPI * PackDDE_t)(UINT, UINT_PTR, UINT_PTR);
    typedef BOOL(WINAPI * UnpackDDE_t)(UINT, LPARAM, PUINT_PTR, PUINT_PTR);
    typedef LPARAM(WINAPI * ReuseDDE_t)(LPARAM, UINT, UINT, UINT_PTR, UINT_PTR);
    typedef BOOL(WINAPI * FreeDDE_t)(UINT, LPARAM);
    PackDDE_t pPack = hu32 ? (PackDDE_t)GetProcAddress(hu32, "PackDDElParam") : NULL;
    UnpackDDE_t pUnpack = hu32 ? (UnpackDDE_t)GetProcAddress(hu32, "UnpackDDElParam") : NULL;
    ReuseDDE_t pReuse = hu32 ? (ReuseDDE_t)GetProcAddress(hu32, "ReuseDDElParam") : NULL;

    FreeDDE_t pFree = hu32 ? (FreeDDE_t)GetProcAddress(hu32, "FreeDDElParam") : NULL;
    if (pPack && pUnpack && pReuse && pFree) {
        LPARAM lp = pPack(0x03E4 /* WM_DDE_ACK */, 0x1111, 0x2222);
        UINT_PTR lo = 0, hi = 0;
        check(lp != 0 && pUnpack(0x03E4, lp, &lo, &hi) && lo == 0x1111 && hi == 0x2222,
              "PackDDElParam/UnpackDDElParam");
        LPARAM lp2 = pReuse(lp, 0x03E4, 0x03E4, 0x3333, 0x4444);
        lo = hi = 0;
        check(lp2 != 0 && pUnpack(0x03E4, lp2, &lo, &hi) && lo == 0x3333 && hi == 0x4444,
              "ReuseDDElParam");
        check(pFree(0x03E4, lp2), "FreeDDElParam");
    } else {
        check(0, "DDE lParam exports");
    }

    WNDCLASSEXW wce;
    memset(&wce, 0, sizeof wce);
    wce.cbSize = sizeof wce;
    wce.lpfnWndProc = compat_pos_wndproc;
    wce.hInstance = GetModuleHandleW(NULL);
    wce.lpszClassName = L"PetraAsepriteClass";
    check(RegisterClassExW(&wce) != 0, "RegisterClassExW for Aseprite checks");
    WNDCLASSEXW qce;
    memset(&qce, 0, sizeof qce);
    qce.cbSize = sizeof qce;
    check(GetClassInfoExW(GetModuleHandleW(NULL), L"PetraAsepriteClass", &qce) &&
              qce.lpfnWndProc == compat_pos_wndproc,
          "GetClassInfoExW");

    /* CreateWindowExW synchronous WM_SIZE + no stale queued WM_SIZE after ShowWindow(SW_MAXIMIZE)
     */
    g_pos_wpc = g_pos_size = 0;
    g_pos_size_wp = 0;
    g_pos_size_w = g_pos_size_h = 0;
    HWND hw = CreateWindowExW(0, L"PetraAsepriteClass", L"SyncSize", WS_OVERLAPPEDWINDOW, 40, 40,
                              640, 320, NULL, NULL, GetModuleHandleW(NULL), NULL);
    check(hw != NULL && g_pos_size >= 1 && g_pos_size_wp == SIZE_RESTORED,
          "CreateWindowExW delivers synchronous WM_SIZE");

    if (hw) {
        g_pos_size = 0;
        ShowWindow(hw, SW_SHOWMAXIMIZED);
        int max_w = g_pos_size_w, max_h = g_pos_size_h;
        check(g_pos_size >= 1 && g_pos_size_wp == SIZE_MAXIMIZED && max_w > 640,
              "ShowWindow(SW_SHOWMAXIMIZED) delivers SIZE_MAXIMIZED");
        MSG msg;
        while (PeekMessageW(&msg, hw, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        check(g_pos_size_w == max_w && g_pos_size_h == max_h,
              "no stale queued WM_SIZE clobbers maximized size");
        DestroyWindow(hw);
    }

    /* WSASetEvent */
    WSAEVENT ev = WSACreateEvent();
    check(ev != WSA_INVALID_EVENT && WSASetEvent(ev) == TRUE, "WSASetEvent");

    if (ev != WSA_INVALID_EVENT) {
        WSACloseEvent(ev);
    }

    /* comctl32!_TrackMouseEvent */
    HMODULE hcc = LoadLibraryA("comctl32.dll");
    typedef BOOL(WINAPI * TME_t)(LPTRACKMOUSEEVENT);

    TME_t pTME = hcc ? (TME_t)GetProcAddress(hcc, "_TrackMouseEvent") : NULL;
    if (pTME) {
        TRACKMOUSEEVENT tme;
        memset(&tme, 0, sizeof tme);
        tme.cbSize = sizeof tme;
        tme.dwFlags = TME_LEAVE;
        check(pTME(&tme) != 0, "comctl32!_TrackMouseEvent");
    } else {
        check(0, "comctl32!_TrackMouseEvent export");
    }

    /* SHGetDesktopFolder + IShellFolder + IEnumIDList + SHGetPathFromIDListW + StrRetToBufW */
    HMODULE hsh = LoadLibraryA("shell32.dll");
    HMODULE hsl = LoadLibraryA("shlwapi.dll");
    typedef HRESULT(WINAPI * SHGetDesktopFolder_t)(void **);
    typedef HRESULT(WINAPI * SHGetSpecialFolderLocation_t)(HWND, int, void **);
    typedef BOOL(WINAPI * SHGetPathFromIDListW_t)(const void *, LPWSTR);
    typedef HRESULT(WINAPI * StrRetToBufW_t)(void *, const void *, LPWSTR, UINT);
    SHGetDesktopFolder_t pDesktop =
        hsh ? (SHGetDesktopFolder_t)GetProcAddress(hsh, "SHGetDesktopFolder") : NULL;
    SHGetSpecialFolderLocation_t pSpecLoc =
        hsh ? (SHGetSpecialFolderLocation_t)GetProcAddress(hsh, "SHGetSpecialFolderLocation")
            : NULL;
    SHGetPathFromIDListW_t pGetPath =
        hsh ? (SHGetPathFromIDListW_t)GetProcAddress(hsh, "SHGetPathFromIDListW") : NULL;
    StrRetToBufW_t pStrRet = hsl ? (StrRetToBufW_t)GetProcAddress(hsl, "StrRetToBufW") : NULL;
    HMODULE hole = LoadLibraryA("ole32.dll");
    typedef void(WINAPI * CoTaskMemFree_t)(LPVOID);
    CoTaskMemFree_t pCoFree = hole ? (CoTaskMemFree_t)GetProcAddress(hole, "CoTaskMemFree") : NULL;

    void *desk_pidl = NULL;
    if (pSpecLoc && pSpecLoc(NULL, 0 /* CSIDL_DESKTOP */, &desk_pidl) == 0 && desk_pidl) {
        check(*(const WORD *)desk_pidl == 0,
              "SHGetSpecialFolderLocation(CSIDL_DESKTOP) empty PIDL");
    } else {
        check(0, "SHGetSpecialFolderLocation(CSIDL_DESKTOP)");
    }

    void *psf = NULL;
    if (pDesktop && pGetPath && pStrRet && pDesktop(&psf) == 0 && psf) {
        typedef HRESULT(WINAPI * ParseDisp_t)(void *, HWND, void *, LPWSTR, ULONG *, void **,
                                              ULONG *);
        typedef HRESULT(WINAPI * EnumObj_t)(void *, HWND, DWORD, void **);
        typedef HRESULT(WINAPI * GetDisp_t)(void *, const void *, DWORD, void *);
        typedef HRESULT(WINAPI * CmpIds_t)(void *, LPARAM, const void *, const void *);
        typedef HRESULT(WINAPI * EnumNext_t)(void *, ULONG, void **, ULONG *);
        typedef ULONG(WINAPI * Rel_t)(void *);
        void **vt = *(void ***)psf;
        ParseDisp_t pParse = (ParseDisp_t)vt[3];
        EnumObj_t pEnum = (EnumObj_t)vt[4];
        CmpIds_t pCmp = (CmpIds_t)vt[7];
        GetDisp_t pDisp = (GetDisp_t)vt[11];
        Rel_t pRel = (Rel_t)vt[2];

        if (desk_pidl) {
            struct {
                UINT uType;
                union {
                    LPWSTR pOleStr;
                    UINT uOffset;
                    char cStr[260];
                };
            } dsr;
            memset(&dsr, 0, sizeof dsr);
            WCHAR dbuf[MAX_PATH] = {0};
            check(pDisp(psf, desk_pidl, 0x8000 /* SHGDN_FORPARSING */, &dsr) == 0 &&
                      pStrRet(&dsr, desk_pidl, dbuf, MAX_PATH) == 0 && dbuf[0] == L':',
                  "IShellFolder::GetDisplayNameOf(Desktop, SHGDN_FORPARSING) returns CLSID");

            if (pCoFree) {
                pCoFree(desk_pidl);
            }
        }

        void *pidl = NULL;
        WCHAR pstr[] = L"C:\\";
        HRESULT hr = pParse(psf, NULL, NULL, pstr, NULL, &pidl, NULL);
        check(hr == 0 && pidl != NULL, "IShellFolder::ParseDisplayName");

        if (pidl) {
            WCHAR outp[MAX_PATH] = {0};
            check(pGetPath(pidl, outp) && wcscmp(outp, L"C:\\") == 0, "SHGetPathFromIDListW");
            check(pCmp(psf, 0, pidl, pidl) == 0, "IShellFolder::CompareIDs");
            struct {
                UINT uType;
                union {
                    LPWSTR pOleStr;
                    UINT uOffset;
                    char cStr[260];
                };
            } sr;
            memset(&sr, 0, sizeof sr);
            WCHAR dbuf[MAX_PATH] = {0};
            check(pDisp(psf, pidl, 0x8000 /* SHGDN_FORPARSING */, &sr) == 0 &&
                      pStrRet(&sr, pidl, dbuf, MAX_PATH) == 0 && wcscmp(dbuf, L"C:\\") == 0,
                  "IShellFolder::GetDisplayNameOf + StrRetToBufW");

            if (pCoFree) {
                pCoFree(pidl);
            }
        }

        /* Multi-segment PIDL + SHGDN_INFOLDER */
        void *mpidl = NULL;
        WCHAR mstr[] = L"C:\\SubDir\\File.txt";

        if (pParse(psf, NULL, NULL, mstr, NULL, &mpidl, NULL) == 0 && mpidl) {
            WCHAR outp[MAX_PATH] = {0};
            check(pGetPath(mpidl, outp) && wcscmp(outp, L"C:\\SubDir\\File.txt") == 0,
                  "multi-segment PIDL roundtrip");
            struct {
                UINT uType;
                union {
                    LPWSTR pOleStr;
                    UINT uOffset;
                    char cStr[260];
                };
            } sr;
            memset(&sr, 0, sizeof sr);
            WCHAR lbuf[MAX_PATH] = {0};
            check(pDisp(psf, mpidl, 0x8001 /* SHGDN_FORPARSING | SHGDN_INFOLDER */, &sr) == 0 &&
                      pStrRet(&sr, mpidl, lbuf, MAX_PATH) == 0 && wcscmp(lbuf, L"File.txt") == 0,
                  "IShellFolder::GetDisplayNameOf SHGDN_INFOLDER");

            if (pCoFree) {
                pCoFree(mpidl);
            }
        } else {
            check(0, "multi-segment ParseDisplayName");
        }

        /* IEnumIDList enumeration of Desktop drives */
        void *penum = NULL;
        if (pEnum(psf, NULL, 0x60 /* SHCONTF_FOLDERS | SHCONTF_NONFOLDERS */, &penum) == 0 &&
            penum) {
            void **evt = *(void ***)penum;
            EnumNext_t pNext = (EnumNext_t)evt[3];
            Rel_t pERel = (Rel_t)evt[2];
            void *items[16] = {0};
            ULONG fetched = 0;
            int count = 0;
            while (pNext(penum, 16, items, &fetched) == 0 && fetched > 0) {
                for (ULONG j = 0; j < fetched; j++) {
                    count++;

                    if (pCoFree) {
                        pCoFree(items[j]);
                    }
                }
            }
            check(count >= 1, "IShellFolder::EnumObjects batch Next enumerates mounted drives");
            pERel(penum);
        } else {
            check(0, "IShellFolder::EnumObjects");
        }

        pRel(psf);
    } else {
        check(0, "SHGetDesktopFolder");
    }

    printf("compattest: aseprite compat ok\n");
}

static void test_home_folders(void)
{
    int has_c = (GetDriveTypeA("C:\\") == DRIVE_FIXED);
    const wchar_t *exp_profile = has_c ? L"C:\\Home" : L"C:\\";
    const wchar_t *exp_desktop = has_c ? L"C:\\Home\\Desktop" : L"C:\\";
    const wchar_t *exp_docs = has_c ? L"C:\\Home\\Documents" : L"C:\\";
    const wchar_t *exp_dl = has_c ? L"C:\\Home\\Downloads" : L"C:\\";
    const wchar_t *exp_roam = has_c ? L"C:\\Home\\AppData\\Roaming" : L"C:\\";
    const wchar_t *exp_local = has_c ? L"C:\\Home\\AppData\\Local" : L"C:\\";
    const wchar_t *exp_temp = has_c ? L"C:\\Temp\\" : L"C:\\";

    WCHAR buf[MAX_PATH] = {0};
    check(GetEnvironmentVariableW(L"USERPROFILE", buf, MAX_PATH) > 0 &&
              wcscmp(buf, exp_profile) == 0,
          "env USERPROFILE");
    check(GetEnvironmentVariableW(L"APPDATA", buf, MAX_PATH) > 0 && wcscmp(buf, exp_roam) == 0,
          "env APPDATA");
    check(GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH) > 0 &&
              wcscmp(buf, exp_local) == 0,
          "env LOCALAPPDATA");

    /* GetTempPathW + GetTempPath2W + env override */
    check(GetTempPathW(MAX_PATH, buf) > 0 && wcscmp(buf, exp_temp) == 0, "GetTempPathW");
    HMODULE hk32 = GetModuleHandleA("kernel32.dll");
    typedef DWORD(WINAPI * GetTempPath2W_t)(DWORD, LPWSTR);
    GetTempPath2W_t pTmp2 = hk32 ? (GetTempPath2W_t)GetProcAddress(hk32, "GetTempPath2W") : NULL;
    check(pTmp2 && pTmp2(MAX_PATH, buf) > 0 && wcscmp(buf, exp_temp) == 0, "GetTempPath2W");

    if (has_c) {
        DWORD attr = GetFileAttributesW(L"C:\\Temp");
        check(attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY),
              "C:\\Temp created lazily");
    }

    /* GetUserProfileDirectoryW */
    HMODULE huenv = LoadLibraryA("userenv.dll");
    typedef BOOL(WINAPI * GetUserProfileDirectoryW_t)(HANDLE, LPWSTR, LPDWORD);
    GetUserProfileDirectoryW_t pProf =
        huenv ? (GetUserProfileDirectoryW_t)GetProcAddress(huenv, "GetUserProfileDirectoryW")
              : NULL;
    DWORD psz = MAX_PATH;
    check(pProf && pProf(NULL, buf, &psz) && wcscmp(buf, exp_profile) == 0,
          "GetUserProfileDirectoryW");

    /* SHGetFolderPathW / SHGetSpecialFolderPathW / SHGetKnownFolderPath */
    HMODULE hsh = LoadLibraryA("shell32.dll");
    HMODULE hole = LoadLibraryA("ole32.dll");
    typedef HRESULT(WINAPI * SHGetFolderPathW_t)(HWND, int, HANDLE, DWORD, LPWSTR);
    typedef BOOL(WINAPI * SHGetSpecialFolderPathW_t)(HWND, LPWSTR, int, BOOL);
    typedef HRESULT(WINAPI * SHGetKnownFolderPath_t)(const GUID *, DWORD, HANDLE, PWSTR *);
    typedef void(WINAPI * CoTaskMemFree_t)(LPVOID);
    SHGetFolderPathW_t pFP =
        hsh ? (SHGetFolderPathW_t)GetProcAddress(hsh, "SHGetFolderPathW") : NULL;
    SHGetSpecialFolderPathW_t pSFP =
        hsh ? (SHGetSpecialFolderPathW_t)GetProcAddress(hsh, "SHGetSpecialFolderPathW") : NULL;
    SHGetKnownFolderPath_t pKFP =
        hsh ? (SHGetKnownFolderPath_t)GetProcAddress(hsh, "SHGetKnownFolderPath") : NULL;
    CoTaskMemFree_t pCoFree = hole ? (CoTaskMemFree_t)GetProcAddress(hole, "CoTaskMemFree") : NULL;

    check(pFP && pFP(NULL, 0x10 /* CSIDL_DESKTOPDIRECTORY */, NULL, 0, buf) == 0 &&
              wcscmp(buf, exp_desktop) == 0,
          "SHGetFolderPathW(CSIDL_DESKTOPDIRECTORY)");
    check(pFP && pFP(NULL, 0x05 /* CSIDL_PERSONAL */, NULL, 0, buf) == 0 &&
              wcscmp(buf, exp_docs) == 0,
          "SHGetFolderPathW(CSIDL_PERSONAL)");
    check(pFP && pFP(NULL, 0x1A /* CSIDL_APPDATA */, NULL, 0, buf) == 0 &&
              wcscmp(buf, exp_roam) == 0,
          "SHGetFolderPathW(CSIDL_APPDATA)");
    check(pFP && pFP(NULL, 0x1C /* CSIDL_LOCAL_APPDATA */, NULL, 0, buf) == 0 &&
              wcscmp(buf, exp_local) == 0,
          "SHGetFolderPathW(CSIDL_LOCAL_APPDATA)");
    check(pSFP && pSFP(NULL, buf, 0x28 /* CSIDL_PROFILE */, FALSE) && wcscmp(buf, exp_profile) == 0,
          "SHGetSpecialFolderPathW(CSIDL_PROFILE)");

    static const GUID fid_downloads = {
        0x374DE290u, 0x123Fu, 0x4565u, {0x91, 0x64, 0x39, 0xC4, 0x92, 0x5E, 0x46, 0x7B}};
    static const GUID fid_roaming = {
        0x3EB685DBu, 0x65F9u, 0x4CF6u, {0xA0, 0x3A, 0xE3, 0xEF, 0x65, 0x72, 0x9F, 0x3D}};

    PWSTR kpath = NULL;
    if (pKFP && pKFP(&fid_downloads, 0, NULL, &kpath) == 0 && kpath) {
        check(wcscmp(kpath, exp_dl) == 0, "SHGetKnownFolderPath(FOLDERID_Downloads)");

        if (pCoFree) {
            pCoFree(kpath);
        }
    } else {
        check(0, "SHGetKnownFolderPath(FOLDERID_Downloads)");
    }

    kpath = NULL;
    if (pKFP && pKFP(&fid_roaming, 0, NULL, &kpath) == 0 && kpath) {
        check(wcscmp(kpath, exp_roam) == 0, "SHGetKnownFolderPath(FOLDERID_RoamingAppData)");

        if (pCoFree) {
            pCoFree(kpath);
        }
    } else {
        check(0, "SHGetKnownFolderPath(FOLDERID_RoamingAppData)");
    }

    if (has_c) {
        DWORD ad = GetFileAttributesW(L"C:\\Home\\Downloads");
        DWORD ar = GetFileAttributesW(L"C:\\Home\\AppData\\Roaming");
        check(ad != INVALID_FILE_ATTRIBUTES && (ad & FILE_ATTRIBUTE_DIRECTORY) &&
                  ar != INVALID_FILE_ATTRIBUTES && (ar & FILE_ATTRIBUTE_DIRECTORY),
              "C:\\Home known folders created lazily on C:");
    }

    printf("compattest: home folders ok\n");
}

static void test_filedlg_and_sockets(void)
{
    /* Socket table capacity > 256 (MAX_SOCKETS/MAX_PROC_SOCKETS raised to 1024) */
    WSADATA wd;
    WSAStartup(MAKEWORD(2, 2), &wd);
    SOCKET socks[300];
    int opened = 0;
    for (int i = 0; i < 300; i++) {
        socks[i] = socket(AF_INET, SOCK_STREAM, 0);
        if (socks[i] == INVALID_SOCKET) {
            break;
        }

        opened++;
    }
    check(opened == 300, "open 300 concurrent sockets (MAX_SOCKETS >= 1024)");
    for (int i = 0; i < opened; i++) {
        closesocket(socks[i]);
    }
    WSACleanup();

    /* SHCreateItemFromParsingName + IShellItem + CoCreateInstance(CLSID_FileSaveDialog/OpenDialog)
     */
    HMODULE hsh = LoadLibraryA("shell32.dll");
    HMODULE hole = LoadLibraryA("ole32.dll");
    typedef HRESULT(WINAPI * SHCreateItem_t)(PCWSTR, void *, const GUID *, void **);
    typedef HRESULT(WINAPI * CoCreate_t)(const GUID *, void *, DWORD, const GUID *, void **);
    typedef void(WINAPI * CoFree_t)(LPVOID);
    SHCreateItem_t pCreateItem =
        hsh ? (SHCreateItem_t)GetProcAddress(hsh, "SHCreateItemFromParsingName") : NULL;
    CoCreate_t pCoCreate = hole ? (CoCreate_t)GetProcAddress(hole, "CoCreateInstance") : NULL;
    CoFree_t pCoFree = hole ? (CoFree_t)GetProcAddress(hole, "CoTaskMemFree") : NULL;

    static const GUID iid_si = {
        0x43826D1Eu, 0xE718u, 0x42EEu, {0xBC, 0x55, 0xA1, 0xE2, 0x61, 0xC3, 0x7B, 0xFE}};
    static const GUID clsid_save = {
        0xC0B4E2F3u, 0xBA21u, 0x4773u, {0x8D, 0xBA, 0x33, 0x5E, 0xC9, 0x46, 0xEB, 0x8B}};
    static const GUID clsid_open = {
        0xDC1C5A9Cu, 0xE88Au, 0x4DDEu, {0xA5, 0xA1, 0x60, 0xF8, 0x2A, 0x20, 0xAE, 0xF7}};
    static const GUID iid_fd = {
        0x42F85136u, 0xDB7Eu, 0x439Cu, {0x85, 0xF1, 0xE4, 0x07, 0x5D, 0x13, 0x5F, 0xC8}};
    static const GUID iid_bad = {
        0x11111111u, 0x2222u, 0x3333u, {0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xAA, 0xBB}};

    void *psi = NULL;
    if (pCreateItem && pCreateItem(L"C:\\Home\\Downloads", NULL, &iid_si, &psi) == 0 && psi) {
        typedef HRESULT(WINAPI * GetDisp_t)(void *, DWORD, PWSTR *);
        typedef HRESULT(WINAPI * Cmp_t)(void *, void *, DWORD, int *);
        typedef ULONG(WINAPI * Rel_t)(void *);
        void **vt = *(void ***)psi;
        PWSTR pfull = NULL, pleaf = NULL;
        check(((GetDisp_t)vt[5])(psi, 0x80058000u /* SIGDN_FILESYSPATH */, &pfull) == 0 && pfull &&
                  wcscmp(pfull, L"C:\\Home\\Downloads") == 0,
              "IShellItem::GetDisplayName(FILESYSPATH)");
        check(((GetDisp_t)vt[5])(psi, 0 /* SIGDN_NORMALDISPLAY */, &pleaf) == 0 && pleaf &&
                  wcscmp(pleaf, L"Downloads") == 0,
              "IShellItem::GetDisplayName(NORMALDISPLAY)");
        int ord = 99;
        check(((Cmp_t)vt[7])(psi, psi, 0, &ord) == 0 && ord == 0, "IShellItem::Compare");

        if (pfull && pCoFree) {
            pCoFree(pfull);
        }

        if (pleaf && pCoFree) {
            pCoFree(pleaf);
        }

        void *pfd = NULL;
        if (pCoCreate && pCoCreate(&clsid_save, NULL, 1, &iid_fd, &pfd) == 0 && pfd) {
            typedef HRESULT(WINAPI * QI_t)(void *, const GUID *, void **);
            typedef HRESULT(WINAPI * SetStr_t)(void *, PCWSTR);
            typedef HRESULT(WINAPI * GetStr_t)(void *, PWSTR *);
            typedef HRESULT(WINAPI * SetOpt_t)(void *, DWORD);
            typedef HRESULT(WINAPI * GetOpt_t)(void *, DWORD *);
            typedef HRESULT(WINAPI * SetItem_t)(void *, void *);
            typedef HRESULT(WINAPI * GetItem_t)(void *, void **);
            void **fvt = *(void ***)pfd;
            void *qout = NULL;
            check(((QI_t)fvt[0])(pfd, &iid_fd, &qout) == 0 && qout == pfd,
                  "IFileSaveDialog::QI(IFileDialog)");
            check(((QI_t)fvt[0])(pfd, &iid_bad, &qout) != 0 && qout == NULL,
                  "IFileSaveDialog::QI(unknown) E_NOINTERFACE");
            check(((SetOpt_t)fvt[9])(pfd, 0x20u) == 0, "IFileDialog::SetOptions");
            DWORD opts = 0;
            check(((GetOpt_t)fvt[10])(pfd, &opts) == 0 && opts == 0x20u, "IFileDialog::GetOptions");
            check(((SetItem_t)fvt[12])(pfd, psi) == 0, "IFileDialog::SetFolder");

            void *gf = NULL;
            if (((GetItem_t)fvt[13])(pfd, &gf) == 0 && gf) {
                void **gvt = *(void ***)gf;
                PWSTR gpath = NULL;
                check(((GetDisp_t)gvt[5])(gf, 0x80058000u, &gpath) == 0 && gpath &&
                          wcscmp(gpath, L"C:\\Home\\Downloads") == 0,
                      "IFileDialog::GetFolder roundtrip");

                if (gpath && pCoFree) {
                    pCoFree(gpath);
                }

                ((Rel_t)gvt[2])(gf);
            } else {
                check(0, "IFileDialog::GetFolder");
            }

            check(((SetStr_t)fvt[15])(pfd, L"test.zip") == 0, "IFileDialog::SetFileName");
            PWSTR fn = NULL;
            check(((GetStr_t)fvt[16])(pfd, &fn) == 0 && fn && wcscmp(fn, L"test.zip") == 0,
                  "IFileDialog::GetFileName roundtrip");

            if (fn && pCoFree) {
                pCoFree(fn);
            }

            check(((SetStr_t)fvt[17])(pfd, L"Save Test") == 0, "IFileDialog::SetTitle");
            check(((SetStr_t)fvt[22])(pfd, L"zip") == 0, "IFileDialog::SetDefaultExtension");
            ((Rel_t)fvt[2])(pfd);
        } else {
            check(0, "CoCreateInstance(CLSID_FileSaveDialog)");
        }

        void *pfo = NULL;
        if (pCoCreate && pCoCreate(&clsid_open, NULL, 1, &iid_fd, &pfo) == 0 && pfo) {
            void **ovt = *(void ***)pfo;
            ((Rel_t)ovt[2])(pfo);
            check(1, "CoCreateInstance(CLSID_FileOpenDialog)");
        } else {
            check(0, "CoCreateInstance(CLSID_FileOpenDialog)");
        }

        ((Rel_t)vt[2])(psi);
    } else {
        check(0, "SHCreateItemFromParsingName");
    }

    printf("compattest: filedlg and sockets ok\n");
}

static volatile LONG g_regwait_fired = 0;
static volatile LONG g_regwait_timedout = 0;
static HANDLE g_regwait_done_ev = NULL;

static VOID CALLBACK compat_regwait_cb(PVOID param, BOOLEAN timed_out)
{
    if ((uintptr_t)param == 0x12345678ull) {
        if (timed_out) {
            InterlockedIncrement(&g_regwait_timedout);
        } else {
            InterlockedIncrement(&g_regwait_fired);
        }
    }

    if (g_regwait_done_ev) {
        SetEvent(g_regwait_done_ev);
    }
}

static LPVOID g_fiber_main = NULL;
static int g_fiber_ran = 0;

static VOID WINAPI compat_fiber_proc(LPVOID param)
{
    if ((uintptr_t)param == 0xCAFEBABEull && GetFiberData() == param) {
        g_fiber_ran = 1;
    }

    SwitchToFiber(g_fiber_main);
}

static void test_brave_compat(void)
{
    /* 1. Overlapped Named Pipe + IOCP + ConnectNamedPipe + GetOverlappedResult + CancelIoEx */
    HANDLE iocp = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 1);
    check(iocp != NULL, "brave: CreateIoCompletionPort");
    HANDLE hSrv = CreateNamedPipeW(
        L"\\\\.\\pipe\\petra_brave_test", PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1, 4096, 4096, 0, NULL);
    check(hSrv != INVALID_HANDLE_VALUE, "brave: CreateNamedPipeW overlapped");

    if (iocp && hSrv != INVALID_HANDLE_VALUE) {
        HANDLE r = CreateIoCompletionPort(hSrv, iocp, 0xABCDull, 0);
        check(r == iocp, "brave: associate pipe with IOCP");
        OVERLAPPED ovc;
        memset(&ovc, 0, sizeof ovc);
        BOOL cr = ConnectNamedPipe(hSrv, &ovc);
        check(!cr && GetLastError() == ERROR_IO_PENDING,
              "brave: ConnectNamedPipe ERROR_IO_PENDING");
        HANDLE hCli = CreateFileW(L"\\\\.\\pipe\\petra_brave_test", GENERIC_READ | GENERIC_WRITE, 0,
                                  NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
        check(hCli != INVALID_HANDLE_VALUE, "brave: CreateFileW client named pipe");
        DWORD nb = 0;
        ULONG_PTR key = 0;
        LPOVERLAPPED pov = NULL;
        check(GetQueuedCompletionStatus(iocp, &nb, &key, &pov, 2000) && key == 0xABCDull &&
                  pov == &ovc,
              "brave: IOCP ConnectNamedPipe completion");

        OVERLAPPED ovr;
        memset(&ovr, 0, sizeof ovr);
        char rbuf[32];
        memset(rbuf, 0, sizeof rbuf);
        DWORD rd_imm = 0;
        BOOL rr = ReadFile(hSrv, rbuf, sizeof rbuf, &rd_imm, &ovr);
        check(!rr && GetLastError() == ERROR_IO_PENDING, "brave: overlapped pipe ReadFile pending");
        DWORD wr_n = 0;
        check(WriteFile(hCli, "hello-mojo", 10, &wr_n, NULL) && wr_n == 10,
              "brave: pipe WriteFile");
        nb = 0;
        key = 0;
        pov = NULL;
        check(GetQueuedCompletionStatus(iocp, &nb, &key, &pov, 2000) && nb == 10 &&
                  key == 0xABCDull && pov == &ovr && memcmp(rbuf, "hello-mojo", 10) == 0,
              "brave: IOCP pipe ReadFile completion");
        DWORD gor_n = 0;
        check(GetOverlappedResult(hSrv, &ovr, &gor_n, FALSE) && gor_n == 10,
              "brave: GetOverlappedResult after IOCP read");

        /* CancelIoEx on pending overlapped pipe read */
        OVERLAPPED ovx;
        memset(&ovx, 0, sizeof ovx);
        rr = ReadFile(hSrv, rbuf, sizeof rbuf, &rd_imm, &ovx);
        check(!rr && GetLastError() == ERROR_IO_PENDING, "brave: second pending pipe read");
        check(CancelIoEx(hSrv, &ovx) != 0, "brave: CancelIoEx on pipe");
        nb = 99;
        key = 0;
        pov = NULL;
        check(GetQueuedCompletionStatus(iocp, &nb, &key, &pov, 2000) && nb == 0 && pov == &ovx,
              "brave: IOCP receives cancelled read");
        check(!GetOverlappedResult(hSrv, &ovx, &gor_n, FALSE) &&
                  GetLastError() == ERROR_OPERATION_ABORTED,
              "brave: GetOverlappedResult ERROR_OPERATION_ABORTED");

        if (hCli != INVALID_HANDLE_VALUE) {
            CloseHandle(hCli);
        }
    }

    if (hSrv != INVALID_HANDLE_VALUE) {
        CloseHandle(hSrv);
    }

    if (iocp) {
        CloseHandle(iocp);
    }

    /* 2. RegisterWaitForSingleObject / UnregisterWaitEx */
    g_regwait_fired = 0;
    g_regwait_timedout = 0;
    g_regwait_done_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    HANDLE hSig = CreateEventW(NULL, TRUE, FALSE, NULL);
    HANDLE hWait = NULL;
    check(RegisterWaitForSingleObject(&hWait, hSig, compat_regwait_cb,
                                      (PVOID)(uintptr_t)0x12345678ull, INFINITE,
                                      WT_EXECUTEONLYONCE) &&
              hWait != NULL,
          "brave: RegisterWaitForSingleObject signal");
    SetEvent(hSig);
    check(WaitForSingleObject(g_regwait_done_ev, 2000) == WAIT_OBJECT_0 && g_regwait_fired == 1,
          "brave: RegisterWaitForSingleObject callback fired");
    check(UnregisterWaitEx(hWait, INVALID_HANDLE_VALUE) != 0, "brave: UnregisterWaitEx signal");

    ResetEvent(hSig);
    hWait = NULL;
    check(RegisterWaitForSingleObject(&hWait, hSig, compat_regwait_cb,
                                      (PVOID)(uintptr_t)0x12345678ull, 40, WT_EXECUTEONLYONCE) &&
              hWait != NULL,
          "brave: RegisterWaitForSingleObject timeout");
    check(WaitForSingleObject(g_regwait_done_ev, 2000) == WAIT_OBJECT_0 && g_regwait_timedout == 1,
          "brave: RegisterWaitForSingleObject timeout callback fired");
    check(UnregisterWaitEx(hWait, INVALID_HANDLE_VALUE) != 0, "brave: UnregisterWaitEx timeout");
    CloseHandle(hSig);
    CloseHandle(g_regwait_done_ev);
    g_regwait_done_ev = NULL;

    /* 3. DuplicateHandle(GetCurrentThread()) returns unique real handles */
    HANDLE th1 = NULL, th2 = NULL;
    check(DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &th1, 0,
                          FALSE, DUPLICATE_SAME_ACCESS) &&
              DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &th2, 0,
                              FALSE, DUPLICATE_SAME_ACCESS) &&
              th1 != GetCurrentThread() && th2 != GetCurrentThread() && th1 != th2 &&
              GetThreadId(th1) == GetCurrentThreadId() && GetThreadId(th2) == GetCurrentThreadId(),
          "brave: DuplicateHandle(GetCurrentThread()) unique real handles");

    if (th1) {
        CloseHandle(th1);
    }

    if (th2) {
        CloseHandle(th2);
    }

    /* 4. Shared memory multi-view, read-only DuplicateHandle, NtQuerySection,
     * CreateDIBSection(hSection) */
    HANDLE hMap = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 8192, NULL);
    check(hMap != NULL, "brave: CreateFileMappingW anonymous");

    if (hMap) {
        volatile DWORD *v1 = (volatile DWORD *)MapViewOfFile(hMap, FILE_MAP_WRITE, 0, 0, 8192);
        volatile DWORD *v2 = (volatile DWORD *)MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, 8192);
        check(v1 && v2 && v1 != v2, "brave: two MapViewOfFile views");

        if (v1 && v2) {
            v1[0] = 0x55AA1234u;
            check(v2[0] == 0x55AA1234u, "brave: shared memory coherent across views");
        }

        HANDLE hRo = NULL;
        check(DuplicateHandle(GetCurrentProcess(), hMap, GetCurrentProcess(), &hRo, FILE_MAP_READ,
                              FALSE, 0) &&
                  hRo != NULL,
              "brave: DuplicateHandle section read-only");

        if (hRo) {
            void *bad_w = MapViewOfFile(hRo, FILE_MAP_WRITE, 0, 0, 4096);
            check(bad_w == NULL, "brave: read-only duplicated section rejects FILE_MAP_WRITE");

            if (bad_w) {
                UnmapViewOfFile(bad_w);
            }

            const DWORD *vro = (const DWORD *)MapViewOfFile(hRo, FILE_MAP_READ, 0, 0, 4096);
            check(vro && vro[0] == 0x55AA1234u,
                  "brave: read-only duplicated section maps FILE_MAP_READ");

            if (vro) {
                UnmapViewOfFile(vro);
            }

            CloseHandle(hRo);
        }

        HMODULE hnt = GetModuleHandleA("ntdll.dll");
        typedef LONG(NTAPI * NtQuerySection_t)(HANDLE, ULONG, PVOID, SIZE_T, PSIZE_T);
        NtQuerySection_t pQS = hnt ? (NtQuerySection_t)GetProcAddress(hnt, "NtQuerySection") : NULL;
        struct {
            PVOID base;
            ULONG attr;
            LARGE_INTEGER sz;
        } sbi;
        memset(&sbi, 0, sizeof sbi);
        SIZE_T retl = 0;
        check(pQS && pQS(hMap, 0, &sbi, sizeof sbi, &retl) == 0 && sbi.sz.QuadPart >= 8192,
              "brave: NtQuerySection size");
        BITMAPINFO bmi;
        memset(&bmi, 0, sizeof bmi);
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = 16;
        bmi.bmiHeader.biHeight = -16;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        void *dib_bits = NULL;
        HBITMAP hDib = CreateDIBSection(NULL, &bmi, DIB_RGB_COLORS, &dib_bits, hMap, 0);
        check(hDib != NULL && dib_bits != NULL && GetObjectType(hDib) == OBJ_BITMAP,
              "brave: CreateDIBSection backed by hSection");

        if (hDib && dib_bits && v1) {
            *(DWORD *)dib_bits = 0xDEADBEEFu;
            check(v1[0] == 0xDEADBEEFu, "brave: DIB section shares backing pages");
        }

        if (hDib) {
            DeleteObject(hDib);
        }

        if (v1) {
            UnmapViewOfFile((void *)v1);
        }

        if (v2) {
            UnmapViewOfFile((void *)v2);
        }

        CloseHandle(hMap);
    }

    /* 5. Process Token, SIDs, DPAPI */
    HANDLE hTok = NULL;
    check(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hTok) && hTok != NULL,
          "brave: OpenProcessToken");

    if (hTok) {
        BYTE tbuf[256];
        DWORD tlen = 0;
        check(GetTokenInformation(hTok, TokenUser, tbuf, sizeof tbuf, &tlen) && tlen > 0,
              "brave: GetTokenInformation(TokenUser)");
        CloseHandle(hTok);
    }

    HMODULE hadv = LoadLibraryA("advapi32.dll");
    typedef BOOL(WINAPI * ConvSid_t)(LPCWSTR, PSID *);
    ConvSid_t pConvSid = hadv ? (ConvSid_t)GetProcAddress(hadv, "ConvertStringSidToSidW") : NULL;
    PSID wdsid = NULL;
    check(pConvSid && pConvSid(L"WD", &wdsid) && wdsid != NULL,
          "brave: ConvertStringSidToSidW(WD)");

    if (wdsid) {
        LocalFree(wdsid);
    }

    SID_IDENTIFIER_AUTHORITY nt_auth = SECURITY_NT_AUTHORITY;
    PSID asid = NULL;
    check(AllocateAndInitializeSid(&nt_auth, 1, SECURITY_LOCAL_SYSTEM_RID, 0, 0, 0, 0, 0, 0, 0,
                                   &asid) &&
              asid,
          "brave: AllocateAndInitializeSid");

    if (asid) {
        FreeSid(asid);
    }

    HMODULE hcr = LoadLibraryA("crypt32.dll");
    typedef struct {
        DWORD cbData;
        BYTE *pbData;
    } CBlob;
    typedef BOOL(WINAPI * Prot_t)(CBlob *, LPCWSTR, CBlob *, PVOID, PVOID, DWORD, CBlob *);
    typedef BOOL(WINAPI * Unprot_t)(CBlob *, LPWSTR *, CBlob *, PVOID, PVOID, DWORD, CBlob *);
    Prot_t pProt = hcr ? (Prot_t)GetProcAddress(hcr, "CryptProtectData") : NULL;

    Unprot_t pUnprot = hcr ? (Unprot_t)GetProcAddress(hcr, "CryptUnprotectData") : NULL;
    if (pProt && pUnprot) {
        BYTE plain[] = "brave-secret-key";
        CBlob in = {sizeof plain, plain}, enc = {0, NULL}, dec = {0, NULL};
        check(pProt(&in, NULL, NULL, NULL, NULL, 0, &enc) && enc.pbData && enc.cbData > 0,
              "brave: CryptProtectData");
        check(pUnprot(&enc, NULL, NULL, NULL, NULL, 0, &dec) && dec.pbData &&
                  dec.cbData == sizeof plain && memcmp(dec.pbData, plain, sizeof plain) == 0,
              "brave: CryptUnprotectData roundtrip");

        if (enc.pbData) {
            LocalFree(enc.pbData);
        }

        if (dec.pbData) {
            LocalFree(dec.pbData);
        }
    } else {
        check(0, "brave: DPAPI exports");
    }

    /* 6. Win64 Fibers */
    g_fiber_ran = 0;
    g_fiber_main = ConvertThreadToFiber((LPVOID)(uintptr_t)0x1111ull);
    check(g_fiber_main != NULL && IsThreadAFiber(), "brave: ConvertThreadToFiber");

    if (g_fiber_main) {
        LPVOID wf = CreateFiber(65536, compat_fiber_proc, (LPVOID)(uintptr_t)0xCAFEBABEull);
        check(wf != NULL, "brave: CreateFiber");

        if (wf) {
            SwitchToFiber(wf);
            check(g_fiber_ran == 1, "brave: SwitchToFiber + GetFiberData roundtrip");
            DeleteFiber(wf);
        }

        check(ConvertFiberToThread() != 0 && !IsThreadAFiber(), "brave: ConvertFiberToThread");
    }

    /* 7. Desktop HWND, WindowFromDC(GetDC(NULL)), GetObjectType, 70-char RegisterClassW, SetParent
     */
    HWND hDesk = GetDesktopWindow();
    HDC hNullDc = GetDC(NULL);
    check(hDesk != NULL && hNullDc != NULL && WindowFromDC(hNullDc) == hDesk &&
              GetObjectType(hNullDc) == OBJ_DC,
          "brave: GetDesktopWindow + WindowFromDC(GetDC(NULL))");
    HDC hMem = CreateCompatibleDC(hNullDc);
    HPEN hPen = CreatePen(PS_SOLID, 1, RGB(255, 0, 0));
    HBRUSH hBr = CreateSolidBrush(RGB(0, 255, 0));
    HRGN hRgn = CreateRectRgn(0, 0, 10, 10);
    check(GetObjectType(hMem) == OBJ_MEMDC && GetObjectType(hPen) == OBJ_PEN &&
              GetObjectType(hBr) == OBJ_BRUSH && GetObjectType(hRgn) == OBJ_REGION,
          "brave: GetObjectType on GDI handles");

    if (hRgn) {
        DeleteObject(hRgn);
    }

    if (hBr) {
        DeleteObject(hBr);
    }

    if (hPen) {
        DeleteObject(hPen);
    }

    if (hMem) {
        DeleteDC(hMem);
    }

    if (hNullDc) {
        ReleaseDC(NULL, hNullDc);
    }

    const WCHAR *long_cls = L"ANGLE DisplayVkWin32 0x0000123456789ABC Intermediate Window Class";
    WNDCLASSW lwc;
    memset(&lwc, 0, sizeof lwc);
    lwc.lpfnWndProc = DefWindowProcW;
    lwc.hInstance = GetModuleHandleW(NULL);
    lwc.lpszClassName = long_cls;
    check(RegisterClassW(&lwc) != 0, "brave: RegisterClassW > 64 chars");
    HWND hp = CreateWindowExW(0, long_cls, L"Parent", WS_OVERLAPPEDWINDOW, 10, 10, 300, 200, NULL,
                              NULL, GetModuleHandleW(NULL), NULL);

    HWND hc = CreateWindowExW(0, long_cls, L"Child", WS_POPUP, 0, 0, 120, 80, NULL, NULL,
                              GetModuleHandleW(NULL), NULL);
    if (hp && hc) {
        SetParent(hc, hp);
        RECT crc = {0, 0, 0, 0};
        check(GetClientRect(hc, &crc) && (crc.right - crc.left) == 120 &&
                  (crc.bottom - crc.top) == 80,
              "brave: SetParent preserves child client rect");
    } else {
        check(0, "brave: long class CreateWindowExW");
    }

    if (hc) {
        DestroyWindow(hc);
    }

    if (hp) {
        DestroyWindow(hp);
    }

    check(UnregisterClassW(long_cls, GetModuleHandleW(NULL)) != 0,
          "brave: UnregisterClassW > 64 chars");

    /* 8. DirectWrite (dwrite.dll) */
    HMODULE hdw = LoadLibraryA("dwrite.dll");
    typedef HRESULT(WINAPI * DWCreate_t)(int, const GUID *, void **);
    DWCreate_t pDW = hdw ? (DWCreate_t)GetProcAddress(hdw, "DWriteCreateFactory") : NULL;
    static const GUID iid_dwf = {
        0xb859ee5au, 0xd838u, 0x4b5bu, {0xa2, 0xe8, 0x1a, 0xdc, 0x7d, 0x93, 0xdb, 0x48}};

    void *pfac = NULL;
    if (pDW && pDW(0, &iid_dwf, &pfac) == 0 && pfac) {
        typedef HRESULT(WINAPI * GetSysCol_t)(void *, void **, BOOL);
        typedef UINT32(WINAPI * GetCnt_t)(void *);
        typedef HRESULT(WINAPI * GetFam_t)(void *, UINT32, void **);
        typedef HRESULT(WINAPI * GetFont_t)(void *, UINT32, void **);
        typedef HRESULT(WINAPI * CreateFace_t)(void *, void **);
        typedef HRESULT(WINAPI * TryTbl_t)(void *, UINT32, const void **, UINT32 *, void **,
                                           BOOL *);
        typedef void(WINAPI * RelTbl_t)(void *, void *);
        typedef ULONG(WINAPI * Rel_t)(void *);
        void *pcol = NULL;
        void **fvt = *(void ***)pfac;
        check(((GetSysCol_t)fvt[3])(pfac, &pcol, FALSE) == 0 && pcol != NULL,
              "brave: DWrite GetSystemFontCollection");

        if (pcol) {
            void **cvt = *(void ***)pcol;
            UINT32 nfam = ((GetCnt_t)cvt[3])(pcol);
            check(nfam >= 1, "brave: DWrite system font family count >= 1");

            void *pfam = NULL;
            if (nfam >= 1 && ((GetFam_t)cvt[4])(pcol, 0, &pfam) == 0 && pfam) {
                void **fmvt = *(void ***)pfam;

                void *pfnt = NULL;
                if (((GetFont_t)fmvt[5])(pfam, 0, &pfnt) == 0 && pfnt) {
                    void **fnvt = *(void ***)pfnt;

                    void *pface = NULL;
                    if (((CreateFace_t)fnvt[13])(pfnt, &pface) == 0 && pface) {
                        void **fcvt = *(void ***)pface;
                        const void *tdata = NULL;
                        UINT32 tsz = 0;
                        void *tctx = NULL;
                        BOOL exists = FALSE;
                        /* 'head' tag in little-endian OpenType format: 'd','a','e','h' ->
                         * 0x64616568 */
                        check(((TryTbl_t)fcvt[12])(pface, 0x64616568u, &tdata, &tsz, &tctx,
                                                   &exists) == 0 &&
                                  exists && tdata && tsz >= 54,
                              "brave: DWrite TryGetFontTable(head)");

                        if (exists && tctx) {
                            ((RelTbl_t)fcvt[13])(pface, tctx);
                        }

                        ((Rel_t)fcvt[2])(pface);
                    } else {
                        check(0, "brave: DWrite CreateFontFace");
                    }

                    ((Rel_t)fnvt[2])(pfnt);
                } else {
                    check(0, "brave: DWrite GetFont(0)");
                }

                ((Rel_t)fmvt[2])(pfam);
            }

            ((Rel_t)cvt[2])(pcol);
        }

        ((Rel_t)fvt[2])(pfac);
    } else {
        check(0, "brave: DWriteCreateFactory");
    }

    printf("compattest: brave compat ok\n");
}

static volatile LONG g_pool_wait_hits;

static VOID CALLBACK compat_pool_wait_cb(PVOID param, BOOLEAN timed_out)
{
    (void)param;

    if (!timed_out) {
        InterlockedIncrement(&g_pool_wait_hits);
    }
}

static void test_brave_stability_apis(void)
{
    /* 1. Layered windows: SetLayeredWindowAttributes (LWA_ALPHA, LWA_COLORKEY) +
     * UpdateLayeredWindow alpha */
    WNDCLASSW lwc;
    memset(&lwc, 0, sizeof lwc);
    lwc.lpfnWndProc = DefWindowProcW;
    lwc.hInstance = GetModuleHandleW(NULL);
    lwc.lpszClassName = L"PetraLayeredTestCls";
    RegisterClassW(&lwc);
    HWND hlay = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW, L"PetraLayeredTestCls", L"",
                                WS_POPUP, 10, 10, 64, 64, NULL, NULL, GetModuleHandleW(NULL), NULL);
    check(hlay != NULL, "brave-stab: WS_EX_LAYERED CreateWindowExW");

    if (hlay) {
        check(SetLayeredWindowAttributes(hlay, 0, 180, LWA_ALPHA) != 0,
              "brave-stab: SetLayeredWindowAttributes LWA_ALPHA");
        check(SetLayeredWindowAttributes(hlay, RGB(1, 2, 3), 255, LWA_COLORKEY | LWA_ALPHA) != 0,
              "brave-stab: SetLayeredWindowAttributes LWA_COLORKEY");
        BLENDFUNCTION bf = {AC_SRC_OVER, 0, 200, 0};
        check(UpdateLayeredWindow(hlay, NULL, NULL, NULL, NULL, NULL, 0, &bf, ULW_ALPHA) != 0,
              "brave-stab: UpdateLayeredWindow alpha-only");
        DestroyWindow(hlay);
    }

    UnregisterClassW(L"PetraLayeredTestCls", GetModuleHandleW(NULL));

    /* 2. WinHTTP proxy config & platform checks */
    HMODULE hwh = LoadLibraryA("winhttp.dll");
    typedef BOOL(WINAPI * WHCheck_t)(void);
    typedef struct {
        BOOL fAutoDetect;
        LPWSTR lpszAutoConfigUrl;
        LPWSTR lpszProxy;
        LPWSTR lpszProxyBypass;
    } WH_IE_PROXY;
    typedef struct {
        DWORD dwAccessType;
        LPWSTR lpszProxy;
        LPWSTR lpszProxyBypass;
    } WH_PROXY;
    typedef BOOL(WINAPI * WHGetIE_t)(WH_IE_PROXY *);
    typedef BOOL(WINAPI * WHGetDef_t)(WH_PROXY *);
    WHCheck_t pChk = hwh ? (WHCheck_t)GetProcAddress(hwh, "WinHttpCheckPlatform") : NULL;
    WHGetIE_t pIE =
        hwh ? (WHGetIE_t)GetProcAddress(hwh, "WinHttpGetIEProxyConfigForCurrentUser") : NULL;
    WHGetDef_t pDef =
        hwh ? (WHGetDef_t)GetProcAddress(hwh, "WinHttpGetDefaultProxyConfiguration") : NULL;
    WH_IE_PROXY iep;
    memset(&iep, 0xCC, sizeof iep);
    WH_PROXY dp;
    memset(&dp, 0xCC, sizeof dp);
    check(pChk && pChk() != 0, "brave-stab: WinHttpCheckPlatform");
    check(pIE && pIE(&iep) != 0 && iep.fAutoDetect == FALSE && iep.lpszProxy == NULL,
          "brave-stab: WinHttpGetIEProxyConfigForCurrentUser");
    check(pDef && pDef(&dp) != 0 && dp.dwAccessType == 1 && dp.lpszProxy == NULL,
          "brave-stab: WinHttpGetDefaultProxyConfiguration");

    /* 3. iphlpapi GetNetworkParams */
    HMODULE hiph = LoadLibraryA("iphlpapi.dll");
    typedef DWORD(WINAPI * GetNetParams_t)(void *, ULONG *);
    GetNetParams_t pGnp = hiph ? (GetNetParams_t)GetProcAddress(hiph, "GetNetworkParams") : NULL;
    ULONG nplen = 0;
    DWORD gnr = pGnp ? pGnp(NULL, &nplen) : 0;
    check(pGnp && gnr == ERROR_BUFFER_OVERFLOW && nplen >= 500,
          "brave-stab: GetNetworkParams size query");

    if (nplen > 0 && nplen <= 4096) {
        BYTE *npbuf = (BYTE *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, nplen);
        check(npbuf && pGnp(npbuf, &nplen) == ERROR_SUCCESS, "brave-stab: GetNetworkParams fill");

        if (npbuf) {
            HeapFree(GetProcessHeap(), 0, npbuf);
        }
    }

    /* 4. Seeded Tcpip registry key + async RegNotifyChangeKeyValue */
    HKEY htcp = NULL;
    LONG rr =
        RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\Tcpip\\Parameters",
                      0, KEY_READ, &htcp);
    check(rr == ERROR_SUCCESS && htcp != NULL, "brave-stab: RegOpenKeyExW Tcpip\\Parameters");

    if (htcp) {
        HANDLE hev = CreateEventW(NULL, TRUE, FALSE, NULL);
        check(hev != NULL && RegNotifyChangeKeyValue(htcp, TRUE, REG_NOTIFY_CHANGE_LAST_SET, hev,
                                                     TRUE) == ERROR_SUCCESS,
              "brave-stab: RegNotifyChangeKeyValue async");

        if (hev) {
            CloseHandle(hev);
        }

        RegCloseKey(htcp);
    }

    /* 5. FindFirstChangeNotificationW / Next / Close */
    HANDLE hcn =
        FindFirstChangeNotificationW(L"C:\\PetraOS\\system", FALSE, FILE_NOTIFY_CHANGE_FILE_NAME);
    check(hcn != INVALID_HANDLE_VALUE && FindNextChangeNotification(hcn) != 0 &&
              FindCloseChangeNotification(hcn) != 0,
          "brave-stab: FindFirstChangeNotificationW roundtrip");

    /* 6. Pooled RegisterWaitForSingleObject stress (20 concurrent waits + clean unregister) */
    enum { NPOOL = 20 };
    HANDLE evs[NPOOL], waits[NPOOL];
    g_pool_wait_hits = 0;
    int all_reg = 1;
    for (int i = 0; i < NPOOL; i++) {
        evs[i] = CreateEventW(NULL, TRUE, FALSE, NULL);

        waits[i] = NULL;
        if (!evs[i] ||
            !RegisterWaitForSingleObject(&waits[i], evs[i], compat_pool_wait_cb,
                                         (PVOID)(uintptr_t)i, INFINITE, WT_EXECUTEONLYONCE)) {
            all_reg = 0;
        }
    }
    check(all_reg, "brave-stab: pooled RegisterWaitForSingleObject x20");
    for (int i = 0; i < NPOOL; i++) {
        if (evs[i]) {
            SetEvent(evs[i]);
        }
    }
    for (int spin = 0; spin < 200 && g_pool_wait_hits < NPOOL; spin++) {
        Sleep(10);
    }
    check(g_pool_wait_hits == NPOOL, "brave-stab: pooled wait callbacks all fired");
    int all_unreg = 1;
    for (int i = 0; i < NPOOL; i++) {
        if (waits[i] && !UnregisterWaitEx(waits[i], INVALID_HANDLE_VALUE)) {
            all_unreg = 0;
        }

        if (evs[i]) {
            CloseHandle(evs[i]);
        }
    }
    check(all_unreg, "brave-stab: pooled UnregisterWaitEx x20");

    /* 7. iphlpapi GetAdaptersAddresses + ConvertInterfaceIndexToLuid/LuidToIndex */
    typedef ULONG(WINAPI * GetAdaptersAddresses_t)(ULONG, ULONG, PVOID, PVOID, PULONG);
    typedef DWORD(WINAPI * IdxToLuid_t)(ULONG, UINT64 *);
    typedef DWORD(WINAPI * LuidToIdx_t)(const UINT64 *, ULONG *);
    GetAdaptersAddresses_t pGaa =
        hiph ? (GetAdaptersAddresses_t)GetProcAddress(hiph, "GetAdaptersAddresses") : NULL;
    IdxToLuid_t pI2L =
        hiph ? (IdxToLuid_t)GetProcAddress(hiph, "ConvertInterfaceIndexToLuid") : NULL;
    LuidToIdx_t pL2I =
        hiph ? (LuidToIdx_t)GetProcAddress(hiph, "ConvertInterfaceLuidToIndex") : NULL;
    check(pGaa != NULL && pI2L != NULL && pL2I != NULL, "brave-stab: iphlpapi adapter exports");

    if (pGaa && pI2L && pL2I) {
        ULONG gsz = 0;
        ULONG gr6 = pGaa(23 /* AF_INET6 */, 0, NULL, NULL, &gsz);
        check(gr6 == 232 /* ERROR_NO_DATA */,
              "brave-stab: GetAdaptersAddresses AF_INET6 -> ERROR_NO_DATA");
        gsz = 0;

        ULONG gr4 = pGaa(2 /* AF_INET */, 0x80 /* INCLUDE_GATEWAYS */, NULL, NULL, &gsz);
        check(gr4 == 111 /* ERROR_BUFFER_OVERFLOW */ || gr4 == 232 /* ERROR_NO_DATA */,
              "brave-stab: GetAdaptersAddresses AF_INET probe");
        if (gr4 == 111 && gsz >= 448 && gsz <= 4096) {
            BYTE *ab = (BYTE *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, gsz);
            ULONG gr_ok = ab ? pGaa(2, 0x80, NULL, ab, &gsz) : 1;
            check(gr_ok == 0 && *(ULONG *)(ab + 0) == 448 && *(ULONG *)(ab + 4) == 1 &&
                      *(ULONG *)(ab + 104) == 1 && *(UINT64 *)(ab + 24) != 0,
                  "brave-stab: GetAdaptersAddresses AF_INET fill");

            if (ab) {
                HeapFree(GetProcessHeap(), 0, ab);
            }
        }

        UINT64 luid = 0;
        ULONG idx_out = 0;
        check(pI2L(1, &luid) == 0 && luid != 0 && pL2I(&luid, &idx_out) == 0 && idx_out == 1,
              "brave-stab: ConvertInterfaceIndexToLuid/LuidToIndex roundtrip");
    }

    /* 8. SwitchToThread */
    SwitchToThread();
    printf("compattest: brave stability apis ok\n");
}

static int g_cf_custom = 1;
static int g_cf_nccalc_hits = 0;

static LRESULT CALLBACK compat_custom_frame_proc(HWND hw, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_NCCALCSIZE && wp) {
        g_cf_nccalc_hits++;

        if (g_cf_custom) {
            return 0;
        }
    }

    if (msg == WM_NCHITTEST && g_cf_custom) {
        RECT wr;

        if (GetWindowRect(hw, &wr)) {
            int sy = (int)(short)HIWORD(lp);
            if (sy >= wr.top && sy < wr.top + 32) {
                return HTCAPTION;
            }
        }

        return HTCLIENT;
    }

    return DefWindowProcW(hw, msg, wp, lp);
}

static void test_custom_frame_and_input(void)
{
    /* 1. MapVirtualKey* PS/2 Set-1 scancodes (fixes Bevy/winit Ctrl -> W bug) */
    check(MapVirtualKeyW(VK_CONTROL, MAPVK_VK_TO_VSC) == 0x1D,
          "input: VK_CONTROL -> scancode 0x1D");
    check(MapVirtualKeyW('W', MAPVK_VK_TO_VSC) == 0x11, "input: 'W' -> scancode 0x11");
    check(MapVirtualKeyW('A', MAPVK_VK_TO_VSC) == 0x1E &&
              MapVirtualKeyW('S', MAPVK_VK_TO_VSC) == 0x1F &&
              MapVirtualKeyW('D', MAPVK_VK_TO_VSC) == 0x20,
          "input: ASD -> scancodes 0x1E/1F/20");
    check(MapVirtualKeyA(0x11, MAPVK_VSC_TO_VK) == 'W', "input: scancode 0x11 -> 'W'");
    check(MapVirtualKeyW(0x1D, MAPVK_VSC_TO_VK) == VK_CONTROL,
          "input: scancode 0x1D -> VK_CONTROL");
    check(MapVirtualKeyExW(0x1D, MAPVK_VSC_TO_VK_EX, NULL) == VK_LCONTROL,
          "input: 0x1D -> VK_LCONTROL");
    check(MapVirtualKeyExW(0xE01D, MAPVK_VSC_TO_VK_EX, NULL) == VK_RCONTROL,
          "input: 0xE01D -> VK_RCONTROL");
    check(MapVirtualKeyExA(VK_UP, MAPVK_VK_TO_VSC_EX, NULL) == 0xE048, "input: VK_UP -> 0xE048");
    check(MapVirtualKeyW('W', MAPVK_VK_TO_CHAR) == 'W', "input: 'W' -> char 'W'");

    /* 2. Raw Input device enumeration, info, and HWND_MESSAGE registration */
    UINT ndev = 0;
    UINT rlist0 = GetRawInputDeviceList(NULL, &ndev, sizeof(RAWINPUTDEVICELIST));
    check(rlist0 == 0 && ndev >= 2, "input: GetRawInputDeviceList count >= 2");

    if (ndev >= 2 && ndev <= 16) {
        RAWINPUTDEVICELIST devs[16];
        UINT got = GetRawInputDeviceList(devs, &ndev, sizeof(RAWINPUTDEVICELIST));
        check(got >= 2 && devs[0].dwType == RIM_TYPEMOUSE && devs[1].dwType == RIM_TYPEKEYBOARD,
              "input: GetRawInputDeviceList mouse + keyboard");
        UINT nlen = 0;
        UINT rn0 = GetRawInputDeviceInfoW(devs[0].hDevice, RIDI_DEVICENAME, NULL, &nlen);
        WCHAR dname[128] = {0};
        UINT ncap = 128;
        UINT rn1 = (rn0 == 0 && nlen > 0 && nlen < 128)
                       ? GetRawInputDeviceInfoW(devs[0].hDevice, RIDI_DEVICENAME, dname, &ncap)
                       : (UINT)-1;
        check(rn1 != (UINT)-1 && dname[0] != 0, "input: GetRawInputDeviceInfoW RIDI_DEVICENAME");
        RID_DEVICE_INFO rdi;
        ZeroMemory(&rdi, sizeof(rdi));
        rdi.cbSize = sizeof(rdi);
        UINT isz = sizeof(rdi);
        UINT ri = GetRawInputDeviceInfoW(devs[0].hDevice, RIDI_DEVICEINFO, &rdi, &isz);
        check(ri == sizeof(rdi) && rdi.dwType == RIM_TYPEMOUSE && rdi.mouse.dwNumberOfButtons >= 3,
              "input: GetRawInputDeviceInfoW RIDI_DEVICEINFO mouse");
    }

    HWND hmsg = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, NULL, NULL);
    check(hmsg != NULL, "input: HWND_MESSAGE raw target window");

    if (hmsg) {
        RAWINPUTDEVICE rids[2];
        rids[0].usUsagePage = 1;
        rids[0].usUsage = 2;
        rids[0].dwFlags = RIDEV_INPUTSINK;
        rids[0].hwndTarget = hmsg;
        rids[1].usUsagePage = 1;
        rids[1].usUsage = 6;
        rids[1].dwFlags = RIDEV_INPUTSINK;
        rids[1].hwndTarget = hmsg;
        check(RegisterRawInputDevices(rids, 2, sizeof(RAWINPUTDEVICE)) != 0,
              "input: RegisterRawInputDevices mouse+kbd HWND_MESSAGE");
        rids[0].dwFlags = RIDEV_REMOVE;
        rids[0].hwndTarget = NULL;
        RegisterRawInputDevices(&rids[0], 1, sizeof(RAWINPUTDEVICE));
        DestroyWindow(hmsg);
    }

    /* 3. Custom title-bar detection via WM_NCCALCSIZE + SWP_FRAMECHANGED + WM_SYSCOMMAND */
    WNDCLASSW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.lpfnWndProc = compat_custom_frame_proc;
    wc.lpszClassName = L"CompatCustomFrameCls";
    RegisterClassW(&wc);

    g_cf_custom = 1;
    g_cf_nccalc_hits = 0;
    HWND hc = CreateWindowExW(0, L"CompatCustomFrameCls", L"CustomChrome", WS_OVERLAPPEDWINDOW, 80,
                              80, 400, 300, NULL, NULL, NULL, NULL);
    check(hc != NULL, "cframe: create custom-frame window");

    if (hc) {
        RECT wr, cr;
        GetWindowRect(hc, &wr);
        GetClientRect(hc, &cr);
        check(g_cf_nccalc_hits >= 1, "cframe: WM_NCCALCSIZE probed on create");
        check((wr.right - wr.left) == 400 && (wr.bottom - wr.top) == 300,
              "cframe: outer size 400x300");
        check((cr.right - cr.left) == 400 && (cr.bottom - cr.top) == 300,
              "cframe: custom WM_NCCALCSIZE removes OS title bar");
        LRESULT ht = SendMessageW(hc, WM_NCHITTEST, 0, MAKELPARAM(wr.left + 40, wr.top + 10));
        check(ht == HTCAPTION, "cframe: WM_NCHITTEST returns HTCAPTION");
        SendMessageW(hc, WM_SYSCOMMAND, SC_MAXIMIZE, 0);
        check(IsZoomed(hc) != 0, "cframe: WM_SYSCOMMAND SC_MAXIMIZE");
        SendMessageW(hc, WM_SYSCOMMAND, SC_RESTORE, 0);
        check(IsZoomed(hc) == 0, "cframe: WM_SYSCOMMAND SC_RESTORE");

        /* Toggle back to standard frame via SWP_FRAMECHANGED and verify OS titlebar returns. */
        g_cf_custom = 0;
        SetWindowPos(hc, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
        GetClientRect(hc, &cr);
        check((cr.bottom - cr.top) < 280 && (cr.right - cr.left) < 400,
              "cframe: SWP_FRAMECHANGED back to standard frame restores title bar");
        DestroyWindow(hc);
    }

    printf("compattest: custom frame & input ok\n");
}

static void test_vscode_conpty_and_watch(void)
{
    /* 1. Default Windows env vars needed by VS Code / Node.js / node-pty */
    char envv[256];
    DWORD en = GetEnvironmentVariableA("COMSPEC", envv, sizeof envv);
    check(en > 0 && _stricmp(envv, "C:\\PetraOS\\system\\cmd.exe") == 0,
          "vsc: COMSPEC=C:\\PetraOS\\system\\cmd.exe");
    en = GetEnvironmentVariableA("WINDIR", envv, sizeof envv);
    check(en > 0, "vsc: WINDIR set");

    /* 2. ReadDirectoryChangesW over IOCP */
    CreateDirectoryA("C:\\Temp", NULL);
    CreateDirectoryA("C:\\Temp\\vsc_watch", NULL);
    DeleteFileA("C:\\Temp\\vsc_watch\\hello.txt");
    HANDLE hdir =
        CreateFileW(L"C:\\Temp\\vsc_watch", FILE_LIST_DIRECTORY,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, NULL);
    check(hdir != INVALID_HANDLE_VALUE, "vsc: open watch dir");

    if (hdir != INVALID_HANDLE_VALUE) {
        HANDLE iocp = CreateIoCompletionPort(hdir, NULL, 0x55AA, 1);
        check(iocp != NULL, "vsc: bind dir to IOCP");
        BYTE nbuf[512];
        memset(nbuf, 0, sizeof nbuf);
        OVERLAPPED ov;
        memset(&ov, 0, sizeof ov);
        BOOL ok = ReadDirectoryChangesW(
            hdir, nbuf, sizeof nbuf, TRUE,
            FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE, NULL, &ov, NULL);
        check(ok != 0, "vsc: ReadDirectoryChangesW armed");

        if (ok && iocp) {
            HANDLE hf = CreateFileA("C:\\Temp\\vsc_watch\\hello.txt", GENERIC_WRITE, 0, NULL,
                                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            check(hf != INVALID_HANDLE_VALUE, "vsc: create watched file");

            if (hf != INVALID_HANDLE_VALUE) {
                DWORD wr = 0;
                WriteFile(hf, "hi", 2, &wr, NULL);
                CloseHandle(hf);
            }

            DWORD bytes = 0;
            ULONG_PTR key = 0;
            LPOVERLAPPED pov = NULL;
            BOOL gq = GetQueuedCompletionStatus(iocp, &bytes, &key, &pov, 2000);
            check(gq && key == 0x55AA && pov == &ov && bytes >= 12,
                  "vsc: IOCP received dir watch event");

            if (gq && bytes >= 12) {
                FILE_NOTIFY_INFORMATION *fni = (FILE_NOTIFY_INFORMATION *)nbuf;
                check(fni->Action == FILE_ACTION_ADDED, "vsc: FILE_ACTION_ADDED");
                check(fni->FileNameLength == 9 * 2 && memcmp(fni->FileName, L"hello.txt", 18) == 0,
                      "vsc: watched filename matches hello.txt");
            }
        }

        CloseHandle(hdir);

        if (iocp) {
            CloseHandle(iocp);
        }
    }

    DeleteFileA("C:\\Temp\\vsc_watch\\hello.txt");
    RemoveDirectoryA("C:\\Temp\\vsc_watch");

    /* 3. ConPTY + PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE + X:\cmd.exe (via
     * C:\Windows\System32\cmd.exe) */
    typedef HRESULT(WINAPI * PFN_CreatePCon)(COORD, HANDLE, HANDLE, DWORD, HPCON *);
    typedef HRESULT(WINAPI * PFN_ResizePCon)(HPCON, COORD);
    typedef void(WINAPI * PFN_ClosePCon)(HPCON);
    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    PFN_CreatePCon pCreate = (PFN_CreatePCon)GetProcAddress(k32, "CreatePseudoConsole");
    PFN_ResizePCon pResize = (PFN_ResizePCon)GetProcAddress(k32, "ResizePseudoConsole");
    PFN_ClosePCon pClose = (PFN_ClosePCon)GetProcAddress(k32, "ClosePseudoConsole");
    check(pCreate && pResize && pClose, "vsc: ConPTY exports present");

    if (pCreate && pResize && pClose) {
        HANDLE inR = NULL, inW = NULL, outR = NULL, outW = NULL;
        check(CreatePipe(&inR, &inW, NULL, 0) && CreatePipe(&outR, &outW, NULL, 0),
              "vsc: ConPTY pipes");
        HPCON hpc = NULL;
        COORD sz = {80, 25};
        HRESULT hr = pCreate(sz, inR, outW, 0, &hpc);
        check(SUCCEEDED(hr) && hpc != NULL, "vsc: CreatePseudoConsole S_OK");
        /* node-pty closes child-side pipe ends immediately after CreatePseudoConsole! */
        CloseHandle(inR);
        CloseHandle(outW);

        if (SUCCEEDED(hr) && hpc) {
            COORD sz2 = {120, 40};
            check(SUCCEEDED(pResize(hpc, sz2)), "vsc: ResizePseudoConsole S_OK");
            SIZE_T al_sz = 0;
            InitializeProcThreadAttributeList(NULL, 1, 0, &al_sz);
            LPPROC_THREAD_ATTRIBUTE_LIST al =
                (LPPROC_THREAD_ATTRIBUTE_LIST)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, al_sz);
            check(al && InitializeProcThreadAttributeList(al, 1, 0, &al_sz), "vsc: init attr list");
            check(al && UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, hpc,
                                                  sizeof(HPCON), NULL, NULL),
                  "vsc: set PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE");
            STARTUPINFOEXW siex;
            memset(&siex, 0, sizeof siex);
            siex.StartupInfo.cb = sizeof siex;
            siex.lpAttributeList = al;
            PROCESS_INFORMATION pi;
            memset(&pi, 0, sizeof pi);
            wchar_t cmdline[128];
            wcscpy_s(cmdline, 128, L"C:\\Windows\\System32\\cmd.exe /c echo CONPTY_OK");
            BOOL sp = CreateProcessW(NULL, cmdline, NULL, NULL, FALSE, EXTENDED_STARTUPINFO_PRESENT,
                                     NULL, NULL, &siex.StartupInfo, &pi);
            check(sp != 0, "vsc: CreateProcessW with ConPTY + cmd.exe redirect");

            if (sp) {
                WaitForSingleObject(pi.hProcess, 5000);
                DWORD ec = 999;
                GetExitCodeProcess(pi.hProcess, &ec);
                check(ec == 0, "vsc: cmd.exe exited 0");
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
            }

            pClose(hpc);
            char obuf[256];
            memset(obuf, 0, sizeof obuf);
            DWORD tot = 0, rd = 0;
            while (tot + 1 < sizeof obuf &&
                   ReadFile(outR, obuf + tot, (DWORD)(sizeof obuf - 1 - tot), &rd, NULL) &&
                   rd > 0) {
                tot += rd;
            }
            check(strstr(obuf, "CONPTY_OK") != NULL, "vsc: ConPTY output contains CONPTY_OK");

            if (al) {
                DeleteProcThreadAttributeList(al);
                HeapFree(GetProcessHeap(), 0, al);
            }
        }

        CloseHandle(inW);
        CloseHandle(outR);
    }

    printf("compattest: vscode conpty & dir watch ok\n");
}

static void test_audit_regressions(void)
{
    /* SEC-2 / SEC-5: ring-3 blocked from writing *.efi, C:\PetraOS\kexec\*, C:\.__dev_tmp.bin,
       and blocked from reading C:\PetraOS\dev.key */
    const char *blocked_wr[] = {
        "C:\\evil_test.efi",
        "C:\\PetraOS\\kexec\\evil.bin",
        "C:\\.__dev_tmp.bin",
    };
    for (int i = 0; i < 3; i++) {
        HANDLE h = CreateFileA(blocked_wr[i], GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, NULL);
        check(h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED,
              "sec: ring-3 blocked from writing protected path");

        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
        }
    }

    /* SEC-1 / DISP-1 / CAPGPU-4: untrusted process denied PetraDisplaySetMode and PetraCaptureStart
     */
    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    typedef ULONGLONG(WINAPI * PFN_DispSet)(unsigned int, unsigned int, unsigned int);
    typedef BOOL(WINAPI * PFN_CapStart)(DWORD, void *);
    PFN_DispSet pDispSet = (PFN_DispSet)GetProcAddress(k32, "PetraDisplaySetMode");
    PFN_CapStart pCapStart = (PFN_CapStart)GetProcAddress(k32, "PetraCaptureStart");

    if (pDispSet) {
        check(pDispSet(800, 600, 60) == 0, "sec: untrusted process denied PetraDisplaySetMode");
    }

    if (pCapStart) {
        BYTE cap_info[64] = {};
        check(pCapStart(0, cap_info) == FALSE, "sec: untrusted process denied PetraCaptureStart");
    }

    /* FONT-1: default console codepage is UTF-8 (65001) */
    check(GetConsoleCP() == 65001 && GetConsoleOutputCP() == 65001, "con: default CP is 65001");

    /* FS-6: duplicated file handle shares file pointer position */
    HANDLE hf1 = CreateFileA("C:\\Temp\\spos_test.txt", GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, NULL);
    check(hf1 != INVALID_HANDLE_VALUE, "fs6: create shared-pos test file");

    if (hf1 != INVALID_HANDLE_VALUE) {
        DWORD wr = 0;
        WriteFile(hf1, "ABCDEFGH", 8, &wr, NULL);
        SetFilePointer(hf1, 0, NULL, FILE_BEGIN);
        HANDLE hf2 = NULL;
        BOOL dup_ok = DuplicateHandle(GetCurrentProcess(), hf1, GetCurrentProcess(), &hf2, 0, FALSE,
                                      DUPLICATE_SAME_ACCESS);
        check(dup_ok && hf2 != NULL, "fs6: DuplicateHandle succeeded");

        if (dup_ok && hf2) {
            char b1[5] = {}, b2[5] = {};
            DWORD r1 = 0, r2 = 0;
            ReadFile(hf1, b1, 4, &r1, NULL);
            ReadFile(hf2, b2, 4, &r2, NULL);
            check(r1 == 4 && memcmp(b1, "ABCD", 4) == 0 && r2 == 4 && memcmp(b2, "EFGH", 4) == 0,
                  "fs6: duplicated handles share file offset");
            CloseHandle(hf2);
        }

        CloseHandle(hf1);
        DeleteFileA("C:\\Temp\\spos_test.txt");
    }

    /* FS-1: named pipe dup + DisconnectNamedPipe + close does not leak/cross-wire next pipe */
    HANDLE hnp = CreateNamedPipeA("\\\\.\\pipe\\petra_fs1_test", PIPE_ACCESS_DUPLEX,
                                  PIPE_TYPE_BYTE | PIPE_WAIT, 1, 4096, 4096, 0, NULL);
    check(hnp != INVALID_HANDLE_VALUE, "fs1: CreateNamedPipeA succeeded");

    if (hnp != INVALID_HANDLE_VALUE) {
        HANDLE hnp_dup = NULL;
        DuplicateHandle(GetCurrentProcess(), hnp, GetCurrentProcess(), &hnp_dup, 0, FALSE,
                        DUPLICATE_SAME_ACCESS);
        DisconnectNamedPipe(hnp);

        if (hnp_dup) {
            CloseHandle(hnp_dup);
        }

        HANDLE pr = NULL, pw = NULL;
        check(CreatePipe(&pr, &pw, NULL, 0) != 0, "fs1: CreatePipe after disconnect+close");

        HANDLE hcli = CreateFileA("\\\\.\\pipe\\petra_fs1_test", GENERIC_READ | GENERIC_WRITE, 0,
                                  NULL, OPEN_EXISTING, 0, NULL);
        if (hcli != INVALID_HANDLE_VALUE) {
            DWORD wr = 0;
            WriteFile(hcli, "X", 1, &wr, NULL);
            DWORD avail = 0;
            PeekNamedPipe(pr, NULL, 0, NULL, &avail, NULL);
            check(avail == 0, "fs1: anonymous pipe not cross-wired to named pipe client");
            CloseHandle(hcli);
        }

        if (pr) {
            CloseHandle(pr);
        }

        if (pw) {
            CloseHandle(pw);
        }

        CloseHandle(hnp);
    }

    /* CON-5 / CON-7 / CON-12: cmd.exe quote stripping, undefined %VAR%, set "VAR=val", ^ escape */
    auto run_cmd_capture = [](const char *cmdline, char *out, size_t cap) -> DWORD {
        SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};

        HANDLE pr = NULL, pw = NULL;
        if (!CreatePipe(&pr, &pw, &sa, 0)) {
            return 999;
        }

        SetHandleInformation(pr, HANDLE_FLAG_INHERIT, 0);
        STARTUPINFOA si;
        PROCESS_INFORMATION pi;
        memset(&si, 0, sizeof si);
        memset(&pi, 0, sizeof pi);
        si.cb = sizeof si;
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        si.hStdOutput = pw;
        si.hStdError = pw;
        char mut[512];
        snprintf(mut, sizeof mut, "%s", cmdline);
        BOOL ok = CreateProcessA("C:\\PetraOS\\system\\cmd.exe", mut, NULL, NULL, TRUE, 0, NULL,
                                 NULL, &si, &pi);
        CloseHandle(pw);
        DWORD ec = 999;
        size_t tot = 0;

        if (ok) {
            DWORD rd = 0;
            while (tot + 1 < cap && ReadFile(pr, out + tot, (DWORD)(cap - 1 - tot), &rd, NULL) &&
                   rd > 0) {
                tot += rd;
            }
            WaitForSingleObject(pi.hProcess, 5000);
            GetExitCodeProcess(pi.hProcess, &ec);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }

        out[tot] = 0;
        CloseHandle(pr);
        return ec;
    };
    char cout[256];
    DWORD ec1 = run_cmd_capture("cmd.exe /c \"echo \"quoted_ok\"\"", cout, sizeof cout);
    check(ec1 == 0 && strstr(cout, "\"quoted_ok\"") != NULL, "con5: cmd /c strips outer quotes");
    DWORD ec2 = run_cmd_capture("cmd.exe /c echo 10% and 20%", cout, sizeof cout);
    check(ec2 == 0 && strstr(cout, "10% and 20%") != NULL, "con7: cmd preserves undefined %...%");
    DWORD ec3 =
        run_cmd_capture("cmd.exe /c set \"PETRA_Q=val123\" && echo %PETRA_Q%", cout, sizeof cout);
    check(ec3 == 0 && strstr(cout, "val123") != NULL, "con12: cmd set \"VAR=val\" strips quotes");
    DWORD ec4 = run_cmd_capture("cmd.exe /c echo a ^& b", cout, sizeof cout);
    check(ec4 == 0 && strstr(cout, "a & b") != NULL, "con12: cmd caret escapes &");

    /* RT-5: repeated gradual HeapReAlloc shrink preserves data cleanly */
    HANDLE hp = GetProcessHeap();
    size_t sz = 1024 * 1024;
    BYTE *hb = (BYTE *)HeapAlloc(hp, 0, sz);
    check(hb != NULL, "rt5: HeapAlloc 1MB");

    if (hb) {
        for (size_t i = 0; i < 4096; i++) {
            hb[i] = (BYTE)(i ^ 0x5A);
        }
        for (int step = 0; step < 6; step++) {
            sz = (sz * 6) / 10;

            hb = (BYTE *)HeapReAlloc(hp, 0, hb, sz);
            if (!hb) {
                break;
            }
        }

        bool ok_data = (hb != NULL);
        if (ok_data) {
            for (size_t i = 0; i < 4096; i++) {
                if (hb[i] != (BYTE)(i ^ 0x5A)) {
                    ok_data = false;
                    break;
                }
            }
        }

        check(ok_data, "rt5: repeated gradual HeapReAlloc shrink preserves data");

        if (hb) {
            HeapFree(hp, 0, hb);
        }
    }

    /* SEC-2 / FS-7: read-only handle + SetFileInformationByHandle(FileDispositionInfo)
       must NOT delete a protected or read-only file, and FileDispositionInfo{FALSE} must cancel
       delete. */
    {
        HANDLE hro = CreateFileA("C:\\PetraOS\\system\\readme.txt", GENERIC_READ,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL, NULL);
        if (hro != INVALID_HANDLE_VALUE) {
            FILE_DISPOSITION_INFO fdi = {TRUE};
            BOOL ok_del = SetFileInformationByHandle(hro, FileDispositionInfo, &fdi, sizeof fdi);
            check(!ok_del && GetLastError() == ERROR_ACCESS_DENIED,
                  "fs7: FileDispositionInfo blocked on read-only/protected file");
            CloseHandle(hro);
        }

        HANDLE hd = CreateFileA("C:\\Temp\\fs7_cancel.txt", GENERIC_READ | GENERIC_WRITE | DELETE,
                                0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (hd != INVALID_HANDLE_VALUE) {
            FILE_DISPOSITION_INFO fdi1 = {TRUE}, fdi0 = {FALSE};
            check(SetFileInformationByHandle(hd, FileDispositionInfo, &fdi1, sizeof fdi1) != 0,
                  "fs7: set delete-on-close");
            check(SetFileInformationByHandle(hd, FileDispositionInfo, &fdi0, sizeof fdi0) != 0,
                  "fs7: clear delete-on-close");
            CloseHandle(hd);
            DWORD attr = GetFileAttributesA("C:\\Temp\\fs7_cancel.txt");
            check(attr != INVALID_FILE_ATTRIBUTES,
                  "fs7: file survives after cancelling delete-on-close");
            DeleteFileA("C:\\Temp\\fs7_cancel.txt");
        }
    }

    printf("compattest: audit regressions ok\n");
}

static int run_child_hwnd_mode(const char *hex_hwnd)
{
    unsigned long long hv = 0;
    for (const char *p = hex_hwnd; *p; p++) {
        hv <<= 4;

        if (*p >= '0' && *p <= '9') {
            hv |= (unsigned long long)(*p - '0');
        } else if (*p >= 'a' && *p <= 'f') {
            hv |= (unsigned long long)(*p - 'a' + 10);
        } else if (*p >= 'A' && *p <= 'F') {
            hv |= (unsigned long long)(*p - 'A' + 10);
        }
    }
    HWND hw = (HWND)(uintptr_t)hv;

    HANDLE hp = CreateFileA("\\\\.\\pipe\\petra_reg_hwnd_sync", GENERIC_READ | GENERIC_WRITE, 0,
                            NULL, OPEN_EXISTING, 0, NULL);
    if (!hw || hp == INVALID_HANDLE_VALUE) {
        return 10;
    }

    RECT rc = {0};
    if (!GetClientRect(hw, &rc) || (rc.right - rc.left) <= 0) {
        CloseHandle(hp);
        return 11;
    }

    HDC hdc = GetDC(hw);
    if (!hdc) {
        CloseHandle(hp);
        return 12;
    }

    if (WindowFromDC(hdc) != hw) {
        ReleaseDC(hw, hdc);
        CloseHandle(hp);
        return 13;
    }

    DWORD n = 0;

    char ch = 'R';
    if (!WriteFile(hp, &ch, 1, &n, NULL) || n != 1) {
        ReleaseDC(hw, hdc);
        CloseHandle(hp);
        return 14;
    }

    if (!ReadFile(hp, &ch, 1, &n, NULL) || n != 1 || ch != 'D') {
        ReleaseDC(hw, hdc);
        CloseHandle(hp);
        return 15;
    }

    /* Parent destroyed hw and recycled its slot into a new window: dc_win() serial check must
     * reject it. */
    HWND after = WindowFromDC(hdc);
    ReleaseDC(hw, hdc);
    CloseHandle(hp);
    return (after == NULL) ? 0 : 16;
}

static void test_pipe_net_gui_regressions(void)
{
    /* 1. Bidirectional >64 KB overlapped pipe writes (2 concurrent writes each way from 1 thread).
     */
    {
        const DWORD CHUNK = 80000;
        HANDLE iocp = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 1);
        check(iocp != NULL, "reg: pipe iocp");
        HANDLE hsrv = CreateNamedPipeA("\\\\.\\pipe\\petra_pendwr_bidi",
                                       PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                                       PIPE_TYPE_BYTE | PIPE_WAIT, 1, 65536, 65536, 0, NULL);
        check(hsrv != INVALID_HANDLE_VALUE, "reg: create bidi pipe");
        HANDLE hcli = CreateFileA("\\\\.\\pipe\\petra_pendwr_bidi", GENERIC_READ | GENERIC_WRITE, 0,
                                  NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
        check(hcli != INVALID_HANDLE_VALUE, "reg: open bidi pipe");

        if (iocp && hsrv != INVALID_HANDLE_VALUE && hcli != INVALID_HANDLE_VALUE) {
            check(CreateIoCompletionPort(hsrv, iocp, 1, 0) == iocp, "reg: bind srv iocp");
            check(CreateIoCompletionPort(hcli, iocp, 2, 0) == iocp, "reg: bind cli iocp");

            BYTE *sb1 = (BYTE *)HeapAlloc(GetProcessHeap(), 0, CHUNK);
            BYTE *sb2 = (BYTE *)HeapAlloc(GetProcessHeap(), 0, CHUNK);
            BYTE *cb1 = (BYTE *)HeapAlloc(GetProcessHeap(), 0, CHUNK);
            BYTE *cb2 = (BYTE *)HeapAlloc(GetProcessHeap(), 0, CHUNK);
            BYTE *rd_s = (BYTE *)HeapAlloc(GetProcessHeap(), 0, CHUNK * 2);
            BYTE *rd_c = (BYTE *)HeapAlloc(GetProcessHeap(), 0, CHUNK * 2);
            for (DWORD i = 0; i < CHUNK; i++) {
                sb1[i] = (BYTE)((i * 7 + 1) & 0xFF);
                sb2[i] = (BYTE)((i * 11 + 2) & 0xFF);
                cb1[i] = (BYTE)((i * 13 + 3) & 0xFF);
                cb2[i] = (BYTE)((i * 17 + 4) & 0xFF);
            }
            OVERLAPPED ovs1 = {}, ovs2 = {}, ovc1 = {}, ovc2 = {};
            ovs1.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
            ovs2.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
            ovc1.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
            ovc2.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);

            BOOL r1 = WriteFile(hsrv, sb1, CHUNK, NULL, &ovs1);
            check(!r1 && GetLastError() == ERROR_IO_PENDING, "reg: srv write 1 IO_PENDING");
            BOOL r2 = WriteFile(hsrv, sb2, CHUNK, NULL, &ovs2);
            check(!r2 && GetLastError() == ERROR_IO_PENDING, "reg: srv write 2 FIFO IO_PENDING");
            BOOL r3 = WriteFile(hcli, cb1, CHUNK, NULL, &ovc1);
            check(!r3 && GetLastError() == ERROR_IO_PENDING, "reg: cli write 1 IO_PENDING");
            BOOL r4 = WriteFile(hcli, cb2, CHUNK, NULL, &ovc2);
            check(!r4 && GetLastError() == ERROR_IO_PENDING, "reg: cli write 2 FIFO IO_PENDING");

            /* Drain both directions alternately and verify exact FIFO byte order. */
            DWORD got_c = 0, got_s = 0;
            for (int iter = 0; iter < 64 && (got_c < CHUNK * 2 || got_s < CHUNK * 2); iter++) {
                if (got_c < CHUNK * 2) {
                    DWORD want = (CHUNK * 2 - got_c > 16384) ? 16384 : (CHUNK * 2 - got_c);

                    DWORD n = 0;
                    if (ReadFile(hcli, rd_c + got_c, want, &n, NULL)) {
                        got_c += n;
                    }
                }

                if (got_s < CHUNK * 2) {
                    DWORD want = (CHUNK * 2 - got_s > 16384) ? 16384 : (CHUNK * 2 - got_s);

                    DWORD n = 0;
                    if (ReadFile(hsrv, rd_s + got_s, want, &n, NULL)) {
                        got_s += n;
                    }
                }
            }
            check(got_c == CHUNK * 2 && memcmp(rd_c, sb1, CHUNK) == 0 &&
                      memcmp(rd_c + CHUNK, sb2, CHUNK) == 0,
                  "reg: srv->cli 160KB FIFO byte order");
            check(got_s == CHUNK * 2 && memcmp(rd_s, cb1, CHUNK) == 0 &&
                      memcmp(rd_s + CHUNK, cb2, CHUNK) == 0,
                  "reg: cli->srv 160KB FIFO byte order");

            int iocp_ok = 0;
            for (int k = 0; k < 4; k++) {
                DWORD nb = 0;
                ULONG_PTR key = 0;

                OVERLAPPED *pov = NULL;
                if (GetQueuedCompletionStatus(iocp, &nb, &key, &pov, 1000) && nb == CHUNK) {
                    iocp_ok++;
                }
            }
            check(iocp_ok == 4, "reg: 4 overlapped pipe writes completed via IOCP");

            CloseHandle(ovs1.hEvent);
            CloseHandle(ovs2.hEvent);
            CloseHandle(ovc1.hEvent);
            CloseHandle(ovc2.hEvent);
            HeapFree(GetProcessHeap(), 0, sb1);
            HeapFree(GetProcessHeap(), 0, sb2);
            HeapFree(GetProcessHeap(), 0, cb1);
            HeapFree(GetProcessHeap(), 0, cb2);
            HeapFree(GetProcessHeap(), 0, rd_s);
            HeapFree(GetProcessHeap(), 0, rd_c);
        }

        if (hcli != INVALID_HANDLE_VALUE) {
            CloseHandle(hcli);
        }

        if (hsrv != INVALID_HANDLE_VALUE) {
            CloseHandle(hsrv);
        }

        if (iocp) {
            CloseHandle(iocp);
        }
    }

    /* 2. CancelIoEx, DisconnectNamedPipe, and CloseHandle complete pending writes cleanly. */
    {
        const DWORD CHUNK = 80000;
        BYTE *buf = (BYTE *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, CHUNK);
        HANDLE iocp = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 1);
        HANDLE hsrv = CreateNamedPipeA("\\\\.\\pipe\\petra_pendwr_disc",
                                       PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                                       PIPE_TYPE_BYTE | PIPE_WAIT, 1, 65536, 65536, 0, NULL);

        HANDLE hcli = CreateFileA("\\\\.\\pipe\\petra_pendwr_disc", GENERIC_READ | GENERIC_WRITE, 0,
                                  NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
        if (buf && iocp && hsrv != INVALID_HANDLE_VALUE && hcli != INVALID_HANDLE_VALUE) {
            CreateIoCompletionPort(hsrv, iocp, 11, 0);
            OVERLAPPED ov1 = {}, ov2 = {};
            ov1.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
            ov2.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
            check(!WriteFile(hsrv, buf, CHUNK, NULL, &ov1) && GetLastError() == ERROR_IO_PENDING,
                  "reg: disc wr1 pend");
            check(!WriteFile(hsrv, buf, CHUNK, NULL, &ov2) && GetLastError() == ERROR_IO_PENDING,
                  "reg: disc wr2 pend");
            check(CancelIoEx(hsrv, &ov2) != 0, "reg: CancelIoEx on 2nd pending write");
            check(WaitForSingleObject(ov2.hEvent, 500) == WAIT_OBJECT_0,
                  "reg: CancelIoEx signaled ov2");
            DisconnectNamedPipe(hsrv);
            check(WaitForSingleObject(ov1.hEvent, 500) == WAIT_OBJECT_0,
                  "reg: DisconnectNamedPipe completed ov1");
            int got_pkts = 0;
            for (int k = 0; k < 2; k++) {
                DWORD nb = 0;
                ULONG_PTR key = 0;

                OVERLAPPED *pov = NULL;
                if (GetQueuedCompletionStatus(iocp, &nb, &key, &pov, 500)) {
                    got_pkts++;
                }
            }
            check(got_pkts == 2, "reg: cancel+disconnect posted 2 IOCP completions");
            CloseHandle(ov1.hEvent);
            CloseHandle(ov2.hEvent);
        }

        if (hcli != INVALID_HANDLE_VALUE) {
            CloseHandle(hcli);
        }

        if (hsrv != INVALID_HANDLE_VALUE) {
            CloseHandle(hsrv);
        }

        HANDLE hsrv2 = CreateNamedPipeA("\\\\.\\pipe\\petra_pendwr_close",
                                        PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                                        PIPE_TYPE_BYTE | PIPE_WAIT, 1, 65536, 65536, 0, NULL);

        HANDLE hcli2 = CreateFileA("\\\\.\\pipe\\petra_pendwr_close", GENERIC_READ | GENERIC_WRITE,
                                   0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
        if (buf && iocp && hsrv2 != INVALID_HANDLE_VALUE && hcli2 != INVALID_HANDLE_VALUE) {
            CreateIoCompletionPort(hcli2, iocp, 22, 0);
            OVERLAPPED ovc = {};
            ovc.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
            check(!WriteFile(hcli2, buf, CHUNK, NULL, &ovc) && GetLastError() == ERROR_IO_PENDING,
                  "reg: close wr pend");
            CloseHandle(hcli2);
            hcli2 = INVALID_HANDLE_VALUE;
            check(WaitForSingleObject(ovc.hEvent, 500) == WAIT_OBJECT_0,
                  "reg: CloseHandle completed pending write");
            DWORD nb = 0;
            ULONG_PTR key = 0;
            OVERLAPPED *pov = NULL;
            check(GetQueuedCompletionStatus(iocp, &nb, &key, &pov, 500) && pov == &ovc,
                  "reg: CloseHandle posted IOCP for pending write");
            CloseHandle(ovc.hEvent);
        }

        if (hcli2 != INVALID_HANDLE_VALUE) {
            CloseHandle(hcli2);
        }

        if (hsrv2 != INVALID_HANDLE_VALUE) {
            CloseHandle(hsrv2);
        }

        if (iocp) {
            CloseHandle(iocp);
        }

        if (buf) {
            HeapFree(GetProcessHeap(), 0, buf);
        }
    }

    /* 3. IOCP per-process limit > 16 (bumped to 32). */
    {
        HANDLE ports[24] = {};
        int ok_cnt = 0;
        for (int i = 0; i < 24; i++) {
            ports[i] = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 1);
            if (ports[i]) {
                ok_cnt++;
            }
        }
        check(ok_cnt == 24, "reg: 24 simultaneous IOCPs per process");
        for (int i = 0; i < 24; i++) {
            if (ports[i]) {
                CloseHandle(ports[i]);
            }
        }
    }

    /* 4. Winsock WSARecvMsg / WSASendMsg (QUIC/HTTP3): round-trip, MSG_TRUNC (sync + ov), GSO
     * reject, TCP reject. */
    {
        WSADATA wd;
        WSAStartup(MAKEWORD(2, 2), &wd);
        typedef int(WSAAPI * PFN_WSARecvMsg)(SOCKET, LPWSAMSG, LPDWORD, LPWSAOVERLAPPED,
                                             LPWSAOVERLAPPED_COMPLETION_ROUTINE);
        typedef int(WSAAPI * PFN_WSASendMsg)(SOCKET, LPWSAMSG, DWORD, LPDWORD, LPWSAOVERLAPPED,
                                             LPWSAOVERLAPPED_COMPLETION_ROUTINE);
        static const GUID g_recvmsg = {
            0xf689d7c8, 0x6f1f, 0x436b, {0x8a, 0x53, 0xe5, 0x4f, 0xe3, 0x51, 0xc3, 0x22}};
        static const GUID g_sendmsg = {
            0xa441e712, 0x754f, 0x43ca, {0x84, 0xa7, 0x0d, 0xee, 0x44, 0xcf, 0x60, 0x6d}};
        SOCKET su1 = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        SOCKET su2 = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        SOCKET stcp = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        PFN_WSARecvMsg pRecvMsg = NULL;
        PFN_WSASendMsg pSendMsg = NULL;
        DWORD br = 0;
        check(WSAIoctl(su1, SIO_GET_EXTENSION_FUNCTION_POINTER, (void *)&g_recvmsg,
                       sizeof g_recvmsg, &pRecvMsg, sizeof pRecvMsg, &br, NULL, NULL) == 0 &&
                  pRecvMsg != NULL,
              "reg: WSAIoctl WSAID_WSARECVMSG");
        check(WSAIoctl(su1, SIO_GET_EXTENSION_FUNCTION_POINTER, (void *)&g_sendmsg,
                       sizeof g_sendmsg, &pSendMsg, sizeof pSendMsg, &br, NULL, NULL) == 0 &&
                  pSendMsg != NULL,
              "reg: WSAIoctl WSAID_WSASENDMSG");

        if (pRecvMsg && pSendMsg && su1 != INVALID_SOCKET && su2 != INVALID_SOCKET) {
            struct sockaddr_in a1 = {}, a2 = {};
            a1.sin_family = AF_INET;
            a1.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            a1.sin_port = 0;
            a2.sin_family = AF_INET;
            a2.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            a2.sin_port = 0;
            bind(su1, (struct sockaddr *)&a1, sizeof a1);
            bind(su2, (struct sockaddr *)&a2, sizeof a2);
            int l1 = sizeof a1, l2 = sizeof a2;
            getsockname(su1, (struct sockaddr *)&a1, &l1);
            getsockname(su2, (struct sockaddr *)&a2, &l2);

            /* Normal round-trip */
            char tx[64];
            for (int i = 0; i < 64; i++) {
                tx[i] = (char)('A' + (i % 26));
            }
            WSABUF sbuf = {12, tx};
            WSAMSG smsg = {};
            smsg.name = (LPSOCKADDR)&a2;
            smsg.namelen = sizeof a2;
            smsg.lpBuffers = &sbuf;
            smsg.dwBufferCount = 1;
            DWORD sent = 0;
            check(pSendMsg(su1, &smsg, 0, &sent, NULL, NULL) == 0 && sent == 12,
                  "reg: WSASendMsg loopback");

            char rx[64] = {}, ctrl[64] = {};
            struct sockaddr_in from = {};
            WSABUF rbuf = {sizeof rx, rx};
            WSAMSG rmsg = {};
            rmsg.name = (LPSOCKADDR)&from;
            rmsg.namelen = sizeof from;
            rmsg.lpBuffers = &rbuf;
            rmsg.dwBufferCount = 1;
            rmsg.Control.buf = ctrl;
            rmsg.Control.len = sizeof ctrl;
            DWORD recvd = 0;
            check(pRecvMsg(su2, &rmsg, &recvd, NULL, NULL) == 0 && recvd == 12 &&
                      memcmp(rx, tx, 12) == 0 && from.sin_port == a1.sin_port &&
                      rmsg.Control.len == 0,
                  "reg: WSARecvMsg loopback + Control.len==0");

            /* Sync truncation -> WSAEMSGSIZE + MSG_TRUNC (0x0100) */
            sbuf.len = 64;
            check(pSendMsg(su1, &smsg, 0, &sent, NULL, NULL) == 0 && sent == 64,
                  "reg: WSASendMsg 64B");
            rbuf.len = 16;
            rmsg.dwFlags = 0;
            rmsg.Control.len = sizeof ctrl;
            int tr = pRecvMsg(su2, &rmsg, &recvd, NULL, NULL);
            check(tr == SOCKET_ERROR && WSAGetLastError() == WSAEMSGSIZE &&
                      (rmsg.dwFlags & 0x0100u) != 0 && (rmsg.dwFlags & 0x8000u) == 0,
                  "reg: WSARecvMsg sync MSG_TRUNC");

            /* Overlapped truncation -> WSA_IO_PENDING then rmsg.dwFlags updated with MSG_TRUNC */
            WSAOVERLAPPED wov = {};
            wov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
            rbuf.len = 16;
            rmsg.dwFlags = 0;
            rmsg.Control.len = sizeof ctrl;
            int or1 = pRecvMsg(su2, &rmsg, NULL, &wov, NULL);
            check(or1 == SOCKET_ERROR && WSAGetLastError() == WSA_IO_PENDING,
                  "reg: WSARecvMsg overlapped pending");
            pSendMsg(su1, &smsg, 0, &sent, NULL, NULL);
            DWORD ov_bytes = 0, ov_flags = 0;
            BOOL gor = WSAGetOverlappedResult(su2, &wov, &ov_bytes, TRUE, &ov_flags);
            check(!gor && WSAGetLastError() == WSAEMSGSIZE && (ov_flags & 0x0100u) != 0 &&
                      (rmsg.dwFlags & 0x0100u) != 0,
                  "reg: WSARecvMsg overlapped MSG_TRUNC + dwFlags update");
            CloseHandle(wov.hEvent);

            /* WSASendMsg rejects UDP_SEND_MSG_SIZE (GSO) */
            struct {
                SIZE_T len;
                INT level;
                INT type;
                DWORD seg_sz;
            } gso_cmsg = {20, IPPROTO_UDP, 2, 1200};
            smsg.Control.buf = (char *)&gso_cmsg;
            smsg.Control.len = sizeof gso_cmsg;
            check(pSendMsg(su1, &smsg, 0, &sent, NULL, NULL) == SOCKET_ERROR &&
                      WSAGetLastError() == WSAEINVAL,
                  "reg: WSASendMsg rejects UDP_SEND_MSG_SIZE");
            smsg.Control.buf = NULL;
            smsg.Control.len = 0;

            /* TCP socket rejected with WSAEOPNOTSUPP */
            if (stcp != INVALID_SOCKET) {
                check(pSendMsg(stcp, &smsg, 0, &sent, NULL, NULL) == SOCKET_ERROR &&
                          WSAGetLastError() == WSAEOPNOTSUPP,
                      "reg: WSASendMsg rejects TCP");
                rmsg.Control.len = sizeof ctrl;
                check(pRecvMsg(stcp, &rmsg, &recvd, NULL, NULL) == SOCKET_ERROR &&
                          WSAGetLastError() == WSAEOPNOTSUPP && rmsg.Control.len == sizeof ctrl,
                      "reg: WSARecvMsg rejects TCP before mutating Control.len");
            }
        }

        if (stcp != INVALID_SOCKET) {
            closesocket(stcp);
        }

        if (su2 != INVALID_SOCKET) {
            closesocket(su2);
        }

        if (su1 != INVALID_SOCKET) {
            closesocket(su1);
        }

        WSACleanup();
    }

    /* 5. Direct-child GetDC (win_same_family), recycled HWND dc_win serial guard, and ShmObj owner
     * transfer. */
    {
        WNDCLASSA wc = {};
        wc.lpfnWndProc = DefWindowProcA;
        wc.hInstance = GetModuleHandleA(NULL);
        wc.lpszClassName = "CompatRegHost";
        RegisterClassA(&wc);
        HWND hwA = CreateWindowExA(0, "CompatRegHost", "HostA", WS_OVERLAPPEDWINDOW, 10, 10, 240,
                                   160, NULL, NULL, wc.hInstance, NULL);
        HANDLE hsync = CreateNamedPipeA("\\\\.\\pipe\\petra_reg_hwnd_sync", PIPE_ACCESS_DUPLEX,
                                        PIPE_TYPE_BYTE | PIPE_WAIT, 1, 4096, 4096, 0, NULL);
        check(hwA != NULL && hsync != INVALID_HANDLE_VALUE, "reg: create host window + sync pipe");

        if (hwA && hsync != INVALID_HANDLE_VALUE) {
            char self_path[MAX_PATH] = {};
            GetModuleFileNameA(NULL, self_path, MAX_PATH);
            char cmd[512];
            snprintf(cmd, sizeof cmd, "\"%s\" --child-hwnd %llx", self_path,
                     (unsigned long long)(uintptr_t)hwA);
            STARTUPINFOA si = {};
            si.cb = sizeof si;
            PROCESS_INFORMATION pi = {};
            BOOL ok = CreateProcessA(self_path, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
            check(ok != 0, "reg: spawn --child-hwnd");

            if (ok) {
                /* Exercise ShmObj owner_pid transfer on DuplicateHandle(DUPLICATE_CLOSE_SOURCE) ->
                 * child -> remote close. */
                HANDLE hm =
                    CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 4096, NULL);
                HANDLE hrem = NULL;

                if (hm) {
                    BOOL dok =
                        DuplicateHandle(GetCurrentProcess(), hm, pi.hProcess, &hrem, 0, FALSE,
                                        DUPLICATE_SAME_ACCESS | DUPLICATE_CLOSE_SOURCE);
                    check(dok && hrem != NULL, "reg: ShmObj transfer DUPLICATE_CLOSE_SOURCE");

                    if (dok && hrem) {
                        DuplicateHandle(pi.hProcess, hrem, NULL, NULL, 0, FALSE,
                                        DUPLICATE_CLOSE_SOURCE);
                    }
                }

                ConnectNamedPipe(hsync, NULL);
                char ch = 0;
                DWORD n = 0;
                check(ReadFile(hsync, &ch, 1, &n, NULL) && n == 1 && ch == 'R',
                      "reg: child acquired parent DC");
                DestroyWindow(hwA);
                HWND hwB = CreateWindowExA(0, "CompatRegHost", "HostB", WS_OVERLAPPEDWINDOW, 20, 20,
                                           240, 160, NULL, NULL, wc.hInstance, NULL);
                ch = 'D';
                WriteFile(hsync, &ch, 1, &n, NULL);
                check(WaitForSingleObject(pi.hProcess, 5000) == WAIT_OBJECT_0, "reg: child exited");
                DWORD ec = 999;
                GetExitCodeProcess(pi.hProcess, &ec);

                if (ec != 0) {
                    printf("compattest: --child-hwnd exit code=%lu\n", (unsigned long)ec);
                }

                check(ec == 0, "reg: child direct GetDC + dc_win recycled-slot serial guard");

                if (hwB) {
                    DestroyWindow(hwB);
                }

                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
            } else {
                DestroyWindow(hwA);
            }
        }

        if (hsync != INVALID_HANDLE_VALUE) {
            CloseHandle(hsync);
        }
    }

    /* 6. GetClipboardData() returns GlobalSize-compatible HGLOBAL with exact byte size,
          and GlobalSize/HeapSize on a raw page-aligned VirtualAlloc pointer does not fault. */
    {
        if (OpenClipboard(NULL)) {
            EmptyClipboard();
            const wchar_t wmsg[] = L"PetraOS clipboard test";
            SIZE_T wbytes = sizeof(wmsg);

            HGLOBAL hset = GlobalAlloc(GMEM_MOVEABLE, wbytes);
            if (hset) {
                void *p = GlobalLock(hset);
                if (p) {
                    memcpy(p, wmsg, wbytes);
                    GlobalUnlock(hset);
                }

                SetClipboardData(CF_UNICODETEXT, hset);
            }

            HANDLE hget_w = GetClipboardData(CF_UNICODETEXT);
            SIZE_T sz_w = hget_w ? GlobalSize(hget_w) : 0;
            check(hget_w != NULL && sz_w == wbytes,
                  "reg: GlobalSize(GetClipboardData(CF_UNICODETEXT)) exact");

            /* Clipboard handle is OS-owned (BLK_PINNED): GlobalFree must reject it
               and leave the process heap/slab intact. */
            if (hget_w) {
                HGLOBAL gf = GlobalFree((HGLOBAL)hget_w);
                check(gf == (HGLOBAL)hget_w,
                      "reg: GlobalFree(GetClipboardData) rejected (BLK_PINNED)");
                void *big = HeapAlloc(GetProcessHeap(), 0, 65536);
                check(big != NULL && big != hget_w,
                      "reg: 64 KB HeapAlloc after rejected GlobalFree(clipboard)");

                if (big) {
                    HeapFree(GetProcessHeap(), 0, big);
                }
            }

            HANDLE hget_a = GetClipboardData(CF_TEXT);
            SIZE_T sz_a = hget_a ? GlobalSize(hget_a) : 0;
            check(hget_a != NULL && sz_a == strlen("PetraOS clipboard test") + 1,
                  "reg: GlobalSize(GetClipboardData(CF_TEXT)) exact");
            EmptyClipboard();
            CloseClipboard();
        }

        void *vp = VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        check(vp != NULL, "reg: VirtualAlloc for GlobalSize guard check");

        if (vp) {
            check(GlobalSize((HGLOBAL)vp) == 0,
                  "reg: GlobalSize(VirtualAlloc ptr) returns 0 without fault");
            check(HeapSize(GetProcessHeap(), 0, vp) == (SIZE_T)-1,
                  "reg: HeapSize(VirtualAlloc ptr) returns -1 without fault");
            VirtualFree(vp, 0, MEM_RELEASE);
        }
    }

    /* 7. NamedPipeInst capacity (>64 concurrent named pipes), CloseHandle cancels pending
          overlapped ConnectNamedPipe, DDE lParam handles are disjoint from pipe handles,
          OpenProcess >64 capacity + forged H_PROC0+pid rejection, and CLRCreateInstance. */
    {
        const int NP_N = 80;
        HANDLE srv[NP_N];
        HANDLE cli[NP_N];
        int all_ok = 1;
        for (int round = 0; round < 2 && all_ok; round++) {
            for (int i = 0; i < NP_N; i++) {
                srv[i] = INVALID_HANDLE_VALUE;
                cli[i] = INVALID_HANDLE_VALUE;
            }
            for (int i = 0; i < NP_N; i++) {
                char pname[64];
                snprintf(pname, sizeof pname, "\\\\.\\pipe\\compat_np_%d_%d", round, i);

                srv[i] = CreateNamedPipeA(pname, PIPE_ACCESS_DUPLEX,
                                          PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                                          PIPE_UNLIMITED_INSTANCES, 4096, 4096, 0, NULL);
                if (srv[i] == INVALID_HANDLE_VALUE) {
                    all_ok = 0;
                    break;
                }

                cli[i] = CreateFileA(pname, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0,
                                     NULL);
                if (cli[i] == INVALID_HANDLE_VALUE) {
                    all_ok = 0;
                    break;
                }
            }

            if (all_ok) {
                const char ping[4] = {'P', 'I', 'N', 'G'};
                char pong[4] = {0};

                DWORD nw = 0, nr = 0;
                if (!WriteFile(cli[NP_N - 1], ping, 4, &nw, NULL) || nw != 4 ||
                    !ReadFile(srv[NP_N - 1], pong, 4, &nr, NULL) || nr != 4 ||
                    memcmp(ping, pong, 4) != 0) {
                    all_ok = 0;
                }
            }

            for (int i = 0; i < NP_N; i++) {
                if (cli[i] != INVALID_HANDLE_VALUE) {
                    CloseHandle(cli[i]);
                }

                if (srv[i] != INVALID_HANDLE_VALUE) {
                    CloseHandle(srv[i]);
                }
            }
        }
        check(all_ok, "reg: 80 concurrent named pipes x2 rounds (>64 cap, no slot leak)");

        /* Overlapped ConnectNamedPipe cancelled cleanly on CloseHandle */
        HANDLE ev = CreateEventA(NULL, TRUE, FALSE, NULL);

        HANDLE np_ov = CreateNamedPipeA(
            "\\\\.\\pipe\\compat_np_cancel", PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1, 4096, 4096, 0, NULL);
        if (ev && np_ov != INVALID_HANDLE_VALUE) {
            OVERLAPPED ov;
            memset(&ov, 0, sizeof ov);
            ov.hEvent = ev;
            BOOL rc = ConnectNamedPipe(np_ov, &ov);
            DWORD err = rc ? 0 : GetLastError();
            check(!rc && err == ERROR_IO_PENDING, "reg: overlapped ConnectNamedPipe pending");
            CloseHandle(np_ov);
            DWORD wr = WaitForSingleObject(ev, 500);
            check(wr == WAIT_OBJECT_0 && (ULONG)ov.Internal == 0xC0000120UL,
                  "reg: CloseHandle completes pending ConnectNamedPipe with STATUS_CANCELLED");
            /* PackDDElParam handle range (H_DDE0 = 0xE0000) must not collide with H_PIPE0 (0xD0000)
             */
            HMODULE hu32 = GetModuleHandleA("user32.dll");
            typedef LPARAM(WINAPI * FnPackDDE)(UINT, UINT_PTR, UINT_PTR);
            typedef BOOL(WINAPI * FnFreeDDE)(UINT, LPARAM);
            FnPackDDE fn_pack = hu32 ? (FnPackDDE)GetProcAddress(hu32, "PackDDElParam") : NULL;

            FnFreeDDE fn_free = hu32 ? (FnFreeDDE)GetProcAddress(hu32, "FreeDDElParam") : NULL;
            if (fn_pack && fn_free) {
                LPARAM lp = fn_pack(0x03E4u /* WM_DDE_ACK */, 1, 2);
                check(lp != 0 && (uintptr_t)lp != (uintptr_t)np_ov && ((uintptr_t)lp >= 0xE0000u),
                      "reg: PackDDElParam uses H_DDE0 range disjoint from H_PIPE0");
                fn_free(0x03E4u, lp);
            }
        }

        if (ev) {
            CloseHandle(ev);
        }

        /* OpenProcess >64 handles + forged H_PROC0+pid handle rejected by ReadProcessMemory */
        const int PROC_N = 72;
        HANDLE ph[PROC_N];
        memset(ph, 0, sizeof ph);
        DWORD my_pid = GetCurrentProcessId();
        int ph_ok = 1;
        for (int i = 0; i < PROC_N; i++) {
            ph[i] = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, my_pid);
            if (!ph[i]) {
                ph_ok = 0;
                break;
            }
        }
        for (int i = 0; i < PROC_N; i++) {
            if (ph[i]) {
                CloseHandle(ph[i]);
            }
        }
        check(ph_ok, "reg: 72 concurrent OpenProcess handles (>64 cap)");

        DWORD probe_var = 0x12345678u, probe_out = 0;
        SIZE_T nread = 0;
        HANDLE forged = (HANDLE)(uintptr_t)(0x60000u + my_pid); /* H_PROC0 + pid */
        BOOL rpm_ok = ReadProcessMemory(forged, &probe_var, &probe_out, sizeof probe_out, &nread);
        check(!rpm_ok, "reg: forged H_PROC0+pid handle rejected by ReadProcessMemory");

        HMODULE hmsc = LoadLibraryA("mscoree.dll");
        typedef HRESULT(WINAPI * FnClrCreate)(const void *, const void *, void **);
        FnClrCreate fn_clr = hmsc ? (FnClrCreate)GetProcAddress(hmsc, "CLRCreateInstance") : NULL;
        void *iface = (void *)(uintptr_t)0x12345678u;
        HRESULT hr1 = fn_clr ? fn_clr(NULL, NULL, &iface) : S_OK;
        HRESULT hr2 = fn_clr ? fn_clr(NULL, NULL, NULL) : S_OK;
        check(fn_clr != NULL && hr1 == (HRESULT)0x80004001L && iface == NULL &&
                  hr2 == (HRESULT)0x80004003L,
              "reg: mscoree.dll!CLRCreateInstance returns E_NOTIMPL/E_POINTER and zeroes "
              "*ppInterface");

        /* NTFS (W:) default-off & privilege checks: ordinary ring-3 apps cannot trigger
           the mount prompt, disable W:, or mutate privacy.cfg / ntfs.cfg. */
        HMODULE hk32_ntfs = GetModuleHandleA("kernel32.dll");
        typedef ULONGLONG(WINAPI * FnNtfs0)(void);
        FnNtfs0 fn_nst = hk32_ntfs ? (FnNtfs0)GetProcAddress(hk32_ntfs, "PetraNtfsStatus") : NULL;
        FnNtfs0 fn_npm =
            hk32_ntfs ? (FnNtfs0)GetProcAddress(hk32_ntfs, "PetraNtfsPromptMount") : NULL;
        FnNtfs0 fn_ndi = hk32_ntfs ? (FnNtfs0)GetProcAddress(hk32_ntfs, "PetraNtfsDisable") : NULL;
        check(fn_nst != NULL && fn_npm != NULL && fn_ndi != NULL,
              "reg: PetraNtfs* exports present in kernel32.dll");

        if (fn_nst && fn_npm && fn_ndi) {
            ULONGLONG nst = fn_nst();
            check((nst & 1ull) == 0ull || (nst & 4ull) != 0ull,
                  "reg: W: NTFS drive is unmounted unless Always consent is saved");
            check(fn_npm() == 3ull /* PETRA_NTFS_PROMPT_DENIED */,
                  "reg: PetraNtfsPromptMount denied to ordinary ring-3 process");
            check(fn_ndi() == 0ull /* PETRA_NTFS_DISABLE_DENIED */,
                  "reg: PetraNtfsDisable denied to ordinary ring-3 process");
            HANDLE hpriv = CreateFileA("C:\\PetraOS\\config\\privacy.cfg", GENERIC_WRITE, 0, NULL,
                                       CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            check(hpriv == INVALID_HANDLE_VALUE,
                  "reg: C:\\PetraOS\\config\\privacy.cfg write denied to ordinary ring-3 process");

            if (hpriv != INVALID_HANDLE_VALUE) {
                CloseHandle(hpriv);
            }

            HANDLE hntfs = CreateFileA("C:\\PetraOS\\config\\ntfs.cfg", GENERIC_WRITE, 0, NULL,
                                       CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            check(hntfs == INVALID_HANDLE_VALUE,
                  "reg: C:\\PetraOS\\config\\ntfs.cfg write denied to ordinary ring-3 process");

            if (hntfs != INVALID_HANDLE_VALUE) {
                CloseHandle(hntfs);
            }
        }
    }

    printf("compattest: pipe/net/gui regressions ok\n");
}

enum {
    TEST_HLS_MAX = 240,
    TEST_HLS_HALF = 120,
    TEST_LUMA_STEP_UP = 500,
    TEST_LUMA_STEP_DOWN = -500,
    TEST_COMPACT_BUDGET = 20,
    TEST_URL_SMALL_BUFFER = 4,
    TEST_URL_PORT_CUSTOM = 8443,
    TEST_COMPACT_LONG_BUDGET = 15,
    TEST_CP1252_S_CARON = 0x9A,
    TEST_CP1252_OE_LIGATURE = 0x9C,
    TEST_CP1252_Z_CARON = 0x9E,
    TEST_HATCH_SAMPLE_COORD = 4,
    TEST_HATCH_BDIAGONAL_X = 3,
    TEST_HATCH_BDIAGONAL_Y = 4,
    TEST_SCROLLBAR_CONTROL_WIDTH = 160,
    TEST_SCROLLBAR_CONTROL_HEIGHT = 20,
    TEST_SCROLLBAR_POS_LOW = 10,
    TEST_SCROLLBAR_POS_HIGH = 80,
    TEST_ERASE_INVALID_SIZE = 20,
    TEST_WRAPPER_BONUS = 100,
    TEST_POLYGON_VERTEX_COUNT = 3,
    TEST_ROUND_CORNER_SIZE = 10,
    TEST_POLYGON_BOTTOM_UP_TOP_Y = 4,
    TEST_POLYGON_BOTTOM_UP_BOTTOM_Y = 20,
    TEST_POLYGON_BOTTOM_UP_X1 = 4,
    TEST_POLYGON_BOTTOM_UP_X2 = 30,
    TEST_POLYGON_EDGE_SAMPLE_OFFSET = 4,
    TEST_PIXEL_BLUE = 0x000000FFu,
    TEST_DWP_EXIT_WAIT_MS = 5000,
    TEST_SUBCLASS_THREAD_WAIT_MS = 5000,
    TEST_ORDINAL_SH_CREATE_DIRECTORY = 165,
    TEST_ORDINAL_LOAD_ICON_SCALED = 381,
    TEST_DIB_SIDE = 64,
    TEST_DIB_BPP = 32,
    TEST_ORIGIN_DX1 = 10,
    TEST_ORIGIN_DY1 = 20,
    TEST_ORIGIN_DX2 = -3,
    TEST_ORIGIN_DY2 = 5,
    TEST_INVALID_HATCH = 99,
    TEST_ACCEL_COMMAND_SAVE = 42001,
    TEST_SCROLL_MAX = 100,
    TEST_SCROLL_PAGE = 20,
    TEST_SCROLL_POSITION = 40,
    TEST_SCROLL_DX = 10,
    TEST_SCROLL_DY = 15,
    TEST_SUBCLASS_ID_ONE = 101,
    TEST_SUBCLASS_ID_TWO = 202,
    TEST_SUBCLASS_REF_ONE = 0x1111,
    TEST_SUBCLASS_REF_TWO = 0x2222,
    TEST_SUBCLASS_REF_UPDATED = 0x3333,
    TEST_SUBCLASS_BASE_RESULT = 7,
    TEST_SUBCLASS_MSG = WM_USER + 0x55,
    TEST_SUBCLASS_TRACE_CAPACITY = 8,
    TEST_SUBCLASS_FULL_CHAIN_LENGTH = 3,
    TEST_SUBCLASS_REMAINING_CHAIN_LENGTH = 2,
    TEST_DWP_CHILD1_X = 12,
    TEST_DWP_CHILD1_Y = 18,
    TEST_DWP_CHILD1_WIDTH = 80,
    TEST_DWP_CHILD1_HEIGHT = 28,
    TEST_DWP_CHILD2_X = 104,
    TEST_DWP_CHILD2_Y = 22,
    TEST_DWP_CHILD2_WIDTH = 90,
    TEST_DWP_CHILD2_HEIGHT = 34,
    TEST_HOST_X = 40,
    TEST_HOST_Y = 40,
    TEST_HOST_WIDTH = 320,
    TEST_HOST_HEIGHT = 220,
    TEST_CHILD_INITIAL_SIDE = 20,
    TEST_STRIP_BUFFER_CHARS = 64,
    TEST_COMPACT_BUFFER_CHARS = 32,
    TEST_BAD_PE_BUFFER_BYTES = 64,
    TEST_URL_SCHEME_CHARS = 16,
    TEST_URL_HOST_CHARS = 64,
    TEST_URL_CREDENTIAL_CHARS = 32,
    TEST_URL_PATH_CHARS = 64,
    TEST_URL_EXTRA_CHARS = 32,
    TEST_NLS_SAMPLE_LENGTH = 3,
    TEST_EXTENT_SAMPLE_LENGTH = 6,
    TEST_EXTENT_LAST_INDEX = 5,
    TEST_EXTENT_CUTOFF_INDEX = 2,
    TEST_EXTENT_CUTOFF_COUNT = 3,
    TEST_EXTENT_MAX_WIDTH = 1000,
    TEST_TEXT_DRAW_X = 2,
    TEST_TEXT_DRAW_Y = 2,
    TEST_TEXT_DRAW_LENGTH = 2,
    TEST_KEY_STATE_SIZE = 256,
    TEST_KEY_DOWN = 0x80,
    TEST_ICON_SIZE = 16,
    TEST_STUB_INFO_BYTES = 64,
    TEST_MENU_TEXT_CHARS = 16,
    TEST_PRINT_DIALOG_BYTES = 128,
    TEST_PIXEL_RGB_MASK = 0x00FFFFFFu,
    TEST_PIXEL_RED = 0x00FF0000u,
    TEST_PIXEL_WHITE = 0x00FFFFFFu,
    TEST_COLOR_CHANNEL_MAX = 255,
    TEST_COLOR_BASE_RED = 80,
    TEST_COLOR_BASE_GREEN = 100,
    TEST_COLOR_BASE_BLUE = 120,
};

static void test_shlwapi_paths(HMODULE shlwapi_module)
{
    typedef BOOL(WINAPI * path_is_network_a_function)(LPCSTR);
    typedef BOOL(WINAPI * path_is_network_function)(LPCWSTR);
    typedef VOID(WINAPI * path_strip_a_function)(LPSTR);
    typedef VOID(WINAPI * path_strip_function)(LPWSTR);
    typedef BOOL(WINAPI * path_compact_ex_a_function)(LPSTR, LPCSTR, UINT, DWORD);
    typedef BOOL(WINAPI * path_compact_ex_function)(LPWSTR, LPCWSTR, UINT, DWORD);

    path_is_network_a_function path_is_network_a =
        (path_is_network_a_function)GetProcAddress(shlwapi_module, "PathIsNetworkPathA");
    path_is_network_function path_is_network =
        (path_is_network_function)GetProcAddress(shlwapi_module, "PathIsNetworkPathW");
    path_strip_a_function path_strip_a =
        (path_strip_a_function)GetProcAddress(shlwapi_module, "PathStripPathA");
    path_strip_function path_strip =
        (path_strip_function)GetProcAddress(shlwapi_module, "PathStripPathW");
    path_compact_ex_a_function path_compact_ex_a =
        (path_compact_ex_a_function)GetProcAddress(shlwapi_module, "PathCompactPathExA");
    path_compact_ex_function path_compact_ex =
        (path_compact_ex_function)GetProcAddress(shlwapi_module, "PathCompactPathExW");
    check(path_is_network_a && path_is_network && path_strip_a && path_strip && path_compact_ex_a &&
              path_compact_ex,
          "shlwapi: path exports resolved");

    if (path_is_network && path_is_network_a) {
        check(path_is_network(L"\\\\fileserver\\share") == TRUE, "shlwapi: PathIsNetworkPathW UNC");
        check(path_is_network(L"\\\\?\\UNC\\srv\\share") == TRUE,
              "shlwapi: PathIsNetworkPathW extended UNC");
        check(path_is_network(L"C:\\Temp\\note.txt") == FALSE,
              "shlwapi: PathIsNetworkPathW local drive");
        check(path_is_network(L"\\\\?\\C:\\Temp\\note.txt") == FALSE,
              "shlwapi: PathIsNetworkPathW extended local drive");
        check(path_is_network_a("\\\\fileserver\\share") == TRUE &&
                  path_is_network_a("C:\\Temp\\note.txt") == FALSE,
              "shlwapi: PathIsNetworkPathA classifies UNC and local");
    }

    if (path_strip && path_strip_a) {
        WCHAR strip_buffer[TEST_STRIP_BUFFER_CHARS] = L"C:\\Alpha\\Beta\\note.txt";
        path_strip(strip_buffer);
        check(wcscmp(strip_buffer, L"note.txt") == 0, "shlwapi: PathStripPathW removes dir");

        char strip_ansi[TEST_STRIP_BUFFER_CHARS] = "C:\\Alpha\\Beta\\note.txt";
        path_strip_a(strip_ansi);
        check(strcmp(strip_ansi, "note.txt") == 0, "shlwapi: PathStripPathA removes dir");
    }

    if (path_compact_ex && path_compact_ex_a) {
        WCHAR compact_out[TEST_COMPACT_BUFFER_CHARS] = {0};
        BOOL compacted = path_compact_ex(compact_out, L"C:\\VeryLongFolder\\SubFolder\\readme.txt",
                                         TEST_COMPACT_BUDGET, 0);
        size_t compact_length = wcslen(compact_out);
        check(compacted && compact_length > 0 && compact_length < TEST_COMPACT_BUDGET &&
                  wcsstr(compact_out, L"...") != NULL && wcsstr(compact_out, L"readme.txt") != NULL,
              "shlwapi: PathCompactPathExW keeps ellipsis and filename");

        check(path_compact_ex(compact_out, L"C:\\Dir\\VeryLongFilenameExceedingBudget.txt",
                              TEST_COMPACT_LONG_BUDGET, 0) &&
                  wcscmp(compact_out, L"...\\VeryLon...") == 0,
              "shlwapi: PathCompactPathExW compacts overlong filename keeping start");

        check(path_compact_ex(compact_out, L"C:\\Dir\\readme.txt", TEST_COMPACT_LONG_BUDGET, 0) &&
                  wcscmp(compact_out, L"...\\readme.txt") == 0,
              "shlwapi: PathCompactPathExW preserves exact-fit filename");

        char compact_ansi[TEST_COMPACT_BUFFER_CHARS] = {0};
        check(path_compact_ex_a(compact_ansi, "VeryLongFilenameWithoutSlash.txt",
                                TEST_COMPACT_LONG_BUDGET, 0) &&
                  strcmp(compact_ansi, "VeryLongFil...") == 0,
              "shlwapi: PathCompactPathExA compacts bare overlong filename");
    }
}

static void test_shlwapi_url_conversion(HMODULE shlwapi_module)
{
    typedef HRESULT(WINAPI * path_from_url_a_function)(LPCSTR, LPSTR, DWORD *, DWORD);
    typedef HRESULT(WINAPI * path_from_url_function)(LPCWSTR, LPWSTR, DWORD *, DWORD);
    path_from_url_a_function path_from_url_a =
        (path_from_url_a_function)GetProcAddress(shlwapi_module, "PathCreateFromUrlA");
    path_from_url_function path_from_url =
        (path_from_url_function)GetProcAddress(shlwapi_module, "PathCreateFromUrlW");
    check(path_from_url_a != NULL && path_from_url != NULL,
          "shlwapi: PathCreateFromUrlA/W resolved");

    if (!path_from_url || !path_from_url_a) {
        return;
    }

    WCHAR url_path[MAX_PATH] = {0};
    DWORD url_chars = MAX_PATH;
    HRESULT hr_ok = path_from_url(L"file:///C:/Temp/my%20note.txt", url_path, &url_chars, 0);
    check(hr_ok == S_OK && wcscmp(url_path, L"C:\\Temp\\my note.txt") == 0 &&
              url_chars == wcslen(url_path),
          "shlwapi: PathCreateFromUrlW decodes file URL");

    url_chars = MAX_PATH;
    check(path_from_url(L"file://C:/dir/a.txt", url_path, &url_chars, 0) == S_OK &&
              wcscmp(url_path, L"C:\\dir\\a.txt") == 0,
          "shlwapi: PathCreateFromUrlW handles file://C:/ form");

    url_chars = MAX_PATH;
    check(path_from_url(L"file:////server/share/a.txt", url_path, &url_chars, 0) == S_OK &&
              wcscmp(url_path, L"\\\\server\\share\\a.txt") == 0,
          "shlwapi: PathCreateFromUrlW handles file:////server/share form");

    url_chars = MAX_PATH;
    check(path_from_url(L"file:////C:/dir/a.txt", url_path, &url_chars, 0) == S_OK &&
              wcscmp(url_path, L"C:\\dir\\a.txt") == 0,
          "shlwapi: PathCreateFromUrlW handles file:////C:/ local drive form");

    url_chars = MAX_PATH;
    check(path_from_url(L"file://C|/dir/a.txt", url_path, &url_chars, 0) == S_OK &&
              wcscmp(url_path, L"C:\\dir\\a.txt") == 0,
          "shlwapi: PathCreateFromUrlW converts C| drive pipe (2-slash)");

    url_chars = MAX_PATH;
    check(path_from_url(L"file:///C|/dir/a.txt", url_path, &url_chars, 0) == S_OK &&
              wcscmp(url_path, L"C:\\dir\\a.txt") == 0,
          "shlwapi: PathCreateFromUrlW converts C| drive pipe (3-slash)");

    char ansi_path[MAX_PATH] = {0};
    DWORD ansi_chars = MAX_PATH;
    check(path_from_url_a("file:///C:/Temp/my%20note.txt", ansi_path, &ansi_chars, 0) == S_OK &&
              strcmp(ansi_path, "C:\\Temp\\my note.txt") == 0,
          "shlwapi: PathCreateFromUrlA decodes file URL");

    DWORD tiny_chars = TEST_URL_SMALL_BUFFER;
    HRESULT hr_small = path_from_url(L"file:///C:/Temp/longname.txt", url_path, &tiny_chars, 0);
    check(hr_small == E_POINTER && tiny_chars > TEST_URL_SMALL_BUFFER,
          "shlwapi: PathCreateFromUrlW reports needed size on small buffer");

    DWORD bad_chars = MAX_PATH;
    check(path_from_url(L"https://example.com/a", url_path, &bad_chars, 0) == E_INVALIDARG,
          "shlwapi: PathCreateFromUrlW rejects non-file scheme");
}

static void test_shlwapi_colors(HMODULE shlwapi_module)
{
    typedef VOID(WINAPI * rgb_to_hls_fn)(COLORREF, WORD *, WORD *, WORD *);
    typedef COLORREF(WINAPI * hls_to_rgb_fn)(WORD, WORD, WORD);
    typedef COLORREF(WINAPI * adjust_luma_fn)(COLORREF, int, BOOL);

    rgb_to_hls_fn rgb_to_hls = (rgb_to_hls_fn)GetProcAddress(shlwapi_module, "ColorRGBToHLS");
    hls_to_rgb_fn hls_to_rgb = (hls_to_rgb_fn)GetProcAddress(shlwapi_module, "ColorHLSToRGB");
    adjust_luma_fn adjust_luma = (adjust_luma_fn)GetProcAddress(shlwapi_module, "ColorAdjustLuma");
    check(rgb_to_hls && hls_to_rgb && adjust_luma, "shlwapi: color exports resolved");

    if (!rgb_to_hls || !hls_to_rgb || !adjust_luma) {
        return;
    }

    WORD hue = 0;
    WORD luminance = 0;
    WORD saturation = 0;
    COLORREF pure_red = RGB(TEST_COLOR_CHANNEL_MAX, 0, 0);
    rgb_to_hls(pure_red, &hue, &luminance, &saturation);
    check(hue == 0 && luminance == TEST_HLS_HALF && saturation == TEST_HLS_MAX,
          "shlwapi: ColorRGBToHLS pure red");
    check(hls_to_rgb(hue, luminance, saturation) == pure_red,
          "shlwapi: ColorHLSToRGB round-trip red");

    COLORREF base_color = RGB(TEST_COLOR_BASE_RED, TEST_COLOR_BASE_GREEN, TEST_COLOR_BASE_BLUE);
    WORD base_luminance = 0;
    WORD lighter_luminance = 0;
    WORD darker_luminance = 0;
    rgb_to_hls(base_color, NULL, &base_luminance, NULL);
    COLORREF lighter = adjust_luma(base_color, TEST_LUMA_STEP_UP, TRUE);
    COLORREF darker = adjust_luma(base_color, TEST_LUMA_STEP_DOWN, TRUE);
    rgb_to_hls(lighter, NULL, &lighter_luminance, NULL);
    rgb_to_hls(darker, NULL, &darker_luminance, NULL);
    check(lighter_luminance > base_luminance && darker_luminance < base_luminance,
          "shlwapi: ColorAdjustLuma raises and lowers luminance");
}

static void test_shlwapi_helpers(void)
{
    HMODULE shlwapi_module = LoadLibraryA("shlwapi.dll");
    check(shlwapi_module != NULL, "shlwapi: load shlwapi.dll");

    if (!shlwapi_module) {
        return;
    }

    test_shlwapi_paths(shlwapi_module);
    test_shlwapi_url_conversion(shlwapi_module);
    test_shlwapi_colors(shlwapi_module);
    FreeLibrary(shlwapi_module);
}

static void test_dbghelp_image_nt_header(void)
{
    HMODULE dbghelp_module = LoadLibraryA("dbghelp.dll");
    typedef PIMAGE_NT_HEADERS(WINAPI * image_nt_header_fn)(PVOID);
    image_nt_header_fn image_nt_header =
        dbghelp_module ? (image_nt_header_fn)GetProcAddress(dbghelp_module, "ImageNtHeader") : NULL;
    check(image_nt_header != NULL, "dbghelp: ImageNtHeader resolved");

    if (image_nt_header) {
        PIMAGE_NT_HEADERS nt_headers = image_nt_header(GetModuleHandleW(NULL));
        check(nt_headers != NULL && nt_headers->Signature == IMAGE_NT_SIGNATURE &&
                  nt_headers->FileHeader.Machine == IMAGE_FILE_MACHINE_AMD64,
              "dbghelp: ImageNtHeader parses current PE64");

        BYTE bad_image[TEST_BAD_PE_BUFFER_BYTES] = {0};
        SetLastError(0);
        check(image_nt_header(bad_image) == NULL && GetLastError() == ERROR_BAD_EXE_FORMAT,
              "dbghelp: ImageNtHeader rejects non-PE buffer");
    }

    if (dbghelp_module) {
        FreeLibrary(dbghelp_module);
    }
}

static void test_wininet_crack_url(void)
{
    HMODULE wininet_module = LoadLibraryA("wininet.dll");
    typedef BOOL(WINAPI * crack_url_a_function)(LPCSTR, DWORD, DWORD, LPURL_COMPONENTSA);
    typedef BOOL(WINAPI * crack_url_w_function)(LPCWSTR, DWORD, DWORD, LPURL_COMPONENTSW);
    crack_url_a_function crack_url_a =
        wininet_module ? (crack_url_a_function)GetProcAddress(wininet_module, "InternetCrackUrlA")
                       : NULL;
    crack_url_w_function crack_url_w =
        wininet_module ? (crack_url_w_function)GetProcAddress(wininet_module, "InternetCrackUrlW")
                       : NULL;
    check(crack_url_a != NULL && crack_url_w != NULL, "wininet: InternetCrackUrlA/W resolved");

    if (crack_url_w && crack_url_a) {
        WCHAR scheme_buffer[TEST_URL_SCHEME_CHARS] = {0};
        WCHAR host_buffer[TEST_URL_HOST_CHARS] = {0};
        WCHAR user_buffer[TEST_URL_CREDENTIAL_CHARS] = {0};
        WCHAR password_buffer[TEST_URL_CREDENTIAL_CHARS] = {0};
        WCHAR path_buffer[TEST_URL_PATH_CHARS] = {0};
        WCHAR extra_buffer[TEST_URL_EXTRA_CHARS] = {0};
        URL_COMPONENTSW parts;
        memset(&parts, 0, sizeof parts);
        parts.dwStructSize = sizeof parts;
        parts.lpszScheme = scheme_buffer;
        parts.dwSchemeLength = ARRAYSIZE(scheme_buffer);
        parts.lpszHostName = host_buffer;
        parts.dwHostNameLength = ARRAYSIZE(host_buffer);
        parts.lpszUserName = user_buffer;
        parts.dwUserNameLength = ARRAYSIZE(user_buffer);
        parts.lpszPassword = password_buffer;
        parts.dwPasswordLength = ARRAYSIZE(password_buffer);
        parts.lpszUrlPath = path_buffer;
        parts.dwUrlPathLength = ARRAYSIZE(path_buffer);
        parts.lpszExtraInfo = extra_buffer;
        parts.dwExtraInfoLength = ARRAYSIZE(extra_buffer);

        BOOL cracked =
            crack_url_w(L"https://alice:secret@example.com:8443/dir/doc.txt?k=1", 0, 0, &parts);
        check(cracked && parts.nScheme == INTERNET_SCHEME_HTTPS &&
                  wcscmp(scheme_buffer, L"https") == 0 &&
                  wcscmp(host_buffer, L"example.com") == 0 && parts.nPort == TEST_URL_PORT_CUSTOM &&
                  wcscmp(user_buffer, L"alice") == 0 && wcscmp(password_buffer, L"secret") == 0 &&
                  wcscmp(path_buffer, L"/dir/doc.txt") == 0 && wcscmp(extra_buffer, L"?k=1") == 0,
              "wininet: InternetCrackUrlW extracts full URL parts");

        URL_COMPONENTSW default_parts;
        memset(&default_parts, 0, sizeof default_parts);
        default_parts.dwStructSize = sizeof default_parts;
        default_parts.lpszHostName = host_buffer;
        default_parts.dwHostNameLength = ARRAYSIZE(host_buffer);
        default_parts.lpszUrlPath = path_buffer;
        default_parts.dwUrlPathLength = ARRAYSIZE(path_buffer);
        check(crack_url_w(L"https://petra.test/path?q=1", 0, 0, &default_parts) &&
                  default_parts.nPort == INTERNET_DEFAULT_HTTPS_PORT &&
                  wcscmp(host_buffer, L"petra.test") == 0 && wcscmp(path_buffer, L"/path?q=1") == 0,
              "wininet: InternetCrackUrlW keeps query in path when extra_info omitted");

        URL_COMPONENTSW decode_parts;
        memset(&decode_parts, 0, sizeof decode_parts);
        decode_parts.dwStructSize = sizeof decode_parts;
        decode_parts.lpszUrlPath = path_buffer;
        decode_parts.dwUrlPathLength = ARRAYSIZE(path_buffer);
        check(crack_url_w(L"https://petra.test/my%20doc.txt", 0, ICU_DECODE, &decode_parts) &&
                  wcscmp(path_buffer, L"/my doc.txt") == 0,
              "wininet: InternetCrackUrlW ICU_DECODE decodes path");

        decode_parts.lpszUrlPath = path_buffer;
        decode_parts.dwUrlPathLength = ARRAYSIZE(path_buffer);
        check(crack_url_w(L"https://petra.test/my%20doc.txt", 0, ICU_ESCAPE, &decode_parts) &&
                  wcscmp(path_buffer, L"/my doc.txt") == 0,
              "wininet: InternetCrackUrlW ICU_ESCAPE decodes path");

        URL_COMPONENTSW pointer_decode;
        memset(&pointer_decode, 0, sizeof pointer_decode);
        pointer_decode.dwStructSize = sizeof pointer_decode;
        pointer_decode.dwUrlPathLength = 1;
        SetLastError(0);
        check(!crack_url_w(L"https://petra.test/a%20b", 0, ICU_DECODE, &pointer_decode) &&
                  GetLastError() == ERROR_INVALID_PARAMETER,
              "wininet: InternetCrackUrlW rejects ICU_DECODE in pointer mode");

        URL_COMPONENTSW file_parts;
        memset(&file_parts, 0, sizeof file_parts);
        file_parts.dwStructSize = sizeof file_parts;
        file_parts.lpszUrlPath = path_buffer;
        file_parts.dwUrlPathLength = ARRAYSIZE(path_buffer);
        check(crack_url_w(L"file:///C:/Temp/note.txt", 0, 0, &file_parts) &&
                  file_parts.nScheme == INTERNET_SCHEME_FILE &&
                  wcscmp(path_buffer, L"/C:/Temp/note.txt") == 0,
              "wininet: InternetCrackUrlW parses file scheme");

        char host_ansi[TEST_URL_HOST_CHARS] = {0};
        char path_ansi[TEST_URL_PATH_CHARS] = {0};
        URL_COMPONENTSA ansi_parts;
        memset(&ansi_parts, 0, sizeof ansi_parts);
        ansi_parts.dwStructSize = sizeof ansi_parts;
        ansi_parts.lpszHostName = host_ansi;
        ansi_parts.dwHostNameLength = ARRAYSIZE(host_ansi);
        ansi_parts.lpszUrlPath = path_ansi;
        ansi_parts.dwUrlPathLength = ARRAYSIZE(path_ansi);
        check(crack_url_a("https://example.org/a%20b", 0, ICU_DECODE, &ansi_parts) &&
                  strcmp(host_ansi, "example.org") == 0 && strcmp(path_ansi, "/a b") == 0,
              "wininet: InternetCrackUrlA decodes host and path");
    }

    if (wininet_module) {
        FreeLibrary(wininet_module);
    }
}

static void test_sensapi_network(void)
{
    HMODULE sensapi_module = LoadLibraryA("sensapi.dll");
    typedef BOOL(WINAPI * is_network_alive_function)(LPDWORD);
    typedef BOOL(WINAPI * is_destination_reachable_a_function)(LPCSTR, LPQOCINFO);
    typedef BOOL(WINAPI * is_destination_reachable_w_function)(LPCWSTR, LPQOCINFO);
    is_network_alive_function is_network_alive =
        sensapi_module ? (is_network_alive_function)GetProcAddress(sensapi_module, "IsNetworkAlive")
                       : NULL;
    is_destination_reachable_a_function is_destination_reachable_a =
        sensapi_module ? (is_destination_reachable_a_function)GetProcAddress(
                             sensapi_module, "IsDestinationReachableA")
                       : NULL;
    is_destination_reachable_w_function is_destination_reachable_w =
        sensapi_module ? (is_destination_reachable_w_function)GetProcAddress(
                             sensapi_module, "IsDestinationReachableW")
                       : NULL;
    check(is_network_alive != NULL && is_destination_reachable_a != NULL &&
              is_destination_reachable_w != NULL,
          "sensapi: ring-3 DLL exports resolved");

    if (is_network_alive && is_destination_reachable_a && is_destination_reachable_w) {
        SetLastError(0);
        check(!is_network_alive(NULL) && GetLastError() == ERROR_INVALID_PARAMETER,
              "sensapi: IsNetworkAlive rejects NULL");

        DWORD alive_flags = 0;
        BOOL alive = is_network_alive(&alive_flags);
        check(alive && (alive_flags & NETWORK_ALIVE_LAN) != 0,
              "sensapi: IsNetworkAlive reports LAN up");

        QOCINFO qoc;
        memset(&qoc, 0, sizeof qoc);
        qoc.dwSize = sizeof qoc;
        check(is_destination_reachable_w(L"localhost", &qoc) &&
                  (qoc.dwFlags & NETWORK_ALIVE_LAN) != 0 && qoc.dwInSpeed > 0 && qoc.dwOutSpeed > 0,
              "sensapi: IsDestinationReachableW resolves localhost and fills QOCINFO");
        check(is_destination_reachable_a("localhost", &qoc) && qoc.dwInSpeed > 0,
              "sensapi: IsDestinationReachableA resolves localhost");

        QOCINFO bad_qoc;
        memset(&bad_qoc, 0, sizeof bad_qoc);
        bad_qoc.dwSize = sizeof(DWORD);
        SetLastError(0);
        check(!is_destination_reachable_w(L"localhost", &bad_qoc) &&
                  GetLastError() == ERROR_INVALID_PARAMETER,
              "sensapi: IsDestinationReachableW rejects undersized QOCINFO");
    }

    if (sensapi_module) {
        FreeLibrary(sensapi_module);
    }
}

static void test_nls_string_type_ex(void)
{
    WORD ansi_types[TEST_NLS_SAMPLE_LENGTH] = {0};
    check(GetStringTypeExA(LOCALE_USER_DEFAULT, CT_CTYPE1, "A1 ", TEST_NLS_SAMPLE_LENGTH,
                           ansi_types) &&
              (ansi_types[0] & C1_UPPER) != 0 && (ansi_types[1] & C1_DIGIT) != 0 &&
              (ansi_types[2] & C1_SPACE) != 0,
          "kernel32: GetStringTypeExA classifies ANSI characters");
}

static void test_shell32_create_directory(void)
{
    HMODULE shell32_module = LoadLibraryA("shell32.dll");
    typedef int(WINAPI * shell_create_directory_fn)(HWND, LPCWSTR);
    shell_create_directory_fn shell_create_directory =
        shell32_module ? (shell_create_directory_fn)GetProcAddress(
                             shell32_module, MAKEINTRESOURCEA(TEST_ORDINAL_SH_CREATE_DIRECTORY))
                       : NULL;
    check(shell_create_directory != NULL, "shell32: ordinal #165 (SHCreateDirectory) resolved");

    if (shell_create_directory) {
        CreateDirectoryW(L"C:\\Temp", NULL);
        RemoveDirectoryW(L"C:\\Temp\\compat_dir_a\\sub_b");
        RemoveDirectoryW(L"C:\\Temp\\compat_dir_a");

        int create_status = shell_create_directory(NULL, L"C:\\Temp\\compat_dir_a\\sub_b");
        DWORD attributes = GetFileAttributesW(L"C:\\Temp\\compat_dir_a\\sub_b");
        check(create_status == ERROR_SUCCESS && attributes != INVALID_FILE_ATTRIBUTES &&
                  (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0,
              "shell32: #165 creates nested directory");
        check(shell_create_directory(NULL, L"C:\\Temp\\compat_dir_a\\sub_b") ==
                  ERROR_ALREADY_EXISTS,
              "shell32: #165 reports ERROR_ALREADY_EXISTS on repeat");

        RemoveDirectoryW(L"C:\\Temp\\compat_dir_a\\sub_b");
        RemoveDirectoryW(L"C:\\Temp\\compat_dir_a");
    }

    if (shell32_module) {
        FreeLibrary(shell32_module);
    }
}

static void test_gdi_window_origin(HDC memory_dc)
{
    POINT previous_origin = {0, 0};
    POINT current_origin = {0, 0};
    check(OffsetWindowOrgEx(memory_dc, TEST_ORIGIN_DX1, TEST_ORIGIN_DY1, &previous_origin) &&
              previous_origin.x == 0 && previous_origin.y == 0,
          "gdi32: OffsetWindowOrgEx first shift");
    check(OffsetWindowOrgEx(memory_dc, TEST_ORIGIN_DX2, TEST_ORIGIN_DY2, &previous_origin) &&
              previous_origin.x == TEST_ORIGIN_DX1 && previous_origin.y == TEST_ORIGIN_DY1 &&
              GetWindowOrgEx(memory_dc, &current_origin) &&
              current_origin.x == TEST_ORIGIN_DX1 + TEST_ORIGIN_DX2 &&
              current_origin.y == TEST_ORIGIN_DY1 + TEST_ORIGIN_DY2,
          "gdi32: OffsetWindowOrgEx accumulates origin");
    SetWindowOrgEx(memory_dc, 0, 0, NULL);
}

static void test_gdi_rop2(HDC memory_dc)
{
    check(GetROP2(memory_dc) == R2_COPYPEN, "gdi32: default GetROP2 is R2_COPYPEN");
    check(SetROP2(memory_dc, R2_XORPEN) == R2_COPYPEN && GetROP2(memory_dc) == R2_XORPEN,
          "gdi32: SetROP2/GetROP2 tracks mode");

    int saved_id = SaveDC(memory_dc);
    SetROP2(memory_dc, R2_NOT);
    check(GetROP2(memory_dc) == R2_NOT && RestoreDC(memory_dc, saved_id) &&
              GetROP2(memory_dc) == R2_XORPEN,
          "gdi32: SaveDC/RestoreDC preserves ROP2");
    SetROP2(memory_dc, R2_COPYPEN);
}

static void count_red_white_pixels(const DWORD *pixels, int *red_out, int *white_out)
{
    int red_count = 0;
    int white_count = 0;

    for (int i = 0; i < TEST_DIB_SIDE * TEST_DIB_SIDE; i++) {
        DWORD pixel_color = pixels[i] & TEST_PIXEL_RGB_MASK;
        if (pixel_color == TEST_PIXEL_RED) {
            red_count++;
        } else if (pixel_color == TEST_PIXEL_WHITE) {
            white_count++;
        }
    }

    *red_out = red_count;
    *white_out = white_count;
}

static HBITMAP create_test_dib(HDC memory_dc, int height, DWORD **pixels_out)
{
    BITMAPINFO bitmap_info;
    memset(&bitmap_info, 0, sizeof bitmap_info);
    bitmap_info.bmiHeader.biSize = sizeof bitmap_info.bmiHeader;
    bitmap_info.bmiHeader.biWidth = TEST_DIB_SIDE;
    bitmap_info.bmiHeader.biHeight = height;
    bitmap_info.bmiHeader.biPlanes = 1;
    bitmap_info.bmiHeader.biBitCount = TEST_DIB_BPP;
    bitmap_info.bmiHeader.biCompression = BI_RGB;

    *pixels_out = NULL;
    return CreateDIBSection(memory_dc, &bitmap_info, DIB_RGB_COLORS, (void **)pixels_out, NULL, 0);
}

static void test_gdi_bottom_up_hatch(HDC memory_dc)
{
    DWORD *bottom_up_pixels = NULL;
    HBITMAP bottom_up_dib = create_test_dib(memory_dc, TEST_DIB_SIDE, &bottom_up_pixels);
    check(bottom_up_dib != NULL && bottom_up_pixels != NULL,
          "gdi32: create bottom-up DIB for hatch");

    if (!bottom_up_dib || !bottom_up_pixels) {
        return;
    }

    COLORREF red_color = RGB(TEST_COLOR_CHANNEL_MAX, 0, 0);
    COLORREF white_color =
        RGB(TEST_COLOR_CHANNEL_MAX, TEST_COLOR_CHANNEL_MAX, TEST_COLOR_CHANNEL_MAX);
    RECT fill_box = {0, 0, TEST_DIB_SIDE, TEST_DIB_SIDE};

    HGDIOBJ saved_bitmap = SelectObject(memory_dc, bottom_up_dib);
    SetBkMode(memory_dc, OPAQUE);
    SetBkColor(memory_dc, white_color);
    HBRUSH forward_diagonal = CreateHatchBrush(HS_FDIAGONAL, red_color);
    HBRUSH backward_diagonal = CreateHatchBrush(HS_BDIAGONAL, red_color);
    check(forward_diagonal != NULL && backward_diagonal != NULL,
          "gdi32: create diagonal hatch brushes");

    if (forward_diagonal && backward_diagonal) {
        FillRect(memory_dc, &fill_box, forward_diagonal);
        int top_memory_row = TEST_DIB_SIDE - 1 - TEST_HATCH_SAMPLE_COORD;
        DWORD forward_diagonal_on =
            bottom_up_pixels[top_memory_row * TEST_DIB_SIDE + TEST_HATCH_SAMPLE_COORD] &
            TEST_PIXEL_RGB_MASK;
        DWORD forward_diagonal_off =
            bottom_up_pixels[top_memory_row * TEST_DIB_SIDE + TEST_HATCH_BDIAGONAL_X] &
            TEST_PIXEL_RGB_MASK;

        FillRect(memory_dc, &fill_box, backward_diagonal);
        int backward_diagonal_memory_row = TEST_DIB_SIDE - 1 - TEST_HATCH_BDIAGONAL_Y;
        DWORD backward_diagonal_on = bottom_up_pixels[backward_diagonal_memory_row * TEST_DIB_SIDE +
                                                      TEST_HATCH_BDIAGONAL_X] &
                                     TEST_PIXEL_RGB_MASK;
        DWORD backward_diagonal_off =
            bottom_up_pixels[backward_diagonal_memory_row * TEST_DIB_SIDE +
                             TEST_HATCH_SAMPLE_COORD] &
            TEST_PIXEL_RGB_MASK;

        check(forward_diagonal_on == TEST_PIXEL_RED && forward_diagonal_off == TEST_PIXEL_WHITE &&
                  backward_diagonal_on == TEST_PIXEL_RED &&
                  backward_diagonal_off == TEST_PIXEL_WHITE,
              "gdi32: bottom-up DIB keeps logical HS_FDIAGONAL and HS_BDIAGONAL slopes");
    }

    if (forward_diagonal) {
        DeleteObject(forward_diagonal);
    }

    if (backward_diagonal) {
        DeleteObject(backward_diagonal);
    }

    SelectObject(memory_dc, saved_bitmap);
    DeleteObject(bottom_up_dib);
}

static void test_gdi_bottom_up_polygon_outline(HDC memory_dc)
{
    DWORD *bottom_up_pixels = NULL;
    HBITMAP bottom_up_dib = create_test_dib(memory_dc, TEST_DIB_SIDE, &bottom_up_pixels);
    check(bottom_up_dib != NULL && bottom_up_pixels != NULL,
          "gdi32: create bottom-up DIB for polygon");

    if (!bottom_up_dib || !bottom_up_pixels) {
        return;
    }

    COLORREF red_color = RGB(TEST_COLOR_CHANNEL_MAX, 0, 0);
    COLORREF blue_color = RGB(0, 0, TEST_COLOR_CHANNEL_MAX);
    HGDIOBJ saved_bitmap = SelectObject(memory_dc, bottom_up_dib);
    memset(bottom_up_pixels, 0, TEST_DIB_SIDE * TEST_DIB_SIDE * sizeof(DWORD));
    HPEN blue_pen = CreatePen(PS_SOLID, 1, blue_color);
    HBRUSH red_brush = CreateSolidBrush(red_color);
    check(blue_pen != NULL && red_brush != NULL, "gdi32: create polygon pen and brush");

    if (blue_pen && red_brush) {
        HGDIOBJ old_pen = SelectObject(memory_dc, blue_pen);
        HGDIOBJ old_brush = SelectObject(memory_dc, red_brush);
        POINT top_triangle[TEST_POLYGON_VERTEX_COUNT] = {
            {TEST_POLYGON_BOTTOM_UP_X1, TEST_POLYGON_BOTTOM_UP_TOP_Y},
            {TEST_POLYGON_BOTTOM_UP_X2, TEST_POLYGON_BOTTOM_UP_TOP_Y},
            {TEST_POLYGON_BOTTOM_UP_X1, TEST_POLYGON_BOTTOM_UP_BOTTOM_Y},
        };

        Polygon(memory_dc, top_triangle, TEST_POLYGON_VERTEX_COUNT);

        int top_edge_memory_y = TEST_DIB_SIDE - 1 - TEST_POLYGON_BOTTOM_UP_TOP_Y;
        int mirrored_memory_y = TEST_POLYGON_BOTTOM_UP_TOP_Y;
        int sample_x = TEST_POLYGON_BOTTOM_UP_X1 + TEST_POLYGON_EDGE_SAMPLE_OFFSET;
        DWORD top_edge_pixel =
            bottom_up_pixels[top_edge_memory_y * TEST_DIB_SIDE + sample_x] & TEST_PIXEL_RGB_MASK;
        DWORD mirrored_pixel =
            bottom_up_pixels[mirrored_memory_y * TEST_DIB_SIDE + sample_x] & TEST_PIXEL_RGB_MASK;
        check(top_edge_pixel == TEST_PIXEL_BLUE && mirrored_pixel == 0,
              "gdi32: bottom-up Polygon outline aligns with logical top edge");

        SelectObject(memory_dc, old_pen);
        SelectObject(memory_dc, old_brush);
    }

    if (blue_pen) {
        DeleteObject(blue_pen);
    }

    if (red_brush) {
        DeleteObject(red_brush);
    }

    SelectObject(memory_dc, saved_bitmap);
    DeleteObject(bottom_up_dib);
}

static void test_gdi_hatch_brush(HDC memory_dc, DWORD *pixels)
{
    COLORREF red_color = RGB(TEST_COLOR_CHANNEL_MAX, 0, 0);
    COLORREF white_color =
        RGB(TEST_COLOR_CHANNEL_MAX, TEST_COLOR_CHANNEL_MAX, TEST_COLOR_CHANNEL_MAX);

    check(CreateHatchBrush(TEST_INVALID_HATCH, red_color) == NULL,
          "gdi32: CreateHatchBrush rejects invalid style");
    HBRUSH hatch = CreateHatchBrush(HS_CROSS, red_color);
    check(hatch != NULL, "gdi32: CreateHatchBrush(HS_CROSS) creates brush");

    if (!hatch) {
        return;
    }

    SetBkMode(memory_dc, OPAQUE);
    SetBkColor(memory_dc, white_color);
    RECT fill_box = {0, 0, TEST_DIB_SIDE, TEST_DIB_SIDE};
    FillRect(memory_dc, &fill_box, hatch);

    int red_count = 0;
    int white_count = 0;
    count_red_white_pixels(pixels, &red_count, &white_count);
    check(red_count > 0 && white_count > 0,
          "gdi32: CreateHatchBrush draws distinct hatch and background pixels");

    HGDIOBJ previous_brush = SelectObject(memory_dc, hatch);
    HGDIOBJ previous_pen = SelectObject(memory_dc, GetStockObject(NULL_PEN));

    memset(pixels, 0, TEST_DIB_SIDE * TEST_DIB_SIDE * sizeof(DWORD));
    Rectangle(memory_dc, 0, 0, TEST_DIB_SIDE, TEST_DIB_SIDE);
    count_red_white_pixels(pixels, &red_count, &white_count);
    check(red_count > 0 && white_count > 0, "gdi32: Rectangle honors hatch brush");

    memset(pixels, 0, TEST_DIB_SIDE * TEST_DIB_SIDE * sizeof(DWORD));
    POINT triangle[TEST_POLYGON_VERTEX_COUNT] = {
        {0, 0},
        {TEST_DIB_SIDE - 1, 0},
        {0, TEST_DIB_SIDE - 1},
    };
    Polygon(memory_dc, triangle, TEST_POLYGON_VERTEX_COUNT);
    count_red_white_pixels(pixels, &red_count, &white_count);
    check(red_count > 0 && white_count > 0, "gdi32: Polygon honors hatch brush");

    memset(pixels, 0, TEST_DIB_SIDE * TEST_DIB_SIDE * sizeof(DWORD));
    Ellipse(memory_dc, 0, 0, TEST_DIB_SIDE, TEST_DIB_SIDE);
    count_red_white_pixels(pixels, &red_count, &white_count);
    check(red_count > 0 && white_count > 0, "gdi32: Ellipse honors hatch brush");

    memset(pixels, 0, TEST_DIB_SIDE * TEST_DIB_SIDE * sizeof(DWORD));
    RoundRect(memory_dc, 0, 0, TEST_DIB_SIDE, TEST_DIB_SIDE, TEST_ROUND_CORNER_SIZE,
              TEST_ROUND_CORNER_SIZE);
    count_red_white_pixels(pixels, &red_count, &white_count);
    check(red_count > 0 && white_count > 0, "gdi32: RoundRect honors hatch brush");

    SelectObject(memory_dc, previous_pen);
    SelectObject(memory_dc, previous_brush);
    DeleteObject(hatch);
}

static void test_gdi_text_extents(HDC memory_dc)
{
    INT partial_dx_a[TEST_EXTENT_SAMPLE_LENGTH] = {0};
    INT fit_a = 0;
    SIZE extent_a = {0, 0};
    check(GetTextExtentExPointA(memory_dc, "ABCDEF", TEST_EXTENT_SAMPLE_LENGTH,
                                TEST_EXTENT_MAX_WIDTH, &fit_a, partial_dx_a, &extent_a) &&
              fit_a == TEST_EXTENT_SAMPLE_LENGTH &&
              extent_a.cx == partial_dx_a[TEST_EXTENT_LAST_INDEX] && extent_a.cy > 0 &&
              partial_dx_a[0] > 0 && partial_dx_a[TEST_EXTENT_CUTOFF_INDEX] > partial_dx_a[0],
          "gdi32: GetTextExtentExPointA measures full string and partial widths");

    INT fit_cut_a = 0;
    check(GetTextExtentExPointA(memory_dc, "ABCDEF", TEST_EXTENT_SAMPLE_LENGTH,
                                partial_dx_a[TEST_EXTENT_CUTOFF_INDEX], &fit_cut_a, NULL,
                                &extent_a) &&
              fit_cut_a == TEST_EXTENT_CUTOFF_COUNT,
          "gdi32: GetTextExtentExPointA computes exact nFit cutoff");

    INT partial_dx_w[TEST_EXTENT_SAMPLE_LENGTH] = {0};
    INT fit_w = 0;
    SIZE extent_w = {0, 0};
    check(GetTextExtentExPointW(memory_dc, L"ABCDEF", TEST_EXTENT_SAMPLE_LENGTH,
                                partial_dx_a[TEST_EXTENT_CUTOFF_INDEX], &fit_w, partial_dx_w,
                                &extent_w) &&
              fit_w == TEST_EXTENT_CUTOFF_COUNT &&
              extent_w.cx == partial_dx_w[TEST_EXTENT_LAST_INDEX] && extent_w.cy > 0,
          "gdi32: GetTextExtentExPointW computes exact nFit and alpDx");
}

static void test_gdi_ext_text_out(HDC memory_dc, DWORD *pixels)
{
    for (int i = 0; i < TEST_DIB_SIDE * TEST_DIB_SIDE; i++) {
        pixels[i] = TEST_PIXEL_WHITE;
    }

    COLORREF black_color = RGB(0, 0, 0);
    COLORREF white_color =
        RGB(TEST_COLOR_CHANNEL_MAX, TEST_COLOR_CHANNEL_MAX, TEST_COLOR_CHANNEL_MAX);
    SetTextColor(memory_dc, black_color);
    SetBkColor(memory_dc, white_color);
    RECT text_box = {0, 0, TEST_DIB_SIDE, TEST_DIB_SIDE};
    check(ExtTextOutA(memory_dc, TEST_TEXT_DRAW_X, TEST_TEXT_DRAW_Y, ETO_OPAQUE | ETO_CLIPPED,
                      &text_box, "Hi", TEST_TEXT_DRAW_LENGTH, NULL),
          "gdi32: ExtTextOutA draws ANSI text");

    int ink_pixels = 0;
    for (int i = 0; i < TEST_DIB_SIDE * TEST_DIB_SIDE; i++) {
        if ((pixels[i] & TEST_PIXEL_RGB_MASK) != TEST_PIXEL_WHITE) {
            ink_pixels++;
        }
    }

    check(ink_pixels > 0, "gdi32: ExtTextOutA rendered visible glyph pixels");
}

static void test_gdi_drawing_helpers(void)
{
    HDC memory_dc = CreateCompatibleDC(NULL);
    check(memory_dc != NULL, "gdi32: CreateCompatibleDC");

    if (!memory_dc) {
        return;
    }

    DWORD *pixels = NULL;
    HBITMAP dib = create_test_dib(memory_dc, -TEST_DIB_SIDE, &pixels);
    check(dib != NULL && pixels != NULL, "gdi32: CreateDIBSection 64x64");

    if (dib && pixels) {
        HGDIOBJ previous_bitmap = SelectObject(memory_dc, dib);
        test_gdi_window_origin(memory_dc);
        test_gdi_rop2(memory_dc);
        test_gdi_hatch_brush(memory_dc, pixels);
        test_gdi_bottom_up_hatch(memory_dc);
        test_gdi_bottom_up_polygon_outline(memory_dc);
        test_gdi_text_extents(memory_dc);
        test_gdi_ext_text_out(memory_dc, pixels);
        SelectObject(memory_dc, previous_bitmap);
        DeleteObject(dib);
    }

    DeleteDC(memory_dc);
}

static WORD g_accel_seen_command = 0;
static WORD g_accel_seen_high_word = 0;
static int g_subclass_trace[TEST_SUBCLASS_TRACE_CAPACITY];
static int g_subclass_trace_length = 0;
static HRGN g_erase_delete_region = NULL;
static int g_erase_return_zero = 0;
static int g_capture_erase_clip = 0;
static RECT g_captured_erase_clip = {0, 0, 0, 0};
static WNDPROC g_wrapper_previous_proc = NULL;

typedef LRESULT(CALLBACK *test_subclass_proc_fn)(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);
typedef BOOL(WINAPI *set_window_subclass_fn)(HWND, test_subclass_proc_fn, UINT_PTR, DWORD_PTR);
typedef BOOL(WINAPI *get_window_subclass_fn)(HWND, test_subclass_proc_fn, UINT_PTR, DWORD_PTR *);
typedef BOOL(WINAPI *remove_window_subclass_fn)(HWND, test_subclass_proc_fn, UINT_PTR);
typedef LRESULT(WINAPI *def_subclass_proc_fn)(HWND, UINT, WPARAM, LPARAM);

static def_subclass_proc_fn g_def_subclass_proc = NULL;
static remove_window_subclass_fn g_remove_window_subclass = NULL;

static void subclass_trace_append(int value)
{
    if (g_subclass_trace_length < ARRAYSIZE(g_subclass_trace)) {
        g_subclass_trace[g_subclass_trace_length++] = value;
    }
}

static LRESULT CALLBACK test_host_window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
{
    if (message == WM_COMMAND) {
        g_accel_seen_command = LOWORD(wparam);
        g_accel_seen_high_word = HIWORD(wparam);
        return 0;
    }

    if (message == WM_ERASEBKGND) {
        if (g_capture_erase_clip) {
            GetClipBox((HDC)wparam, &g_captured_erase_clip);
            g_capture_erase_clip = 0;
        }

        if (g_erase_delete_region) {
            DeleteObject(g_erase_delete_region);
            g_erase_delete_region = NULL;
            return 1;
        }

        if (g_erase_return_zero) {
            return 0;
        }
    }

    if (message == TEST_SUBCLASS_MSG) {
        subclass_trace_append(TEST_SUBCLASS_BASE_RESULT);
        return TEST_SUBCLASS_BASE_RESULT;
    }

    return DefWindowProcW(hwnd, message, wparam, lparam);
}

static LRESULT CALLBACK test_subclass_one(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam,
                                          UINT_PTR subclass_id, DWORD_PTR ref_data)
{
    if (message == TEST_SUBCLASS_MSG) {
        subclass_trace_append((int)subclass_id);

        if (wparam == 1 && g_remove_window_subclass) {
            g_remove_window_subclass(hwnd, test_subclass_one, subclass_id);
        }

        return g_def_subclass_proc(hwnd, message, wparam, lparam) + (LRESULT)ref_data;
    }

    return g_def_subclass_proc(hwnd, message, wparam, lparam);
}

static LRESULT CALLBACK test_subclass_two(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam,
                                          UINT_PTR subclass_id, DWORD_PTR ref_data)
{
    if (message == TEST_SUBCLASS_MSG) {
        subclass_trace_append((int)subclass_id);
        return g_def_subclass_proc(hwnd, message, wparam, lparam) + (LRESULT)ref_data;
    }

    return g_def_subclass_proc(hwnd, message, wparam, lparam);
}

static LRESULT CALLBACK test_outer_wrapper_proc(HWND hwnd, UINT message, WPARAM wparam,
                                                LPARAM lparam)
{
    if (message == TEST_SUBCLASS_MSG) {
        return CallWindowProcW(g_wrapper_previous_proc, hwnd, message, wparam, lparam) +
               TEST_WRAPPER_BONUS;
    }

    return CallWindowProcW(g_wrapper_previous_proc, hwnd, message, wparam, lparam);
}

static void test_user32_char_lower(void)
{
    check(IsCharLowerW(L'a') == TRUE && IsCharLowerW(L'z') == TRUE && IsCharLowerW(L'A') == FALSE &&
              IsCharLowerW(L'5') == FALSE,
          "user32: IsCharLowerW classifies characters");
    check(IsCharLowerA('a') == TRUE && IsCharLowerA('A') == FALSE &&
              IsCharLowerA((CHAR)TEST_CP1252_S_CARON) == TRUE &&
              IsCharLowerA((CHAR)TEST_CP1252_OE_LIGATURE) == TRUE &&
              IsCharLowerA((CHAR)TEST_CP1252_Z_CARON) == TRUE,
          "user32: IsCharLowerA classifies ASCII and CP1252 lowercase");
}

static void test_user32_dwp(HWND child_one, HWND child_two)
{
    HDWP dwp = BeginDeferWindowPos(2);
    check(dwp != NULL, "user32: BeginDeferWindowPos");

    if (!dwp || !child_one || !child_two) {
        return;
    }

    dwp = DeferWindowPos(dwp, child_one, NULL, TEST_DWP_CHILD1_X, TEST_DWP_CHILD1_Y,
                         TEST_DWP_CHILD1_WIDTH, TEST_DWP_CHILD1_HEIGHT, SWP_NOZORDER);
    dwp = DeferWindowPos(dwp, child_two, NULL, TEST_DWP_CHILD2_X, TEST_DWP_CHILD2_Y,
                         TEST_DWP_CHILD2_WIDTH, TEST_DWP_CHILD2_HEIGHT, SWP_NOZORDER);
    check(dwp != NULL && EndDeferWindowPos(dwp), "user32: DeferWindowPos + EndDeferWindowPos");

    RECT rect_one = {0};
    RECT rect_two = {0};
    GetWindowRect(child_one, &rect_one);
    GetWindowRect(child_two, &rect_two);
    check((rect_one.right - rect_one.left) == TEST_DWP_CHILD1_WIDTH &&
              (rect_one.bottom - rect_one.top) == TEST_DWP_CHILD1_HEIGHT &&
              (rect_two.right - rect_two.left) == TEST_DWP_CHILD2_WIDTH &&
              (rect_two.bottom - rect_two.top) == TEST_DWP_CHILD2_HEIGHT,
          "user32: EndDeferWindowPos applied child sizes");
}

static void test_user32_dwp_destroyed_child(HWND host)
{
    HWND doomed_child =
        CreateWindowExW(0, L"STATIC", L"T", WS_CHILD, 0, 0, TEST_CHILD_INITIAL_SIDE,
                        TEST_CHILD_INITIAL_SIDE, host, NULL, GetModuleHandleW(NULL), NULL);
    check(doomed_child != NULL, "user32: create temporary child for DWP destroy test");

    if (!doomed_child) {
        return;
    }

    HDWP doomed_dwp = BeginDeferWindowPos(1);
    check(doomed_dwp != NULL, "user32: BeginDeferWindowPos for destroyed child");

    if (doomed_dwp) {
        doomed_dwp = DeferWindowPos(doomed_dwp, doomed_child, NULL, 0, 0, TEST_DWP_CHILD1_WIDTH,
                                    TEST_DWP_CHILD1_HEIGHT, SWP_NOZORDER);
        DestroyWindow(doomed_child);
        check(doomed_dwp != NULL && !EndDeferWindowPos(doomed_dwp),
              "user32: EndDeferWindowPos returns 0 when a deferred window was destroyed");
    } else {
        DestroyWindow(doomed_child);
    }
}

static void test_user32_dwp_exit_process(void)
{
    STARTUPINFOA startup_info;
    PROCESS_INFORMATION process_info;
    memset(&startup_info, 0, sizeof startup_info);
    memset(&process_info, 0, sizeof process_info);
    startup_info.cb = sizeof startup_info;
    char command_line[] = "compattest.exe --dwp-exit";

    BOOL spawned = CreateProcessA(NULL, command_line, NULL, NULL, FALSE, 0, NULL, NULL,
                                  &startup_info, &process_info);
    check(spawned != FALSE, "user32: spawn --dwp-exit child");

    if (spawned) {
        DWORD wait_status = WaitForSingleObject(process_info.hProcess, TEST_DWP_EXIT_WAIT_MS);
        DWORD exit_code = 1;
        GetExitCodeProcess(process_info.hProcess, &exit_code);
        check(wait_status == WAIT_OBJECT_0 && exit_code == 0,
              "user32: --dwp-exit child exited cleanly during EndDeferWindowPos");
        CloseHandle(process_info.hThread);
        CloseHandle(process_info.hProcess);
    }
}

static void test_user32_scroll_window(HWND host, HWND child_one)
{
    if (!child_one) {
        return;
    }

    RECT before_scroll = {0};
    RECT after_scroll = {0};
    GetWindowRect(child_one, &before_scroll);
    check(ScrollWindow(host, TEST_SCROLL_DX, TEST_SCROLL_DY, NULL, NULL),
          "user32: ScrollWindow shifts children");
    GetWindowRect(child_one, &after_scroll);
    check(after_scroll.left == before_scroll.left + TEST_SCROLL_DX &&
              after_scroll.top == before_scroll.top + TEST_SCROLL_DY,
          "user32: ScrollWindow moved child origin");
}

static void test_user32_update_region(HWND host)
{
    HRGN update_region = CreateRectRgn(0, 0, 0, 0);
    int region_kind = GetUpdateRgn(host, update_region, FALSE);
    RECT update_box = {0};
    GetRgnBox(update_region, &update_box);
    check(region_kind == SIMPLEREGION && update_box.right > update_box.left &&
              update_box.bottom > update_box.top,
          "user32: GetUpdateRgn returns non-empty SIMPLEREGION after scroll");
    DeleteObject(update_region);

    InvalidateRect(host, NULL, TRUE);
    HRGN doomed_region = CreateRectRgn(0, 0, 0, 0);
    g_erase_delete_region = doomed_region;
    check(GetUpdateRgn(host, doomed_region, TRUE) == ERROR && g_erase_delete_region == NULL,
          "user32: GetUpdateRgn handles region deleted during WM_ERASEBKGND");
}

static void test_user32_update_region_erase_clip(HWND host)
{
    /* When WM_ERASEBKGND returns 0, BeginPaint must still see fErase != 0 and DC must be clipped.
     */
    ValidateRect(host, NULL);
    RECT partial_invalid = {0, 0, TEST_ERASE_INVALID_SIZE, TEST_ERASE_INVALID_SIZE};
    InvalidateRect(host, &partial_invalid, TRUE);
    HRGN keep_region = CreateRectRgn(0, 0, 0, 0);
    memset(&g_captured_erase_clip, 0, sizeof g_captured_erase_clip);
    g_capture_erase_clip = 1;
    g_erase_return_zero = 1;

    check(GetUpdateRgn(host, keep_region, TRUE) == SIMPLEREGION,
          "user32: GetUpdateRgn returns SIMPLEREGION when WM_ERASEBKGND returns 0");
    g_erase_return_zero = 0;
    check(g_capture_erase_clip == 0 && g_captured_erase_clip.left == 0 &&
              g_captured_erase_clip.top == 0 &&
              g_captured_erase_clip.right == TEST_ERASE_INVALID_SIZE &&
              g_captured_erase_clip.bottom == TEST_ERASE_INVALID_SIZE,
          "user32: GetUpdateRgn clips WM_ERASEBKGND DC to invalid rectangle");

    PAINTSTRUCT paint_state;
    memset(&paint_state, 0, sizeof paint_state);
    HDC paint_dc = BeginPaint(host, &paint_state);
    check(paint_dc != NULL && paint_state.fErase != 0,
          "user32: BeginPaint still reports fErase=1 when GetUpdateRgn erase returned 0");

    if (paint_dc) {
        EndPaint(host, &paint_state);
    }

    DeleteObject(keep_region);
}

static void test_user32_scrollbar_info(HWND host)
{
    SCROLLINFO scroll_info;
    memset(&scroll_info, 0, sizeof scroll_info);
    scroll_info.cbSize = sizeof scroll_info;
    scroll_info.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
    scroll_info.nMin = 0;
    scroll_info.nMax = TEST_SCROLL_MAX;
    scroll_info.nPage = TEST_SCROLL_PAGE;
    scroll_info.nPos = TEST_SCROLL_POSITION;
    SetScrollInfo(host, SB_VERT, &scroll_info, FALSE);

    SCROLLBARINFO bar_info;
    memset(&bar_info, 0, sizeof bar_info);
    bar_info.cbSize = sizeof bar_info;
    check(GetScrollBarInfo(host, OBJID_VSCROLL, &bar_info) && bar_info.dxyLineButton > 0 &&
              bar_info.xyThumbBottom > bar_info.xyThumbTop &&
              bar_info.rcScrollBar.right > bar_info.rcScrollBar.left,
          "user32: GetScrollBarInfo fills rect and thumb bounds");
}

static void test_user32_scrollbar_control(HWND host, HINSTANCE instance)
{
    /* OBJID_CLIENT horizontal scroll bar control with page == 0. */
    HWND horizontal_scroll_bar = CreateWindowExW(
        0, L"SCROLLBAR", L"", WS_CHILD | WS_VISIBLE | SBS_HORZ, 0, 0, TEST_SCROLLBAR_CONTROL_WIDTH,
        TEST_SCROLLBAR_CONTROL_HEIGHT, host, NULL, instance, NULL);
    check(horizontal_scroll_bar != NULL, "user32: create horizontal SCROLLBAR control");

    if (!horizontal_scroll_bar) {
        return;
    }

    SetScrollRange(horizontal_scroll_bar, SB_CTL, 0, TEST_SCROLL_MAX, FALSE);
    SetScrollPos(horizontal_scroll_bar, SB_CTL, TEST_SCROLLBAR_POS_LOW, FALSE);

    SCROLLBARINFO low_info;
    memset(&low_info, 0, sizeof low_info);
    low_info.cbSize = sizeof low_info;
    BOOL low_ok = GetScrollBarInfo(horizontal_scroll_bar, OBJID_CLIENT, &low_info);

    SetScrollPos(horizontal_scroll_bar, SB_CTL, TEST_SCROLLBAR_POS_HIGH, FALSE);
    SCROLLBARINFO high_info;
    memset(&high_info, 0, sizeof high_info);
    high_info.cbSize = sizeof high_info;
    BOOL high_ok = GetScrollBarInfo(horizontal_scroll_bar, OBJID_CLIENT, &high_info);

    check(low_ok && high_ok &&
              (low_info.rcScrollBar.right - low_info.rcScrollBar.left) ==
                  TEST_SCROLLBAR_CONTROL_WIDTH &&
              (low_info.rcScrollBar.bottom - low_info.rcScrollBar.top) ==
                  TEST_SCROLLBAR_CONTROL_HEIGHT &&
              high_info.xyThumbTop > low_info.xyThumbTop,
          "user32: GetScrollBarInfo OBJID_CLIENT uses control rect and moves thumb with page=0");

    DestroyWindow(horizontal_scroll_bar);
}

static void test_user32_tooltip_class(HWND host, HINSTANCE instance)
{
    HWND tooltip_hwnd =
        CreateWindowExW(0, L"tooltips_class32", L"", WS_POPUP, 0, 0, TEST_CHILD_INITIAL_SIDE,
                        TEST_CHILD_INITIAL_SIDE, host, NULL, instance, NULL);
    check(tooltip_hwnd != NULL, "user32: tooltips_class32 window created");

    if (tooltip_hwnd) {
        DestroyWindow(tooltip_hwnd);
    }
}

static void test_user32_accelerators(HWND host)
{
    ACCEL accel_entries[1];
    accel_entries[0].fVirt = FVIRTKEY | FCONTROL;
    accel_entries[0].key = 'S';
    accel_entries[0].cmd = TEST_ACCEL_COMMAND_SAVE;
    HACCEL accel = CreateAcceleratorTableW(accel_entries, 1);
    check(accel != NULL, "user32: CreateAcceleratorTableW");

    if (!accel) {
        return;
    }

    ACCEL copied[1];
    memset(copied, 0, sizeof copied);
    check(CopyAcceleratorTableW(accel, copied, 1) == 1 &&
              copied[0].cmd == TEST_ACCEL_COMMAND_SAVE && copied[0].key == 'S',
          "user32: CopyAcceleratorTableW round-trips entry");

    BYTE key_state[TEST_KEY_STATE_SIZE];
    memset(key_state, 0, sizeof key_state);
    key_state[VK_CONTROL] = TEST_KEY_DOWN;
    SetKeyboardState(key_state);

    g_accel_seen_command = 0;
    g_accel_seen_high_word = 0;
    MSG key_msg;
    memset(&key_msg, 0, sizeof key_msg);
    key_msg.hwnd = host;
    key_msg.message = WM_KEYDOWN;
    key_msg.wParam = 'S';
    check(TranslateAcceleratorW(host, accel, &key_msg) != 0 &&
              g_accel_seen_command == TEST_ACCEL_COMMAND_SAVE && g_accel_seen_high_word == 1,
          "user32: TranslateAcceleratorW dispatches Ctrl+S WM_COMMAND");

    memset(key_state, 0, sizeof key_state);
    SetKeyboardState(key_state);
    check(TranslateAcceleratorW(host, accel, &key_msg) == 0,
          "user32: TranslateAcceleratorW ignores unmodified S");

    check(DestroyAcceleratorTable(accel), "user32: DestroyAcceleratorTable");
    check(TranslateAcceleratorW(host, accel, &key_msg) == 0,
          "user32: destroyed accelerator table no longer translates");

    HACCEL accel_a = CreateAcceleratorTableA(accel_entries, 1);
    check(accel_a != NULL, "user32: CreateAcceleratorTableA");

    if (accel_a) {
        memset(key_state, 0, sizeof key_state);
        key_state[VK_CONTROL] = TEST_KEY_DOWN;
        SetKeyboardState(key_state);
        g_accel_seen_command = 0;

        check(TranslateAcceleratorA(host, accel_a, &key_msg) != 0 &&
                  g_accel_seen_command == TEST_ACCEL_COMMAND_SAVE,
              "user32: TranslateAcceleratorA dispatches Ctrl+S WM_COMMAND");

        memset(key_state, 0, sizeof key_state);
        SetKeyboardState(key_state);
        DestroyAcceleratorTable(accel_a);
    }
}

typedef struct CrossThreadSubclassArgs {
    HWND host;
    set_window_subclass_fn set_subclass;
    get_window_subclass_fn get_subclass;
    remove_window_subclass_fn remove_subclass;
    int all_rejected;
} CrossThreadSubclassArgs;

static DWORD WINAPI cross_thread_subclass_worker(LPVOID parameter)
{
    CrossThreadSubclassArgs *args = (CrossThreadSubclassArgs *)parameter;
    DWORD_PTR fetched = 0;
    BOOL set_ok = args->set_subclass(args->host, test_subclass_two, TEST_SUBCLASS_ID_TWO,
                                     TEST_SUBCLASS_REF_TWO);
    BOOL get_ok = args->get_subclass(args->host, test_subclass_one, TEST_SUBCLASS_ID_ONE, &fetched);
    BOOL remove_ok = args->remove_subclass(args->host, test_subclass_one, TEST_SUBCLASS_ID_ONE);
    args->all_rejected = (!set_ok && !get_ok && !remove_ok);
    return 0;
}

static LRESULT CALLBACK dwp_exit_child_wndproc(HWND hwnd, UINT message, WPARAM wparam,
                                               LPARAM lparam)
{
    if (message == WM_SIZE) {
        ExitProcess(0);
    }

    return DefWindowProcW(hwnd, message, wparam, lparam);
}

static int run_dwp_exit_mode(void)
{
    WNDCLASSW window_class;
    memset(&window_class, 0, sizeof window_class);
    window_class.lpfnWndProc = dwp_exit_child_wndproc;
    window_class.hInstance = GetModuleHandleW(NULL);
    window_class.lpszClassName = L"PetraDwpExitChild";
    RegisterClassW(&window_class);

    HWND host = CreateWindowExW(0, L"STATIC", L"DwpHost", WS_OVERLAPPEDWINDOW, TEST_HOST_X,
                                TEST_HOST_Y, TEST_HOST_WIDTH, TEST_HOST_HEIGHT, NULL, NULL,
                                window_class.hInstance, NULL);
    HWND child = CreateWindowExW(0, window_class.lpszClassName, L"C", WS_CHILD | WS_VISIBLE, 0, 0,
                                 TEST_CHILD_INITIAL_SIDE, TEST_CHILD_INITIAL_SIDE, host, NULL,
                                 window_class.hInstance, NULL);

    HDWP dwp = BeginDeferWindowPos(1);
    if (dwp && child) {
        dwp = DeferWindowPos(dwp, child, NULL, TEST_DWP_CHILD1_X, TEST_DWP_CHILD1_Y,
                             TEST_DWP_CHILD1_WIDTH, TEST_DWP_CHILD1_HEIGHT, SWP_NOZORDER);
        if (dwp) {
            EndDeferWindowPos(dwp);
        }
    }

    return 1;
}

static void test_comctl32_subclass_cross_thread(HWND host, set_window_subclass_fn set_subclass,
                                                get_window_subclass_fn get_subclass,
                                                remove_window_subclass_fn remove_subclass)
{
    static CrossThreadSubclassArgs thread_args;
    thread_args.host = host;
    thread_args.set_subclass = set_subclass;
    thread_args.get_subclass = get_subclass;
    thread_args.remove_subclass = remove_subclass;
    thread_args.all_rejected = 0;

    HANDLE worker = CreateThread(NULL, 0, cross_thread_subclass_worker, &thread_args, 0, NULL);
    DWORD wait_status = WAIT_FAILED;

    if (worker) {
        wait_status = WaitForSingleObject(worker, TEST_SUBCLASS_THREAD_WAIT_MS);
        CloseHandle(worker);
    }

    check(wait_status == WAIT_OBJECT_0 && thread_args.all_rejected != 0,
          "comctl32: cross-thread Set/Get/RemoveWindowSubclass rejected");
}

static void test_comctl32_subclass_outer_wrapper(HWND host, set_window_subclass_fn set_subclass,
                                                 remove_window_subclass_fn remove_subclass)
{
    /* Removing last subclass while another WndProc sits above master must keep chaining. */
    check(set_subclass(host, test_subclass_one, TEST_SUBCLASS_ID_ONE, TEST_SUBCLASS_REF_ONE),
          "comctl32: SetWindowSubclass before outer WndProc wrap");

    g_wrapper_previous_proc =
        (WNDPROC)SetWindowLongPtrW(host, GWLP_WNDPROC, (LONG_PTR)test_outer_wrapper_proc);
    check(remove_subclass(host, test_subclass_one, TEST_SUBCLASS_ID_ONE),
          "comctl32: RemoveWindowSubclass under outer WndProc");

    LRESULT wrapped_result = SendMessageW(host, TEST_SUBCLASS_MSG, 0, 0);
    check(wrapped_result == (LRESULT)(TEST_SUBCLASS_BASE_RESULT + TEST_WRAPPER_BONUS),
          "comctl32: outer WndProc still reaches original WndProc after last subclass removed");

    SetWindowLongPtrW(host, GWLP_WNDPROC, (LONG_PTR)g_wrapper_previous_proc);
    SendMessageW(host, TEST_SUBCLASS_MSG, 0, 0);
}

static void test_comctl32_subclassing(HWND host)
{
    HMODULE comctl_module = LoadLibraryA("comctl32.dll");
    set_window_subclass_fn set_subclass =
        comctl_module ? (set_window_subclass_fn)GetProcAddress(
                            comctl_module, MAKEINTRESOURCEA(TEST_ORDINAL_SET_SUBCLASS))
                      : NULL;
    get_window_subclass_fn get_subclass =
        comctl_module ? (get_window_subclass_fn)GetProcAddress(
                            comctl_module, MAKEINTRESOURCEA(TEST_ORDINAL_GET_SUBCLASS))
                      : NULL;
    g_remove_window_subclass =
        comctl_module ? (remove_window_subclass_fn)GetProcAddress(
                            comctl_module, MAKEINTRESOURCEA(TEST_ORDINAL_REMOVE_SUBCLASS))
                      : NULL;
    g_def_subclass_proc = comctl_module
                              ? (def_subclass_proc_fn)GetProcAddress(
                                    comctl_module, MAKEINTRESOURCEA(TEST_ORDINAL_DEF_SUBCLASS))
                              : NULL;
    check(set_subclass && get_subclass && g_remove_window_subclass && g_def_subclass_proc,
          "comctl32: ring-3 subclassing ordinals #410..#413 resolved");

    if (set_subclass && get_subclass && g_remove_window_subclass && g_def_subclass_proc) {
        check(set_subclass(host, test_subclass_one, TEST_SUBCLASS_ID_ONE, TEST_SUBCLASS_REF_ONE),
              "comctl32: SetWindowSubclass first");
        check(set_subclass(host, test_subclass_two, TEST_SUBCLASS_ID_TWO, TEST_SUBCLASS_REF_TWO),
              "comctl32: SetWindowSubclass second");

        DWORD_PTR fetched_ref = 0;
        check(get_subclass(host, test_subclass_one, TEST_SUBCLASS_ID_ONE, &fetched_ref) &&
                  fetched_ref == TEST_SUBCLASS_REF_ONE,
              "comctl32: GetWindowSubclass reads ref data");

        check(set_subclass(host, test_subclass_one, TEST_SUBCLASS_ID_ONE,
                           TEST_SUBCLASS_REF_UPDATED) &&
                  get_subclass(host, test_subclass_one, TEST_SUBCLASS_ID_ONE, &fetched_ref) &&
                  fetched_ref == TEST_SUBCLASS_REF_UPDATED,
              "comctl32: SetWindowSubclass updates existing ref data in place");

        g_subclass_trace_length = 0;
        LRESULT chain_sum = SendMessageW(host, TEST_SUBCLASS_MSG, 0, 0);
        check(chain_sum == (LRESULT)(TEST_SUBCLASS_BASE_RESULT + TEST_SUBCLASS_REF_UPDATED +
                                     TEST_SUBCLASS_REF_TWO) &&
                  g_subclass_trace_length == TEST_SUBCLASS_FULL_CHAIN_LENGTH &&
                  g_subclass_trace[0] == TEST_SUBCLASS_ID_TWO &&
                  g_subclass_trace[1] == TEST_SUBCLASS_ID_ONE &&
                  g_subclass_trace[2] == TEST_SUBCLASS_BASE_RESULT,
              "comctl32: DefSubclassProc invokes chain in LIFO order");

        test_comctl32_subclass_cross_thread(host, set_subclass, get_subclass,
                                            g_remove_window_subclass);

        /* Self-removal of subclass_one during dispatch, then verify only subclass_two remains. */
        g_subclass_trace_length = 0;
        SendMessageW(host, TEST_SUBCLASS_MSG, 1, 0);
        check(!get_subclass(host, test_subclass_one, TEST_SUBCLASS_ID_ONE, &fetched_ref),
              "comctl32: re-entrant RemoveWindowSubclass detaches entry");

        g_subclass_trace_length = 0;
        LRESULT remaining_sum = SendMessageW(host, TEST_SUBCLASS_MSG, 0, 0);
        check(remaining_sum == (LRESULT)(TEST_SUBCLASS_BASE_RESULT + TEST_SUBCLASS_REF_TWO) &&
                  g_subclass_trace_length == TEST_SUBCLASS_REMAINING_CHAIN_LENGTH &&
                  g_subclass_trace[0] == TEST_SUBCLASS_ID_TWO &&
                  g_subclass_trace[1] == TEST_SUBCLASS_BASE_RESULT,
              "comctl32: remaining subclass still chains to original WndProc");

        check(g_remove_window_subclass(host, test_subclass_two, TEST_SUBCLASS_ID_TWO) &&
                  !get_subclass(host, test_subclass_two, TEST_SUBCLASS_ID_TWO, &fetched_ref),
              "comctl32: RemoveWindowSubclass detaches final entry");

        test_comctl32_subclass_outer_wrapper(host, set_subclass, g_remove_window_subclass);
    }

    if (comctl_module) {
        FreeLibrary(comctl_module);
    }
}

static void test_user32_window_and_subclass(void)
{
    test_user32_char_lower();

    WNDCLASSW window_class;
    memset(&window_class, 0, sizeof window_class);
    window_class.lpfnWndProc = test_host_window_proc;
    window_class.hInstance = GetModuleHandleW(NULL);
    window_class.lpszClassName = L"PetraCompatHost";
    RegisterClassW(&window_class);

    HWND host = CreateWindowExW(
        0, window_class.lpszClassName, L"Host", WS_OVERLAPPEDWINDOW | WS_VSCROLL, TEST_HOST_X,
        TEST_HOST_Y, TEST_HOST_WIDTH, TEST_HOST_HEIGHT, NULL, NULL, window_class.hInstance, NULL);
    check(host != NULL, "user32: create host window for DWP/scroll/accel/subclass");

    if (!host) {
        return;
    }

    HWND child_one =
        CreateWindowExW(0, L"STATIC", L"C1", WS_CHILD | WS_VISIBLE, 0, 0, TEST_CHILD_INITIAL_SIDE,
                        TEST_CHILD_INITIAL_SIDE, host, NULL, window_class.hInstance, NULL);
    HWND child_two =
        CreateWindowExW(0, L"STATIC", L"C2", WS_CHILD | WS_VISIBLE, 0, 0, TEST_CHILD_INITIAL_SIDE,
                        TEST_CHILD_INITIAL_SIDE, host, NULL, window_class.hInstance, NULL);
    check(child_one != NULL && child_two != NULL, "user32: create child windows");

    test_user32_dwp(child_one, child_two);
    test_user32_dwp_destroyed_child(host);
    test_user32_dwp_exit_process();
    test_user32_scroll_window(host, child_one);
    test_user32_update_region(host);
    test_user32_update_region_erase_clip(host);
    test_user32_scrollbar_info(host);
    test_user32_scrollbar_control(host, window_class.hInstance);
    test_user32_tooltip_class(host, window_class.hInstance);
    test_user32_accelerators(host);
    test_comctl32_subclassing(host);
    DestroyWindow(host);
}

static void test_comctl32_failure_stubs(void)
{
    HMODULE comctl_module = LoadLibraryA("comctl32.dll");
    if (!comctl_module) {
        return;
    }

    typedef BOOL(WINAPI * image_list_remove_fn)(void *, int);
    typedef BOOL(WINAPI * image_list_set_icon_size_fn)(void *, int, int);
    typedef HICON(WINAPI * image_list_get_icon_fn)(void *, int, UINT);
    typedef BOOL(WINAPI * image_list_get_info_fn)(void *, int, void *);
    typedef HRESULT(WINAPI * load_icon_scaled_fn)(HINSTANCE, PCWSTR, int, int, HICON *);

    image_list_remove_fn image_list_remove =
        (image_list_remove_fn)GetProcAddress(comctl_module, "ImageList_Remove");
    image_list_set_icon_size_fn image_list_set_icon_size =
        (image_list_set_icon_size_fn)GetProcAddress(comctl_module, "ImageList_SetIconSize");
    image_list_get_icon_fn image_list_get_icon =
        (image_list_get_icon_fn)GetProcAddress(comctl_module, "ImageList_GetIcon");
    image_list_get_info_fn image_list_get_info =
        (image_list_get_info_fn)GetProcAddress(comctl_module, "ImageList_GetImageInfo");
    load_icon_scaled_fn load_icon_scaled = (load_icon_scaled_fn)GetProcAddress(
        comctl_module, MAKEINTRESOURCEA(TEST_ORDINAL_LOAD_ICON_SCALED));

    check(image_list_remove && !image_list_remove(NULL, 0) &&
              GetLastError() == ERROR_CALL_NOT_IMPLEMENTED,
          "stub-fail: ImageList_Remove fails with ERROR_CALL_NOT_IMPLEMENTED");
    check(image_list_set_icon_size &&
              !image_list_set_icon_size(NULL, TEST_ICON_SIZE, TEST_ICON_SIZE) &&
              GetLastError() == ERROR_CALL_NOT_IMPLEMENTED,
          "stub-fail: ImageList_SetIconSize fails");
    check(image_list_get_icon && image_list_get_icon(NULL, 0, 0) == NULL &&
              GetLastError() == ERROR_CALL_NOT_IMPLEMENTED,
          "stub-fail: ImageList_GetIcon fails");
    BYTE info_buffer[TEST_STUB_INFO_BYTES] = {0};
    check(image_list_get_info && !image_list_get_info(NULL, 0, info_buffer) &&
              GetLastError() == ERROR_CALL_NOT_IMPLEMENTED,
          "stub-fail: ImageList_GetImageInfo fails");
    HICON out_icon = NULL;
    check(load_icon_scaled && load_icon_scaled(NULL, L"IDI_TEST", TEST_ICON_SIZE, TEST_ICON_SIZE,
                                               &out_icon) == E_NOTIMPL,
          "stub-fail: comctl32!#381 returns E_NOTIMPL");
    FreeLibrary(comctl_module);
}

static void test_user32_failure_stubs(void)
{
    SetLastError(0);
    check(!AppendMenuA(NULL, 0, 0, "Item") && GetLastError() == ERROR_CALL_NOT_IMPLEMENTED,
          "stub-fail: AppendMenuA fails");
    WCHAR menu_text[TEST_MENU_TEXT_CHARS] = {0};
    SetLastError(0);
    check(GetMenuStringW(NULL, 0, menu_text, ARRAYSIZE(menu_text), MF_BYPOSITION) == 0 &&
              GetLastError() == ERROR_CALL_NOT_IMPLEMENTED,
          "stub-fail: GetMenuStringW fails");
    MENUBARINFO menu_bar_info;
    memset(&menu_bar_info, 0, sizeof menu_bar_info);
    menu_bar_info.cbSize = sizeof menu_bar_info;
    SetLastError(0);
    check(!GetMenuBarInfo(NULL, OBJID_MENU, 0, &menu_bar_info) &&
              GetLastError() == ERROR_CALL_NOT_IMPLEMENTED,
          "stub-fail: GetMenuBarInfo fails");
    SetLastError(0);
    check(!LockWindowUpdate(NULL) && GetLastError() == ERROR_CALL_NOT_IMPLEMENTED,
          "stub-fail: LockWindowUpdate fails");
    SetLastError(0);
    mouse_event(0, 0, 0, 0, 0);
    check(GetLastError() == ERROR_CALL_NOT_IMPLEMENTED,
          "stub-fail: mouse_event sets ERROR_CALL_NOT_IMPLEMENTED");
}

static void test_uxtheme_failure_stubs(void)
{
    HMODULE uxtheme_module = LoadLibraryA("uxtheme.dll");
    if (!uxtheme_module) {
        return;
    }

    typedef HANDLE(WINAPI * begin_animation_fn)(HWND, HDC, const RECT *, int, void *, void *, HDC *,
                                                HDC *);
    typedef HRESULT(WINAPI * end_animation_fn)(HANDLE, BOOL);
    typedef BOOL(WINAPI * render_animation_fn)(HWND, HDC);
    typedef HRESULT(WINAPI * stop_animation_fn)(HWND);
    typedef HRESULT(WINAPI * draw_parent_background_fn)(HWND, HDC, const RECT *);

    begin_animation_fn begin_animation =
        (begin_animation_fn)GetProcAddress(uxtheme_module, "BeginBufferedAnimation");
    end_animation_fn end_animation =
        (end_animation_fn)GetProcAddress(uxtheme_module, "EndBufferedAnimation");
    render_animation_fn render_animation =
        (render_animation_fn)GetProcAddress(uxtheme_module, "BufferedPaintRenderAnimation");
    stop_animation_fn stop_animation =
        (stop_animation_fn)GetProcAddress(uxtheme_module, "BufferedPaintStopAllAnimations");
    draw_parent_background_fn draw_parent_background =
        (draw_parent_background_fn)GetProcAddress(uxtheme_module, "DrawThemeParentBackground");

    check(begin_animation && begin_animation(NULL, NULL, NULL, 0, NULL, NULL, NULL, NULL) == NULL,
          "stub-fail: BeginBufferedAnimation fails");
    check(end_animation && end_animation(NULL, FALSE) == E_NOTIMPL,
          "stub-fail: EndBufferedAnimation returns E_NOTIMPL");
    check(render_animation && !render_animation(NULL, NULL),
          "stub-fail: BufferedPaintRenderAnimation fails");
    check(stop_animation && stop_animation(NULL) == E_NOTIMPL,
          "stub-fail: BufferedPaintStopAllAnimations returns E_NOTIMPL");
    check(draw_parent_background && draw_parent_background(NULL, NULL, NULL) == E_NOTIMPL,
          "stub-fail: DrawThemeParentBackground returns E_NOTIMPL");
    FreeLibrary(uxtheme_module);
}

static void test_imm32_failure_stubs(void)
{
    HMODULE imm32_module = LoadLibraryA("imm32.dll");
    if (!imm32_module) {
        return;
    }

    typedef BOOL(WINAPI * imm_set_composition_fn)(HANDLE, DWORD, const void *, DWORD, const void *,
                                                  DWORD);
    typedef LRESULT(WINAPI * imm_escape_fn)(HKL, HANDLE, UINT, void *);
    imm_set_composition_fn imm_set_composition =
        (imm_set_composition_fn)GetProcAddress(imm32_module, "ImmSetCompositionStringW");
    imm_escape_fn imm_escape = (imm_escape_fn)GetProcAddress(imm32_module, "ImmEscapeW");
    check(imm_set_composition && !imm_set_composition(NULL, 0, NULL, 0, NULL, 0),
          "stub-fail: ImmSetCompositionStringW fails");
    check(imm_escape && imm_escape(NULL, NULL, 0, NULL) == 0, "stub-fail: ImmEscapeW fails");
    FreeLibrary(imm32_module);
}

static void test_kernel32_failure_stubs(void)
{
    HMODULE kernel32_module = GetModuleHandleA("kernel32.dll");
    if (!kernel32_module) {
        return;
    }

    typedef HANDLE(WINAPI * find_first_stream_fn)(LPCWSTR, int, void *, DWORD);
    typedef HRESULT(WINAPI * get_restart_fn)(HANDLE, PWSTR, PDWORD, PDWORD);
    typedef HRESULT(WINAPI * unregister_restart_fn)(void);
    find_first_stream_fn find_stream =
        (find_first_stream_fn)GetProcAddress(kernel32_module, "FindFirstStreamW");
    get_restart_fn get_restart =
        (get_restart_fn)GetProcAddress(kernel32_module, "GetApplicationRestartSettings");
    unregister_restart_fn unregister_restart =
        (unregister_restart_fn)GetProcAddress(kernel32_module, "UnregisterApplicationRestart");

    BYTE stream_buffer[TEST_STUB_INFO_BYTES] = {0};
    SetLastError(0);
    check(find_stream && find_stream(L"C:\\Temp", 0, stream_buffer, 0) == INVALID_HANDLE_VALUE &&
              GetLastError() == ERROR_CALL_NOT_IMPLEMENTED,
          "stub-fail: FindFirstStreamW returns INVALID_HANDLE_VALUE");
    DWORD chars = 0;
    DWORD flags = 0;
    check(get_restart && get_restart(GetCurrentProcess(), NULL, &chars, &flags) == E_NOTIMPL,
          "stub-fail: GetApplicationRestartSettings returns E_NOTIMPL");
    check(unregister_restart && unregister_restart() == E_NOTIMPL,
          "stub-fail: UnregisterApplicationRestart returns E_NOTIMPL");
}

static void test_dwmapi_failure_stubs(void)
{
    HMODULE dwmapi_module = LoadLibraryA("dwmapi.dll");
    if (!dwmapi_module) {
        return;
    }

    typedef HRESULT(WINAPI * dwm_color_fn)(DWORD *, BOOL *);
    dwm_color_fn dwm_color = (dwm_color_fn)GetProcAddress(dwmapi_module, "DwmGetColorizationColor");
    DWORD color = 0;
    BOOL opaque = FALSE;
    check(dwm_color && dwm_color(&color, &opaque) == E_NOTIMPL,
          "stub-fail: DwmGetColorizationColor returns E_NOTIMPL");
    FreeLibrary(dwmapi_module);
}

static void test_comdlg32_failure_stubs(void)
{
    HMODULE comdlg32_module = LoadLibraryA("comdlg32.dll");
    if (!comdlg32_module) {
        return;
    }

    typedef BOOL(WINAPI * print_dialog_w_fn)(void *);
    print_dialog_w_fn print_dialog_w =
        (print_dialog_w_fn)GetProcAddress(comdlg32_module, "PrintDlgW");
    BYTE print_buffer[TEST_PRINT_DIALOG_BYTES] = {0};
    SetLastError(0);
    check(print_dialog_w && !print_dialog_w(print_buffer) &&
              GetLastError() == ERROR_CALL_NOT_IMPLEMENTED,
          "stub-fail: PrintDlgW fails");
    FreeLibrary(comdlg32_module);
}

static void test_documented_failure_stubs(void)
{
    test_comctl32_failure_stubs();
    test_user32_failure_stubs();
    test_uxtheme_failure_stubs();
    test_imm32_failure_stubs();
    test_kernel32_failure_stubs();
    test_dwmapi_failure_stubs();
    test_comdlg32_failure_stubs();
}

static void test_stub_logging(void)
{
    /* Call a shared stub (stub_one via RevertToSelf), a named placeholder
       (CreateJobObjectW), and real non-stub functions twice each so the
       harness can verify dmesg records exactly one stub line per (program,
       function) and zero false positives from real implementations. */
    (void)RevertToSelf();
    (void)RevertToSelf();
    BYTE sd[64];
    InitializeSecurityDescriptor(sd, SECURITY_DESCRIPTOR_REVISION);
    InitializeSecurityDescriptor(sd, SECURITY_DESCRIPTOR_REVISION);
    HANDLE hj1 = CreateJobObjectW(NULL, NULL);
    HANDLE hj2 = CreateJobObjectW(NULL, NULL);
    check(hj1 != NULL && hj2 != NULL, "stub-log: CreateJobObjectW returned handles");
    (void)IsDebuggerPresent();
    (void)IsDebuggerPresent();
    (void)AreFileApisANSI();
    (void)AreFileApisANSI();
}

int main(int argc, char **argv)
{
    if (argc >= 3 && strcmp(argv[1], "--child-hwnd") == 0) {
        return run_child_hwnd_mode(argv[2]);
    }

    if (argc >= 2 && strcmp(argv[1], "--dwp-exit") == 0) {
        return run_dwp_exit_mode();
    }

    if (argc >= 2 && strcmp(argv[1], "--fill-dmesg") == 0) {
        char pad[256];
        memset(pad, 'd', sizeof(pad) - 2);
        pad[sizeof(pad) - 2] = '\n';
        pad[sizeof(pad) - 1] = '\0';
        for (int i = 0; i < 140; i++) {
            OutputDebugStringA(pad);
        }
        return 0;
    }

    test_ntdll_and_pe();
    test_msvcrt_and_env();
    test_registry();
    test_valloc_tp_iocp();
    test_process_and_pipe();
    test_winsock2();
    test_gui_clipboard_controls();
    test_round2_compat();
    test_palemoon_compat();
    test_aseprite_compat();
    test_home_folders();
    test_filedlg_and_sockets();
    test_brave_compat();
    test_brave_stability_apis();
    test_custom_frame_and_input();
    test_reported_failures();
    test_ring3_helpers();
    test_vscode_conpty_and_watch();
    test_audit_regressions();
    test_pipe_net_gui_regressions();
    test_shlwapi_helpers();
    test_dbghelp_image_nt_header();
    test_wininet_crack_url();
    test_sensapi_network();
    test_nls_string_type_ex();
    test_shell32_create_directory();
    test_gdi_drawing_helpers();
    test_user32_window_and_subclass();
    test_documented_failure_stubs();
    test_stub_logging();
    dc_run_all(check);
    printf("compattest: timerqueue/dinput8/xaudio ok\n");

    if (g_fail) {
        printf("compattest: FAILED (%d checks)\n", g_fail);
        return 1;
    }

    printf("compattest: PASS\n");
    return 0;
}

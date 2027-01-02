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
#include "test_icon_resource.h"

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
        check(pTME(&tme) == 0 && GetLastError() == ERROR_INVALID_WINDOW_HANDLE,
              "comctl32!_TrackMouseEvent rejects NULL hwnd");

        memset(&tme, 0, sizeof tme);
        tme.cbSize = sizeof tme;
        tme.dwFlags = TME_QUERY;
        check(pTME(&tme) != 0, "comctl32!_TrackMouseEvent TME_QUERY");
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
    TEST_PRINT_DIALOG_BYTES = 128,
    TEST_PIXEL_RGB_MASK = 0x00FFFFFFu,
    TEST_PIXEL_RED = 0x00FF0000u,
    TEST_PIXEL_GREEN = 0x0000FF00u,
    TEST_PIXEL_WHITE = 0x00FFFFFFu,
    TEST_PIXEL_ALPHA_SHIFT = 24,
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

enum {
    TEST_RESOURCE_PE_FILE_SIZE = 0x1000,
    TEST_RESOURCE_FILE_OFFSET = 0x400,
    TEST_RESOURCE_RVA = 0x1000,
    TEST_RESOURCE_SIZE = 0x800,
    TEST_RESOURCE_IMAGE_SIZE = 0x2000,
    TEST_RESOURCE_SECTION_ALIGNMENT = 0x1000,
    TEST_RESOURCE_FILE_ALIGNMENT = 0x200,
    TEST_RESOURCE_PE_HEADER_OFFSET = 0x80,
    TEST_RESOURCE_OS_VERSION = 6,
    TEST_RESOURCE_ROOT_ENTRY_COUNT = 3,
    TEST_RESOURCE_BITMAP_ENTRY_COUNT = 3,
    TEST_RESOURCE_BITMAP_ID = 101,
    TEST_RESOURCE_BITMAP_V5_ID = 103,
    TEST_RESOURCE_BITMAP_BITFIELDS_ID = 104,
    TEST_RESOURCE_ICON_ID = 1,
    TEST_RESOURCE_GROUP_ICON_ID = 102,
    TEST_RESOURCE_MISSING_ID = 9999,
    TEST_RESOURCE_BITMAP_SIDE = 4,
    TEST_RESOURCE_BITMAP_HALF = 2,
    TEST_RESOURCE_BITMAP_STRIDE_24 = 12,
    TEST_RESOURCE_ICON_MASK_STRIDE = 4,
    TEST_RESOURCE_BIT_COUNT_8 = 8,
    TEST_RESOURCE_BITMAP_BIT_COUNT_24 = 24,
    TEST_RESOURCE_ICON_BIT_COUNT_32 = 32,
    TEST_RESOURCE_RGB24_BYTES = 3,
    TEST_RESOURCE_RED_BYTE_OFFSET = 2,
    TEST_RESOURCE_GRAY_CHANNEL = 0xC0,
    TEST_RESOURCE_CHANNEL_FULL = 0xFF,
    TEST_RESOURCE_YELLOW_PIXEL = 0x00FFFF00u,
    TEST_RESOURCE_BLACK_PIXEL = 0x00000000u,
    TEST_RESOURCE_V5_ALPHA_PIXEL = 0x80FF0000u,
    TEST_RESOURCE_BITFIELDS_OPAQUE_RED = 0xFFFF0000u,
    TEST_RESOURCE_RED_MASK = 0x00FF0000u,
    TEST_RESOURCE_GREEN_MASK = 0x0000FF00u,
    TEST_RESOURCE_BLUE_MASK = 0x000000FFu,
    TEST_RESOURCE_ALPHA_MASK = 0xFF000000u,
    TEST_RESOURCE_ICON_RIGHT_HALF_MASK = 0x30,
    TEST_RESOURCE_GROUP_ICON_TYPE = 1,
    TEST_RESOURCE_DIRECTORY_BITMAP_OFFSET = 0x380,
    TEST_RESOURCE_DIRECTORY_ICON_OFFSET = 0x040,
    TEST_RESOURCE_DIRECTORY_GROUP_OFFSET = 0x340,
    TEST_RESOURCE_NAME_MAINICON_OFFSET = 0x360,
    TEST_RESOURCE_LANGUAGE_BITMAP_OFFSET = 0x070,
    TEST_RESOURCE_LANGUAGE_BITMAP_V5_OFFSET = 0x3B0,
    TEST_RESOURCE_LANGUAGE_BITMAP_BITFIELDS_OFFSET = 0x3C8,
    TEST_RESOURCE_LANGUAGE_ICON_OFFSET = 0x088,
    TEST_RESOURCE_LANGUAGE_GROUP_OFFSET = 0x0A0,
    TEST_RESOURCE_DATA_BITMAP_OFFSET = 0x0B8,
    TEST_RESOURCE_DATA_BITMAP_V5_OFFSET = 0x3E0,
    TEST_RESOURCE_DATA_BITMAP_BITFIELDS_OFFSET = 0x3F0,
    TEST_RESOURCE_DATA_ICON_OFFSET = 0x0C8,
    TEST_RESOURCE_DATA_GROUP_OFFSET = 0x0D8,
    TEST_RESOURCE_PAYLOAD_BITMAP_OFFSET = 0x100,
    TEST_RESOURCE_PAYLOAD_ICON_OFFSET = 0x200,
    TEST_RESOURCE_PAYLOAD_GROUP_OFFSET = 0x300,
    TEST_RESOURCE_PAYLOAD_BITMAP_V5_OFFSET = 0x400,
    TEST_RESOURCE_PAYLOAD_BITMAP_BITFIELDS_OFFSET = 0x540,
    ICON_RESOURCE_VERSION = 0x00030000,
    EDGE_MIN_BLENDED_ALPHA = 0x7Fu,
    EDGE_GRAY8_VALUE = 0x80,
};

static const COLORREF TEST_COLOR_BLACK = RGB(0, 0, 0);
static const COLORREF TEST_COLOR_WHITE =
    RGB(TEST_COLOR_CHANNEL_MAX, TEST_COLOR_CHANNEL_MAX, TEST_COLOR_CHANNEL_MAX);
static const COLORREF TEST_COLOR_RED = RGB(TEST_COLOR_CHANNEL_MAX, 0, 0);
static const COLORREF TEST_COLOR_GREEN = RGB(0, TEST_COLOR_CHANNEL_MAX, 0);
static const COLORREF TEST_COLOR_BLUE = RGB(0, 0, TEST_COLOR_CHANNEL_MAX);
static const COLORREF TEST_COLOR_YELLOW = RGB(TEST_COLOR_CHANNEL_MAX, TEST_COLOR_CHANNEL_MAX, 0);
static const COLORREF TEST_COLOR_CYAN = RGB(0, TEST_COLOR_CHANNEL_MAX, TEST_COLOR_CHANNEL_MAX);

static const ULONGLONG TEST_RESOURCE_IMAGE_BASE = 0x110000000ull;
static const char TEST_RESOURCE_SECTION_NAME[] = ".rsrc";
static const WORD TEST_RIGHT_HALF_MASK_BITS[TEST_RESOURCE_BITMAP_SIDE] = {
    TEST_RESOURCE_ICON_RIGHT_HALF_MASK,
    TEST_RESOURCE_ICON_RIGHT_HALF_MASK,
    TEST_RESOURCE_ICON_RIGHT_HALF_MASK,
    TEST_RESOURCE_ICON_RIGHT_HALF_MASK,
};

static DWORD pixel_alpha(DWORD pixel)
{
    return (pixel >> TEST_PIXEL_ALPHA_SHIFT) & TEST_RESOURCE_CHANNEL_FULL;
}

static BOOL draw_icon_on_blue_canvas(HDC memory_dc, HBITMAP canvas, const RECT *canvas_rect,
                                     HICON icon, int side)
{
    SelectObject(memory_dc, canvas);
    HBRUSH blue_brush = CreateSolidBrush(TEST_COLOR_BLUE);
    FillRect(memory_dc, canvas_rect, blue_brush);
    DeleteObject(blue_brush);
    return icon != NULL && DrawIconEx(memory_dc, 0, 0, icon, side, side, 0, NULL, DI_NORMAL);
}

static HICON create_masked_icon(HBITMAP color_bitmap,
                                const WORD mask_bits[TEST_RESOURCE_BITMAP_SIDE])
{
    HBITMAP mask_bitmap =
        CreateBitmap(TEST_RESOURCE_BITMAP_SIDE, TEST_RESOURCE_BITMAP_SIDE, 1, 1, mask_bits);

    if (!color_bitmap || !mask_bitmap) {
        if (mask_bitmap) {
            DeleteObject(mask_bitmap);
        }

        return NULL;
    }

    ICONINFO icon_info;
    memset(&icon_info, 0, sizeof icon_info);
    icon_info.fIcon = TRUE;
    icon_info.hbmMask = mask_bitmap;
    icon_info.hbmColor = color_bitmap;
    HICON icon = CreateIconIndirect(&icon_info);
    DeleteObject(mask_bitmap);
    return icon;
}

static BOOL load_resource_dib_alpha(HMODULE resource_module, WORD resource_id, DWORD *alpha_out)
{
    HBITMAP bitmap = (HBITMAP)LoadImageW(resource_module, MAKEINTRESOURCEW(resource_id),
                                         IMAGE_BITMAP, 0, 0, LR_CREATEDIBSECTION);

    if (!bitmap) {
        return FALSE;
    }

    DIBSECTION dib;
    memset(&dib, 0, sizeof dib);
    BOOL ok = GetObjectA(bitmap, sizeof dib, &dib) == sizeof dib && dib.dsBm.bmBits != NULL;

    if (ok) {
        *alpha_out = pixel_alpha(((const DWORD *)dib.dsBm.bmBits)[0]);
    }

    DeleteObject(bitmap);
    return ok;
}

static BOOL draw_icon_on_dib_and_read_alpha(HDC memory_dc, HBITMAP canvas,
                                            const BITMAPINFO *dib_info, HICON icon,
                                            DWORD *alpha_out)
{
    DWORD *dib_pixels = NULL;
    HBITMAP dib_canvas =
        CreateDIBSection(memory_dc, dib_info, DIB_RGB_COLORS, (void **)&dib_pixels, NULL, 0);

    if (!dib_canvas || !dib_pixels || !icon) {
        if (dib_canvas) {
            DeleteObject(dib_canvas);
        }

        return FALSE;
    }

    memset(dib_pixels, 0, TEST_RESOURCE_BITMAP_SIDE * TEST_RESOURCE_BITMAP_SIDE * sizeof(DWORD));
    SelectObject(memory_dc, dib_canvas);
    BOOL drew = DrawIconEx(memory_dc, 0, 0, icon, TEST_RESOURCE_BITMAP_SIDE,
                           TEST_RESOURCE_BITMAP_SIDE, 0, NULL, DI_NORMAL);
    SelectObject(memory_dc, canvas);
    *alpha_out = pixel_alpha(dib_pixels[0]);
    DeleteObject(dib_canvas);
    return drew;
}

static HBITMAP create_gray8_dib_section(HDC memory_dc, BYTE gray_value)
{
    BITMAPINFO dib8_info;
    memset(&dib8_info, 0, sizeof dib8_info);
    dib8_info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    dib8_info.bmiHeader.biWidth = TEST_RESOURCE_BITMAP_SIDE;
    dib8_info.bmiHeader.biHeight = -TEST_RESOURCE_BITMAP_SIDE;
    dib8_info.bmiHeader.biPlanes = 1;
    dib8_info.bmiHeader.biBitCount = TEST_RESOURCE_BIT_COUNT_8;
    BYTE *dib8_pixels = NULL;
    HBITMAP dib8 =
        CreateDIBSection(memory_dc, &dib8_info, DIB_RGB_COLORS, (void **)&dib8_pixels, NULL, 0);

    if (dib8 && dib8_pixels) {
        memset(dib8_pixels, gray_value, TEST_RESOURCE_BITMAP_SIDE * TEST_RESOURCE_BITMAP_SIDE);
    }

    return dib8;
}

static void init_test_resource_pe_headers(BYTE *image)
{
    IMAGE_DOS_HEADER *dos_header = (IMAGE_DOS_HEADER *)image;
    dos_header->e_magic = IMAGE_DOS_SIGNATURE;
    dos_header->e_lfanew = TEST_RESOURCE_PE_HEADER_OFFSET;

    IMAGE_NT_HEADERS64 *nt_headers = (IMAGE_NT_HEADERS64 *)(image + TEST_RESOURCE_PE_HEADER_OFFSET);
    nt_headers->Signature = IMAGE_NT_SIGNATURE;
    nt_headers->FileHeader.Machine = IMAGE_FILE_MACHINE_AMD64;
    nt_headers->FileHeader.NumberOfSections = 1;
    nt_headers->FileHeader.SizeOfOptionalHeader = sizeof(IMAGE_OPTIONAL_HEADER64);
    nt_headers->FileHeader.Characteristics = IMAGE_FILE_EXECUTABLE_IMAGE | IMAGE_FILE_DLL;

    IMAGE_OPTIONAL_HEADER64 *optional_header = &nt_headers->OptionalHeader;
    optional_header->Magic = IMAGE_NT_OPTIONAL_HDR64_MAGIC;
    optional_header->AddressOfEntryPoint = 0;
    optional_header->ImageBase = TEST_RESOURCE_IMAGE_BASE;
    optional_header->SectionAlignment = TEST_RESOURCE_SECTION_ALIGNMENT;
    optional_header->FileAlignment = TEST_RESOURCE_FILE_ALIGNMENT;
    optional_header->MajorOperatingSystemVersion = TEST_RESOURCE_OS_VERSION;
    optional_header->MajorSubsystemVersion = TEST_RESOURCE_OS_VERSION;
    optional_header->SizeOfImage = TEST_RESOURCE_IMAGE_SIZE;
    optional_header->SizeOfHeaders = TEST_RESOURCE_FILE_ALIGNMENT;
    optional_header->Subsystem = IMAGE_SUBSYSTEM_WINDOWS_GUI;
    optional_header->NumberOfRvaAndSizes = IMAGE_NUMBEROF_DIRECTORY_ENTRIES;
    optional_header->DataDirectory[IMAGE_DIRECTORY_ENTRY_RESOURCE].VirtualAddress =
        TEST_RESOURCE_RVA;
    optional_header->DataDirectory[IMAGE_DIRECTORY_ENTRY_RESOURCE].Size = TEST_RESOURCE_SIZE;

    IMAGE_SECTION_HEADER *section_header = IMAGE_FIRST_SECTION(nt_headers);
    memcpy(section_header->Name, TEST_RESOURCE_SECTION_NAME,
           sizeof(TEST_RESOURCE_SECTION_NAME) - 1);
    section_header->Misc.VirtualSize = TEST_RESOURCE_SIZE;
    section_header->VirtualAddress = TEST_RESOURCE_RVA;
    section_header->SizeOfRawData = TEST_RESOURCE_SIZE;
    section_header->PointerToRawData = TEST_RESOURCE_FILE_OFFSET;
    section_header->Characteristics = IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ;
}

static void init_test_root_directory(BYTE *resource_base)
{
    IMAGE_RESOURCE_DIRECTORY *root_directory = (IMAGE_RESOURCE_DIRECTORY *)resource_base;
    root_directory->NumberOfIdEntries = TEST_RESOURCE_ROOT_ENTRY_COUNT;

    IMAGE_RESOURCE_DIRECTORY_ENTRY *root_entries =
        (IMAGE_RESOURCE_DIRECTORY_ENTRY *)(root_directory + 1);
    root_entries[0].Name = (DWORD)(ULONG_PTR)RT_BITMAP;
    root_entries[0].OffsetToData =
        IMAGE_RESOURCE_DATA_IS_DIRECTORY | TEST_RESOURCE_DIRECTORY_BITMAP_OFFSET;
    root_entries[1].Name = (DWORD)(ULONG_PTR)RT_ICON;
    root_entries[1].OffsetToData =
        IMAGE_RESOURCE_DATA_IS_DIRECTORY | TEST_RESOURCE_DIRECTORY_ICON_OFFSET;
    root_entries[2].Name = (DWORD)(ULONG_PTR)RT_GROUP_ICON;
    root_entries[2].OffsetToData =
        IMAGE_RESOURCE_DATA_IS_DIRECTORY | TEST_RESOURCE_DIRECTORY_GROUP_OFFSET;
}

static void init_test_bitmap_directory(BYTE *resource_base)
{
    IMAGE_RESOURCE_DIRECTORY *bitmap_directory =
        (IMAGE_RESOURCE_DIRECTORY *)(resource_base + TEST_RESOURCE_DIRECTORY_BITMAP_OFFSET);
    bitmap_directory->NumberOfIdEntries = TEST_RESOURCE_BITMAP_ENTRY_COUNT;
    IMAGE_RESOURCE_DIRECTORY_ENTRY *bitmap_entries =
        (IMAGE_RESOURCE_DIRECTORY_ENTRY *)(bitmap_directory + 1);
    bitmap_entries[0].Name = TEST_RESOURCE_BITMAP_ID;
    bitmap_entries[0].OffsetToData =
        IMAGE_RESOURCE_DATA_IS_DIRECTORY | TEST_RESOURCE_LANGUAGE_BITMAP_OFFSET;
    bitmap_entries[1].Name = TEST_RESOURCE_BITMAP_V5_ID;
    bitmap_entries[1].OffsetToData =
        IMAGE_RESOURCE_DATA_IS_DIRECTORY | TEST_RESOURCE_LANGUAGE_BITMAP_V5_OFFSET;
    bitmap_entries[2].Name = TEST_RESOURCE_BITMAP_BITFIELDS_ID;
    bitmap_entries[2].OffsetToData =
        IMAGE_RESOURCE_DATA_IS_DIRECTORY | TEST_RESOURCE_LANGUAGE_BITMAP_BITFIELDS_OFFSET;
}

static void init_test_group_icon_directory(BYTE *resource_base)
{
    static const WCHAR k_group_name[] = L"MAINICON";
    enum {
        GROUP_NAME_CHARS = 8,
    };

    IMAGE_RESOURCE_DIR_STRING_U *name_string =
        (IMAGE_RESOURCE_DIR_STRING_U *)(resource_base + TEST_RESOURCE_NAME_MAINICON_OFFSET);
    name_string->Length = GROUP_NAME_CHARS;
    memcpy(name_string->NameString, k_group_name, GROUP_NAME_CHARS * sizeof(WCHAR));

    IMAGE_RESOURCE_DIRECTORY *group_directory =
        (IMAGE_RESOURCE_DIRECTORY *)(resource_base + TEST_RESOURCE_DIRECTORY_GROUP_OFFSET);
    group_directory->NumberOfNamedEntries = 1;
    group_directory->NumberOfIdEntries = 1;
    IMAGE_RESOURCE_DIRECTORY_ENTRY *group_entries =
        (IMAGE_RESOURCE_DIRECTORY_ENTRY *)(group_directory + 1);
    group_entries[0].Name = IMAGE_RESOURCE_NAME_IS_STRING | TEST_RESOURCE_NAME_MAINICON_OFFSET;
    group_entries[0].OffsetToData =
        IMAGE_RESOURCE_DATA_IS_DIRECTORY | TEST_RESOURCE_LANGUAGE_GROUP_OFFSET;
    group_entries[1].Name = TEST_RESOURCE_GROUP_ICON_ID;
    group_entries[1].OffsetToData =
        IMAGE_RESOURCE_DATA_IS_DIRECTORY | TEST_RESOURCE_LANGUAGE_GROUP_OFFSET;
}

static void init_test_language_directories(BYTE *resource_base)
{
    DWORD language_en_us = MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US);
    write_single_entry_resource_directory(resource_base, TEST_RESOURCE_LANGUAGE_BITMAP_OFFSET,
                                          language_en_us, TEST_RESOURCE_DATA_BITMAP_OFFSET);
    write_single_entry_resource_directory(resource_base, TEST_RESOURCE_LANGUAGE_BITMAP_V5_OFFSET,
                                          language_en_us, TEST_RESOURCE_DATA_BITMAP_V5_OFFSET);
    write_single_entry_resource_directory(
        resource_base, TEST_RESOURCE_LANGUAGE_BITMAP_BITFIELDS_OFFSET, language_en_us,
        TEST_RESOURCE_DATA_BITMAP_BITFIELDS_OFFSET);
    write_single_entry_resource_directory(resource_base, TEST_RESOURCE_LANGUAGE_ICON_OFFSET,
                                          language_en_us, TEST_RESOURCE_DATA_ICON_OFFSET);
    write_single_entry_resource_directory(resource_base, TEST_RESOURCE_LANGUAGE_GROUP_OFFSET,
                                          language_en_us, TEST_RESOURCE_DATA_GROUP_OFFSET);
}

static void init_test_resource_tree(BYTE *resource_base)
{
    init_test_root_directory(resource_base);
    init_test_bitmap_directory(resource_base);
    write_single_entry_resource_directory(
        resource_base, TEST_RESOURCE_DIRECTORY_ICON_OFFSET, TEST_RESOURCE_ICON_ID,
        IMAGE_RESOURCE_DATA_IS_DIRECTORY | TEST_RESOURCE_LANGUAGE_ICON_OFFSET);
    init_test_group_icon_directory(resource_base);
    init_test_language_directories(resource_base);
}

static void write_test_v5_bitfields_payload(BYTE *resource_base)
{
    DWORD v5_size = sizeof(BITMAPV5HEADER) +
                    TEST_RESOURCE_BITMAP_SIDE * TEST_RESOURCE_BITMAP_SIDE * sizeof(DWORD);
    IMAGE_RESOURCE_DATA_ENTRY *v5_entry =
        (IMAGE_RESOURCE_DATA_ENTRY *)(resource_base + TEST_RESOURCE_DATA_BITMAP_V5_OFFSET);
    v5_entry->OffsetToData = TEST_RESOURCE_RVA + TEST_RESOURCE_PAYLOAD_BITMAP_V5_OFFSET;
    v5_entry->Size = v5_size;

    BITMAPV5HEADER *v5_header =
        (BITMAPV5HEADER *)(resource_base + TEST_RESOURCE_PAYLOAD_BITMAP_V5_OFFSET);
    v5_header->bV5Size = sizeof(BITMAPV5HEADER);
    v5_header->bV5Width = TEST_RESOURCE_BITMAP_SIDE;
    v5_header->bV5Height = TEST_RESOURCE_BITMAP_SIDE;
    v5_header->bV5Planes = 1;
    v5_header->bV5BitCount = TEST_RESOURCE_ICON_BIT_COUNT_32;
    v5_header->bV5Compression = BI_BITFIELDS;
    v5_header->bV5RedMask = TEST_RESOURCE_RED_MASK;
    v5_header->bV5GreenMask = TEST_RESOURCE_GREEN_MASK;
    v5_header->bV5BlueMask = TEST_RESOURCE_BLUE_MASK;
    v5_header->bV5AlphaMask = TEST_RESOURCE_ALPHA_MASK;

    DWORD *v5_pixels = (DWORD *)(v5_header + 1);

    for (int i = 0; i < TEST_RESOURCE_BITMAP_SIDE * TEST_RESOURCE_BITMAP_SIDE; i++) {
        v5_pixels[i] = TEST_RESOURCE_V5_ALPHA_PIXEL;
    }
}

static void write_test_bitfields_rgb_payload(BYTE *resource_base)
{
    enum {
        BITFIELDS_RGB_MASKS = 3,
    };

    DWORD bitfields_size = sizeof(BITMAPINFOHEADER) + BITFIELDS_RGB_MASKS * sizeof(DWORD) +
                           TEST_RESOURCE_BITMAP_SIDE * TEST_RESOURCE_BITMAP_SIDE * sizeof(DWORD);
    IMAGE_RESOURCE_DATA_ENTRY *bitfields_entry =
        (IMAGE_RESOURCE_DATA_ENTRY *)(resource_base + TEST_RESOURCE_DATA_BITMAP_BITFIELDS_OFFSET);
    bitfields_entry->OffsetToData =
        TEST_RESOURCE_RVA + TEST_RESOURCE_PAYLOAD_BITMAP_BITFIELDS_OFFSET;
    bitfields_entry->Size = bitfields_size;

    BITMAPINFOHEADER *bitfields_header =
        (BITMAPINFOHEADER *)(resource_base + TEST_RESOURCE_PAYLOAD_BITMAP_BITFIELDS_OFFSET);
    bitfields_header->biSize = sizeof(BITMAPINFOHEADER);
    bitfields_header->biWidth = TEST_RESOURCE_BITMAP_SIDE;
    bitfields_header->biHeight = TEST_RESOURCE_BITMAP_SIDE;
    bitfields_header->biPlanes = 1;
    bitfields_header->biBitCount = TEST_RESOURCE_ICON_BIT_COUNT_32;
    bitfields_header->biCompression = BI_BITFIELDS;

    DWORD *bitfields_masks = (DWORD *)(bitfields_header + 1);
    bitfields_masks[0] = TEST_RESOURCE_RED_MASK;
    bitfields_masks[1] = TEST_RESOURCE_GREEN_MASK;
    bitfields_masks[2] = TEST_RESOURCE_BLUE_MASK;
    DWORD *bitfields_pixels = bitfields_masks + BITFIELDS_RGB_MASKS;

    for (int i = 0; i < TEST_RESOURCE_BITMAP_SIDE * TEST_RESOURCE_BITMAP_SIDE; i++) {
        bitfields_pixels[i] = TEST_RESOURCE_BITFIELDS_OPAQUE_RED;
    }
}

static void write_test_bitmap_payload(BYTE *resource_base)
{
    DWORD bitmap_size =
        sizeof(BITMAPINFOHEADER) + TEST_RESOURCE_BITMAP_SIDE * TEST_RESOURCE_BITMAP_STRIDE_24;
    IMAGE_RESOURCE_DATA_ENTRY *data_entry =
        (IMAGE_RESOURCE_DATA_ENTRY *)(resource_base + TEST_RESOURCE_DATA_BITMAP_OFFSET);
    data_entry->OffsetToData = TEST_RESOURCE_RVA + TEST_RESOURCE_PAYLOAD_BITMAP_OFFSET;
    data_entry->Size = bitmap_size;

    BITMAPINFOHEADER *bitmap_header =
        (BITMAPINFOHEADER *)(resource_base + TEST_RESOURCE_PAYLOAD_BITMAP_OFFSET);
    bitmap_header->biSize = sizeof(BITMAPINFOHEADER);
    bitmap_header->biWidth = TEST_RESOURCE_BITMAP_SIDE;
    bitmap_header->biHeight = TEST_RESOURCE_BITMAP_SIDE;
    bitmap_header->biPlanes = 1;
    bitmap_header->biBitCount = TEST_RESOURCE_BITMAP_BIT_COUNT_24;

    BYTE *bitmap_pixels = (BYTE *)(bitmap_header + 1);

    /* Bottom-up row 3 is top row y=0: (0,0)=0xC0C0C0 gray, (1,0)=red, rest green. */
    for (int row = 0; row < TEST_RESOURCE_BITMAP_SIDE; row++) {
        BYTE *row_bytes = bitmap_pixels + row * TEST_RESOURCE_BITMAP_STRIDE_24;

        for (int column = 0; column < TEST_RESOURCE_BITMAP_SIDE; column++) {
            BYTE *pixel = row_bytes + column * TEST_RESOURCE_RGB24_BYTES;

            if (row == TEST_RESOURCE_BITMAP_SIDE - 1 && column == 0) {
                pixel[0] = TEST_RESOURCE_GRAY_CHANNEL;
                pixel[1] = TEST_RESOURCE_GRAY_CHANNEL;
                pixel[2] = TEST_RESOURCE_GRAY_CHANNEL;
            } else if (row == TEST_RESOURCE_BITMAP_SIDE - 1 && column == 1) {
                pixel[0] = 0;
                pixel[1] = 0;
                pixel[2] = TEST_RESOURCE_CHANNEL_FULL;
            } else {
                pixel[0] = 0;
                pixel[1] = TEST_RESOURCE_CHANNEL_FULL;
                pixel[2] = 0;
            }
        }
    }
}

static DWORD write_test_icon_payload(BYTE *resource_base)
{
    DWORD icon_size = sizeof(BITMAPINFOHEADER) +
                      TEST_RESOURCE_BITMAP_SIDE * TEST_RESOURCE_BITMAP_SIDE * sizeof(DWORD) +
                      TEST_RESOURCE_BITMAP_SIDE * TEST_RESOURCE_ICON_MASK_STRIDE;
    IMAGE_RESOURCE_DATA_ENTRY *data_entry =
        (IMAGE_RESOURCE_DATA_ENTRY *)(resource_base + TEST_RESOURCE_DATA_ICON_OFFSET);
    data_entry->OffsetToData = TEST_RESOURCE_RVA + TEST_RESOURCE_PAYLOAD_ICON_OFFSET;
    data_entry->Size = icon_size;

    BITMAPINFOHEADER *icon_header =
        (BITMAPINFOHEADER *)(resource_base + TEST_RESOURCE_PAYLOAD_ICON_OFFSET);
    icon_header->biSize = sizeof(BITMAPINFOHEADER);
    icon_header->biWidth = TEST_RESOURCE_BITMAP_SIDE;
    icon_header->biHeight = TEST_RESOURCE_BITMAP_SIDE * TEST_ICON_DIB_HEIGHT_FACTOR;
    icon_header->biPlanes = 1;
    icon_header->biBitCount = TEST_RESOURCE_ICON_BIT_COUNT_32;

    DWORD *icon_pixels = (DWORD *)(icon_header + 1);

    for (int row = 0; row < TEST_RESOURCE_BITMAP_SIDE; row++) {
        for (int column = 0; column < TEST_RESOURCE_BITMAP_SIDE; column++) {
            /* Left half opaque yellow (A=0 -> AND mask decides), right half masked black. */
            icon_pixels[row * TEST_RESOURCE_BITMAP_SIDE + column] =
                (column < TEST_RESOURCE_BITMAP_HALF) ? TEST_RESOURCE_YELLOW_PIXEL
                                                     : TEST_RESOURCE_BLACK_PIXEL;
        }
    }

    BYTE *icon_and_mask =
        (BYTE *)(icon_pixels + TEST_RESOURCE_BITMAP_SIDE * TEST_RESOURCE_BITMAP_SIDE);

    for (int row = 0; row < TEST_RESOURCE_BITMAP_SIDE; row++) {
        /* Bits 7,6 = 0 (opaque left half), bits 5,4 = 1 (masked right half). */
        icon_and_mask[row * TEST_RESOURCE_ICON_MASK_STRIDE] = TEST_RESOURCE_ICON_RIGHT_HALF_MASK;
    }

    return icon_size;
}

static void write_test_group_icon_payload(BYTE *resource_base, DWORD icon_size)
{
    DWORD group_size = sizeof(TestGroupIconDirectory) + sizeof(TestGroupIconDirectoryEntry);
    IMAGE_RESOURCE_DATA_ENTRY *data_entry =
        (IMAGE_RESOURCE_DATA_ENTRY *)(resource_base + TEST_RESOURCE_DATA_GROUP_OFFSET);
    data_entry->OffsetToData = TEST_RESOURCE_RVA + TEST_RESOURCE_PAYLOAD_GROUP_OFFSET;
    data_entry->Size = group_size;

    TestGroupIconDirectory *group_header =
        (TestGroupIconDirectory *)(resource_base + TEST_RESOURCE_PAYLOAD_GROUP_OFFSET);
    group_header->reserved = 0;
    group_header->type = TEST_RESOURCE_GROUP_ICON_TYPE;
    group_header->count = 1;

    TestGroupIconDirectoryEntry *group_entry = (TestGroupIconDirectoryEntry *)(group_header + 1);
    group_entry->width = TEST_RESOURCE_BITMAP_SIDE;
    group_entry->height = TEST_RESOURCE_BITMAP_SIDE;
    group_entry->color_count = 0;
    group_entry->reserved = 0;
    group_entry->planes = 1;
    group_entry->bit_count = TEST_RESOURCE_ICON_BIT_COUNT_32;
    group_entry->resource_bytes = icon_size;
    group_entry->icon_id = TEST_RESOURCE_ICON_ID;
}

static BOOL write_test_image_file(const WCHAR *path, const BYTE *image, DWORD size)
{
    HANDLE file =
        CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);

    if (file == INVALID_HANDLE_VALUE) {
        return FALSE;
    }

    DWORD written = 0;
    BOOL ok = WriteFile(file, image, size, &written, NULL) && written == size;
    CloseHandle(file);
    return ok;
}

/* Build a minimal valid PE32+ DLL on disk with a real .rsrc section containing:
 *   RT_BITMAP (2) IDs 101 (24-bit), 103 (V5 BI_BITFIELDS alpha), 104 (40-byte BI_BITFIELDS)
 *   RT_ICON (3) ID 1: 4x4 32-bit DIB + AND mask (left half opaque yellow, right half masked)
 *   RT_GROUP_ICON (14) ID 102 and named "MAINICON": 1-entry group pointing to RT_ICON ID 1. */
static BOOL write_test_resource_dll(const WCHAR *path)
{
    BYTE image[TEST_RESOURCE_PE_FILE_SIZE];
    memset(image, 0, sizeof image);

    init_test_resource_pe_headers(image);

    BYTE *resource_base = image + TEST_RESOURCE_FILE_OFFSET;
    init_test_resource_tree(resource_base);
    write_test_bitmap_payload(resource_base);
    write_test_v5_bitfields_payload(resource_base);
    write_test_bitfields_rgb_payload(resource_base);
    DWORD icon_size = write_test_icon_payload(resource_base);
    write_test_group_icon_payload(resource_base, icon_size);

    return write_test_image_file(path, image, sizeof image);
}

static void test_create_icon_indirect_and_draw(HDC memory_dc, HBITMAP canvas,
                                               const RECT *canvas_rect)
{
    enum {
        TEST_ICON_SIDE = 8,
        TEST_ICON_HALF = 4,
        TEST_SCALED_ICON_SIDE = 16,
        TEST_DRAW_OFFSET = 2,
        TEST_SAMPLE_NEAR = 1,
        TEST_SAMPLE_FAR = 6,
    };

    DWORD color_bits[TEST_ICON_SIDE * TEST_ICON_SIDE];
    WORD mask_bits[TEST_ICON_SIDE];

    for (int y = 0; y < TEST_ICON_SIDE; y++) {
        BYTE row_mask = 0;

        for (int x = 0; x < TEST_ICON_SIDE; x++) {
            if (x < TEST_ICON_HALF && y < TEST_ICON_HALF) {
                color_bits[y * TEST_ICON_SIDE + x] = 0x00FF0000u; /* opaque red */
            } else if (x >= TEST_ICON_HALF && y >= TEST_ICON_HALF) {
                color_bits[y * TEST_ICON_SIDE + x] = 0x0000FF00u; /* opaque green */
            } else {
                color_bits[y * TEST_ICON_SIDE + x] = 0x00000000u; /* transparent via AND mask */
                row_mask |= (BYTE)(0x80u >> x);
            }
        }

        mask_bits[y] = row_mask;
    }

    HBITMAP color_bitmap = CreateBitmap(TEST_ICON_SIDE, TEST_ICON_SIDE, 1,
                                        TEST_RESOURCE_ICON_BIT_COUNT_32, color_bits);
    HBITMAP mask_bitmap = CreateBitmap(TEST_ICON_SIDE, TEST_ICON_SIDE, 1, 1, mask_bits);
    check(color_bitmap != NULL && mask_bitmap != NULL,
          "icon: CreateBitmap populates color and mask");

    ICONINFO icon_info;
    memset(&icon_info, 0, sizeof icon_info);
    icon_info.fIcon = TRUE;
    icon_info.hbmMask = mask_bitmap;
    icon_info.hbmColor = color_bitmap;

    HICON indirect_icon = CreateIconIndirect(&icon_info);
    DeleteObject(color_bitmap);
    DeleteObject(mask_bitmap);
    check(indirect_icon != NULL, "icon: CreateIconIndirect returns real handle");

    ICONINFO queried;
    memset(&queried, 0, sizeof queried);
    BOOL info_ok = GetIconInfo(indirect_icon, &queried);
    check(info_ok && queried.fIcon && queried.hbmColor != NULL && queried.hbmMask != NULL,
          "icon: GetIconInfo returns bitmaps");

    if (info_ok && queried.hbmColor) {
        HGDIOBJ prev = SelectObject(memory_dc, queried.hbmColor);
        COLORREF top_left_color = GetPixel(memory_dc, TEST_SAMPLE_NEAR, TEST_SAMPLE_NEAR);
        COLORREF bottom_right_color = GetPixel(memory_dc, TEST_SAMPLE_FAR, TEST_SAMPLE_FAR);
        SelectObject(memory_dc, prev);
        check(top_left_color == RGB(255, 0, 0) && bottom_right_color == RGB(0, 255, 0),
              "icon: GetIconInfo color bitmap preserves pixels");
    }

    if (queried.hbmColor) {
        DeleteObject(queried.hbmColor);
    }

    if (queried.hbmMask) {
        DeleteObject(queried.hbmMask);
    }

    SelectObject(memory_dc, canvas);
    HBRUSH blue_brush = CreateSolidBrush(RGB(0, 0, 255));
    FillRect(memory_dc, canvas_rect, blue_brush);
    DeleteObject(blue_brush);

    BOOL drew = DrawIconEx(memory_dc, TEST_DRAW_OFFSET, TEST_DRAW_OFFSET, indirect_icon,
                           TEST_ICON_SIDE, TEST_ICON_SIDE, 0, NULL, DI_NORMAL);
    COLORREF red_pixel = GetPixel(memory_dc, TEST_DRAW_OFFSET + TEST_SAMPLE_NEAR,
                                  TEST_DRAW_OFFSET + TEST_SAMPLE_NEAR);
    COLORREF masked_pixel = GetPixel(memory_dc, TEST_DRAW_OFFSET + TEST_SAMPLE_FAR,
                                     TEST_DRAW_OFFSET + TEST_SAMPLE_NEAR);
    COLORREF green_pixel =
        GetPixel(memory_dc, TEST_DRAW_OFFSET + TEST_SAMPLE_FAR, TEST_DRAW_OFFSET + TEST_SAMPLE_FAR);
    check(drew && red_pixel == RGB(255, 0, 0) && masked_pixel == RGB(0, 0, 255) &&
              green_pixel == RGB(0, 255, 0),
          "icon: DrawIconEx draws opaque pixels and preserves masked background");

    HICON scaled_copy = (HICON)CopyImage(indirect_icon, IMAGE_ICON, TEST_SCALED_ICON_SIDE,
                                         TEST_SCALED_ICON_SIDE, 0);
    ICONINFO scaled_info;
    memset(&scaled_info, 0, sizeof scaled_info);
    BITMAP scaled_bitmap;
    memset(&scaled_bitmap, 0, sizeof scaled_bitmap);

    if (scaled_copy && GetIconInfo(scaled_copy, &scaled_info)) {
        GetObjectA(scaled_info.hbmColor, sizeof scaled_bitmap, &scaled_bitmap);
        DeleteObject(scaled_info.hbmColor);
        DeleteObject(scaled_info.hbmMask);
    }

    check(scaled_copy != NULL && scaled_bitmap.bmWidth == TEST_SCALED_ICON_SIDE &&
              scaled_bitmap.bmHeight == TEST_SCALED_ICON_SIDE,
          "icon: CopyImage scales icon to requested dimensions");

    if (scaled_copy) {
        DestroyIcon(scaled_copy);
    }

    check(DestroyIcon(indirect_icon) != 0 && DestroyIcon(indirect_icon) == 0,
          "icon: DestroyIcon frees handle once and rejects double-destroy");
}

static void test_stock_icon_draw(HDC memory_dc, HBITMAP canvas, const RECT *canvas_rect)
{
    int canvas_side = canvas_rect->right;
    SelectObject(memory_dc, canvas);

    HICON application_icon_a = LoadIconA(NULL, IDI_APPLICATION);
    HICON application_icon_w = LoadIconW(NULL, MAKEINTRESOURCEW((ULONG_PTR)IDI_APPLICATION));
    FillRect(memory_dc, canvas_rect, (HBRUSH)GetStockObject(BLACK_BRUSH));
    BOOL drew_stock = DrawIconEx(memory_dc, 0, 0, application_icon_w, canvas_side, canvas_side, 0,
                                 NULL, DI_NORMAL);
    COLORREF stock_center = GetPixel(memory_dc, canvas_side / 2, canvas_side / 2);
    check(application_icon_a != NULL && application_icon_w != NULL && drew_stock &&
              stock_center != TEST_COLOR_BLACK,
          "icon: stock LoadIconA/W(IDI_APPLICATION) renders non-empty pixels");
}

static void test_stock_icon_monochrome(HDC memory_dc)
{
    enum {
        STOCK_MONOCHROME_PROBE_COORD = 4,
    };

    HICON monochrome_stock = (HICON)LoadImageW(NULL, MAKEINTRESOURCEW((ULONG_PTR)IDI_APPLICATION),
                                               IMAGE_ICON, 0, 0, LR_DEFAULTSIZE | LR_MONOCHROME);
    ICONINFO monochrome_info;
    memset(&monochrome_info, 0, sizeof monochrome_info);
    int monochrome_colors_ok = 0;

    if (monochrome_stock && GetIconInfo(monochrome_stock, &monochrome_info) &&
        monochrome_info.hbmColor) {
        HGDIOBJ previous = SelectObject(memory_dc, monochrome_info.hbmColor);
        COLORREF border_pixel =
            GetPixel(memory_dc, STOCK_MONOCHROME_PROBE_COORD, STOCK_MONOCHROME_PROBE_COORD);
        SelectObject(memory_dc, previous);
        monochrome_colors_ok =
            (border_pixel == TEST_COLOR_BLACK || border_pixel == TEST_COLOR_WHITE);
    }

    delete_bitmap_pair(monochrome_info.hbmColor, monochrome_info.hbmMask);

    if (monochrome_stock) {
        DestroyIcon(monochrome_stock);
    }

    check(monochrome_stock != NULL && monochrome_colors_ok,
          "icon: stock LoadImageW(LR_MONOCHROME) produces black/white pixels");
}

static void test_stock_application_icon(HDC memory_dc, HBITMAP canvas, const RECT *canvas_rect)
{
    test_stock_icon_draw(memory_dc, canvas, canvas_rect);
    test_stock_icon_monochrome(memory_dc);
}

static void test_resource_bitmap_loading(HMODULE resource_module, HDC memory_dc, HBITMAP canvas)
{
    enum {
        TEST_GREEN_SAMPLE_COORD = 2,
    };

    HBITMAP missing_bitmap =
        LoadBitmapW(resource_module, MAKEINTRESOURCEW(TEST_RESOURCE_MISSING_ID));
    check(missing_bitmap == NULL, "icon: LoadBitmapW returns NULL for a missing resource");

    HBITMAP loaded_bitmap = LoadBitmapW(resource_module, MAKEINTRESOURCEW(TEST_RESOURCE_BITMAP_ID));
    check(loaded_bitmap != NULL, "icon: LoadBitmapW loads RT_BITMAP resource");

    if (loaded_bitmap) {
        SelectObject(memory_dc, loaded_bitmap);
        COLORREF gray_pixel = GetPixel(memory_dc, 0, 0);
        COLORREF red_pixel = GetPixel(memory_dc, 1, 0);
        COLORREF green_pixel =
            GetPixel(memory_dc, TEST_GREEN_SAMPLE_COORD, TEST_GREEN_SAMPLE_COORD);
        SelectObject(memory_dc, canvas);
        check(gray_pixel == RGB(TEST_RESOURCE_GRAY_CHANNEL, TEST_RESOURCE_GRAY_CHANNEL,
                                TEST_RESOURCE_GRAY_CHANNEL) &&
                  red_pixel == TEST_COLOR_RED && green_pixel == TEST_COLOR_GREEN,
              "icon: LoadBitmapW decodes the gray, red and green 24-bit DIB pixels");
        DeleteObject(loaded_bitmap);
    }
}

static void test_resource_bitmap_scaling_and_color_map(HMODULE resource_module, HDC memory_dc,
                                                       HBITMAP canvas)
{
    enum {
        TEST_MAPPED_BITMAP_SIDE = 8,
    };

    HBITMAP mapped_bitmap = (HBITMAP)LoadImageW(
        resource_module, MAKEINTRESOURCEW(TEST_RESOURCE_BITMAP_ID), IMAGE_BITMAP,
        TEST_MAPPED_BITMAP_SIDE, TEST_MAPPED_BITMAP_SIDE, LR_LOADMAP3DCOLORS);

    if (mapped_bitmap) {
        BITMAP mapped_info;
        memset(&mapped_info, 0, sizeof mapped_info);
        GetObjectA(mapped_bitmap, sizeof mapped_info, &mapped_info);
        SelectObject(memory_dc, mapped_bitmap);
        COLORREF mapped_gray_pixel = GetPixel(memory_dc, 0, 0);
        SelectObject(memory_dc, canvas);
        check(mapped_info.bmWidth == TEST_MAPPED_BITMAP_SIDE &&
                  mapped_info.bmHeight == TEST_MAPPED_BITMAP_SIDE &&
                  mapped_gray_pixel == GetSysColor(COLOR_BTNFACE),
              "icon: LoadImageW scales bitmap and maps LR_LOADMAP3DCOLORS");
        DeleteObject(mapped_bitmap);
    } else {
        check(0, "icon: LoadImageW IMAGE_BITMAP failed");
    }
}

static void test_resource_group_icon(HMODULE resource_module, HDC memory_dc, HBITMAP canvas,
                                     const RECT *canvas_rect)
{
    HICON resource_icon = LoadIconW(resource_module, MAKEINTRESOURCEW(TEST_RESOURCE_GROUP_ICON_ID));
    check(resource_icon != NULL, "icon: LoadIconW loads RT_GROUP_ICON / RT_ICON");

    if (resource_icon) {
        BOOL drew_resource = draw_icon_on_blue_canvas(memory_dc, canvas, canvas_rect, resource_icon,
                                                      TEST_RESOURCE_BITMAP_SIDE);
        COLORREF left_pixel = GetPixel(memory_dc, 0, 0);
        COLORREF right_pixel = GetPixel(memory_dc, TEST_RESOURCE_BITMAP_SIDE - 1, 0);
        check(drew_resource && left_pixel == TEST_COLOR_YELLOW && right_pixel == TEST_COLOR_BLUE,
              "icon: resource icon draws XOR color and honors AND transparency mask");
    }
}

static HICON test_named_icon_cache(HMODULE resource_module)
{
    enum {
        NAMED_SHARED_LOAD_COUNT = 300,
    };

    HICON first_named = LoadIconW(resource_module, L"MAINICON");
    int all_named_reused = (first_named != NULL);

    for (int load_index = 0; load_index < NAMED_SHARED_LOAD_COUNT; load_index++) {
        if (LoadIconW(resource_module, L"MAINICON") != first_named) {
            all_named_reused = 0;
            break;
        }
    }

    check(all_named_reused, "icon: >256 named LoadIconW calls reuse cached shared handle");
    return first_named;
}

static void test_named_icon_info_ex(HICON first_named)
{
    ICONINFOEXW named_ex_w;
    memset(&named_ex_w, 0, sizeof named_ex_w);
    named_ex_w.cbSize = sizeof named_ex_w;
    BOOL got_ex_w = first_named && GetIconInfoExW(first_named, &named_ex_w);
    check(got_ex_w && wcscmp(named_ex_w.szResName, L"MAINICON") == 0 &&
              named_ex_w.szModName[0] != L'\0',
          "icon: GetIconInfoExW populates szResName and szModName");
    delete_bitmap_pair(named_ex_w.hbmColor, named_ex_w.hbmMask);

    ICONINFOEXA named_ex_a;
    memset(&named_ex_a, 0, sizeof named_ex_a);
    named_ex_a.cbSize = sizeof named_ex_a;
    BOOL got_ex_a = first_named && GetIconInfoExA(first_named, &named_ex_a);
    check(got_ex_a && strcmp(named_ex_a.szResName, "MAINICON") == 0 &&
              named_ex_a.szModName[0] != '\0',
          "icon: GetIconInfoExA populates szResName and szModName");
    delete_bitmap_pair(named_ex_a.hbmColor, named_ex_a.hbmMask);
}

static void test_monochrome_icon_cache(HMODULE resource_module, HICON first_named)
{
    enum {
        MONOCHROME_SHARED_LOAD_COUNT = 300,
    };

    HICON first_monochrome = (HICON)LoadImageW(resource_module, L"MAINICON", IMAGE_ICON, 0, 0,
                                               LR_DEFAULTSIZE | LR_SHARED | LR_MONOCHROME);
    int all_monochrome_reused = (first_monochrome != NULL && first_monochrome != first_named);

    for (int load_index = 0; load_index < MONOCHROME_SHARED_LOAD_COUNT; load_index++) {
        HICON repeat_monochrome = (HICON)LoadImageW(resource_module, L"MAINICON", IMAGE_ICON, 0, 0,
                                                    LR_DEFAULTSIZE | LR_SHARED | LR_MONOCHROME);

        if (repeat_monochrome != first_monochrome) {
            all_monochrome_reused = 0;
            break;
        }
    }

    check(all_monochrome_reused,
          "icon: >256 LR_SHARED | LR_MONOCHROME loads reuse distinct cached handle");
}

static void test_copy_image_from_resource(HICON first_named)
{
    enum {
        TEST_COPY_ICON_SIDE = 8,
    };

    HICON copied_from_resource = (HICON)CopyImage(first_named, IMAGE_ICON, TEST_COPY_ICON_SIDE,
                                                  TEST_COPY_ICON_SIDE, LR_COPYFROMRESOURCE);
    ICONINFOEXW resource_copy_ex;
    memset(&resource_copy_ex, 0, sizeof resource_copy_ex);
    resource_copy_ex.cbSize = sizeof resource_copy_ex;
    BITMAP resource_copy_bitmap;
    memset(&resource_copy_bitmap, 0, sizeof resource_copy_bitmap);
    int resource_copy_name_ok = 0;

    if (copied_from_resource && GetIconInfoExW(copied_from_resource, &resource_copy_ex)) {
        GetObjectA(resource_copy_ex.hbmColor, sizeof resource_copy_bitmap, &resource_copy_bitmap);
        resource_copy_name_ok = (wcscmp(resource_copy_ex.szResName, L"MAINICON") == 0);
        delete_bitmap_pair(resource_copy_ex.hbmColor, resource_copy_ex.hbmMask);
    }

    check(copied_from_resource != NULL && resource_copy_bitmap.bmWidth == TEST_COPY_ICON_SIDE &&
              resource_copy_bitmap.bmHeight == TEST_COPY_ICON_SIDE && resource_copy_name_ok,
          "icon: CopyImage(LR_COPYFROMRESOURCE) reloads named resource at requested size");

    if (copied_from_resource) {
        DestroyIcon(copied_from_resource);
    }
}

static void test_copy_image_default_size(HMODULE resource_module)
{
    enum {
        TEST_DEFAULT_ICON_SIDE = 32,
    };

    HICON small_resource_icon = (HICON)LoadImageW(
        resource_module, MAKEINTRESOURCEW(TEST_RESOURCE_GROUP_ICON_ID), IMAGE_ICON, 0, 0, 0);
    ICONINFO small_icon_info;
    memset(&small_icon_info, 0, sizeof small_icon_info);
    BITMAP small_icon_bitmap;
    memset(&small_icon_bitmap, 0, sizeof small_icon_bitmap);

    if (small_resource_icon && GetIconInfo(small_resource_icon, &small_icon_info)) {
        GetObjectA(small_icon_info.hbmColor, sizeof small_icon_bitmap, &small_icon_bitmap);
        delete_bitmap_pair(small_icon_info.hbmColor, small_icon_info.hbmMask);
    }

    HICON default_sized_copy =
        small_resource_icon
            ? (HICON)CopyImage(small_resource_icon, IMAGE_ICON, 0, 0, LR_DEFAULTSIZE)
            : NULL;
    ICONINFO default_copy_info;
    memset(&default_copy_info, 0, sizeof default_copy_info);
    BITMAP default_copy_bitmap;
    memset(&default_copy_bitmap, 0, sizeof default_copy_bitmap);

    if (default_sized_copy && GetIconInfo(default_sized_copy, &default_copy_info)) {
        GetObjectA(default_copy_info.hbmColor, sizeof default_copy_bitmap, &default_copy_bitmap);
        delete_bitmap_pair(default_copy_info.hbmColor, default_copy_info.hbmMask);
    }

    check(small_resource_icon != NULL && small_icon_bitmap.bmWidth == TEST_RESOURCE_BITMAP_SIDE &&
              default_sized_copy != NULL && default_copy_bitmap.bmWidth == TEST_DEFAULT_ICON_SIDE &&
              default_copy_bitmap.bmHeight == TEST_DEFAULT_ICON_SIDE,
          "icon: CopyImage(LR_DEFAULTSIZE) scales 4x4 icon to default 32x32 size");

    if (default_sized_copy) {
        DestroyIcon(default_sized_copy);
    }

    if (small_resource_icon) {
        DestroyIcon(small_resource_icon);
    }
}

static void test_bitfields_resource_bitmaps(HMODULE resource_module)
{
    enum {
        TEST_V5_EXPECTED_ALPHA = 0x80u,
    };

    DWORD v5_alpha = 0u;
    BOOL got_v5 = load_resource_dib_alpha(resource_module, TEST_RESOURCE_BITMAP_V5_ID, &v5_alpha);
    check(got_v5 && v5_alpha == TEST_V5_EXPECTED_ALPHA,
          "icon: V5 BI_BITFIELDS bitmap decodes and preserves real alpha channel");

    DWORD bitfields_alpha = TEST_RESOURCE_CHANNEL_FULL;
    BOOL got_bitfields = load_resource_dib_alpha(resource_module, TEST_RESOURCE_BITMAP_BITFIELDS_ID,
                                                 &bitfields_alpha);
    check(got_bitfields && bitfields_alpha == 0u,
          "icon: 40-byte RGB-only BI_BITFIELDS bitmap writes zero alpha");
}

static void test_dib_section_icon_mask(HMODULE resource_module, HDC memory_dc, HBITMAP canvas,
                                       const RECT *canvas_rect)
{
    HBITMAP dib_resource =
        (HBITMAP)LoadImageW(resource_module, MAKEINTRESOURCEW(TEST_RESOURCE_BITMAP_ID),
                            IMAGE_BITMAP, 0, 0, LR_CREATEDIBSECTION);
    DIBSECTION dib_section;
    memset(&dib_section, 0, sizeof dib_section);
    int got_dib_section =
        dib_resource != NULL &&
        GetObjectA(dib_resource, sizeof dib_section, &dib_section) == sizeof dib_section &&
        dib_section.dsBm.bmBits != NULL;

    HICON dib_icon = create_masked_icon(dib_resource, TEST_RIGHT_HALF_MASK_BITS);

    if (dib_resource) {
        DeleteObject(dib_resource);
    }

    BOOL drew_dib_icon = draw_icon_on_blue_canvas(memory_dc, canvas, canvas_rect, dib_icon,
                                                  TEST_RESOURCE_BITMAP_SIDE);
    COLORREF dib_masked_pixel = GetPixel(memory_dc, TEST_RESOURCE_BITMAP_SIDE - 1, 0);
    check(got_dib_section && drew_dib_icon && dib_masked_pixel == TEST_COLOR_CYAN,
          "icon: LR_CREATEDIBSECTION 24-bit bitmap preserves AND mask in CreateIconIndirect");

    if (dib_icon) {
        DestroyIcon(dib_icon);
    }
}

static void test_bitblt_compatible_icon_mask(HMODULE resource_module, HDC memory_dc, HBITMAP canvas,
                                             const RECT *canvas_rect)
{
    HBITMAP src24_bitmap = LoadBitmapW(resource_module, MAKEINTRESOURCEW(TEST_RESOURCE_BITMAP_ID));
    HBITMAP compatible_bitmap =
        CreateCompatibleBitmap(memory_dc, TEST_RESOURCE_BITMAP_SIDE, TEST_RESOURCE_BITMAP_SIDE);
    HDC source_dc = CreateCompatibleDC(NULL);

    if (src24_bitmap && compatible_bitmap && source_dc) {
        HGDIOBJ previous_src = SelectObject(source_dc, src24_bitmap);
        SelectObject(memory_dc, compatible_bitmap);
        BitBlt(memory_dc, 0, 0, TEST_RESOURCE_BITMAP_SIDE, TEST_RESOURCE_BITMAP_SIDE, source_dc, 0,
               0, SRCCOPY);
        SelectObject(source_dc, previous_src);
        SelectObject(memory_dc, canvas);

        HICON compatible_icon = create_masked_icon(compatible_bitmap, TEST_RIGHT_HALF_MASK_BITS);
        BOOL drew_compatible = draw_icon_on_blue_canvas(memory_dc, canvas, canvas_rect,
                                                        compatible_icon, TEST_RESOURCE_BITMAP_SIDE);
        COLORREF compatible_masked = GetPixel(memory_dc, TEST_RESOURCE_BITMAP_SIDE - 1, 0);
        check(drew_compatible && compatible_masked == TEST_COLOR_CYAN,
              "icon: BitBlt(24bpp->CreateCompatibleBitmap) keeps AND mask in CreateIconIndirect");

        if (compatible_icon) {
            DestroyIcon(compatible_icon);
        }
    } else {
        check(0, "icon: BitBlt compatible bitmap setup failed");
    }

    if (source_dc) {
        DeleteDC(source_dc);
    }

    delete_bitmap_pair(compatible_bitmap, src24_bitmap);
}

static void test_copy_image_bitmap_from_resource_failure(HMODULE resource_module)
{
    HBITMAP resource_bitmap =
        LoadBitmapW(resource_module, MAKEINTRESOURCEW(TEST_RESOURCE_BITMAP_ID));

    if (resource_bitmap) {
        SetLastError(0);
        HANDLE bad_copy = CopyImage(resource_bitmap, IMAGE_BITMAP, 0, 0, LR_COPYFROMRESOURCE);
        check(bad_copy == NULL && GetLastError() == ERROR_CALL_NOT_IMPLEMENTED,
              "icon: CopyImage(IMAGE_BITMAP, LR_COPYFROMRESOURCE) fails with "
              "ERROR_CALL_NOT_IMPLEMENTED");
        DeleteObject(resource_bitmap);
    } else {
        check(0, "icon: LoadBitmapW for CopyImage failure check failed");
    }
}

static void test_resource_dll_bitmaps_and_icons(HDC memory_dc, HBITMAP canvas,
                                                const RECT *canvas_rect)
{
    const WCHAR *dll_path = L"C:\\rsrc_test.dll";
    check(write_test_resource_dll(dll_path), "icon: write synthetic resource DLL");
    HMODULE resource_module = LoadLibraryW(dll_path);
    check(resource_module != NULL, "icon: LoadLibraryW resource DLL");

    if (resource_module) {
        test_resource_bitmap_loading(resource_module, memory_dc, canvas);
        test_resource_bitmap_scaling_and_color_map(resource_module, memory_dc, canvas);
        test_resource_group_icon(resource_module, memory_dc, canvas, canvas_rect);
        HICON first_named = test_named_icon_cache(resource_module);
        test_named_icon_info_ex(first_named);
        test_monochrome_icon_cache(resource_module, first_named);
        test_copy_image_from_resource(first_named);
        test_copy_image_default_size(resource_module);
        test_bitfields_resource_bitmaps(resource_module);
        test_dib_section_icon_mask(resource_module, memory_dc, canvas, canvas_rect);
        test_bitblt_compatible_icon_mask(resource_module, memory_dc, canvas, canvas_rect);
        test_copy_image_bitmap_from_resource_failure(resource_module);
        FreeLibrary(resource_module);
    }

    DeleteFileW(dll_path);
}

static void test_icon_24bit_mask(HDC memory_dc, HBITMAP canvas, const RECT *canvas_rect)
{
    BYTE color24[TEST_RESOURCE_BITMAP_SIDE * TEST_RESOURCE_BITMAP_STRIDE_24];
    memset(color24, 0, sizeof color24);

    for (int row = 0; row < TEST_RESOURCE_BITMAP_SIDE; row++) {
        BYTE *row_bytes = color24 + row * TEST_RESOURCE_BITMAP_STRIDE_24;

        for (int column = 0; column < TEST_RESOURCE_BITMAP_HALF; column++) {
            row_bytes[column * TEST_RESOURCE_RGB24_BYTES + TEST_RESOURCE_RED_BYTE_OFFSET] =
                TEST_RESOURCE_CHANNEL_FULL;
        }
    }

    HBITMAP color24_bitmap = CreateBitmap(TEST_RESOURCE_BITMAP_SIDE, TEST_RESOURCE_BITMAP_SIDE, 1,
                                          TEST_RESOURCE_BITMAP_BIT_COUNT_24, color24);
    HICON icon24 = create_masked_icon(color24_bitmap, TEST_RIGHT_HALF_MASK_BITS);

    if (color24_bitmap) {
        DeleteObject(color24_bitmap);
    }

    BOOL drew24 =
        draw_icon_on_blue_canvas(memory_dc, canvas, canvas_rect, icon24, TEST_RESOURCE_BITMAP_SIDE);
    COLORREF left24 = GetPixel(memory_dc, 0, 0);
    COLORREF right24 = GetPixel(memory_dc, TEST_RESOURCE_BITMAP_SIDE - 1, 0);
    check(icon24 != NULL && drew24 && left24 == TEST_COLOR_RED && right24 == TEST_COLOR_BLUE,
          "icon: 24-bit CreateIconIndirect preserves AND mask transparency");

    if (icon24) {
        DestroyIcon(icon24);
    }
}

static void test_copy_image_return_original(HDC memory_dc)
{
    HBITMAP color_bitmap =
        CreateCompatibleBitmap(memory_dc, TEST_RESOURCE_BITMAP_SIDE, TEST_RESOURCE_BITMAP_SIDE);
    HICON icon = create_masked_icon(color_bitmap, TEST_RIGHT_HALF_MASK_BITS);

    if (color_bitmap) {
        DeleteObject(color_bitmap);
    }

    HICON copy_same = icon ? (HICON)CopyImage(icon, IMAGE_ICON, TEST_RESOURCE_BITMAP_SIDE,
                                              TEST_RESOURCE_BITMAP_SIDE, LR_COPYRETURNORG)
                           : NULL;
    check(icon != NULL && copy_same == icon,
          "icon: CopyImage(LR_COPYRETURNORG) returns original handle");

    if (icon) {
        DestroyIcon(icon);
    }
}

static void test_cursor_hotspot(void)
{
    enum {
        EDGE_HOTSPOT_X = 1,
        EDGE_HOTSPOT_Y = 2,
    };

    typedef struct CursorResourceHeader {
        WORD hotspot_x;
        WORD hotspot_y;
        BITMAPINFOHEADER dib_header;
        DWORD pixels[TEST_RESOURCE_BITMAP_SIDE * TEST_RESOURCE_BITMAP_SIDE];
        DWORD and_mask[TEST_RESOURCE_BITMAP_SIDE];
    } CursorResourceHeader;

    CursorResourceHeader cursor_resource;
    memset(&cursor_resource, 0, sizeof cursor_resource);
    cursor_resource.hotspot_x = EDGE_HOTSPOT_X;
    cursor_resource.hotspot_y = EDGE_HOTSPOT_Y;
    cursor_resource.dib_header.biSize = sizeof(BITMAPINFOHEADER);
    cursor_resource.dib_header.biWidth = TEST_RESOURCE_BITMAP_SIDE;
    cursor_resource.dib_header.biHeight = TEST_RESOURCE_BITMAP_SIDE * TEST_ICON_DIB_HEIGHT_FACTOR;
    cursor_resource.dib_header.biPlanes = 1;
    cursor_resource.dib_header.biBitCount = TEST_RESOURCE_ICON_BIT_COUNT_32;
    HICON cursor_handle = CreateIconFromResourceEx((PBYTE)&cursor_resource, sizeof cursor_resource,
                                                   FALSE, ICON_RESOURCE_VERSION, 0, 0, 0);
    ICONINFO cursor_info;
    memset(&cursor_info, 0, sizeof cursor_info);
    BOOL cursor_info_ok = cursor_handle && GetIconInfo(cursor_handle, &cursor_info);
    check(cursor_info_ok && !cursor_info.fIcon && cursor_info.xHotspot == EDGE_HOTSPOT_X &&
              cursor_info.yHotspot == EDGE_HOTSPOT_Y,
          "icon: CreateIconFromResourceEx parses cursor hotspot prefix");
    delete_bitmap_pair(cursor_info.hbmColor, cursor_info.hbmMask);

    if (cursor_handle) {
        DestroyCursor(cursor_handle);
    }
}

static void test_shared_icon_hash(void)
{
    typedef struct IconResourceBuffer {
        BITMAPINFOHEADER dib_header;
        DWORD pixels[TEST_RESOURCE_BITMAP_SIDE * TEST_RESOURCE_BITMAP_SIDE];
        DWORD and_mask[TEST_RESOURCE_BITMAP_SIDE];
    } IconResourceBuffer;

    IconResourceBuffer shared_buffer;
    memset(&shared_buffer, 0, sizeof shared_buffer);
    shared_buffer.dib_header.biSize = sizeof(BITMAPINFOHEADER);
    shared_buffer.dib_header.biWidth = TEST_RESOURCE_BITMAP_SIDE;
    shared_buffer.dib_header.biHeight = TEST_RESOURCE_BITMAP_SIDE * TEST_ICON_DIB_HEIGHT_FACTOR;
    shared_buffer.dib_header.biPlanes = 1;
    shared_buffer.dib_header.biBitCount = TEST_RESOURCE_ICON_BIT_COUNT_32;
    shared_buffer.pixels[0] = TEST_PIXEL_RED;
    HICON shared_a = CreateIconFromResourceEx((PBYTE)&shared_buffer, sizeof shared_buffer, TRUE,
                                              ICON_RESOURCE_VERSION, 0, 0, LR_SHARED);
    shared_buffer.pixels[0] = TEST_PIXEL_GREEN;
    HICON shared_b = CreateIconFromResourceEx((PBYTE)&shared_buffer, sizeof shared_buffer, TRUE,
                                              ICON_RESOURCE_VERSION, 0, 0, LR_SHARED);
    check(shared_a != NULL && shared_b != NULL && shared_a != shared_b,
          "icon: CreateIconFromResourceEx(LR_SHARED) distinguishes changed buffer contents");
}

static void test_alpha_icon_draw(HDC memory_dc, HBITMAP canvas, const BITMAPINFO *dib_info,
                                 const DWORD *alpha_pixels)
{
    HBITMAP alpha_bitmap = CreateBitmap(TEST_RESOURCE_BITMAP_SIDE, TEST_RESOURCE_BITMAP_SIDE, 1,
                                        TEST_RESOURCE_ICON_BIT_COUNT_32, alpha_pixels);
    HICON alpha_icon = create_masked_icon(alpha_bitmap, TEST_RIGHT_HALF_MASK_BITS);

    if (alpha_bitmap) {
        DeleteObject(alpha_bitmap);
    }

    DWORD blended_alpha = 0u;
    BOOL drew_alpha =
        draw_icon_on_dib_and_read_alpha(memory_dc, canvas, dib_info, alpha_icon, &blended_alpha);
    check(drew_alpha && blended_alpha >= EDGE_MIN_BLENDED_ALPHA,
          "icon: DrawIconEx preserves destination alpha for 32-bit alpha icons");

    if (alpha_icon) {
        DestroyIcon(alpha_icon);
    }
}

static void test_create_dibitmap_alpha_icon(HDC memory_dc, HBITMAP canvas,
                                            const BITMAPINFO *dib_info, const DWORD *alpha_pixels)
{
    HBITMAP dib_init_bitmap = CreateDIBitmap(memory_dc, &dib_info->bmiHeader, CBM_INIT,
                                             alpha_pixels, dib_info, DIB_RGB_COLORS);
    HICON dib_init_icon = create_masked_icon(dib_init_bitmap, TEST_RIGHT_HALF_MASK_BITS);

    if (dib_init_bitmap) {
        DeleteObject(dib_init_bitmap);
    }

    DWORD blended_alpha = 0u;
    BOOL drew_dib_init =
        draw_icon_on_dib_and_read_alpha(memory_dc, canvas, dib_info, dib_init_icon, &blended_alpha);
    check(drew_dib_init && blended_alpha >= EDGE_MIN_BLENDED_ALPHA,
          "icon: CreateDIBitmap(CBM_INIT) 32-bit alpha survives CreateIconIndirect");

    if (dib_init_icon) {
        DestroyIcon(dib_init_icon);
    }
}

static void test_alpha_blend_icon_mask(HMODULE msimg32_module, HDC memory_dc, HBITMAP canvas,
                                       const RECT *canvas_rect)
{
    typedef BOOL(WINAPI * AlphaBlendFunction)(HDC, int, int, int, int, HDC, int, int, int, int,
                                              BLENDFUNCTION);

    enum {
        EDGE_HALF_CONSTANT_ALPHA = 128,
    };

    AlphaBlendFunction alpha_blend_function =
        msimg32_module ? (AlphaBlendFunction)GetProcAddress(msimg32_module, "AlphaBlend") : NULL;
    HBITMAP fade_src =
        CreateCompatibleBitmap(memory_dc, TEST_RESOURCE_BITMAP_SIDE, TEST_RESOURCE_BITMAP_SIDE);
    HBITMAP fade_dest =
        CreateCompatibleBitmap(memory_dc, TEST_RESOURCE_BITMAP_SIDE, TEST_RESOURCE_BITMAP_SIDE);
    HDC fade_src_dc = CreateCompatibleDC(NULL);
    RECT edge_rect = {0, 0, TEST_RESOURCE_BITMAP_SIDE, TEST_RESOURCE_BITMAP_SIDE};

    if (alpha_blend_function && fade_src && fade_dest && fade_src_dc) {
        HGDIOBJ prev_fade_src = SelectObject(fade_src_dc, fade_src);
        HBRUSH red_brush = CreateSolidBrush(TEST_COLOR_RED);
        FillRect(fade_src_dc, &edge_rect, red_brush);
        DeleteObject(red_brush);

        SelectObject(memory_dc, fade_dest);
        FillRect(memory_dc, &edge_rect, (HBRUSH)GetStockObject(BLACK_BRUSH));
        BLENDFUNCTION blend_function;
        memset(&blend_function, 0, sizeof blend_function);
        blend_function.BlendOp = AC_SRC_OVER;
        blend_function.SourceConstantAlpha = EDGE_HALF_CONSTANT_ALPHA;
        alpha_blend_function(memory_dc, 0, 0, TEST_RESOURCE_BITMAP_SIDE, TEST_RESOURCE_BITMAP_SIDE,
                             fade_src_dc, 0, 0, TEST_RESOURCE_BITMAP_SIDE,
                             TEST_RESOURCE_BITMAP_SIDE, blend_function);
        SelectObject(fade_src_dc, prev_fade_src);
        SelectObject(memory_dc, canvas);

        HICON fade_icon = create_masked_icon(fade_dest, TEST_RIGHT_HALF_MASK_BITS);
        BOOL drew_fade = draw_icon_on_blue_canvas(memory_dc, canvas, canvas_rect, fade_icon,
                                                  TEST_RESOURCE_BITMAP_SIDE);
        COLORREF fade_masked = GetPixel(memory_dc, TEST_RESOURCE_BITMAP_SIDE - 1, 0);
        check(drew_fade && GetBValue(fade_masked) == TEST_RESOURCE_CHANNEL_FULL,
              "icon: AlphaBlend constant-alpha compatible bitmap keeps AND mask");

        if (fade_icon) {
            DestroyIcon(fade_icon);
        }
    } else {
        check(0, "icon: AlphaBlend test setup failed");
    }

    if (fade_src_dc) {
        DeleteDC(fade_src_dc);
    }

    delete_bitmap_pair(fade_src, fade_dest);
}

static void test_bitblt_8bpp_alpha(HDC memory_dc, HBITMAP canvas, const BITMAPINFO *dib_info)
{
    HBITMAP dib8_src = create_gray8_dib_section(memory_dc, EDGE_GRAY8_VALUE);
    DWORD *dib32_pixels = NULL;
    HBITMAP dib32_dest =
        CreateDIBSection(memory_dc, dib_info, DIB_RGB_COLORS, (void **)&dib32_pixels, NULL, 0);
    HDC dib8_dc = CreateCompatibleDC(NULL);

    if (dib8_src && dib32_dest && dib32_pixels && dib8_dc) {
        memset(dib32_pixels, TEST_RESOURCE_CHANNEL_FULL,
               TEST_RESOURCE_BITMAP_SIDE * TEST_RESOURCE_BITMAP_SIDE * sizeof(DWORD));
        HGDIOBJ prev_dib8 = SelectObject(dib8_dc, dib8_src);
        SelectObject(memory_dc, dib32_dest);
        BitBlt(memory_dc, 0, 0, TEST_RESOURCE_BITMAP_SIDE, TEST_RESOURCE_BITMAP_SIDE, dib8_dc, 0, 0,
               SRCCOPY);
        DWORD bitblt8_alpha = pixel_alpha(dib32_pixels[0]);
        SelectObject(dib8_dc, prev_dib8);
        SelectObject(memory_dc, canvas);
        check(bitblt8_alpha == 0u, "icon: 8-bpp BitBlt writes zero alpha");
    } else {
        check(0, "icon: 8-bpp BitBlt setup failed");
    }

    if (dib8_dc) {
        DeleteDC(dib8_dc);
    }

    delete_bitmap_pair(dib8_src, dib32_dest);
}

static void test_gradient_fill_alpha(HMODULE msimg32_module, HDC memory_dc, HBITMAP canvas,
                                     const BITMAPINFO *dib_info)
{
    typedef BOOL(WINAPI * GradientFillFunction)(HDC, PTRIVERTEX, ULONG, PVOID, ULONG, ULONG);

    enum {
        EDGE_GRADIENT_RED_FULL = 0xFF00,
        EDGE_GRADIENT_ALPHA_FULL = 0xFF00,
        GRADIENT_VERTEX_COUNT = 2,
    };

    GradientFillFunction gradient_fill_function =
        msimg32_module ? (GradientFillFunction)GetProcAddress(msimg32_module, "GradientFill")
                       : NULL;
    DWORD *dib32_pixels = NULL;
    HBITMAP dib32_dest =
        CreateDIBSection(memory_dc, dib_info, DIB_RGB_COLORS, (void **)&dib32_pixels, NULL, 0);

    if (gradient_fill_function && dib32_dest && dib32_pixels) {
        SelectObject(memory_dc, dib32_dest);

        TRIVERTEX gradient_vertices[GRADIENT_VERTEX_COUNT];
        memset(gradient_vertices, 0, sizeof gradient_vertices);
        gradient_vertices[0].x = 0;
        gradient_vertices[0].y = 0;
        gradient_vertices[0].Red = EDGE_GRADIENT_RED_FULL;
        gradient_vertices[1].x = TEST_RESOURCE_BITMAP_SIDE;
        gradient_vertices[1].y = TEST_RESOURCE_BITMAP_SIDE;
        gradient_vertices[1].Red = EDGE_GRADIENT_RED_FULL;
        GRADIENT_RECT gradient_rect = {0, 1};

        memset(dib32_pixels, TEST_RESOURCE_CHANNEL_FULL,
               TEST_RESOURCE_BITMAP_SIDE * TEST_RESOURCE_BITMAP_SIDE * sizeof(DWORD));
        gradient_fill_function(memory_dc, gradient_vertices, GRADIENT_VERTEX_COUNT, &gradient_rect,
                               1, GRADIENT_FILL_RECT_H);
        DWORD gradient_h_zero_alpha = pixel_alpha(dib32_pixels[0]);

        memset(dib32_pixels, TEST_RESOURCE_CHANNEL_FULL,
               TEST_RESOURCE_BITMAP_SIDE * TEST_RESOURCE_BITMAP_SIDE * sizeof(DWORD));
        gradient_fill_function(memory_dc, gradient_vertices, GRADIENT_VERTEX_COUNT, &gradient_rect,
                               1, GRADIENT_FILL_RECT_V);
        DWORD gradient_v_zero_alpha = pixel_alpha(dib32_pixels[0]);

        gradient_vertices[0].Alpha = 0;
        gradient_vertices[1].Alpha = EDGE_GRADIENT_ALPHA_FULL;
        memset(dib32_pixels, 0,
               TEST_RESOURCE_BITMAP_SIDE * TEST_RESOURCE_BITMAP_SIDE * sizeof(DWORD));
        gradient_fill_function(memory_dc, gradient_vertices, GRADIENT_VERTEX_COUNT, &gradient_rect,
                               1, GRADIENT_FILL_RECT_H);
        DWORD gradient_h_mid_alpha = pixel_alpha(dib32_pixels[TEST_RESOURCE_BITMAP_HALF]);

        memset(dib32_pixels, 0,
               TEST_RESOURCE_BITMAP_SIDE * TEST_RESOURCE_BITMAP_SIDE * sizeof(DWORD));
        gradient_fill_function(memory_dc, gradient_vertices, GRADIENT_VERTEX_COUNT, &gradient_rect,
                               1, GRADIENT_FILL_RECT_V);
        DWORD gradient_v_mid_alpha =
            pixel_alpha(dib32_pixels[TEST_RESOURCE_BITMAP_HALF * TEST_RESOURCE_BITMAP_SIDE]);

        SelectObject(memory_dc, canvas);
        check(gradient_h_zero_alpha == 0u && gradient_v_zero_alpha == 0u &&
                  gradient_h_mid_alpha >= EDGE_MIN_BLENDED_ALPHA &&
                  gradient_h_mid_alpha < TEST_RESOURCE_CHANNEL_FULL &&
                  gradient_v_mid_alpha >= EDGE_MIN_BLENDED_ALPHA &&
                  gradient_v_mid_alpha < TEST_RESOURCE_CHANNEL_FULL,
              "icon: GradientFill H/V interpolates vertex alpha");
    } else {
        check(0, "icon: GradientFill alpha setup failed");
    }

    if (dib32_dest) {
        DeleteObject(dib32_dest);
    }
}

static void test_get_dibits_8bpp_alpha(HDC memory_dc, const BITMAPINFO *dib_info)
{
    enum {
        EDGE_GRAY8_BGRA_ZERO_ALPHA = 0x00808080u,
    };

    HBITMAP dib8_src = create_gray8_dib_section(memory_dc, EDGE_GRAY8_VALUE);

    if (dib8_src) {
        DWORD dib8_as32[TEST_RESOURCE_BITMAP_SIDE * TEST_RESOURCE_BITMAP_SIDE];
        memset(dib8_as32, TEST_RESOURCE_CHANNEL_FULL, sizeof dib8_as32);
        BITMAPINFO get_dib_info = *dib_info;
        int got_dib_lines = GetDIBits(memory_dc, dib8_src, 0, TEST_RESOURCE_BITMAP_SIDE, dib8_as32,
                                      &get_dib_info, DIB_RGB_COLORS);
        check(got_dib_lines == TEST_RESOURCE_BITMAP_SIDE &&
                  dib8_as32[0] == EDGE_GRAY8_BGRA_ZERO_ALPHA,
              "icon: GetDIBits 8-bpp to 32-bpp preserves gray value with zero alpha");
        DeleteObject(dib8_src);
    } else {
        check(0, "icon: GetDIBits 8-bpp setup failed");
    }
}

static void test_icon_documented_failures(void)
{
    BYTE raw8_bits[TEST_RESOURCE_BITMAP_SIDE * TEST_RESOURCE_BITMAP_SIDE];
    memset(raw8_bits, 0, sizeof raw8_bits);
    SetLastError(0);
    HBITMAP unsupported_bitmap = CreateBitmap(TEST_RESOURCE_BITMAP_SIDE, TEST_RESOURCE_BITMAP_SIDE,
                                              1, TEST_RESOURCE_BIT_COUNT_8, raw8_bits);
    check(unsupported_bitmap == NULL && GetLastError() == ERROR_NOT_SUPPORTED,
          "icon: CreateBitmap rejects 8-bpp lpBits with ERROR_NOT_SUPPORTED");

    SetLastError(0);
    HANDLE from_file =
        LoadImageW(NULL, L"C:\\nonexistent.bmp", IMAGE_BITMAP, 0, 0, LR_LOADFROMFILE);
    check(from_file == NULL && GetLastError() == ERROR_CALL_NOT_IMPLEMENTED,
          "icon: LoadImageW(LR_LOADFROMFILE) fails with ERROR_CALL_NOT_IMPLEMENTED");
}

static void test_icon_edge_cases(HDC memory_dc, HBITMAP canvas, const RECT *canvas_rect)
{
    BITMAPINFO dib_info;
    memset(&dib_info, 0, sizeof dib_info);
    dib_info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    dib_info.bmiHeader.biWidth = TEST_RESOURCE_BITMAP_SIDE;
    dib_info.bmiHeader.biHeight = -TEST_RESOURCE_BITMAP_SIDE;
    dib_info.bmiHeader.biPlanes = 1;
    dib_info.bmiHeader.biBitCount = TEST_RESOURCE_ICON_BIT_COUNT_32;

    DWORD alpha_pixels[TEST_RESOURCE_BITMAP_SIDE * TEST_RESOURCE_BITMAP_SIDE];

    for (int i = 0; i < TEST_RESOURCE_BITMAP_SIDE * TEST_RESOURCE_BITMAP_SIDE; i++) {
        alpha_pixels[i] = TEST_RESOURCE_V5_ALPHA_PIXEL;
    }

    HMODULE msimg32_module = LoadLibraryA("msimg32.dll");

    test_icon_24bit_mask(memory_dc, canvas, canvas_rect);
    test_copy_image_return_original(memory_dc);
    test_cursor_hotspot();
    test_shared_icon_hash();
    test_alpha_icon_draw(memory_dc, canvas, &dib_info, alpha_pixels);
    test_create_dibitmap_alpha_icon(memory_dc, canvas, &dib_info, alpha_pixels);
    test_alpha_blend_icon_mask(msimg32_module, memory_dc, canvas, canvas_rect);
    test_bitblt_8bpp_alpha(memory_dc, canvas, &dib_info);
    test_gradient_fill_alpha(msimg32_module, memory_dc, canvas, &dib_info);
    test_get_dibits_8bpp_alpha(memory_dc, &dib_info);
    test_icon_documented_failures();

    if (msimg32_module) {
        FreeLibrary(msimg32_module);
    }
}

static void test_icons_and_bitmaps(void)
{
    enum {
        TEST_CANVAS_SIDE = 16,
    };

    HDC memory_dc = CreateCompatibleDC(NULL);
    HBITMAP canvas = CreateCompatibleBitmap(memory_dc, TEST_CANVAS_SIDE, TEST_CANVAS_SIDE);
    HGDIOBJ prev_bitmap = SelectObject(memory_dc, canvas);
    RECT canvas_rect = {0, 0, TEST_CANVAS_SIDE, TEST_CANVAS_SIDE};

    test_create_icon_indirect_and_draw(memory_dc, canvas, &canvas_rect);
    test_stock_application_icon(memory_dc, canvas, &canvas_rect);
    test_resource_dll_bitmaps_and_icons(memory_dc, canvas, &canvas_rect);
    test_icon_edge_cases(memory_dc, canvas, &canvas_rect);

    SelectObject(memory_dc, prev_bitmap);
    DeleteObject(canvas);
    DeleteDC(memory_dc);
}

static int g_nc_scroll_wm_size_count = 0;
static HWND g_destroy_on_wm_size = NULL;

static LRESULT CALLBACK scroll_test_wndproc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    if (msg == WM_SIZE) {
        g_nc_scroll_wm_size_count++;

        if (g_destroy_on_wm_size == hwnd) {
            g_destroy_on_wm_size = NULL;
            DestroyWindow(hwnd);
            return 0;
        }
    }

    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

enum {
    TEST_CARET_FILL_WIDTH = 200,
    TEST_CARET_FILL_HEIGHT = 120,
    TEST_CARET_WIDTH = 4,
    TEST_CARET_HEIGHT = 12,
    TEST_CARET_POS_X1 = 10,
    TEST_CARET_POS_X2 = 30,
    TEST_CARET_POS_Y = 10,
    CARET_PROBE_OFFSET_X = 1,
    CARET_PROBE_OFFSET_Y = 2,
    POLL_INTERVAL_MS = 10,
};

static void test_caret_position_and_visibility(HWND host, HDC hdc, const RECT *fill_rect)
{
    FillRect(hdc, fill_rect, (HBRUSH)GetStockObject(WHITE_BRUSH));

    check(CreateCaret(host, NULL, TEST_CARET_WIDTH, TEST_CARET_HEIGHT) != 0,
          "caret: CreateCaret succeeds");
    POINT caret_pos = {-1, -1};
    check(GetCaretPos(&caret_pos) && caret_pos.x == 0 && caret_pos.y == 0,
          "caret: initial GetCaretPos is (0, 0)");
    check(SetCaretPos(TEST_CARET_POS_X1, TEST_CARET_POS_Y) && GetCaretPos(&caret_pos) &&
              caret_pos.x == TEST_CARET_POS_X1 && caret_pos.y == TEST_CARET_POS_Y,
          "caret: SetCaretPos updates position");
    check(GetPixel(hdc, TEST_CARET_POS_X1 + CARET_PROBE_OFFSET_X,
                   TEST_CARET_POS_Y + CARET_PROBE_OFFSET_Y) == TEST_COLOR_WHITE,
          "caret: newly created caret starts hidden");

    check(ShowCaret(host) != 0, "caret: ShowCaret succeeds");
    check(GetPixel(hdc, TEST_CARET_POS_X1 + CARET_PROBE_OFFSET_X,
                   TEST_CARET_POS_Y + CARET_PROBE_OFFSET_Y) == TEST_COLOR_BLACK,
          "caret: ShowCaret renders visible caret");

    check(SetCaretPos(TEST_CARET_POS_X2, TEST_CARET_POS_Y) != 0, "caret: move visible caret");
    check(GetPixel(hdc, TEST_CARET_POS_X1 + CARET_PROBE_OFFSET_X,
                   TEST_CARET_POS_Y + CARET_PROBE_OFFSET_Y) == TEST_COLOR_WHITE &&
              GetPixel(hdc, TEST_CARET_POS_X2 + CARET_PROBE_OFFSET_X,
                       TEST_CARET_POS_Y + CARET_PROBE_OFFSET_Y) == TEST_COLOR_BLACK,
          "caret: SetCaretPos erases old caret and draws at new position");

    check(HideCaret(host) && HideCaret(host), "caret: nested HideCaret succeeds");
    check(GetPixel(hdc, TEST_CARET_POS_X2 + CARET_PROBE_OFFSET_X,
                   TEST_CARET_POS_Y + CARET_PROBE_OFFSET_Y) == TEST_COLOR_WHITE,
          "caret: HideCaret erases caret");
    check(ShowCaret(host) && GetPixel(hdc, TEST_CARET_POS_X2 + CARET_PROBE_OFFSET_X,
                                      TEST_CARET_POS_Y + CARET_PROBE_OFFSET_Y) == TEST_COLOR_WHITE,
          "caret: single ShowCaret keeps nested hide count > 0");
    check(ShowCaret(host) && GetPixel(hdc, TEST_CARET_POS_X2 + CARET_PROBE_OFFSET_X,
                                      TEST_CARET_POS_Y + CARET_PROBE_OFFSET_Y) == TEST_COLOR_BLACK,
          "caret: second ShowCaret restores caret");
}

static void test_caret_blink(HDC hdc)
{
    enum {
        TEST_BLINK_MS = 250,
        FAST_BLINK_MS = 60,
        BLINK_WAIT_MS = 180,
    };

    UINT saved_blink = GetCaretBlinkTime();
    check(SetCaretBlinkTime(TEST_BLINK_MS) && GetCaretBlinkTime() == TEST_BLINK_MS,
          "caret: SetCaretBlinkTime / GetCaretBlinkTime round-trip");

    SetCaretBlinkTime(FAST_BLINK_MS);
    DWORD blink_deadline = GetTickCount() + BLINK_WAIT_MS;
    int saw_blink_off = 0;

    while (GetTickCount() < blink_deadline) {
        MSG message;

        while (PeekMessageW(&message, NULL, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }

        if (GetPixel(hdc, TEST_CARET_POS_X2 + CARET_PROBE_OFFSET_X,
                     TEST_CARET_POS_Y + CARET_PROBE_OFFSET_Y) == TEST_COLOR_WHITE) {
            saw_blink_off = 1;
            break;
        }

        Sleep(POLL_INTERVAL_MS);
    }

    check(saw_blink_off, "caret: timer blink toggles visible caret off");
    SetCaretBlinkTime(saved_blink);
}

static void test_caret_paint_and_scroll(HWND host, HDC hdc, const RECT *fill_rect)
{
    enum {
        SCROLL_SHIFT_X = 12,
    };

    HideCaret(host);
    ShowCaret(host);

    InvalidateRect(host, fill_rect, FALSE);
    PAINTSTRUCT paint_state;
    HDC paint_dc = BeginPaint(host, &paint_state);
    COLORREF during_paint = GetPixel(paint_dc, TEST_CARET_POS_X2 + CARET_PROBE_OFFSET_X,
                                     TEST_CARET_POS_Y + CARET_PROBE_OFFSET_Y);
    ScrollWindow(host, SCROLL_SHIFT_X, 0, NULL, NULL);
    COLORREF after_nested_scroll =
        GetPixel(paint_dc, TEST_CARET_POS_X2 + SCROLL_SHIFT_X + CARET_PROBE_OFFSET_X,
                 TEST_CARET_POS_Y + CARET_PROBE_OFFSET_Y);
    EndPaint(host, &paint_state);
    POINT scrolled_pos = {-1, -1};
    GetCaretPos(&scrolled_pos);
    COLORREF old_slot = GetPixel(hdc, TEST_CARET_POS_X2 + CARET_PROBE_OFFSET_X,
                                 TEST_CARET_POS_Y + CARET_PROBE_OFFSET_Y);
    COLORREF new_slot = GetPixel(hdc, TEST_CARET_POS_X2 + SCROLL_SHIFT_X + CARET_PROBE_OFFSET_X,
                                 TEST_CARET_POS_Y + CARET_PROBE_OFFSET_Y);
    check(during_paint == TEST_COLOR_WHITE && after_nested_scroll == TEST_COLOR_WHITE &&
              scrolled_pos.x == TEST_CARET_POS_X2 + SCROLL_SHIFT_X &&
              old_slot == TEST_COLOR_WHITE && new_slot == TEST_COLOR_BLACK,
          "caret: BeginPaint and nested ScrollWindow keep caret hidden until EndPaint");

    check(DestroyCaret() &&
              GetPixel(hdc, TEST_CARET_POS_X2 + SCROLL_SHIFT_X + CARET_PROBE_OFFSET_X,
                       TEST_CARET_POS_Y + CARET_PROBE_OFFSET_Y) == TEST_COLOR_WHITE &&
              !DestroyCaret(),
          "caret: DestroyCaret erases caret and fails when called twice");
}

static void test_caret_gray_pattern(HWND host, HDC hdc, const RECT *fill_rect)
{
    static const HBITMAP GRAY_CARET_BITMAP = (HBITMAP)1;

    FillRect(hdc, fill_rect, (HBRUSH)GetStockObject(WHITE_BRUSH));
    check(CreateCaret(host, GRAY_CARET_BITMAP, TEST_CARET_WIDTH, TEST_CARET_HEIGHT) != 0 &&
              SetCaretPos(TEST_CARET_POS_X1, TEST_CARET_POS_Y) && ShowCaret(host),
          "caret: CreateCaret with gray handle succeeds");
    COLORREF gray_even = GetPixel(hdc, TEST_CARET_POS_X1, TEST_CARET_POS_Y);
    COLORREF gray_odd = GetPixel(hdc, TEST_CARET_POS_X1 + CARET_PROBE_OFFSET_X, TEST_CARET_POS_Y);
    check(gray_even == TEST_COLOR_BLACK && gray_odd == TEST_COLOR_WHITE,
          "caret: gray caret renders checkerboard XOR pattern");
    DestroyCaret();
}

static void test_caret_edit_repaint(HWND host)
{
    enum {
        EDIT_CHILD_ID = 755,
        EDIT_POS = 10,
        EDIT_WIDTH = 100,
        EDIT_HEIGHT = 28,
        EDIT_CARET_X = 8,
        EDIT_CARET_Y = 4,
    };

    HWND edit_control = CreateWindowExW(
        0, L"EDIT", L"", WS_CHILD | WS_VISIBLE, EDIT_POS, EDIT_POS, EDIT_WIDTH, EDIT_HEIGHT, host,
        (HMENU)(UINT_PTR)EDIT_CHILD_ID, GetModuleHandleW(NULL), NULL);

    if (edit_control) {
        UpdateWindow(edit_control);
        HDC edit_dc = GetDC(edit_control);
        COLORREF background_pixel = GetPixel(edit_dc, EDIT_CARET_X + CARET_PROBE_OFFSET_X,
                                             EDIT_CARET_Y + CARET_PROBE_OFFSET_Y);
        CreateCaret(edit_control, NULL, TEST_CARET_WIDTH, TEST_CARET_HEIGHT);
        SetCaretPos(EDIT_CARET_X, EDIT_CARET_Y);
        ShowCaret(edit_control);
        InvalidateRect(edit_control, NULL, TRUE);
        UpdateWindow(edit_control);
        COLORREF after_repaint_pixel = GetPixel(edit_dc, EDIT_CARET_X + CARET_PROBE_OFFSET_X,
                                                EDIT_CARET_Y + CARET_PROBE_OFFSET_Y);
        DestroyCaret();
        ReleaseDC(edit_control, edit_dc);
        DestroyWindow(edit_control);
        check(after_repaint_pixel != background_pixel,
              "caret: built-in EDIT repaint restores visible caret");
    } else {
        check(0, "caret: create EDIT child failed");
    }
}

static void test_window_caret(HWND host)
{
    HDC hdc = GetDC(host);
    RECT fill_rect = {0, 0, TEST_CARET_FILL_WIDTH, TEST_CARET_FILL_HEIGHT};
    test_caret_position_and_visibility(host, hdc, &fill_rect);
    test_caret_blink(hdc);
    test_caret_paint_and_scroll(host, hdc, &fill_rect);
    test_caret_gray_pattern(host, hdc, &fill_rect);
    test_caret_edit_repaint(host);
    ReleaseDC(host, hdc);
}

static void test_tme_nonclient_rejection(HWND host)
{
    TRACKMOUSEEVENT nonclient_event;
    memset(&nonclient_event, 0, sizeof nonclient_event);
    nonclient_event.cbSize = sizeof nonclient_event;
    nonclient_event.dwFlags = TME_NONCLIENT | TME_LEAVE;
    nonclient_event.hwndTrack = host;
    SetLastError(0);
    check(!TrackMouseEvent(&nonclient_event) && GetLastError() == ERROR_CALL_NOT_IMPLEMENTED,
          "tme: TME_NONCLIENT fails with ERROR_CALL_NOT_IMPLEMENTED");
}

static void test_tme_hover(HWND host)
{
    enum {
        HOVER_TEST_TIME_MS = 50,
        HOVER_WAIT_MS = 180,
    };

    TRACKMOUSEEVENT track_event;
    memset(&track_event, 0, sizeof track_event);
    track_event.cbSize = sizeof track_event;
    track_event.dwFlags = TME_LEAVE;
    track_event.hwndTrack = host;
    check(TrackMouseEvent(&track_event) != 0, "tme: arm TME_LEAVE while inside");

    TRACKMOUSEEVENT hover_event;
    memset(&hover_event, 0, sizeof hover_event);
    hover_event.cbSize = sizeof hover_event;
    hover_event.dwFlags = TME_HOVER;
    hover_event.hwndTrack = host;
    hover_event.dwHoverTime = HOVER_TEST_TIME_MS;
    check(TrackMouseEvent(&hover_event) != 0, "tme: arm TME_HOVER while inside");

    TRACKMOUSEEVENT query;
    memset(&query, 0, sizeof query);
    query.cbSize = sizeof query;
    query.dwFlags = TME_QUERY;
    check(TrackMouseEvent(&query) && (query.dwFlags & TME_LEAVE) && (query.dwFlags & TME_HOVER) &&
              query.hwndTrack == host,
          "tme: TME_QUERY reports combined TME_LEAVE | TME_HOVER tracking");

    DWORD hover_deadline = GetTickCount() + HOVER_WAIT_MS;
    BOOL saw_hover = FALSE;
    MSG msg;

    while (GetTickCount() < hover_deadline) {
        if (PeekMessageW(&msg, host, WM_MOUSEHOVER, WM_MOUSEHOVER, PM_REMOVE)) {
            saw_hover = TRUE;
            break;
        }

        Sleep(POLL_INTERVAL_MS);
    }

    check(saw_hover, "tme: WM_MOUSEHOVER delivered after hover time elapses");
}

static void test_tme_nonclient_cancel_rejection(HWND host)
{
    TRACKMOUSEEVENT nonclient_cancel;
    memset(&nonclient_cancel, 0, sizeof nonclient_cancel);
    nonclient_cancel.cbSize = sizeof nonclient_cancel;
    nonclient_cancel.dwFlags = TME_CANCEL | TME_NONCLIENT | TME_LEAVE;
    nonclient_cancel.hwndTrack = host;
    SetLastError(0);
    BOOL cancel_nonclient_ok = TrackMouseEvent(&nonclient_cancel);
    DWORD cancel_nonclient_error = GetLastError();

    TRACKMOUSEEVENT query;
    memset(&query, 0, sizeof query);
    query.cbSize = sizeof query;
    query.dwFlags = TME_QUERY;
    TrackMouseEvent(&query);
    check(!cancel_nonclient_ok && cancel_nonclient_error == ERROR_CALL_NOT_IMPLEMENTED &&
              (query.dwFlags & TME_LEAVE) != 0,
          "tme: TME_CANCEL | TME_NONCLIENT fails and keeps client TME_LEAVE active");
}

static void test_tme_cancel(HWND host)
{
    TRACKMOUSEEVENT track_event;
    memset(&track_event, 0, sizeof track_event);
    track_event.cbSize = sizeof track_event;
    track_event.dwFlags = TME_CANCEL | TME_LEAVE;
    track_event.hwndTrack = host;
    check(TrackMouseEvent(&track_event) != 0, "tme: TME_CANCEL succeeds");

    TRACKMOUSEEVENT query;
    memset(&query, 0, sizeof query);
    query.cbSize = sizeof query;
    query.dwFlags = TME_QUERY;
    check(TrackMouseEvent(&query) && query.dwFlags == 0,
          "tme: TME_QUERY reports cleared flags after TME_CANCEL");
}

static void test_tme_immediate_leave(HWND host, const RECT *host_rect)
{
    enum {
        CURSOR_OUTSIDE_OFFSET = 40,
    };

    SetCursorPos(host_rect->right + CURSOR_OUTSIDE_OFFSET,
                 host_rect->bottom + CURSOR_OUTSIDE_OFFSET);
    MSG msg;

    while (PeekMessageW(&msg, host, WM_MOUSELEAVE, WM_MOUSELEAVE, PM_REMOVE)) {
    }

    TRACKMOUSEEVENT track_event;
    memset(&track_event, 0, sizeof track_event);
    track_event.cbSize = sizeof track_event;
    track_event.dwFlags = TME_LEAVE;
    track_event.hwndTrack = host;
    check(TrackMouseEvent(&track_event) != 0, "tme: arm TME_LEAVE while cursor outside");
    BOOL saw_leave = PeekMessageW(&msg, host, WM_MOUSELEAVE, WM_MOUSELEAVE, PM_REMOVE);

    TRACKMOUSEEVENT query;
    memset(&query, 0, sizeof query);
    query.cbSize = sizeof query;
    query.dwFlags = TME_QUERY;
    TrackMouseEvent(&query);
    check(saw_leave && query.dwFlags == 0,
          "tme: immediate WM_MOUSELEAVE queued and tracking disarmed when cursor outside");
}

static void test_window_track_mouse_event(HWND host)
{
    enum {
        CURSOR_INSIDE_OFFSET = 60,
    };

    RECT host_rect;
    GetWindowRect(host, &host_rect);
    SetCursorPos(host_rect.left + CURSOR_INSIDE_OFFSET, host_rect.top + CURSOR_INSIDE_OFFSET);
    test_tme_nonclient_rejection(host);
    test_tme_hover(host);
    test_tme_nonclient_cancel_rejection(host);
    test_tme_cancel(host);
    test_tme_immediate_leave(host, &host_rect);
}

enum {
    NC_SCROLL_CHILD_POS = 10,
    NC_SCROLL_CHILD_WIDTH = 200,
    NC_SCROLL_CHILD_HEIGHT = 120,
    NC_SCROLLBAR_THICKNESS = 16,
};

static void test_nc_scrollbar_visibility(HWND host, const WNDCLASSW *window_class)
{
    enum {
        SCROLL_CHILD_ID = 701,
        SCROLL_MAX = 99,
        SCROLL_PAGE = 20,
        SCROLL_POS = 15,
        SCROLL_SMALL_MAX = 10,
    };

    g_nc_scroll_wm_size_count = 0;
    HWND scrolled = CreateWindowExW(
        0, window_class->lpszClassName, L"", WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_HSCROLL,
        NC_SCROLL_CHILD_POS, NC_SCROLL_CHILD_POS, NC_SCROLL_CHILD_WIDTH, NC_SCROLL_CHILD_HEIGHT,
        host, (HMENU)(UINT_PTR)SCROLL_CHILD_ID, window_class->hInstance, NULL);
    check(scrolled != NULL, "ncscroll: create WS_VSCROLL | WS_HSCROLL child");

    if (!scrolled) {
        return;
    }

    RECT client_rect;
    GetClientRect(scrolled, &client_rect);
    check(client_rect.right == NC_SCROLL_CHILD_WIDTH - NC_SCROLLBAR_THICKNESS &&
              client_rect.bottom == NC_SCROLL_CHILD_HEIGHT - NC_SCROLLBAR_THICKNESS,
          "ncscroll: GetClientRect subtracts 16px for WS_VSCROLL and WS_HSCROLL");

    SCROLLINFO scroll_info;
    memset(&scroll_info, 0, sizeof scroll_info);
    scroll_info.cbSize = sizeof scroll_info;
    scroll_info.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
    scroll_info.nMin = 0;
    scroll_info.nMax = SCROLL_MAX;
    scroll_info.nPage = SCROLL_PAGE;
    scroll_info.nPos = SCROLL_POS;
    SetScrollInfo(scrolled, SB_VERT, &scroll_info, TRUE);

    SCROLLBARINFO scroll_bar_info;
    memset(&scroll_bar_info, 0, sizeof scroll_bar_info);
    scroll_bar_info.cbSize = sizeof scroll_bar_info;
    check(GetScrollBarInfo(scrolled, OBJID_VSCROLL, &scroll_bar_info) &&
              (scroll_bar_info.rgstate[0] & STATE_SYSTEM_INVISIBLE) == 0 &&
              (scroll_bar_info.rcScrollBar.right - scroll_bar_info.rcScrollBar.left) ==
                  NC_SCROLLBAR_THICKNESS,
          "ncscroll: OBJID_VSCROLL is visible with 16px width");

    int size_before = g_nc_scroll_wm_size_count;
    ShowScrollBar(scrolled, SB_HORZ, FALSE);
    GetClientRect(scrolled, &client_rect);
    check(client_rect.right == NC_SCROLL_CHILD_WIDTH - NC_SCROLLBAR_THICKNESS &&
              client_rect.bottom == NC_SCROLL_CHILD_HEIGHT &&
              g_nc_scroll_wm_size_count > size_before,
          "ncscroll: ShowScrollBar(SB_HORZ, FALSE) grows client height and sends WM_SIZE");

    scroll_info.nMax = SCROLL_SMALL_MAX;
    scroll_info.nPage = SCROLL_PAGE;
    SetScrollInfo(scrolled, SB_VERT, &scroll_info, TRUE);
    GetClientRect(scrolled, &client_rect);
    check(client_rect.right == NC_SCROLL_CHILD_WIDTH,
          "ncscroll: SetScrollInfo auto-hides scroll bar when page exceeds range");

    scroll_info.fMask = SIF_RANGE | SIF_PAGE | SIF_DISABLENOSCROLL;
    SetScrollInfo(scrolled, SB_VERT, &scroll_info, TRUE);
    GetClientRect(scrolled, &client_rect);
    check(client_rect.right == NC_SCROLL_CHILD_WIDTH - NC_SCROLLBAR_THICKNESS,
          "ncscroll: SIF_DISABLENOSCROLL keeps non-client scroll bar visible");

    DestroyWindow(scrolled);
}

static void test_nc_scrollbar_style_toggle(HWND host, const WNDCLASSW *window_class)
{
    enum {
        STYLE_SCROLL_CHILD_ID = 704,
    };

    HWND scrolled = CreateWindowExW(
        0, window_class->lpszClassName, L"", WS_CHILD | WS_VISIBLE | WS_VSCROLL,
        NC_SCROLL_CHILD_POS, NC_SCROLL_CHILD_POS, NC_SCROLL_CHILD_WIDTH, NC_SCROLL_CHILD_HEIGHT,
        host, (HMENU)(UINT_PTR)STYLE_SCROLL_CHILD_ID, window_class->hInstance, NULL);

    if (!scrolled) {
        check(0, "ncscroll: create WS_VSCROLL child for style toggle");
        return;
    }

    RECT client_rect;
    LONG old_style = GetWindowLongW(scrolled, GWL_STYLE);
    SetWindowLongW(scrolled, GWL_STYLE, old_style & ~WS_VSCROLL);
    GetClientRect(scrolled, &client_rect);
    check(client_rect.right == NC_SCROLL_CHILD_WIDTH,
          "ncscroll: removing WS_VSCROLL via SetWindowLong restores full client width");

    SetWindowLongW(scrolled, GWL_STYLE, old_style | WS_VSCROLL);
    GetClientRect(scrolled, &client_rect);
    check(client_rect.right == NC_SCROLL_CHILD_WIDTH - NC_SCROLLBAR_THICKNESS,
          "ncscroll: adding WS_VSCROLL via SetWindowLong enables non-client scroll bar");

    DestroyWindow(scrolled);
}

static void test_nc_scrollbar_destroy_in_wm_size(HWND host, const WNDCLASSW *window_class)
{
    enum {
        DESTROY_ON_SIZE_CHILD_ID = 703,
    };

    HWND destroyed_window = CreateWindowExW(
        0, window_class->lpszClassName, L"", WS_CHILD | WS_VISIBLE | WS_VSCROLL,
        NC_SCROLL_CHILD_POS, NC_SCROLL_CHILD_POS, NC_SCROLL_CHILD_WIDTH, NC_SCROLL_CHILD_HEIGHT,
        host, (HMENU)(UINT_PTR)DESTROY_ON_SIZE_CHILD_ID, window_class->hInstance, NULL);
    g_destroy_on_wm_size = destroyed_window;
    ShowScrollBar(destroyed_window, SB_VERT, FALSE);
    check(destroyed_window != NULL && !IsWindow(destroyed_window),
          "ncscroll: DestroyWindow inside ShowScrollBar WM_SIZE destroys the window");
}

static void test_nc_scrollbar_edit_width(HWND host, const WNDCLASSW *window_class)
{
    enum {
        EDIT_SCROLL_CHILD_ID = 702,
    };

    /* Built-in EDIT control with WS_VSCROLL keeps its full client width. */
    HWND edit_child =
        CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_VSCROLL, NC_SCROLL_CHILD_POS,
                        NC_SCROLL_CHILD_POS, NC_SCROLL_CHILD_WIDTH, NC_SCROLL_CHILD_HEIGHT, host,
                        (HMENU)(UINT_PTR)EDIT_SCROLL_CHILD_ID, window_class->hInstance, NULL);
    RECT edit_client;
    memset(&edit_client, 0, sizeof edit_client);

    if (edit_child) {
        GetClientRect(edit_child, &edit_client);
        DestroyWindow(edit_child);
    }

    check(edit_child != NULL && edit_client.right == NC_SCROLL_CHILD_WIDTH,
          "ncscroll: built-in EDIT keeps full client width");
}

static void test_window_nc_scrollbars(HWND host, const WNDCLASSW *window_class)
{
    test_nc_scrollbar_visibility(host, window_class);
    test_nc_scrollbar_style_toggle(host, window_class);
    test_nc_scrollbar_destroy_in_wm_size(host, window_class);
    test_nc_scrollbar_edit_width(host, window_class);
}

static void test_caret_trackmouse_and_scrollbars(void)
{
    enum {
        HOST_POS = 80,
        HOST_WIDTH = 320,
        HOST_HEIGHT = 240,
    };

    WNDCLASSW window_class;
    memset(&window_class, 0, sizeof window_class);
    window_class.lpfnWndProc = scroll_test_wndproc;
    window_class.hInstance = GetModuleHandleW(NULL);
    window_class.hbrBackground = (HBRUSH)GetStockObject(WHITE_BRUSH);
    window_class.lpszClassName = L"PetraScrollCaretTestClass";
    RegisterClassW(&window_class);

    HWND host = CreateWindowExW(0, window_class.lpszClassName, L"ScrollCaretTest",
                                WS_OVERLAPPEDWINDOW | WS_VISIBLE, HOST_POS, HOST_POS, HOST_WIDTH,
                                HOST_HEIGHT, NULL, NULL, window_class.hInstance, NULL);
    check(host != NULL, "gui-window: create test host window");

    if (!host) {
        return;
    }

    ShowWindow(host, SW_SHOW);
    UpdateWindow(host);

    test_window_caret(host);
    test_window_track_mouse_event(host);
    test_window_nc_scrollbars(host, &window_class);

    DestroyWindow(host);
}

enum {
    TEST_MENU_COMMAND_OPEN = 4101,
    TEST_MENU_COMMAND_SAVE = 4102,
    TEST_MENU_COMMAND_RADIO_A = 4110,
    TEST_MENU_COMMAND_RADIO_B = 4111,
    TEST_MENU_COMMAND_RADIO_C = 4112,
    TEST_MENU_COMMAND_EX_ITEM = 4120,
    TEST_MENU_COMMAND_CONTEXT = 4201,
    TEST_MENU_COMMAND_ACTION = 4202,
    TEST_MENU_COMMAND_SUBITEM = 4203,
    TEST_MENU_COMMAND_DROPDOWN = 4204,
    TEST_MENU_COMMAND_MISSING = 4999,
    TEST_MENU_ITEM_DATA = 0x12345678u,
    TEST_MENU_HELP_ID = 777,
    TEST_MENU_MAX_HEIGHT = 240,
    TEST_MENU_STRING_CAPACITY = 64,
    TEST_MENU_ALPHABET_LENGTH = 26,
    TEST_MENU_LONG_CAPTION_LEN = 140,
    TEST_MENU_LONG_BUFFER_CAPACITY = 200,
    TEST_MENU_DAG_FANOUT = 8,
    TEST_MENU_RESOURCE_STANDARD_ID = 201,
    TEST_MENU_RESOURCE_EX_ID = 202,
    TEST_MENU_DIRECTORY_MENU_OFFSET = 0x040,
    TEST_MENU_LANGUAGE_STANDARD_OFFSET = 0x080,
    TEST_MENU_LANGUAGE_EX_OFFSET = 0x0A0,
    TEST_MENU_DATA_STANDARD_OFFSET = 0x0C0,
    TEST_MENU_DATA_EX_OFFSET = 0x0D0,
    TEST_MENU_PAYLOAD_STANDARD_OFFSET = 0x100,
    TEST_MENU_PAYLOAD_EX_OFFSET = 0x200,
    TEST_MENU_WINDOW_POS = 120,
    TEST_MENU_WINDOW_WIDTH = 300,
    TEST_MENU_WINDOW_HEIGHT = 200,
    TEST_MENU_CLIENT_WIDTH = 240,
    TEST_MENU_CLIENT_HEIGHT = 160,
    TEST_MENU_EXPECTED_HEIGHT = 22,
    TEST_MENU_BAR_SAMPLE_X = 6,
    TEST_MENU_BAR_SAMPLE_Y = 2,
    TEST_MENU_BUTTON_POS = 6,
    TEST_MENU_BUTTON_HEIGHT = 22,
    TEST_MENU_CHILD_SIDE = 40,
    TEST_MENU_CHILD_ID = 910,
    TEST_MENU_INVALID_HANDLE = 0xE4FF0u,
    TEST_MENU_RESOURCE_COUNT = 2,
    TEST_MENU_SAVE_POSITION = 2,
    TEST_MENU_REPLACED_POSITION = 2,
    TEST_MENU_COUNT_AFTER_REMOVE = 2,
    TEST_MENU_SUBMENU_ITEM_COUNT = 3,
    TEST_MENU_SHORT_CAPTION_LEN = 5,
    TEST_MENU_OPEN_FILE_LEN = 9,
    TEST_MENU_GUI_MIN_INIT_MENUS = 3,
    TEST_MENU_GUI_EXPECTED_LOOPS = 10,
    TEST_MENU_GUI_EXPECTED_OPENS = 3,
    TEST_MENU_REPEAT_EXPECTED_LOOPS = 4,
    TEST_MENU_REPEAT_EXPECTED_OPENS = 2,
    TEST_MENU_REPEAT_OUTPUT_CAPACITY = 128,
    TEST_MENU_DROPDOWN_MIN_X = 160,
    TEST_MENU_DROPDOWN_MIN_Y = 30,
    TEST_MENU_DROPDOWN_MAX_Y = 80,
    TEST_MENU_DROPDOWN_OFFSET_Y = 20,
    TEST_MENU_OTHER_WINDOW_X = 450,
    TEST_MENU_OTHER_WINDOW_WIDTH = 180,
    TEST_MENU_OTHER_WINDOW_HEIGHT = 140,
    TEST_MENU_EX_ALIGN_MASK = 3,
};

#pragma pack(push, 2)
typedef struct TestMenuTemplateHeader {
    WORD version;
    WORD offset;
} TestMenuTemplateHeader;

typedef struct TestMenuExTemplateHeader {
    WORD version;
    WORD offset;
    DWORD help_id;
} TestMenuExTemplateHeader;

typedef struct TestMenuExItemHeader {
    DWORD type;
    DWORD state;
    DWORD menu_id;
    WORD res_info;
} TestMenuExItemHeader;
#pragma pack(pop)

typedef char check_test_menu_template_header[(sizeof(TestMenuTemplateHeader) == 4) ? 1 : -1];
typedef char check_test_menu_ex_template_header[(sizeof(TestMenuExTemplateHeader) == 8) ? 1 : -1];
typedef char check_test_menu_ex_item_header[(sizeof(TestMenuExItemHeader) == 14) ? 1 : -1];

static BYTE *append_menu_bytes(BYTE *cursor, const void *data, size_t size)
{
    memcpy(cursor, data, size);
    return cursor + size;
}

static BYTE *append_menu_u16_string(BYTE *cursor, const WCHAR *text)
{
    while (*text) {
        WORD unit = (WORD)*text++;
        cursor = append_menu_bytes(cursor, &unit, sizeof unit);
    }

    WORD terminator = 0;
    return append_menu_bytes(cursor, &terminator, sizeof terminator);
}

static BYTE *align_menu_cursor_4(BYTE *base, BYTE *cursor)
{
    uintptr_t offset = (uintptr_t)(cursor - base);
    uintptr_t aligned = (offset + TEST_MENU_EX_ALIGN_MASK) & ~(uintptr_t)TEST_MENU_EX_ALIGN_MASK;
    return base + aligned;
}

static void write_test_standard_menu_payload(BYTE *resource_base)
{
    BYTE *payload = resource_base + TEST_MENU_PAYLOAD_STANDARD_OFFSET;
    BYTE *cursor = payload;

    TestMenuTemplateHeader header = {0, 0};
    cursor = append_menu_bytes(cursor, &header, sizeof header);

    WORD popup_flags = MF_POPUP | MF_END;
    cursor = append_menu_bytes(cursor, &popup_flags, sizeof popup_flags);
    cursor = append_menu_u16_string(cursor, L"&File");

    WORD open_flags = 0;
    WORD open_id = TEST_MENU_COMMAND_OPEN;
    cursor = append_menu_bytes(cursor, &open_flags, sizeof open_flags);
    cursor = append_menu_bytes(cursor, &open_id, sizeof open_id);
    cursor = append_menu_u16_string(cursor, L"&Open\tCtrl+O");

    WORD separator_flags = MF_SEPARATOR;
    WORD separator_id = 0;
    cursor = append_menu_bytes(cursor, &separator_flags, sizeof separator_flags);
    cursor = append_menu_bytes(cursor, &separator_id, sizeof separator_id);
    cursor = append_menu_u16_string(cursor, L"");

    WORD save_flags = MF_GRAYED | MF_END;
    WORD save_id = TEST_MENU_COMMAND_SAVE;
    cursor = append_menu_bytes(cursor, &save_flags, sizeof save_flags);
    cursor = append_menu_bytes(cursor, &save_id, sizeof save_id);
    cursor = append_menu_u16_string(cursor, L"&Save");

    IMAGE_RESOURCE_DATA_ENTRY *entry =
        (IMAGE_RESOURCE_DATA_ENTRY *)(resource_base + TEST_MENU_DATA_STANDARD_OFFSET);
    entry->OffsetToData = TEST_RESOURCE_RVA + TEST_MENU_PAYLOAD_STANDARD_OFFSET;
    entry->Size = (DWORD)(cursor - payload);
}

static void write_test_ex_menu_payload(BYTE *resource_base)
{
    enum {
        MENUEX_VERSION = 1,
        MENUEX_HEADER_OFFSET = 4,
        MENUEX_FLAG_POPUP = 0x0001,
        MENUEX_FLAG_END = 0x0080,
    };

    BYTE *payload = resource_base + TEST_MENU_PAYLOAD_EX_OFFSET;
    BYTE *cursor = payload;

    TestMenuExTemplateHeader header = {MENUEX_VERSION, MENUEX_HEADER_OFFSET, TEST_MENU_HELP_ID};
    cursor = append_menu_bytes(cursor, &header, sizeof header);

    TestMenuExItemHeader popup_item = {0, 0, 0, MENUEX_FLAG_POPUP | MENUEX_FLAG_END};
    cursor = append_menu_bytes(cursor, &popup_item, sizeof popup_item);
    cursor = append_menu_u16_string(cursor, L"&Edit");
    cursor = align_menu_cursor_4(payload, cursor);
    DWORD popup_help_id = 0;
    cursor = append_menu_bytes(cursor, &popup_help_id, sizeof popup_help_id);

    TestMenuExItemHeader leaf_item = {MFT_STRING, MFS_CHECKED, TEST_MENU_COMMAND_EX_ITEM,
                                      MENUEX_FLAG_END};
    cursor = append_menu_bytes(cursor, &leaf_item, sizeof leaf_item);
    cursor = append_menu_u16_string(cursor, L"&Copy");
    cursor = align_menu_cursor_4(payload, cursor);

    IMAGE_RESOURCE_DATA_ENTRY *entry =
        (IMAGE_RESOURCE_DATA_ENTRY *)(resource_base + TEST_MENU_DATA_EX_OFFSET);
    entry->OffsetToData = TEST_RESOURCE_RVA + TEST_MENU_PAYLOAD_EX_OFFSET;
    entry->Size = (DWORD)(cursor - payload);
}

static BOOL write_test_menu_resource_dll(const WCHAR *path)
{
    BYTE image[TEST_RESOURCE_PE_FILE_SIZE];
    memset(image, 0, sizeof image);
    init_test_resource_pe_headers(image);

    BYTE *resource_base = image + TEST_RESOURCE_FILE_OFFSET;
    write_single_entry_resource_directory(resource_base, 0, (DWORD)(ULONG_PTR)RT_MENU,
                                          IMAGE_RESOURCE_DATA_IS_DIRECTORY |
                                              TEST_MENU_DIRECTORY_MENU_OFFSET);

    IMAGE_RESOURCE_DIRECTORY *menu_directory =
        (IMAGE_RESOURCE_DIRECTORY *)(resource_base + TEST_MENU_DIRECTORY_MENU_OFFSET);
    menu_directory->NumberOfIdEntries = TEST_MENU_RESOURCE_COUNT;
    IMAGE_RESOURCE_DIRECTORY_ENTRY *menu_entries =
        (IMAGE_RESOURCE_DIRECTORY_ENTRY *)(menu_directory + 1);
    menu_entries[0].Name = TEST_MENU_RESOURCE_STANDARD_ID;
    menu_entries[0].OffsetToData =
        IMAGE_RESOURCE_DATA_IS_DIRECTORY | TEST_MENU_LANGUAGE_STANDARD_OFFSET;
    menu_entries[1].Name = TEST_MENU_RESOURCE_EX_ID;
    menu_entries[1].OffsetToData = IMAGE_RESOURCE_DATA_IS_DIRECTORY | TEST_MENU_LANGUAGE_EX_OFFSET;

    DWORD language_en_us = MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US);
    write_single_entry_resource_directory(resource_base, TEST_MENU_LANGUAGE_STANDARD_OFFSET,
                                          language_en_us, TEST_MENU_DATA_STANDARD_OFFSET);
    write_single_entry_resource_directory(resource_base, TEST_MENU_LANGUAGE_EX_OFFSET,
                                          language_en_us, TEST_MENU_DATA_EX_OFFSET);
    write_test_standard_menu_payload(resource_base);
    write_test_ex_menu_payload(resource_base);

    return write_test_image_file(path, image, sizeof image);
}

static void test_menu_crud_and_queries(void)
{
    HMENU bar = CreateMenu();
    HMENU popup = CreatePopupMenu();
    check(bar != NULL && popup != NULL && bar != popup,
          "menu: CreateMenu and CreatePopupMenu return distinct handles");

    check(AppendMenuA(popup, MF_STRING, TEST_MENU_COMMAND_OPEN, "&Open") &&
              AppendMenuW(popup, MF_SEPARATOR, 0, NULL) &&
              InsertMenuW(popup, 1, MF_BYPOSITION | MF_STRING, TEST_MENU_COMMAND_SAVE, L"&Save") &&
              AppendMenuW(bar, MF_POPUP, (UINT_PTR)popup, L"&File"),
          "menu: AppendMenuA/W and InsertMenuW populate menu and submenu");

    check(GetMenuItemCount(bar) == 1 && GetMenuItemCount(popup) == TEST_MENU_SUBMENU_ITEM_COUNT &&
              GetSubMenu(bar, 0) == popup,
          "menu: GetMenuItemCount and GetSubMenu reflect inserted items");
    check(GetMenuItemID(popup, 0) == TEST_MENU_COMMAND_OPEN &&
              GetMenuItemID(popup, 1) == TEST_MENU_COMMAND_SAVE &&
              GetMenuItemID(bar, 0) == (UINT)-1,
          "menu: GetMenuItemID returns leaf command IDs and -1 for popups");

    WCHAR wide_buf[TEST_MENU_STRING_CAPACITY] = {0};
    char ascii_buf[TEST_MENU_STRING_CAPACITY] = {0};
    int wide_len =
        GetMenuStringW(bar, TEST_MENU_COMMAND_SAVE, wide_buf, ARRAYSIZE(wide_buf), MF_BYCOMMAND);
    int ascii_len = GetMenuStringA(popup, 0, ascii_buf, ARRAYSIZE(ascii_buf), MF_BYPOSITION);
    check(wide_len == TEST_MENU_SHORT_CAPTION_LEN && wcscmp(wide_buf, L"&Save") == 0 &&
              ascii_len == TEST_MENU_SHORT_CAPTION_LEN && strcmp(ascii_buf, "&Open") == 0,
          "menu: GetMenuStringA/W reads captions by position and nested command ID");

    check(ModifyMenuW(popup, TEST_MENU_COMMAND_SAVE, MF_BYCOMMAND | MF_STRING | MF_GRAYED,
                      TEST_MENU_COMMAND_SAVE, L"Save &As"),
          "menu: ModifyMenuW updates text and disabled state");
    UINT saved_state = GetMenuState(bar, TEST_MENU_COMMAND_SAVE, MF_BYCOMMAND);
    UINT popup_state = GetMenuState(bar, 0, MF_BYPOSITION);
    check((saved_state & MF_GRAYED) != 0 && (popup_state & MF_POPUP) != 0 &&
              HIBYTE(popup_state) == TEST_MENU_SUBMENU_ITEM_COUNT,
          "menu: GetMenuState reports grayed state and popup child count");

    check(DestroyMenu(bar) && !DestroyMenu(bar),
          "menu: DestroyMenu frees menu tree once and rejects double-destroy");
    check(GetMenuItemCount(popup) == -1, "menu: DestroyMenu recursively destroys owned submenus");
}

static void test_menu_state_and_radio(void)
{
    HMENU popup = CreatePopupMenu();
    AppendMenuW(popup, MF_STRING, TEST_MENU_COMMAND_RADIO_A, L"Alpha");
    AppendMenuW(popup, MF_STRING, TEST_MENU_COMMAND_RADIO_B, L"Beta");
    AppendMenuW(popup, MF_STRING, TEST_MENU_COMMAND_RADIO_C, L"Gamma");

    DWORD prev_check = CheckMenuItem(popup, TEST_MENU_COMMAND_RADIO_A, MF_BYCOMMAND | MF_CHECKED);
    DWORD second_check =
        CheckMenuItem(popup, TEST_MENU_COMMAND_RADIO_A, MF_BYCOMMAND | MF_UNCHECKED);
    check(prev_check == MF_UNCHECKED && second_check == MF_CHECKED,
          "menu: CheckMenuItem toggles state and returns previous flag");

    BOOL prev_enable = EnableMenuItem(popup, TEST_MENU_COMMAND_RADIO_B, MF_BYCOMMAND | MF_GRAYED);
    BOOL second_enable =
        EnableMenuItem(popup, TEST_MENU_COMMAND_RADIO_B, MF_BYCOMMAND | MF_ENABLED);
    check(prev_enable == MF_ENABLED && second_enable == MF_GRAYED,
          "menu: EnableMenuItem toggles disabled state and returns previous flag");

    check(CheckMenuRadioItem(popup, TEST_MENU_COMMAND_RADIO_A, TEST_MENU_COMMAND_RADIO_C,
                             TEST_MENU_COMMAND_RADIO_B, MF_BYCOMMAND),
          "menu: CheckMenuRadioItem succeeds by command range");
    check((GetMenuState(popup, TEST_MENU_COMMAND_RADIO_A, MF_BYCOMMAND) & MF_CHECKED) == 0 &&
              (GetMenuState(popup, TEST_MENU_COMMAND_RADIO_B, MF_BYCOMMAND) & MF_CHECKED) != 0 &&
              (GetMenuState(popup, TEST_MENU_COMMAND_RADIO_C, MF_BYCOMMAND) & MF_CHECKED) == 0,
          "menu: CheckMenuRadioItem checks only the chosen item in the range");

    HMENU bar = CreateMenu();
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)popup, L"&Radio");
    check(CheckMenuRadioItem(bar, TEST_MENU_COMMAND_RADIO_A, TEST_MENU_COMMAND_RADIO_C,
                             TEST_MENU_COMMAND_RADIO_C, MF_BYCOMMAND),
          "menu: CheckMenuRadioItem searches submenus by command");

    MENUITEMINFOW radio_b_info;
    memset(&radio_b_info, 0, sizeof radio_b_info);
    radio_b_info.cbSize = sizeof radio_b_info;
    radio_b_info.fMask = MIIM_FTYPE | MIIM_STATE;
    MENUITEMINFOW radio_c_info;
    memset(&radio_c_info, 0, sizeof radio_c_info);
    radio_c_info.cbSize = sizeof radio_c_info;
    radio_c_info.fMask = MIIM_FTYPE | MIIM_STATE;
    check(GetMenuItemInfoW(popup, TEST_MENU_COMMAND_RADIO_B, FALSE, &radio_b_info) &&
              GetMenuItemInfoW(popup, TEST_MENU_COMMAND_RADIO_C, FALSE, &radio_c_info) &&
              (radio_b_info.fType & MFT_RADIOCHECK) == 0 &&
              (radio_b_info.fState & MFS_CHECKED) == 0 &&
              (radio_c_info.fType & MFT_RADIOCHECK) != 0 &&
              (radio_c_info.fState & MFS_CHECKED) != 0,
          "menu: CheckMenuRadioItem clears MFT_RADIOCHECK on unselected items");

    DestroyMenu(bar);
}

static void test_menu_info(void)
{
    HMENU popup = CreatePopupMenu();
    AppendMenuW(popup, MF_STRING, TEST_MENU_COMMAND_RADIO_A, L"Alpha");

    check(SetMenuDefaultItem(popup, 0, TRUE) &&
              (GetMenuState(popup, 0, MF_BYPOSITION) & MFS_DEFAULT) != 0,
          "menu: SetMenuDefaultItem marks default item");

    MENUINFO menu_info;
    memset(&menu_info, 0, sizeof menu_info);
    menu_info.cbSize = sizeof menu_info;
    menu_info.fMask = MIM_MAXHEIGHT | MIM_HELPID | MIM_MENUDATA;
    menu_info.cyMax = TEST_MENU_MAX_HEIGHT;
    menu_info.dwContextHelpID = TEST_MENU_HELP_ID;
    menu_info.dwMenuData = TEST_MENU_ITEM_DATA;
    check(SetMenuInfo(popup, &menu_info), "menu: SetMenuInfo stores menu attributes");

    MENUINFO read_info;
    memset(&read_info, 0, sizeof read_info);
    read_info.cbSize = sizeof read_info;
    read_info.fMask = MIM_MAXHEIGHT | MIM_HELPID | MIM_MENUDATA;
    check(GetMenuInfo(popup, &read_info) && read_info.cyMax == TEST_MENU_MAX_HEIGHT &&
              read_info.dwContextHelpID == TEST_MENU_HELP_ID &&
              read_info.dwMenuData == TEST_MENU_ITEM_DATA,
          "menu: GetMenuInfo returns stored menu attributes");

    DestroyMenu(popup);
}

static void test_menu_item_info_api(void)
{
    HMENU popup = CreatePopupMenu();
    MENUITEMINFOW insert_info;
    memset(&insert_info, 0, sizeof insert_info);
    insert_info.cbSize = sizeof insert_info;
    insert_info.fMask = MIIM_ID | MIIM_STRING | MIIM_DATA | MIIM_STATE;
    insert_info.wID = TEST_MENU_COMMAND_OPEN;
    insert_info.fState = MFS_CHECKED;
    insert_info.dwItemData = TEST_MENU_ITEM_DATA;
    insert_info.dwTypeData = (LPWSTR)L"Open File";
    check(InsertMenuItemW(popup, 0, TRUE, &insert_info), "menu: InsertMenuItemW inserts item");

    MENUITEMINFOW length_query;
    memset(&length_query, 0, sizeof length_query);
    length_query.cbSize = sizeof length_query;
    length_query.fMask = MIIM_STRING | MIIM_DATA | MIIM_STATE | MIIM_ID;
    check(GetMenuItemInfoW(popup, 0, TRUE, &length_query) &&
              length_query.cch == TEST_MENU_OPEN_FILE_LEN &&
              length_query.dwItemData == TEST_MENU_ITEM_DATA &&
              (length_query.fState & MFS_CHECKED) != 0 &&
              length_query.wID == TEST_MENU_COMMAND_OPEN,
          "menu: GetMenuItemInfoW with NULL dwTypeData measures caption length and returns fields");

    WCHAR text_buf[TEST_MENU_STRING_CAPACITY] = {0};
    length_query.dwTypeData = text_buf;
    length_query.cch = ARRAYSIZE(text_buf);
    check(GetMenuItemInfoW(popup, 0, TRUE, &length_query) && wcscmp(text_buf, L"Open File") == 0,
          "menu: GetMenuItemInfoW copies caption into buffer");

    MENUITEMINFOA update_info;
    memset(&update_info, 0, sizeof update_info);
    update_info.cbSize = sizeof update_info;
    update_info.fMask = MIIM_STRING;
    update_info.dwTypeData = (LPSTR) "Renamed";
    check(SetMenuItemInfoA(popup, TEST_MENU_COMMAND_OPEN, FALSE, &update_info),
          "menu: SetMenuItemInfoA updates item caption");

    char ascii_text[TEST_MENU_STRING_CAPACITY] = {0};
    MENUITEMINFOA query_a;
    memset(&query_a, 0, sizeof query_a);
    query_a.cbSize = sizeof query_a;
    query_a.fMask = MIIM_STRING;
    query_a.dwTypeData = ascii_text;
    query_a.cch = ARRAYSIZE(ascii_text);
    check(GetMenuItemInfoA(popup, 0, TRUE, &query_a) && strcmp(ascii_text, "Renamed") == 0,
          "menu: GetMenuItemInfoA reads updated ASCII caption");

    WCHAR long_caption[TEST_MENU_LONG_BUFFER_CAPACITY];
    for (int i = 0; i < TEST_MENU_LONG_CAPTION_LEN; i++) {
        long_caption[i] = (WCHAR)(L'A' + (i % TEST_MENU_ALPHABET_LENGTH));
    }
    long_caption[TEST_MENU_LONG_CAPTION_LEN] = 0;

    MENUITEMINFOW long_update;
    memset(&long_update, 0, sizeof long_update);
    long_update.cbSize = sizeof long_update;
    long_update.fMask = MIIM_STRING;
    long_update.dwTypeData = long_caption;
    WCHAR long_read[TEST_MENU_LONG_BUFFER_CAPACITY] = {0};
    check(SetMenuItemInfoW(popup, 0, TRUE, &long_update) &&
              GetMenuStringW(popup, 0, long_read, ARRAYSIZE(long_read), MF_BYPOSITION) ==
                  TEST_MENU_LONG_CAPTION_LEN &&
              wcscmp(long_read, long_caption) == 0,
          "menu: long captions over 95 characters round-trip without truncation");

    DestroyMenu(popup);
}

static void test_menu_modify_replaces_submenu(void)
{
    HMENU bar = CreateMenu();
    HMENU submenu_replaced = CreatePopupMenu();
    AppendMenuW(submenu_replaced, MF_STRING, TEST_MENU_COMMAND_EX_ITEM, L"Old");
    AppendMenuW(bar, MF_STRING, TEST_MENU_COMMAND_OPEN, L"One");
    AppendMenuW(bar, MF_STRING, TEST_MENU_COMMAND_SAVE, L"Two");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)submenu_replaced, L"Three");

    check(ModifyMenuW(bar, TEST_MENU_REPLACED_POSITION, MF_BYPOSITION | MF_STRING,
                      TEST_MENU_COMMAND_ACTION, L"Leaf") &&
              GetMenuItemCount(submenu_replaced) == -1,
          "menu: ModifyMenuW destroys replaced submenu");

    DestroyMenu(bar);
}

static void test_menu_remove_vs_delete(void)
{
    HMENU bar = CreateMenu();
    HMENU submenu_keep = CreatePopupMenu();
    HMENU submenu_drop = CreatePopupMenu();
    AppendMenuW(submenu_keep, MF_STRING, TEST_MENU_COMMAND_OPEN, L"Keep");
    AppendMenuW(submenu_drop, MF_STRING, TEST_MENU_COMMAND_SAVE, L"Drop");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)submenu_keep, L"One");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)submenu_drop, L"Two");
    AppendMenuW(bar, MF_STRING, TEST_MENU_COMMAND_ACTION, L"Three");

    check(RemoveMenu(bar, 0, MF_BYPOSITION) &&
              GetMenuItemCount(bar) == TEST_MENU_COUNT_AFTER_REMOVE &&
              GetMenuItemCount(submenu_keep) == 1,
          "menu: RemoveMenu detaches submenu without destroying it");
    check(DeleteMenu(bar, 0, MF_BYPOSITION) && GetMenuItemCount(bar) == 1 &&
              GetMenuItemCount(submenu_drop) == -1,
          "menu: DeleteMenu removes item and destroys its submenu");

    DestroyMenu(submenu_keep);
    DestroyMenu(bar);
}

static void test_menu_shared_dag_walk(void)
{
    HMENU root = CreatePopupMenu();
    HMENU middle = CreatePopupMenu();
    HMENU leaf = CreatePopupMenu();
    AppendMenuW(leaf, MF_STRING, TEST_MENU_COMMAND_OPEN, L"Leaf");

    for (int i = 0; i < TEST_MENU_DAG_FANOUT; i++) {
        AppendMenuW(middle, MF_POPUP, (UINT_PTR)leaf, L"Mid");
        AppendMenuW(root, MF_POPUP, (UINT_PTR)middle, L"Root");
    }

    check(GetMenuState(root, TEST_MENU_COMMAND_MISSING, MF_BYCOMMAND) == (UINT)-1 &&
              GetMenuState(root, TEST_MENU_COMMAND_OPEN, MF_BYCOMMAND) != (UINT)-1,
          "menu: shared submenu DAG search finishes without hanging");

    DestroyMenu(root);
}

static void test_menu_class_menu(HMODULE module)
{
    WNDCLASSW class_menu_class;
    memset(&class_menu_class, 0, sizeof class_menu_class);
    class_menu_class.lpfnWndProc = scroll_test_wndproc;
    class_menu_class.hInstance = module;
    class_menu_class.lpszMenuName = MAKEINTRESOURCEW(TEST_MENU_RESOURCE_STANDARD_ID);
    class_menu_class.lpszClassName = L"PetraClassMenuTest";
    RegisterClassW(&class_menu_class);
    HWND class_host =
        CreateWindowExW(0, class_menu_class.lpszClassName, L"ClassMenuHost", WS_OVERLAPPEDWINDOW,
                        TEST_MENU_WINDOW_POS, TEST_MENU_WINDOW_POS, TEST_MENU_WINDOW_WIDTH,
                        TEST_MENU_WINDOW_HEIGHT, NULL, NULL, module, NULL);
    HMENU auto_menu = class_host ? GetMenu(class_host) : NULL;
    check(class_host != NULL && auto_menu != NULL && GetSubMenu(auto_menu, 0) != NULL,
          "menu: class lpszMenuName auto-loads menu on CreateWindowExW");

    if (class_host) {
        DestroyWindow(class_host);
    }
}

static void test_menu_resource_loading(void)
{
    const WCHAR *dll_path = L"C:\\menu_rsrc_test.dll";
    check(write_test_menu_resource_dll(dll_path), "menu: write synthetic RT_MENU resource DLL");
    HMODULE module = LoadLibraryW(dll_path);
    check(module != NULL, "menu: LoadLibraryW synthetic menu DLL");

    if (module) {
        HMENU standard_menu = LoadMenuW(module, MAKEINTRESOURCEW(TEST_MENU_RESOURCE_STANDARD_ID));
        HMENU file_submenu = standard_menu ? GetSubMenu(standard_menu, 0) : NULL;
        WCHAR open_text[TEST_MENU_STRING_CAPACITY] = {0};

        if (file_submenu) {
            GetMenuStringW(file_submenu, 0, open_text, ARRAYSIZE(open_text), MF_BYPOSITION);
        }

        check(standard_menu != NULL && file_submenu != NULL &&
                  GetMenuItemCount(file_submenu) == TEST_MENU_SUBMENU_ITEM_COUNT &&
                  GetMenuItemID(file_submenu, 0) == TEST_MENU_COMMAND_OPEN &&
                  wcscmp(open_text, L"&Open\tCtrl+O") == 0 &&
                  (GetMenuState(file_submenu, 1, MF_BYPOSITION) & MF_SEPARATOR) != 0 &&
                  (GetMenuState(file_submenu, TEST_MENU_SAVE_POSITION, MF_BYPOSITION) &
                   MF_GRAYED) != 0,
              "menu: LoadMenuW parses standard RT_MENU resource tree");

        if (standard_menu) {
            DestroyMenu(standard_menu);
        }

        HMENU ex_menu = LoadMenuA(module, MAKEINTRESOURCEA(TEST_MENU_RESOURCE_EX_ID));
        HMENU edit_submenu = ex_menu ? GetSubMenu(ex_menu, 0) : NULL;
        WCHAR copy_text[TEST_MENU_STRING_CAPACITY] = {0};

        if (edit_submenu) {
            GetMenuStringW(edit_submenu, 0, copy_text, ARRAYSIZE(copy_text), MF_BYPOSITION);
        }

        check(ex_menu != NULL && edit_submenu != NULL && GetMenuItemCount(edit_submenu) == 1 &&
                  GetMenuItemID(edit_submenu, 0) == TEST_MENU_COMMAND_EX_ITEM &&
                  wcscmp(copy_text, L"&Copy") == 0 &&
                  (GetMenuState(edit_submenu, 0, MF_BYPOSITION) & MF_CHECKED) != 0,
              "menu: LoadMenuA parses MENUEX RT_MENU resource tree");

        if (ex_menu) {
            DestroyMenu(ex_menu);
        }

        test_menu_class_menu(module);
        FreeLibrary(module);
    }

    DeleteFileW(dll_path);
}

static HINSTANCE register_menu_test_class(const WCHAR *class_name, WNDPROC window_proc)
{
    WNDCLASSW window_class;
    memset(&window_class, 0, sizeof window_class);
    window_class.lpfnWndProc = window_proc;
    window_class.hInstance = GetModuleHandleW(NULL);
    window_class.hbrBackground = (HBRUSH)GetStockObject(WHITE_BRUSH);
    window_class.lpszClassName = class_name;
    RegisterClassW(&window_class);
    return window_class.hInstance;
}

static HWND create_menu_test_window(const WCHAR *title)
{
    HINSTANCE instance = register_menu_test_class(L"PetraMenuBarTestClass", scroll_test_wndproc);
    return CreateWindowExW(0, L"PetraMenuBarTestClass", title, WS_OVERLAPPEDWINDOW,
                           TEST_MENU_WINDOW_POS, TEST_MENU_WINDOW_POS, TEST_MENU_WINDOW_WIDTH,
                           TEST_MENU_WINDOW_HEIGHT, NULL, NULL, instance, NULL);
}

static void test_menu_metrics_and_adjust_rect(void)
{
    int menu_metric = GetSystemMetrics(SM_CYMENU);
    check(menu_metric == TEST_MENU_EXPECTED_HEIGHT, "menu: GetSystemMetrics(SM_CYMENU) returns 22");

    RECT rect_no_menu = {0, 0, TEST_MENU_CLIENT_WIDTH, TEST_MENU_CLIENT_HEIGHT};
    RECT rect_with_menu = {0, 0, TEST_MENU_CLIENT_WIDTH, TEST_MENU_CLIENT_HEIGHT};
    AdjustWindowRectEx(&rect_no_menu, WS_OVERLAPPEDWINDOW, FALSE, 0);
    AdjustWindowRectEx(&rect_with_menu, WS_OVERLAPPEDWINDOW, TRUE, 0);
    check((rect_with_menu.bottom - rect_with_menu.top) - (rect_no_menu.bottom - rect_no_menu.top) ==
              menu_metric,
          "menu: AdjustWindowRectEx adds SM_CYMENU when bMenu is TRUE");
}

static void test_menu_system_menu(void)
{
    HWND host = create_menu_test_window(L"SystemMenuTest");
    check(host != NULL, "menu: create host window for system menu test");

    if (!host) {
        return;
    }

    HMENU system_menu = GetSystemMenu(host, FALSE);
    check(system_menu != NULL && GetMenuItemCount(system_menu) > 0 &&
              GetSystemMenu(host, TRUE) == NULL,
          "menu: GetSystemMenu creates and reverts system menu");

    DestroyWindow(host);
}

static COLORREF read_menu_bar_pixel(HDC host_dc, int menu_metric)
{
    if (!host_dc) {
        return CLR_INVALID;
    }

    return GetPixel(host_dc, TEST_MENU_BAR_SAMPLE_X, -menu_metric + TEST_MENU_BAR_SAMPLE_Y);
}

static void test_menu_bar_highlight_pixels(HWND host, HMENU bar, int menu_metric)
{
    HDC host_dc = GetDC(host);
    COLORREF bar_normal = read_menu_bar_pixel(host_dc, menu_metric);
    BOOL hilite_ok = HiliteMenuItem(host, bar, 0, MF_BYPOSITION | MF_HILITE);
    UINT hilite_state = GetMenuState(bar, 0, MF_BYPOSITION);
    COLORREF bar_hilite = read_menu_bar_pixel(host_dc, menu_metric);
    BOOL unhilite_ok = HiliteMenuItem(host, bar, 0, MF_BYPOSITION | MF_UNHILITE);
    BOOL draw_ok = DrawMenuBar(host);
    UINT unhilite_state = GetMenuState(bar, 0, MF_BYPOSITION);
    COLORREF bar_restored = read_menu_bar_pixel(host_dc, menu_metric);

    if (host_dc) {
        ReleaseDC(host, host_dc);
    }

    check(hilite_ok && unhilite_ok && draw_ok && (hilite_state & MF_HILITE) != 0 &&
              (unhilite_state & MF_HILITE) == 0 && bar_normal != CLR_INVALID &&
              bar_hilite != CLR_INVALID && bar_hilite != bar_normal && bar_restored == bar_normal,
          "menu: HiliteMenuItem and DrawMenuBar update MF_HILITE state and menu bar pixels");
}

static void test_menu_window_from_point(HWND host, const MENUBARINFO *item_info)
{
    HWND child = CreateWindowExW(0, L"STATIC", L"Child", WS_CHILD | WS_VISIBLE, 0, 0,
                                 TEST_MENU_CHILD_SIDE, TEST_MENU_CHILD_SIDE, host,
                                 (HMENU)(UINT_PTR)TEST_MENU_CHILD_ID, GetModuleHandleW(NULL), NULL);
    ShowWindow(host, SW_SHOW);
    POINT bar_point = {item_info->rcBar.left + TEST_MENU_BAR_SAMPLE_X,
                       item_info->rcBar.top + TEST_MENU_BAR_SAMPLE_Y};
    POINT child_point = {item_info->rcBar.left + TEST_MENU_BAR_SAMPLE_X,
                         item_info->rcBar.bottom + TEST_MENU_BAR_SAMPLE_Y};
    check(child != NULL && WindowFromPoint(bar_point) == host &&
              WindowFromPoint(child_point) == child,
          "menu: WindowFromPoint accounts for menu bar height above child windows");
}

static void test_menu_system_region(HWND host, const MENUBARINFO *bar_info)
{
    HDC region_dc = GetDC(host);
    HRGN system_region = CreateRectRgn(0, 0, 0, 0);
    POINT client_origin = {0, 0};
    ClientToScreen(host, &client_origin);
    RECT region_box = {0};
    int region_ok =
        region_dc && system_region && GetRandomRgn(region_dc, system_region, SYSRGN) == 1;

    if (region_ok) {
        GetRgnBox(system_region, &region_box);
    }

    if (system_region) {
        DeleteObject(system_region);
    }

    if (region_dc) {
        ReleaseDC(host, region_dc);
    }

    check(region_ok && region_box.left == client_origin.x && region_box.top == client_origin.y &&
              region_box.top == bar_info->rcBar.bottom,
          "menu: GetRandomRgn(SYSRGN) starts below menu bar at client screen origin");
}

static void test_menu_invalid_create_handle(void)
{
    HINSTANCE instance = register_menu_test_class(L"PetraMenuBarTestClass", scroll_test_wndproc);
    SetLastError(0);
    HWND bad_host = CreateWindowExW(0, L"PetraMenuBarTestClass", L"BadMenu", WS_OVERLAPPEDWINDOW,
                                    TEST_MENU_WINDOW_POS, TEST_MENU_WINDOW_POS,
                                    TEST_MENU_WINDOW_WIDTH, TEST_MENU_WINDOW_HEIGHT, NULL,
                                    (HMENU)(UINT_PTR)TEST_MENU_INVALID_HANDLE, instance, NULL);
    check(bad_host == NULL && GetLastError() == ERROR_INVALID_MENU_HANDLE,
          "menu: CreateWindowExW rejects invalid non-NULL HMENU");
}

static void test_menu_destroy_attached(HWND host, HMENU bar, LONG original_bottom)
{
    check(SetMenu(host, bar), "menu: re-attach menu before DestroyMenu test");
    g_nc_scroll_wm_size_count = 0;
    check(DestroyMenu(bar), "menu: DestroyMenu destroys attached menu");
    check(g_nc_scroll_wm_size_count == 0,
          "menu: DestroyMenu does not invoke WM_SIZE synchronously");
    MSG drain_message;

    while (PeekMessageW(&drain_message, host, 0, 0, PM_REMOVE)) {
        DispatchMessageW(&drain_message);
    }

    RECT destroyed_client;
    GetClientRect(host, &destroyed_client);
    check(GetMenu(host) == NULL && destroyed_client.bottom == original_bottom &&
              g_nc_scroll_wm_size_count >= 1,
          "menu: DestroyMenu on attached menu restores client height and posts WM_SIZE");
}

static void test_menu_window_bar_layout(void)
{
    int menu_metric = GetSystemMetrics(SM_CYMENU);
    HWND host = create_menu_test_window(L"MenuBarTest");
    check(host != NULL, "menu: create host window for menu bar test");

    if (!host) {
        return;
    }

    RECT before_client;
    GetClientRect(host, &before_client);
    HMENU bar = CreateMenu();
    HMENU file_popup = CreatePopupMenu();
    AppendMenuW(file_popup, MF_STRING, TEST_MENU_COMMAND_OPEN, L"&Open");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)file_popup, L"&File");

    g_nc_scroll_wm_size_count = 0;
    check(SetMenu(host, bar) && GetMenu(host) == bar,
          "menu: SetMenu attaches menu and GetMenu returns it");

    RECT after_client;
    GetClientRect(host, &after_client);
    check(after_client.bottom == before_client.bottom - menu_metric &&
              g_nc_scroll_wm_size_count >= 1,
          "menu: SetMenu shrinks client height by SM_CYMENU and sends WM_SIZE");

    MENUBARINFO bar_info;
    memset(&bar_info, 0, sizeof bar_info);
    bar_info.cbSize = sizeof bar_info;
    MENUBARINFO item_info;
    memset(&item_info, 0, sizeof item_info);
    item_info.cbSize = sizeof item_info;
    check(GetMenuBarInfo(host, OBJID_MENU, 0, &bar_info) && bar_info.hMenu == bar &&
              (bar_info.rcBar.bottom - bar_info.rcBar.top) == menu_metric &&
              GetMenuBarInfo(host, OBJID_MENU, 1, &item_info) &&
              item_info.rcBar.right > item_info.rcBar.left,
          "menu: GetMenuBarInfo reports bar and first item screen rectangles");

    test_menu_bar_highlight_pixels(host, bar, menu_metric);
    test_menu_window_from_point(host, &item_info);
    test_menu_system_region(host, &bar_info);

    check(SetMenu(host, NULL) && GetMenu(host) == NULL, "menu: SetMenu(NULL) detaches menu");
    RECT restored_client;
    GetClientRect(host, &restored_client);
    check(restored_client.bottom == before_client.bottom,
          "menu: detaching menu restores full client height");

    test_menu_destroy_attached(host, bar, before_client.bottom);
    DestroyWindow(host);
}

static void test_win32_menus(void)
{
    test_menu_crud_and_queries();
    test_menu_state_and_radio();
    test_menu_info();
    test_menu_item_info_api();
    test_menu_modify_replaces_submenu();
    test_menu_remove_vs_delete();
    test_menu_shared_dag_walk();
    test_menu_resource_loading();
    test_menu_metrics_and_adjust_rect();
    test_menu_invalid_create_handle();
    test_menu_window_bar_layout();
    test_menu_system_menu();
}

typedef struct MenuGuiState {
    int enter_loop_count;
    int exit_loop_count;
    int init_menu_count;
    int init_popup_count;
    int open_command_count;
    int subitem_command_count;
    int action_command_count;
    int f10_consumed_count;
    int ignored_close_count;
    int unexpected_char_count;
    UINT context_command_returned;
    UINT dropdown_command_returned;
    HMENU context_menu;
    HMENU dropdown_menu;
    HWND other_window;
} MenuGuiState;

static MenuGuiState g_menu_gui;

static LRESULT CALLBACK menu_gui_wndproc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    switch (msg) {
    case WM_ENTERMENULOOP: g_menu_gui.enter_loop_count++; return 0;
    case WM_EXITMENULOOP: g_menu_gui.exit_loop_count++; return 0;
    case WM_INITMENU: g_menu_gui.init_menu_count++; return 0;
    case WM_INITMENUPOPUP: g_menu_gui.init_popup_count++; return 0;
    case WM_COMMAND:
        if (LOWORD(wparam) == TEST_MENU_COMMAND_OPEN) {
            g_menu_gui.open_command_count++;
        } else if (LOWORD(wparam) == TEST_MENU_COMMAND_SUBITEM) {
            g_menu_gui.subitem_command_count++;
        } else if (LOWORD(wparam) == TEST_MENU_COMMAND_ACTION) {
            g_menu_gui.action_command_count++;
        }

        return 0;
    case WM_LBUTTONDOWN: {
        int click_x = (short)LOWORD(lparam);
        int click_y = (short)HIWORD(lparam);

        if (click_x >= TEST_MENU_DROPDOWN_MIN_X && click_y >= TEST_MENU_DROPDOWN_MIN_Y &&
            click_y < TEST_MENU_DROPDOWN_MAX_Y) {
            POINT screen_point = {click_x, click_y + TEST_MENU_DROPDOWN_OFFSET_Y};
            ClientToScreen(hwnd, &screen_point);
            UINT chosen = (UINT)TrackPopupMenuEx(g_menu_gui.dropdown_menu, TPM_RETURNCMD,
                                                 screen_point.x, screen_point.y, hwnd, NULL);
            g_menu_gui.dropdown_command_returned = chosen;
        }

        return 0;
    }
    case WM_RBUTTONUP: {
        POINT screen_point = {(short)LOWORD(lparam), (short)HIWORD(lparam)};
        ClientToScreen(hwnd, &screen_point);
        UINT chosen = (UINT)TrackPopupMenuEx(g_menu_gui.context_menu, TPM_RETURNCMD, screen_point.x,
                                             screen_point.y, hwnd, NULL);
        g_menu_gui.context_command_returned = chosen;
        return 0;
    }
    case WM_CLOSE:
        if (g_menu_gui.ignored_close_count == 0) {
            g_menu_gui.ignored_close_count++;
            return 0;
        }

        if (g_menu_gui.other_window) {
            DestroyWindow(g_menu_gui.other_window);
            g_menu_gui.other_window = NULL;
        }

        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }

    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

static int run_menu_gui_mode(void)
{
    memset(&g_menu_gui, 0, sizeof g_menu_gui);

    HINSTANCE instance = register_menu_test_class(L"PetraMenuGuiTestClass", menu_gui_wndproc);
    register_menu_test_class(L"PetraMenuOtherTestClass", DefWindowProcW);

    HMENU bar = CreateMenu();
    HMENU file_menu = CreatePopupMenu();
    HMENU more_menu = CreatePopupMenu();
    AppendMenuW(more_menu, MF_STRING, TEST_MENU_COMMAND_SUBITEM, L"&SubItem");
    AppendMenuW(file_menu, MF_STRING, TEST_MENU_COMMAND_OPEN, L"&Open");
    AppendMenuW(file_menu, MF_POPUP, (UINT_PTR)more_menu, L"&More");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)file_menu, L"&File");
    AppendMenuW(bar, MF_STRING, TEST_MENU_COMMAND_ACTION, L"&Action");

    g_menu_gui.context_menu = CreatePopupMenu();
    AppendMenuW(g_menu_gui.context_menu, MF_STRING, TEST_MENU_COMMAND_CONTEXT, L"&Context");

    g_menu_gui.dropdown_menu = CreatePopupMenu();
    AppendMenuW(g_menu_gui.dropdown_menu, MF_STRING, TEST_MENU_COMMAND_DROPDOWN, L"&DropItem");

    g_menu_gui.other_window = CreateWindowExW(
        0, L"PetraMenuOtherTestClass", L"MenuFocusOther", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
        TEST_MENU_OTHER_WINDOW_X, TEST_MENU_WINDOW_POS, TEST_MENU_OTHER_WINDOW_WIDTH,
        TEST_MENU_OTHER_WINDOW_HEIGHT, NULL, NULL, instance, NULL);

    HWND window = CreateWindowExW(0, L"PetraMenuGuiTestClass", L"MenuGuiTest",
                                  WS_OVERLAPPEDWINDOW | WS_VISIBLE, TEST_MENU_WINDOW_POS,
                                  TEST_MENU_WINDOW_POS, TEST_MENU_WINDOW_WIDTH,
                                  TEST_MENU_WINDOW_HEIGHT, NULL, bar, instance, NULL);

    if (!window) {
        printf("menu-gui: FAIL create window\n");
        return 1;
    }

    HWND focus_child =
        CreateWindowExW(0, L"BUTTON", L"Btn", WS_CHILD | WS_VISIBLE, TEST_MENU_BUTTON_POS,
                        TEST_MENU_BUTTON_POS, TEST_MENU_CHILD_SIDE, TEST_MENU_BUTTON_HEIGHT, window,
                        (HMENU)(UINT_PTR)TEST_MENU_CHILD_ID, instance, NULL);
    ShowWindow(window, SW_SHOW);
    UpdateWindow(window);

    if (focus_child) {
        SetFocus(focus_child);
    }

    MSG message;

    while (GetMessageW(&message, NULL, 0, 0) > 0) {
        if (message.message == WM_SYSKEYDOWN && message.wParam == VK_F10 &&
            g_menu_gui.f10_consumed_count == 0) {
            g_menu_gui.f10_consumed_count++;
            continue;
        }

        if (message.message == WM_CHAR) {
            g_menu_gui.unexpected_char_count++;
        }

        TranslateMessage(&message);
        DispatchMessageW(&message);
    }

    DestroyMenu(g_menu_gui.context_menu);
    DestroyMenu(g_menu_gui.dropdown_menu);

    int passed = g_menu_gui.enter_loop_count == TEST_MENU_GUI_EXPECTED_LOOPS &&
                 g_menu_gui.exit_loop_count == TEST_MENU_GUI_EXPECTED_LOOPS &&
                 g_menu_gui.init_menu_count >= TEST_MENU_GUI_MIN_INIT_MENUS &&
                 g_menu_gui.init_popup_count >= TEST_MENU_GUI_EXPECTED_LOOPS &&
                 g_menu_gui.open_command_count == TEST_MENU_GUI_EXPECTED_OPENS &&
                 g_menu_gui.subitem_command_count == 1 && g_menu_gui.action_command_count == 0 &&
                 g_menu_gui.f10_consumed_count == 1 && g_menu_gui.ignored_close_count == 1 &&
                 g_menu_gui.unexpected_char_count == 0 &&
                 g_menu_gui.context_command_returned == TEST_MENU_COMMAND_CONTEXT &&
                 g_menu_gui.dropdown_command_returned == TEST_MENU_COMMAND_DROPDOWN;
    printf("menu-gui: %s (enter=%d exit=%d init=%d popup=%d open=%d sub=%d act=%d f10=%d close=%d "
           "chr=%d ctx=%u drop=%u)\n",
           passed ? "PASS" : "FAIL", g_menu_gui.enter_loop_count, g_menu_gui.exit_loop_count,
           g_menu_gui.init_menu_count, g_menu_gui.init_popup_count, g_menu_gui.open_command_count,
           g_menu_gui.subitem_command_count, g_menu_gui.action_command_count,
           g_menu_gui.f10_consumed_count, g_menu_gui.ignored_close_count,
           g_menu_gui.unexpected_char_count, g_menu_gui.context_command_returned,
           g_menu_gui.dropdown_command_returned);
    return passed ? 0 : 1;
}

static LRESULT CALLBACK menu_repeat_wndproc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    switch (msg) {
    case WM_ENTERMENULOOP: g_menu_gui.enter_loop_count++; return 0;
    case WM_EXITMENULOOP: g_menu_gui.exit_loop_count++; return 0;
    case WM_COMMAND:
        if (LOWORD(wparam) == TEST_MENU_COMMAND_OPEN) {
            g_menu_gui.open_command_count++;
        }

        return 0;
    case WM_CLOSE: DestroyWindow(hwnd); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }

    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

static void write_menu_repeat_report(const char *result_path, const char *report, int report_len)
{
    if (!result_path || report_len <= 0) {
        return;
    }

    HANDLE file = CreateFileA(result_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, NULL);

    if (file == INVALID_HANDLE_VALUE) {
        return;
    }

    DWORD written = 0;
    WriteFile(file, report, (DWORD)report_len, &written, NULL);
    CloseHandle(file);
}

static int run_menu_repeat_mode(const char *result_path)
{
    memset(&g_menu_gui, 0, sizeof g_menu_gui);

    HINSTANCE instance = register_menu_test_class(L"PetraMenuRepeatTestClass", menu_repeat_wndproc);

    HMENU bar = CreateMenu();
    HMENU file_menu = CreatePopupMenu();
    AppendMenuW(file_menu, MF_STRING, TEST_MENU_COMMAND_OPEN, L"&Open");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)file_menu, L"&File");
    AppendMenuW(bar, MF_STRING, TEST_MENU_COMMAND_ACTION, L"&Action");

    HWND window = CreateWindowExW(0, L"PetraMenuRepeatTestClass", L"MenuRepeatTest",
                                  WS_OVERLAPPEDWINDOW | WS_VISIBLE, TEST_MENU_WINDOW_POS,
                                  TEST_MENU_WINDOW_POS, TEST_MENU_WINDOW_WIDTH,
                                  TEST_MENU_WINDOW_HEIGHT, NULL, bar, instance, NULL);

    if (!window) {
        return 1;
    }

    ShowWindow(window, SW_SHOW);
    UpdateWindow(window);

    MSG message;

    while (GetMessageW(&message, NULL, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }

    int passed = g_menu_gui.enter_loop_count == TEST_MENU_REPEAT_EXPECTED_LOOPS &&
                 g_menu_gui.exit_loop_count == TEST_MENU_REPEAT_EXPECTED_LOOPS &&
                 g_menu_gui.open_command_count == TEST_MENU_REPEAT_EXPECTED_OPENS;
    char report[TEST_MENU_REPEAT_OUTPUT_CAPACITY];
    int report_len = snprintf(report, sizeof report, "menu-repeat: %s (enter=%d exit=%d open=%d)\n",
                              passed ? "PASS" : "FAIL", g_menu_gui.enter_loop_count,
                              g_menu_gui.exit_loop_count, g_menu_gui.open_command_count);
    printf("%s", report);
    write_menu_repeat_report(result_path, report, report_len);
    return passed ? 0 : 1;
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

typedef struct NcScrollGuiState {
    int tracking_leave;
    int saw_leave;
    int out_of_client_moves;
    int line_up_count;
    int end_scroll_count;
    int client_lbutton_up_count;
    int client_rbutton_up_count;
    HWND sibling_child;
} NcScrollGuiState;

static NcScrollGuiState g_ncscroll_gui;

static LRESULT CALLBACK ncscroll_gui_wndproc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    switch (msg) {
    case WM_MOUSEMOVE: {
        int mouse_x = (short)LOWORD(lparam);
        int mouse_y = (short)HIWORD(lparam);
        RECT client_rect;
        GetClientRect(hwnd, &client_rect);

        if (mouse_x < 0 || mouse_y < 0 || mouse_x >= client_rect.right ||
            mouse_y >= client_rect.bottom) {
            g_ncscroll_gui.out_of_client_moves++;
        }

        if (!g_ncscroll_gui.tracking_leave) {
            TRACKMOUSEEVENT track_event;
            memset(&track_event, 0, sizeof track_event);
            track_event.cbSize = sizeof track_event;
            track_event.dwFlags = TME_LEAVE;
            track_event.hwndTrack = hwnd;

            if (TrackMouseEvent(&track_event)) {
                g_ncscroll_gui.tracking_leave = 1;
            }
        }

        return 0;
    }
    case WM_MOUSELEAVE:
        g_ncscroll_gui.tracking_leave = 0;
        g_ncscroll_gui.saw_leave++;
        return 0;
    case WM_VSCROLL:
        if (LOWORD(wparam) == SB_LINEUP) {
            g_ncscroll_gui.line_up_count++;

            if (g_ncscroll_gui.sibling_child) {
                DestroyWindow(g_ncscroll_gui.sibling_child);
                g_ncscroll_gui.sibling_child = NULL;
            }
        } else if (LOWORD(wparam) == SB_ENDSCROLL) {
            g_ncscroll_gui.end_scroll_count++;
        }

        return 0;
    case WM_LBUTTONUP: g_ncscroll_gui.client_lbutton_up_count++; return 0;
    case WM_RBUTTONUP: g_ncscroll_gui.client_rbutton_up_count++; return 0;
    case WM_CLOSE: DestroyWindow(hwnd); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }

    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

static int run_ncscroll_gui_mode(void)
{
    enum {
        GUI_WINDOW_X = 120,
        GUI_WINDOW_Y = 120,
        GUI_WINDOW_WIDTH = 260,
        GUI_WINDOW_HEIGHT = 200,
        GUI_SIBLING_ID = 901,
        GUI_SIBLING_SIZE = 20,
        GUI_SCROLL_MAX = 100,
        GUI_SCROLL_PAGE = 20,
        GUI_SCROLL_POS = 10,
    };

    memset(&g_ncscroll_gui, 0, sizeof g_ncscroll_gui);

    WNDCLASSW window_class;
    memset(&window_class, 0, sizeof window_class);
    window_class.lpfnWndProc = ncscroll_gui_wndproc;
    window_class.hInstance = GetModuleHandleW(NULL);
    window_class.hbrBackground = (HBRUSH)GetStockObject(WHITE_BRUSH);
    window_class.lpszClassName = L"PetraNcScrollGuiTestClass";
    RegisterClassW(&window_class);

    HWND window = CreateWindowExW(0, window_class.lpszClassName, L"NcScrollGuiTest",
                                  WS_OVERLAPPEDWINDOW | WS_VISIBLE | WS_VSCROLL, GUI_WINDOW_X,
                                  GUI_WINDOW_Y, GUI_WINDOW_WIDTH, GUI_WINDOW_HEIGHT, NULL, NULL,
                                  window_class.hInstance, NULL);

    if (!window) {
        printf("ncscroll-gui: FAIL create window\n");
        return 1;
    }

    g_ncscroll_gui.sibling_child = CreateWindowExW(
        0, L"STATIC", L"", WS_CHILD | WS_VISIBLE, 0, 0, GUI_SIBLING_SIZE, GUI_SIBLING_SIZE, window,
        (HMENU)(UINT_PTR)GUI_SIBLING_ID, window_class.hInstance, NULL);

    SCROLLINFO scroll_info;
    memset(&scroll_info, 0, sizeof scroll_info);
    scroll_info.cbSize = sizeof scroll_info;
    scroll_info.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
    scroll_info.nMin = 0;
    scroll_info.nMax = GUI_SCROLL_MAX;
    scroll_info.nPage = GUI_SCROLL_PAGE;
    scroll_info.nPos = GUI_SCROLL_POS;
    SetScrollInfo(window, SB_VERT, &scroll_info, TRUE);
    ShowWindow(window, SW_SHOW);
    UpdateWindow(window);

    MSG message;

    while (GetMessageW(&message, NULL, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }

    int passed = g_ncscroll_gui.saw_leave >= 1 && g_ncscroll_gui.out_of_client_moves == 0 &&
                 g_ncscroll_gui.line_up_count >= 1 && g_ncscroll_gui.end_scroll_count >= 1 &&
                 g_ncscroll_gui.client_lbutton_up_count == 0 &&
                 g_ncscroll_gui.client_rbutton_up_count == 0 &&
                 g_ncscroll_gui.sibling_child == NULL;
    printf("ncscroll-gui: %s (leave=%d ooc_move=%d lineup=%d end=%d lbtnup=%d rbtnup=%d)\n",
           passed ? "PASS" : "FAIL", g_ncscroll_gui.saw_leave, g_ncscroll_gui.out_of_client_moves,
           g_ncscroll_gui.line_up_count, g_ncscroll_gui.end_scroll_count,
           g_ncscroll_gui.client_lbutton_up_count, g_ncscroll_gui.client_rbutton_up_count);
    return passed ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc >= 3 && strcmp(argv[1], "--child-hwnd") == 0) {
        return run_child_hwnd_mode(argv[2]);
    }

    if (argc >= 2 && strcmp(argv[1], "--dwp-exit") == 0) {
        return run_dwp_exit_mode();
    }

    if (argc >= 2 && strcmp(argv[1], "--ncscroll-gui") == 0) {
        return run_ncscroll_gui_mode();
    }

    if (argc >= 2 && strcmp(argv[1], "--menu-gui") == 0) {
        return run_menu_gui_mode();
    }

    if (argc >= 2 && strcmp(argv[1], "--menu-repeat") == 0) {
        return run_menu_repeat_mode(argc >= 3 ? argv[2] : NULL);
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
    test_icons_and_bitmaps();
    test_caret_trackmouse_and_scrollbars();
    test_win32_menus();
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

/* aitest.cpp -- End-to-end QEMU test for the PetraOS assistant stack:
 *   1. Privacy path tags (C:\private + monotonic inheritance + socket/DNS block +
 * PetraPipePeerPrivacy)
 *   2. System AI Bus (\\.\pipe\ai daemon + streaming client + privacy cloud enforcement +
 * open-before-taint)
 *   3. Kernel-Native Computer Use (PetraUiTreeQuery GDI text + ES_PASSWORD mask + PetraUiSendInput
 * no cursor steal)
 *   4. Transactional Agent Sandboxes helper modes (--tx-setup, --tx-work, --tx-check-untouched,
 * --tx-check-committed)
 */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

typedef unsigned __int64 u64;
typedef unsigned __int32 u32;
typedef __int64 i64;

typedef u64(WINAPI *FnPrivacyQuery)(u32 *out_blocked, char *out_reason, u32 cap);
typedef u64(WINAPI *FnUiTreeQuery)(u32 flags, char *out_buf, u32 cap);
typedef u64(WINAPI *FnUiSendInput)(u64 hwnd, u32 kind, i64 p1, i64 p2);

static int g_fail = 0;

static void check(bool ok, const char *what)
{
    if (ok) {
        printf("  PASS: %s\n", what);
    } else {
        printf("  FAIL: %s (err=%lu, wsa=%d)\n", what, (unsigned long)GetLastError(),
               WSAGetLastError());
        g_fail++;
    }

    fflush(stdout);
}

static bool write_text_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    if (!f) {
        return false;
    }

    fwrite(text, 1, strlen(text), f);
    fclose(f);
    return true;
}

static bool read_text_file(const char *path, char *out, size_t cap)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return false;
    }

    size_t n = fread(out, 1, cap - 1, f);
    out[n] = 0;
    fclose(f);
    return true;
}

static DWORD run_wait(const char *cmd)
{
    STARTUPINFOA si = {};
    PROCESS_INFORMATION pi = {};
    si.cb = sizeof si;
    char buf[512];
    snprintf(buf, sizeof buf, "%s", cmd);

    if (!CreateProcessA(NULL, buf, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        return 999;
    }

    WaitForSingleObject(pi.hProcess, 30000);
    DWORD code = 999;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return code;
}

static HANDLE spawn_bg(const char *cmd)
{
    STARTUPINFOA si = {};
    PROCESS_INFORMATION pi = {};
    si.cb = sizeof si;
    char buf[512];
    snprintf(buf, sizeof buf, "%s", cmd);

    if (!CreateProcessA(NULL, buf, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        return NULL;
    }

    CloseHandle(pi.hThread);
    return pi.hProcess;
}

static int pipe_req(const char *pipe, const char *req, char *resp, size_t cap)
{
    HANDLE h = INVALID_HANDLE_VALUE;
    for (int i = 0; i < 40; i++) {
        h = CreateFileA(pipe, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            break;
        }

        Sleep(25);
    }

    if (h == INVALID_HANDLE_VALUE) {
        return 0;
    }

    DWORD wr = 0;
    WriteFile(h, req, (DWORD)strlen(req), &wr, NULL);
    size_t pos = 0;
    while (pos + 1 < cap) {
        DWORD got = 0;
        if (!ReadFile(h, resp + pos, (DWORD)(cap - 1 - pos), &got, NULL) || got == 0) {
            break;
        }

        pos += got;
        resp[pos] = 0;

        if (strstr(resp, "\"done\":true") || strstr(resp, "\"error\"") ||
            strstr(resp, "\"ok\":true")) {
            break;
        }
    }
    resp[pos] = 0;
    CloseHandle(h);
    return 1;
}

/* ------------------------------------------- Child: Privacy & Inheritance */

static int mode_child_inherit(void)
{
    FnPrivacyQuery q =
        (FnPrivacyQuery)GetProcAddress(GetModuleHandleA("kernel32.dll"), "PetraPrivacyQuery");
    u32 blk = 0;
    char reason[128] = "";
    u64 r = q ? q(&blk, reason, sizeof reason) : 0;
    return (r == 1 && blk == 1 && strstr(reason, "private") != NULL) ? 0 : 1;
}

static int mode_child_priv(void)
{
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    FnPrivacyQuery q =
        (FnPrivacyQuery)GetProcAddress(GetModuleHandleA("kernel32.dll"), "PetraPrivacyQuery");
    u32 blk = 99;
    char reason[128] = "";
    check(q != NULL && q(&blk, reason, sizeof reason) == 0 && blk == 0,
          "clean child starts untainted");

    /* H2: open UDP socket BEFORE taint, then read C:\private\aitest_tmp.txt, then sendto/send MUST
     * fail! */
    SOCKET pre_s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in pre_sin = {};
    pre_sin.sin_family = AF_INET;
    pre_sin.sin_port = htons(5353);
    pre_sin.sin_addr.s_addr = htonl(0x01010101u);
    int pre_c = connect(pre_s, (sockaddr *)&pre_sin, sizeof pre_sin);
    check(pre_c == 0, "pre-taint UDP connect to 1.1.1.1:5353 succeeded");

    /* Read from C:\private\aitest_tmp.txt -> must taint process */
    char buf[64] = "";
    check(read_text_file("C:\\private\\aitest_tmp.txt", buf, sizeof buf) &&
              strstr(buf, "TOP_SECRET"),
          "read C:\\private\\aitest_tmp.txt succeeds");
    check(q(&blk, reason, sizeof reason) == 1 && blk == 1 && strstr(reason, "private") != NULL,
          "PetraPrivacyQuery reports tainted after reading C:\\private");

    /* H2: sending on pre-taint connected socket MUST now fail with WSAEACCES */
    int sr = send(pre_s, "leak", 4, 0);
    check(sr == SOCKET_ERROR && WSAGetLastError() == WSAEACCES,
          "H2: send() on socket connected before taint fails with WSAEACCES");
    closesocket(pre_s);

    /* H3: moving a file out of C:\private MUST be refused */
    check(MoveFileA("C:\\private\\aitest_tmp.txt", "C:\\Temp\\escaped.txt") == 0,
          "H3: MoveFile out of C:\\private is refused");

    /* External TCP connect MUST fail with WSAEACCES */
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in sin = {};
    sin.sin_family = AF_INET;
    sin.sin_port = htons(80);
    sin.sin_addr.s_addr = htonl(0x01010101u); /* 1.1.1.1 */
    int cr = connect(s, (sockaddr *)&sin, sizeof sin);
    check(cr == SOCKET_ERROR && WSAGetLastError() == WSAEACCES,
          "tainted external connect fails with WSAEACCES");
    closesocket(s);

    /* External DNS lookup MUST fail with WSAEACCES */
    addrinfo hints = {}, *res = NULL;
    hints.ai_family = AF_INET;
    int gr = getaddrinfo("example.com", "80", &hints, &res);

    if (res) {
        freeaddrinfo(res);
    }

    check(gr == WSAEACCES, "tainted external DNS fails with WSAEACCES");

    /* Loopback connect MUST NOT fail with WSAEACCES */
    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in lsin = {};
    lsin.sin_family = AF_INET;
    lsin.sin_port = htons(19999);
    lsin.sin_addr.s_addr = htonl(0x7F000001u);
    connect(ls, (sockaddr *)&lsin, sizeof lsin);
    check(WSAGetLastError() != WSAEACCES,
          "tainted loopback socket is not blocked by privacy policy");
    closesocket(ls);

    /* Grandchild MUST inherit net_blocked monotonically */
    check(run_wait("C:\\PetraOS\\system\\aitest.exe --child-inherit") == 0,
          "grandchild monotonically inherits privacy taint");

    /* AI Bus MUST refuse cloud routing for tainted pipe peer */
    char resp[1024] = "";
    check(pipe_req("\\\\.\\pipe\\ai_test", "{\"prompt\":\"leak me\",\"tier\":\"deep\"}\n", resp,
                   sizeof resp) &&
              strstr(resp, "privacy_blocked_cloud") != NULL,
          "ai daemon enforces PetraPipePeerPrivacy and blocks cloud routing");

    WSACleanup();
    return g_fail ? 1 : 0;
}

/* Open pipe BEFORE reading private file -> taint -> write request: must STILL be caught! */
static int mode_child_open_first(void)
{
    HANDLE h = INVALID_HANDLE_VALUE;
    for (int i = 0; i < 40; i++) {
        h = CreateFileA("\\\\.\\pipe\\ai_test", GENERIC_READ | GENERIC_WRITE, 0, NULL,
                        OPEN_EXISTING, 0, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            break;
        }

        Sleep(25);
    }

    if (h == INVALID_HANDLE_VALUE) {
        return 2;
    }

    char buf[64] = "";

    if (!read_text_file("C:\\private\\aitest_tmp.txt", buf, sizeof buf)) {
        CloseHandle(h);
        return 3;
    }

    const char *req = "{\"prompt\":\"open-first-bypass\",\"tier\":\"deep\"}\n";
    DWORD wr = 0;
    WriteFile(h, req, (DWORD)strlen(req), &wr, NULL);
    char resp[1024] = "";
    size_t pos = 0;
    while (pos + 1 < sizeof resp) {
        DWORD got = 0;
        if (!ReadFile(h, resp + pos, (DWORD)(sizeof resp - 1 - pos), &got, NULL) || got == 0) {
            break;
        }

        pos += got;
        resp[pos] = 0;

        if (strstr(resp, "\"done\":true") || strstr(resp, "\"error\"")) {
            break;
        }
    }
    resp[pos] = 0;
    CloseHandle(h);
    return strstr(resp, "privacy_blocked_cloud") != NULL ? 0 : 4;
}

/* ------------------------------------------- Computer Use test */

static int g_cu_clicked = 0;
static char g_cu_char = 0;

static LRESULT CALLBACK cu_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        TextOutA(dc, 12, 10, "HelloGDI_CU", 11);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == 101) {
            g_cu_clicked = 1;
        }

        return 0;
    case WM_CHAR: g_cu_char = (char)wp; return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

static int test_computer_use(void)
{
    HMODULE u32m = GetModuleHandleA("user32.dll");
    if (!u32m) {
        u32m = LoadLibraryA("user32.dll");
    }

    FnUiTreeQuery qtree = (FnUiTreeQuery)GetProcAddress(u32m, "PetraUiTreeQuery");
    FnUiSendInput qin = (FnUiSendInput)GetProcAddress(u32m, "PetraUiSendInput");
    check(qtree != NULL && qin != NULL, "PetraUiTreeQuery and PetraUiSendInput resolved");

    if (!qtree || !qin) {
        return 1;
    }

    WNDCLASSA wc = {};
    wc.lpfnWndProc = cu_wndproc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "CuTestWnd";
    RegisterClassA(&wc);

    HWND hw = CreateWindowExA(0, "CuTestWnd", "CU Test Window", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                              40, 40, 320, 220, NULL, NULL, wc.hInstance, NULL);
    HWND hbtn = CreateWindowExA(0, "BUTTON", "ClickMe", WS_CHILD | WS_VISIBLE, 20, 50, 100, 30, hw,
                                (HMENU)(UINT_PTR)101, wc.hInstance, NULL);
    HWND hpw = CreateWindowExA(0, "EDIT", "TopSecretPw", WS_CHILD | WS_VISIBLE | ES_PASSWORD, 20,
                               95, 160, 24, hw, (HMENU)(UINT_PTR)102, wc.hInstance, NULL);
    check(hw && hbtn && hpw, "created CU test window + button + ES_PASSWORD edit");

    InvalidateRect(hw, NULL, TRUE);
    UpdateWindow(hw);

    char *tree = (char *)malloc(65536);
    u64 n = qtree(0, tree, 65536);
    check(n > 20 && strstr(tree, "CU Test Window") != NULL,
          "PetraUiTreeQuery includes window title");
    check(strstr(tree, "ClickMe") != NULL, "PetraUiTreeQuery includes child BUTTON control");
    check(strstr(tree, "HelloGDI_CU") != NULL,
          "PetraUiTreeQuery captures GDI TextOutA text + rect");
    check(strstr(tree, "TopSecretPw") == NULL && strstr(tree, "****") != NULL,
          "PetraUiTreeQuery masks ES_PASSWORD field");
    free(tree);

    POINT cur0 = {0, 0}, cur1 = {0, 0};
    GetCursorPos(&cur0);
    /* Targeted click at button center (client 50, 65) + targeted char 'Z' */
    check(qin((u64)(UINT_PTR)hw, 4, 50, 65) == 1, "PetraUiSendInput click posted");
    check(qin((u64)(UINT_PTR)hw, 8, 'Z', 0) == 1, "PetraUiSendInput WM_CHAR posted");

    MSG m;
    for (int i = 0; i < 40 && (!g_cu_clicked || g_cu_char != 'Z'); i++) {
        while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessageA(&m);
        }
        Sleep(5);
    }
    GetCursorPos(&cur1);
    check(g_cu_clicked == 1, "targeted virtual click activated child BUTTON");
    check(g_cu_char == 'Z', "targeted virtual WM_CHAR delivered to window");
    check(cur0.x == cur1.x && cur0.y == cur1.y,
          "physical cursor position untouched by PetraUiSendInput");
    check(qin(0x12345678ull, 4, 1, 1) == 0, "PetraUiSendInput rejects invalid HWND");

    DestroyWindow(hw);
    return g_fail ? 1 : 0;
}

/* ------------------------------------------- Transactional Sandbox helpers */

static int mode_tx_setup(void)
{
    CreateDirectoryA("C:\\Temp", NULL);
    DeleteFileA("C:\\Temp\\tx_new.txt");

    if (!write_text_file("C:\\Temp\\tx_orig.txt", "ORIGINAL")) {
        return 1;
    }

    if (!write_text_file("C:\\Temp\\tx_del.txt", "DELETE_ME")) {
        return 1;
    }

    printf("aitest: tx setup ok\n");
    return 0;
}

static int mode_tx_work(void)
{
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    check(write_text_file("C:\\Temp\\tx_orig.txt", "MODIFIED"), "tx modify existing file");
    /* H8: case-only rename of modified file must NOT delete it on commit */
    check(MoveFileA("C:\\Temp\\tx_orig.txt", "C:\\Temp\\TX_ORIG.TXT") != 0,
          "H8: case-only rename in tx succeeds");
    check(write_text_file("C:\\Temp\\tx_new.txt", "CREATED"), "tx create new file");
    /* H6: CopyFile inside sandbox (overwrite existing staged file) must not touch real C: */
    check(CopyFileA("C:\\Temp\\tx_new.txt", "C:\\Temp\\tx_copy.txt", FALSE) != 0,
          "H6: CopyFile create in tx");
    check(CopyFileA("C:\\Temp\\tx_orig.txt", "C:\\Temp\\tx_copy.txt", FALSE) != 0,
          "H6: CopyFile overwrite in tx");
    check(DeleteFileA("C:\\Temp\\tx_copy.txt") != 0, "H6: delete staged copy in tx");
    check(DeleteFileA("C:\\Temp\\tx_del.txt") != 0, "tx delete existing file");

    /* M17: directory listing inside sandbox sees staged new file and hides deleted file */
    WIN32_FIND_DATAA fd;
    HANDLE hf = FindFirstFileA("C:\\Temp\\tx_*", &fd);
    bool saw_new = false, saw_del = false;

    if (hf != INVALID_HANDLE_VALUE) {
        do {
            if (_stricmp(fd.cFileName, "tx_new.txt") == 0) {
                saw_new = true;
            }

            if (_stricmp(fd.cFileName, "tx_del.txt") == 0) {
                saw_del = true;
            }
        } while (FindNextFileA(hf, &fd));
        FindClose(hf);
    }

    check(saw_new && !saw_del, "M17: readdir in tx shows staged new file and hides deleted file");

    /* Read-your-own-writes inside sandbox */
    char buf[64] = "";
    check(read_text_file("C:\\Temp\\tx_new.txt", buf, sizeof buf) && strcmp(buf, "CREATED") == 0,
          "tx read-your-own-write sees staged new file");
    check(read_text_file("C:\\Temp\\tx_orig.txt", buf, sizeof buf) && strcmp(buf, "MODIFIED") == 0,
          "tx read-your-own-write sees staged modified file");
    check(GetFileAttributesA("C:\\Temp\\tx_del.txt") == INVALID_FILE_ATTRIBUTES,
          "tx deleted file appears absent inside sandbox");

    /* Protected system path MUST stay blocked even inside tx */
    HANDLE pe = CreateFileA("C:\\PetraOS\\system\\evil_tx.txt", GENERIC_WRITE, 0, NULL,
                            CREATE_ALWAYS, 0, NULL);
    check(pe == INVALID_HANDLE_VALUE, "tx still blocks writes to C:\\PetraOS\\system");

    /* Outbound network MUST be blocked under default --net=none */
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in sin = {};
    sin.sin_family = AF_INET;
    sin.sin_port = htons(80);
    sin.sin_addr.s_addr = htonl(0x01010101u);
    int cr = connect(s, (sockaddr *)&sin, sizeof sin);
    check(cr == SOCKET_ERROR && WSAGetLastError() == WSAEACCES,
          "tx --net=none blocks outbound socket");
    closesocket(s);
    WSACleanup();
    return g_fail ? 1 : 0;
}

static int mode_tx_check(bool committed)
{
    char buf[64] = "";

    if (!committed) {
        check(read_text_file("C:\\Temp\\tx_orig.txt", buf, sizeof buf) &&
                  strcmp(buf, "ORIGINAL") == 0,
              "C:\\Temp\\tx_orig.txt UNTOUCHED before commit");
        check(GetFileAttributesA("C:\\Temp\\tx_del.txt") != INVALID_FILE_ATTRIBUTES,
              "C:\\Temp\\tx_del.txt STILL EXISTS before commit");
        check(GetFileAttributesA("C:\\Temp\\tx_new.txt") == INVALID_FILE_ATTRIBUTES,
              "C:\\Temp\\tx_new.txt ABSENT before commit");
    } else {
        check(read_text_file("C:\\Temp\\tx_orig.txt", buf, sizeof buf) &&
                  strcmp(buf, "MODIFIED") == 0,
              "C:\\Temp\\tx_orig.txt updated after tx commit");
        check(read_text_file("C:\\Temp\\tx_new.txt", buf, sizeof buf) &&
                  strcmp(buf, "CREATED") == 0,
              "C:\\Temp\\tx_new.txt materialized after tx commit");
        check(GetFileAttributesA("C:\\Temp\\tx_del.txt") == INVALID_FILE_ATTRIBUTES,
              "C:\\Temp\\tx_del.txt deleted after tx commit");
        DeleteFileA("C:\\Temp\\tx_orig.txt");
        DeleteFileA("C:\\Temp\\tx_new.txt");
    }

    return g_fail ? 1 : 0;
}

/* ------------------------------------------- Main */

int main(int argc, char **argv)
{
    if (argc >= 2) {
        if (strcmp(argv[1], "--mk-private") == 0) {
            CreateDirectoryA("C:\\private", NULL);
            return write_text_file("C:\\private\\aitest_tmp.txt", "TOP_SECRET_DATA") ? 0 : 1;
        }

        if (strcmp(argv[1], "--child-priv") == 0) {
            return mode_child_priv();
        }

        if (strcmp(argv[1], "--child-inherit") == 0) {
            return mode_child_inherit();
        }

        if (strcmp(argv[1], "--child-open-first") == 0) {
            return mode_child_open_first();
        }

        if (strcmp(argv[1], "--cu") == 0) {
            return test_computer_use();
        }

        if (strcmp(argv[1], "--tx-setup") == 0) {
            return mode_tx_setup();
        }

        if (strcmp(argv[1], "--tx-work") == 0) {
            return mode_tx_work();
        }

        if (strcmp(argv[1], "--tx-check-untouched") == 0) {
            return mode_tx_check(false);
        }

        if (strcmp(argv[1], "--tx-check-committed") == 0) {
            return mode_tx_check(true);
        }
    }

    printf("aitest: running assistant stack verification\n");
    CreateDirectoryA("C:\\Temp", NULL);
    check(write_text_file("C:\\Temp\\ai_mock.cfg",
                          "provider=mock\nmodel=mock-1\ndefault_tier=deep\n"),
          "write mock ai.cfg");

    /* 1. Start ai.exe --daemon while parent is CLEAN */
    HANDLE h_ai = spawn_bg("C:\\PetraOS\\system\\ai.exe --daemon --pipe \\\\.\\pipe\\ai_test --cfg "
                           "C:\\Temp\\ai_mock.cfg");
    check(h_ai != NULL, "spawned ai.exe --daemon");
    Sleep(150);

    /* 1a. Verify clean client streams response over \\.\pipe\ai_test */
    char clean_resp[1024] = "";
    check(pipe_req("\\\\.\\pipe\\ai_test", "{\"prompt\":\"hello petra\",\"tier\":\"deep\"}\n",
                   clean_resp, sizeof clean_resp) &&
              strstr(clean_resp, "[mock-cloud] hello petra") != NULL &&
              strstr(clean_resp, "\"done\":true") != NULL,
          "clean client streams response from ai.exe --daemon");

    /* 1b. Create C:\private\aitest_tmp.txt in a throwaway helper so parent stays untainted */
    check(run_wait("C:\\PetraOS\\system\\aitest.exe --mk-private") == 0,
          "create C:\\private\\aitest_tmp.txt via helper");

    /* 1c. Test privacy taint + socket/DNS block + grandchild inheritance + peer pipe block */
    check(run_wait("C:\\PetraOS\\system\\aitest.exe --child-priv") == 0,
          "privacy path tags + socket/DNS block + inheritance + peer pipe block");
    check(run_wait("C:\\PetraOS\\system\\aitest.exe --child-open-first") == 0,
          "open-pipe-before-taint bypass blocked by live PetraPipePeerPrivacy");

    char resp[256] = "";
    pipe_req("\\\\.\\pipe\\ai_test", "{\"op\":\"shutdown\"}\n", resp, sizeof resp);

    if (h_ai) {
        WaitForSingleObject(h_ai, 5000);
        CloseHandle(h_ai);
    }

    /* 2. Kernel-Native Computer Use */
    test_computer_use();

    DeleteFileA("C:\\private\\aitest_tmp.txt");
    RemoveDirectoryA("C:\\private");
    DeleteFileA("C:\\Temp\\ai_mock.cfg");

    printf("aitest: %s (%d failures)\n", g_fail == 0 ? "PASS" : "FAIL", g_fail);
    return g_fail ? 1 : 0;
}

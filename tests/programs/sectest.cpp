/* sectest.cpp -- regression tests for Win32 security, path matching, named-pipe
 * peer PID, well-known SIDs, privilege/authz checks, impersonation, and
 * certificate validity dates. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wincrypt.h>
#include <aclapi.h>
#include <sddl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

static int g_fail = 0;

static void check(int cond, const char *name)
{
    if (!cond) {
        printf("sectest: FAIL %s (err=%lu)\n", name, (unsigned long)GetLastError());
        g_fail++;
    }
}

static void test_path_match_spec(void)
{
    HMODULE hsh = LoadLibraryA("shlwapi.dll");
    check(hsh != NULL, "load shlwapi.dll");
    typedef BOOL(WINAPI * PathMatchSpecW_t)(LPCWSTR, LPCWSTR);
    PathMatchSpecW_t pMatch = hsh ? (PathMatchSpecW_t)GetProcAddress(hsh, "PathMatchSpecW") : NULL;
    check(pMatch != NULL, "shlwapi!PathMatchSpecW");

    if (!pMatch) {
        return;
    }

    check(pMatch(L"report.TXT", L"*.doc; *.txt") != FALSE,
          "PathMatchSpecW semicolon case-insensitive match");
    check(pMatch(L"report.png", L"*.doc;*.txt") == FALSE, "PathMatchSpecW mismatch");
    check(pMatch(L"ab1c", L"a?1*") != FALSE, "PathMatchSpecW ? and *");

    /* Exponential backtracking input that froze recursive wild_match_ci. */
    ULONGLONG t0 = GetTickCount64();
    BOOL hit = pMatch(L"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaac", L"*a*a*a*a*a*a*a*a*a*a*b");
    ULONGLONG elapsed = GetTickCount64() - t0;
    check(hit == FALSE && elapsed < 1000ull, "PathMatchSpecW many-* no freeze");
    printf("sectest: PathMatchSpecW ok (%llums)\n", (unsigned long long)elapsed);
}

static int run_pipe_client_child(const char *pipe_name, DWORD expected_server_pid)
{
    HANDLE hc =
        CreateFileA(pipe_name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (hc == INVALID_HANDLE_VALUE) {
        printf("sectest child: CreateFileA failed err=%lu\n", (unsigned long)GetLastError());
        return 10;
    }

    ULONG spid = 0, cpid = 0;
    if (!GetNamedPipeServerProcessId(hc, &spid) || spid != expected_server_pid) {
        printf("sectest child: server pid got=%lu want=%lu err=%lu\n", (unsigned long)spid,
               (unsigned long)expected_server_pid, (unsigned long)GetLastError());
        CloseHandle(hc);
        return 11;
    }

    if (!GetNamedPipeClientProcessId(hc, &cpid) || cpid != GetCurrentProcessId()) {
        printf("sectest child: client pid got=%lu want=%lu err=%lu\n", (unsigned long)cpid,
               (unsigned long)GetCurrentProcessId(), (unsigned long)GetLastError());
        CloseHandle(hc);
        return 12;
    }

    /* Wait for parent to finish querying before closing client end. */
    char byte = 0;
    DWORD got = 0;
    (void)ReadFile(hc, &byte, 1, &got, NULL);
    CloseHandle(hc);
    return 0;
}

static void test_named_pipe_pids(void)
{
    const char *pname = "\\\\.\\pipe\\sectest_pid_pipe";
    DWORD my_pid = GetCurrentProcessId();
    HANDLE hs = CreateNamedPipeA(pname, PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_WAIT, 1, 4096,
                                 4096, 0, NULL);
    check(hs != INVALID_HANDLE_VALUE, "CreateNamedPipeA");

    if (hs == INVALID_HANDLE_VALUE) {
        return;
    }

    /* Invalid handle must fail. */
    ULONG pid = 0xDEADBEEFu;
    SetLastError(0);
    check(!GetNamedPipeClientProcessId(INVALID_HANDLE_VALUE, &pid) &&
              GetLastError() == ERROR_INVALID_HANDLE,
          "GetNamedPipeClientProcessId invalid handle");
    SetLastError(0);
    check(!GetNamedPipeServerProcessId(INVALID_HANDLE_VALUE, &pid) &&
              GetLastError() == ERROR_INVALID_HANDLE,
          "GetNamedPipeServerProcessId invalid handle");

    /* Unconnected server: client PID fails with ERROR_NOT_FOUND; server PID is ours. */
    SetLastError(0);
    check(!GetNamedPipeClientProcessId(hs, &pid) && GetLastError() == ERROR_NOT_FOUND,
          "GetNamedPipeClientProcessId before connect");
    pid = 0;
    check(GetNamedPipeServerProcessId(hs, &pid) && pid == my_pid,
          "GetNamedPipeServerProcessId before connect");

    /* Spawn a second process with a distinct PID to connect to the pipe. */
    char self_path[MAX_PATH] = {0};
    GetModuleFileNameA(NULL, self_path, sizeof self_path);
    char cmd[MAX_PATH + 128];
    snprintf(cmd, sizeof cmd, "\"%s\" --pipe-client %s %lu", self_path, pname,
             (unsigned long)my_pid);
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    memset(&pi, 0, sizeof pi);
    si.cb = sizeof si;
    BOOL spawned = CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
    check(spawned && pi.dwProcessId != my_pid, "spawn pipe client child");

    if (spawned) {
        BOOL conn = ConnectNamedPipe(hs, NULL) || GetLastError() == ERROR_PIPE_CONNECTED;
        check(conn, "ConnectNamedPipe child");
        ULONG cpid = 0, spid = 0;
        check(GetNamedPipeClientProcessId(hs, &cpid) && cpid == pi.dwProcessId && cpid != my_pid,
              "GetNamedPipeClientProcessId returns child PID");
        check(GetNamedPipeServerProcessId(hs, &spid) && spid == my_pid,
              "GetNamedPipeServerProcessId returns server PID");
        DWORD wr = 0;
        char ok = 'K';
        WriteFile(hs, &ok, 1, &wr, NULL);
        WaitForSingleObject(pi.hProcess, 10000);
        DWORD ec = 99;
        GetExitCodeProcess(pi.hProcess, &ec);
        check(ec == 0, "pipe client child verified server PID");
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }

    /* ImpersonateNamedPipeClient must fail honestly rather than reporting success. */
    SetLastError(0);
    check(!ImpersonateNamedPipeClient(hs) && GetLastError() == ERROR_CALL_NOT_IMPLEMENTED,
          "ImpersonateNamedPipeClient fails honestly");

    DisconnectNamedPipe(hs);
    SetLastError(0);
    check(!GetNamedPipeClientProcessId(hs, &pid) && GetLastError() == ERROR_NOT_FOUND,
          "GetNamedPipeClientProcessId after disconnect");
    CloseHandle(hs);
    printf("sectest: named-pipe PIDs and impersonation ok\n");
}

static void test_well_known_sids(void)
{
    static const struct {
        WELL_KNOWN_SID_TYPE type;
        BYTE auth;
        BYTE nsub;
        DWORD sub[2];
        const char *name;
    } k_cases[] = {
        {WinNullSid, 0, 1, {0, 0}, "WinNullSid"},
        {WinWorldSid, 1, 1, {0, 0}, "WinWorldSid"},
        {WinLocalSid, 2, 1, {0, 0}, "WinLocalSid"},
        {WinCreatorOwnerSid, 3, 1, {0, 0}, "WinCreatorOwnerSid"},
        {WinCreatorGroupSid, 3, 1, {1, 0}, "WinCreatorGroupSid"},
        {WinNtAuthoritySid, 5, 0, {0, 0}, "WinNtAuthoritySid"},
        {WinDialupSid, 5, 1, {1, 0}, "WinDialupSid"},
        {WinNetworkSid, 5, 1, {2, 0}, "WinNetworkSid"},
        {WinBatchSid, 5, 1, {3, 0}, "WinBatchSid"},
        {WinInteractiveSid, 5, 1, {4, 0}, "WinInteractiveSid"},
        {WinServiceSid, 5, 1, {6, 0}, "WinServiceSid"},
        {WinAnonymousSid, 5, 1, {7, 0}, "WinAnonymousSid"},
        {WinProxySid, 5, 1, {8, 0}, "WinProxySid"},
        {WinSelfSid, 5, 1, {10, 0}, "WinSelfSid"},
        {WinAuthenticatedUserSid, 5, 1, {11, 0}, "WinAuthenticatedUserSid"},
        {WinRestrictedCodeSid, 5, 1, {12, 0}, "WinRestrictedCodeSid"},
        {WinTerminalServerSid, 5, 1, {13, 0}, "WinTerminalServerSid"},
        {WinLocalSystemSid, 5, 1, {18, 0}, "WinLocalSystemSid"},
        {WinLocalServiceSid, 5, 1, {19, 0}, "WinLocalServiceSid"},
        {WinNetworkServiceSid, 5, 1, {20, 0}, "WinNetworkServiceSid"},
        {WinBuiltinAdministratorsSid, 5, 2, {32, 544}, "WinBuiltinAdministratorsSid"},
        {WinBuiltinUsersSid, 5, 2, {32, 545}, "WinBuiltinUsersSid"},
        {WinBuiltinGuestsSid, 5, 2, {32, 546}, "WinBuiltinGuestsSid"},
        {WinBuiltinPowerUsersSid, 5, 2, {32, 547}, "WinBuiltinPowerUsersSid"},
        {WinBuiltinBackupOperatorsSid, 5, 2, {32, 551}, "WinBuiltinBackupOperatorsSid"},
        {WinBuiltinReplicatorSid, 5, 2, {32, 552}, "WinBuiltinReplicatorSid"},
        {WinBuiltinRemoteDesktopUsersSid, 5, 2, {32, 555}, "WinBuiltinRemoteDesktopUsersSid"},
        {WinUntrustedLabelSid, 16, 1, {0x0000u, 0}, "WinUntrustedLabelSid"},
        {WinLowLabelSid, 16, 1, {0x1000u, 0}, "WinLowLabelSid"},
        {WinMediumLabelSid, 16, 1, {0x2000u, 0}, "WinMediumLabelSid"},
        {WinHighLabelSid, 16, 1, {0x3000u, 0}, "WinHighLabelSid"},
        {WinSystemLabelSid, 16, 1, {0x4000u, 0}, "WinSystemLabelSid"},
    };

    BYTE world[64], admins[64];
    DWORD cb = sizeof world;
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        BYTE buf[64];
        memset(buf, 0xCC, sizeof buf);
        DWORD want_sz = 8u + 4u * k_cases[i].nsub;
        cb = sizeof buf;
        BOOL ok = CreateWellKnownSid(k_cases[i].type, NULL, buf, &cb);
        int match = ok && cb == want_sz && GetLengthSid(buf) == want_sz && buf[0] == SID_REVISION &&
                    buf[1] == k_cases[i].nsub && buf[2] == 0 && buf[3] == 0 && buf[4] == 0 &&
                    buf[5] == 0 && buf[6] == 0 && buf[7] == k_cases[i].auth;
        for (BYTE j = 0; match && j < k_cases[i].nsub; j++) {
            if (*GetSidSubAuthority(buf, j) != k_cases[i].sub[j]) {
                match = 0;
            }
        }
        check(match, k_cases[i].name);

        if (k_cases[i].type == WinWorldSid) {
            memcpy(world, buf, want_sz);
        }

        if (k_cases[i].type == WinBuiltinAdministratorsSid) {
            memcpy(admins, buf, want_sz);
        }
    }

    /* Buffer-too-small query must fail with ERROR_INSUFFICIENT_BUFFER and report exact size. */
    DWORD tiny = 4;
    BYTE tmp[64];
    SetLastError(0);
    check(!CreateWellKnownSid(WinBuiltinAdministratorsSid, NULL, tmp, &tiny) &&
              GetLastError() == ERROR_INSUFFICIENT_BUFFER && tiny == 16,
          "CreateWellKnownSid buffer size query");
    check(!EqualSid(world, admins) && EqualSid(admins, admins),
          "EqualSid distinguishes Everyone vs Admins");

    /* Valid domain-relative enum value -> ERROR_CALL_NOT_IMPLEMENTED; out-of-range ->
     * ERROR_INVALID_PARAMETER. */
    cb = sizeof tmp;
    SetLastError(0);
    check(!CreateWellKnownSid(WinAccountAdministratorSid, NULL, tmp, &cb) &&
              GetLastError() == ERROR_CALL_NOT_IMPLEMENTED,
          "CreateWellKnownSid domain-relative SID returns ERROR_CALL_NOT_IMPLEMENTED");

    cb = sizeof tmp;
    SetLastError(0);
    check(!CreateWellKnownSid((WELL_KNOWN_SID_TYPE)999, NULL, tmp, &cb) &&
              GetLastError() == ERROR_INVALID_PARAMETER,
          "CreateWellKnownSid rejects out-of-range type");
    printf("sectest: CreateWellKnownSid ok\n");
}

static void test_privilege_and_authz(void)
{
    HANDLE tok = NULL;
    check(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok) && tok != NULL,
          "OpenProcessToken");

    PRIVILEGE_SET ps;
    memset(&ps, 0, sizeof ps);
    ps.PrivilegeCount = 1;
    ps.Control = PRIVILEGE_SET_ALL_NECESSARY;
    ps.Privilege[0].Luid.LowPart = 20;
    ps.Privilege[0].Attributes = SE_PRIVILEGE_USED_FOR_ACCESS;
    BOOL has_priv = TRUE;

    /* Invalid token handles must fail with ERROR_INVALID_HANDLE. */
    SetLastError(0);
    check(!PrivilegeCheck(NULL, &ps, &has_priv) && GetLastError() == ERROR_INVALID_HANDLE,
          "PrivilegeCheck rejects NULL token");
    SetLastError(0);
    check(!PrivilegeCheck((HANDLE)1, &ps, &has_priv) && GetLastError() == ERROR_INVALID_HANDLE,
          "PrivilegeCheck rejects invalid token");

    check(PrivilegeCheck(tok, &ps, &has_priv) && has_priv == FALSE &&
              (ps.Privilege[0].Attributes & SE_PRIVILEGE_USED_FOR_ACCESS) == 0,
          "PrivilegeCheck reports privilege not held");

    ps.PrivilegeCount = 0;
    has_priv = FALSE;
    check(PrivilegeCheck(tok, &ps, &has_priv) && has_priv == TRUE,
          "PrivilegeCheck with 0 privileges returns TRUE");

    if (tok) {
        CloseHandle(tok);
    }

    HMODULE hauthz = LoadLibraryA("authz.dll");
    check(hauthz != NULL, "load authz.dll");
    typedef BOOL(WINAPI * AuthzAccessCheck_t)(DWORD, PVOID, PVOID, PVOID, PVOID, PVOID, DWORD,
                                              PVOID, PVOID);
    AuthzAccessCheck_t pAuthz =
        hauthz ? (AuthzAccessCheck_t)GetProcAddress(hauthz, "AuthzAccessCheck") : NULL;
    check(pAuthz != NULL, "authz!AuthzAccessCheck");

    if (pAuthz) {
        DWORD granted = 0, err = 0;
        struct {
            DWORD cnt;
            DWORD *granted;
            DWORD *sacl;
            DWORD *err;
        } reply = {1, &granted, NULL, &err};
        DWORD desired = 0x1234;
        SetLastError(0);
        check(!pAuthz(0, NULL, &desired, NULL, NULL, NULL, 0, &reply, NULL) &&
                  GetLastError() == ERROR_CALL_NOT_IMPLEMENTED && granted == 0,
              "AuthzAccessCheck fails honestly");
    }

    printf("sectest: PrivilegeCheck and AuthzAccessCheck ok\n");
}

static FILETIME make_ft(uint64_t ticks)
{
    FILETIME ft;
    ft.dwLowDateTime = (DWORD)(ticks & 0xFFFFFFFFull);
    ft.dwHighDateTime = (DWORD)(ticks >> 32);
    return ft;
}

static void test_cert_time_validity(void)
{
    HMODULE hcr = LoadLibraryA("crypt32.dll");
    check(hcr != NULL, "load crypt32.dll");
    typedef LONG(WINAPI * CertVerifyTimeValidity_t)(LPFILETIME, PCERT_INFO);
    CertVerifyTimeValidity_t pVerify =
        hcr ? (CertVerifyTimeValidity_t)GetProcAddress(hcr, "CertVerifyTimeValidity") : NULL;
    check(pVerify != NULL, "crypt32!CertVerifyTimeValidity");

    if (!pVerify) {
        return;
    }

    CERT_INFO ci;
    memset(&ci, 0, sizeof ci);
    /* 100ns ticks since 1601: 2020-01-01 .. 2030-01-01 (approx) */
    const uint64_t t_before = 132223104000000000ull;
    const uint64_t t_after = 135379296000000000ull;
    ci.NotBefore = make_ft(t_before);
    ci.NotAfter = make_ft(t_after);

    FILETIME ft = make_ft(t_before - 1);
    check(pVerify(&ft, &ci) == -1, "CertVerifyTimeValidity before NotBefore -> -1");
    ft = make_ft(t_before);
    check(pVerify(&ft, &ci) == 0, "CertVerifyTimeValidity at NotBefore -> 0");
    ft = make_ft(t_before + 10000000ull);
    check(pVerify(&ft, &ci) == 0, "CertVerifyTimeValidity inside window -> 0");
    ft = make_ft(t_after);
    check(pVerify(&ft, &ci) == 0, "CertVerifyTimeValidity at NotAfter -> 0");
    ft = make_ft(t_after + 1);
    check(pVerify(&ft, &ci) == 1, "CertVerifyTimeValidity after NotAfter -> +1");

    /* NULL pTimeToVerify uses current UTC time. */
    ci.NotBefore = make_ft(125911584000000000ull); /* ~2000 */
    ci.NotAfter = make_ft(157469184000000000ull);  /* ~2100 */
    check(pVerify(NULL, &ci) == 0, "CertVerifyTimeValidity(NULL) valid cert -> 0");
    ci.NotBefore = make_ft(122756256000000000ull); /* ~1990 */
    ci.NotAfter = make_ft(124333056000000000ull);  /* ~1995 */
    check(pVerify(NULL, &ci) == 1, "CertVerifyTimeValidity(NULL) expired cert -> +1");
    ci.NotBefore = make_ft(154313472000000000ull); /* ~2090 */
    ci.NotAfter = make_ft(157469184000000000ull);  /* ~2100 */
    check(pVerify(NULL, &ci) == -1, "CertVerifyTimeValidity(NULL) future cert -> -1");
    printf("sectest: CertVerifyTimeValidity ok\n");
}

static void test_rename_protected_parent(void)
{
    /* Caller added C:\privparent\inner as a privacy-protected prefix. */
    CreateDirectoryA("C:\\privparent", NULL);
    CreateDirectoryA("C:\\privparent\\inner", NULL);
    HANDLE hf = CreateFileA("C:\\privparent\\inner\\doc.txt", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                            0, NULL);
    check(hf != INVALID_HANDLE_VALUE, "create file inside protected subfolder");

    if (hf != INVALID_HANDLE_VALUE) {
        DWORD wr = 0;
        WriteFile(hf, "secret", 6, &wr, NULL);
        CloseHandle(hf);
    }

    /* Renaming the ancestor directory must be refused so protection cannot be stripped. */
    check(!MoveFileA("C:\\privparent", "C:\\privparent_moved"),
          "MoveFileA refuses renaming parent of protected folder");
    /* Renaming inside the protected folder must still work. */
    check(MoveFileA("C:\\privparent\\inner\\doc.txt", "C:\\privparent\\inner\\doc2.txt"),
          "MoveFileA allows rename within protected folder");

    DeleteFileA("C:\\privparent\\inner\\doc2.txt");
    RemoveDirectoryA("C:\\privparent\\inner");
    RemoveDirectoryA("C:\\privparent");
    printf("sectest: protected parent rename check ok\n");
}

struct BlockLockCtx {
    HANDLE h;
    HANDLE ready_ev;
    BOOL ok;
    DWORD err;
};

static DWORD WINAPI block_lock_thread(LPVOID param)
{
    BlockLockCtx *ctx = (BlockLockCtx *)param;
    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    ov.Offset = 0;
    SetEvent(ctx->ready_ev);
    ctx->ok = LockFileEx(ctx->h, LOCKFILE_EXCLUSIVE_LOCK, 0, 10, 0, &ov);
    ctx->err = ctx->ok ? 0 : GetLastError();

    if (ctx->ok) {
        UnlockFileEx(ctx->h, 0, 10, 0, &ov);
    }

    return 0;
}

static int run_lock_exit_child(const char *path, const char *pipe_name)
{
    HANDLE hf = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            NULL, OPEN_EXISTING, 0, NULL);
    if (hf == INVALID_HANDLE_VALUE) {
        return 20;
    }

    if (!LockFile(hf, 0, 0, 10, 0)) {
        CloseHandle(hf);
        return 21;
    }

    HANDLE hp =
        CreateFileA(pipe_name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (hp == INVALID_HANDLE_VALUE) {
        CloseHandle(hf);
        return 22;
    }

    DWORD wr = 0, rd = 0;
    char ch = 'L';
    WriteFile(hp, &ch, 1, &wr, NULL);
    /* Wait until parent tells us to exit without unlocking hf. */
    ReadFile(hp, &ch, 1, &rd, NULL);
    ExitProcess(0);
}

static void test_file_locks(void)
{
    const char *path = "C:\\sectest_lock.tmp";
    HANDLE h1 = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            NULL, CREATE_ALWAYS, 0, NULL);
    check(h1 != INVALID_HANDLE_VALUE, "lock create h1");

    if (h1 == INVALID_HANDLE_VALUE) {
        return;
    }

    DWORD nw = 0, nr = 0;
    const char init[] = "0123456789abcdefghijXXXX";
    check(WriteFile(h1, init, 20, &nw, NULL) && nw == 20, "lock init write");

    HANDLE h2 = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            NULL, OPEN_EXISTING, 0, NULL);
    check(h2 != INVALID_HANDLE_VALUE, "lock open h2");

    if (h2 == INVALID_HANDLE_VALUE) {
        CloseHandle(h1);
        DeleteFileA(path);
        return;
    }

    /* Exclusive lock via LockFile on [0..10). */
    check(LockFile(h1, 0, 0, 10, 0), "LockFile exclusive [0..10)");

    /* Same handle cannot overlap exclusive lock on [0..10). */
    SetLastError(0);
    check(!LockFile(h1, 5, 0, 5, 0) && GetLastError() == ERROR_LOCK_VIOLATION,
          "LockFile rejects overlapping exclusive on same handle");

    /* Other handle cannot lock overlapping [0..10) exclusively or shared. */
    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    ov.Offset = 4;
    SetLastError(0);
    check(!LockFileEx(h2, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 6, 0, &ov) &&
              GetLastError() == ERROR_LOCK_VIOLATION,
          "LockFileEx rejects other handle exclusive overlap");
    SetLastError(0);
    check(!LockFileEx(h2, LOCKFILE_FAIL_IMMEDIATELY, 0, 6, 0, &ov) &&
              GetLastError() == ERROR_LOCK_VIOLATION,
          "LockFileEx rejects other handle shared overlap on exclusive lock");

    /* Owner h1 CAN read and write its own exclusively locked range. */
    char buf[16] = {0};
    SetFilePointer(h1, 0, NULL, FILE_BEGIN);
    check(ReadFile(h1, buf, 10, &nr, NULL) && nr == 10 && memcmp(buf, "0123456789", 10) == 0,
          "owner reads own exclusive lock");
    SetFilePointer(h1, 0, NULL, FILE_BEGIN);
    check(WriteFile(h1, "ABCDEFGHIJ", 10, &nw, NULL) && nw == 10,
          "owner writes own exclusive lock");

    /* Other handle h2 CANNOT read or write [0..10), and its file pointer stays at 0. */
    SetFilePointer(h2, 0, NULL, FILE_BEGIN);
    SetLastError(0);
    check(!ReadFile(h2, buf, 5, &nr, NULL) && GetLastError() == ERROR_LOCK_VIOLATION && nr == 0,
          "other handle ReadFile fails with ERROR_LOCK_VIOLATION");
    check(SetFilePointer(h2, 0, NULL, FILE_CURRENT) == 0,
          "failed ReadFile did not advance position");
    SetLastError(0);
    check(!WriteFile(h2, "zzzzz", 5, &nw, NULL) && GetLastError() == ERROR_LOCK_VIOLATION &&
              nw == 0,
          "other handle WriteFile fails with ERROR_LOCK_VIOLATION");

    /* Other handle h2 CAN read and write non-overlapping [10..20). */
    SetFilePointer(h2, 10, NULL, FILE_BEGIN);
    check(ReadFile(h2, buf, 10, &nr, NULL) && nr == 10 && memcmp(buf, "abcdefghij", 10) == 0,
          "other handle reads unlocked range [10..20)");
    SetFilePointer(h2, 10, NULL, FILE_BEGIN);
    check(WriteFile(h2, "KLMNOPQRST", 10, &nw, NULL) && nw == 10,
          "other handle writes unlocked range [10..20)");

    /* Wrong unlock range fails with ERROR_NOT_LOCKED. */
    SetLastError(0);
    check(!UnlockFile(h1, 0, 0, 5, 0) && GetLastError() == ERROR_NOT_LOCKED,
          "UnlockFile wrong range returns ERROR_NOT_LOCKED");
    check(UnlockFile(h1, 0, 0, 10, 0), "UnlockFile exact range");

    /* Shared locks: both h1 and h2 can hold shared lock and read, neither can write. */
    memset(&ov, 0, sizeof ov);
    ov.Offset = 0;
    check(LockFileEx(h1, LOCKFILE_FAIL_IMMEDIATELY, 0, 10, 0, &ov), "h1 shared lock");
    check(LockFileEx(h2, LOCKFILE_FAIL_IMMEDIATELY, 0, 10, 0, &ov), "h2 shared lock coexists");
    SetFilePointer(h2, 0, NULL, FILE_BEGIN);
    check(ReadFile(h2, buf, 10, &nr, NULL) && nr == 10 && memcmp(buf, "ABCDEFGHIJ", 10) == 0,
          "h2 reads under shared locks");
    SetFilePointer(h1, 0, NULL, FILE_BEGIN);
    SetLastError(0);
    check(!WriteFile(h1, "0000000000", 10, &nw, NULL) && GetLastError() == ERROR_LOCK_VIOLATION,
          "h1 write fails under shared lock");
    SetFilePointer(h2, 0, NULL, FILE_BEGIN);
    SetLastError(0);
    check(!WriteFile(h2, "0000000000", 10, &nw, NULL) && GetLastError() == ERROR_LOCK_VIOLATION,
          "h2 write fails under shared lock");
    SetLastError(0);
    check(!LockFileEx(h1, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 10, 0, &ov) &&
              GetLastError() == ERROR_LOCK_VIOLATION,
          "exclusive lock fails while shared lock held");
    check(UnlockFileEx(h1, 0, 10, 0, &ov), "h1 unlock shared");
    check(UnlockFileEx(h2, 0, 10, 0, &ov), "h2 unlock shared");

    /* Range wrapping past 2^64 fails with ERROR_INVALID_LOCK_RANGE;
       offset 1 + 0xFFFFFFFFFFFFFFFF ends at 2^64 - 1 and succeeds, matching Windows. */
    memset(&ov, 0, sizeof ov);
    ov.Offset = 2;
    SetLastError(0);
    check(!LockFileEx(h1, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 0xFFFFFFFFu,
                      0xFFFFFFFFu, &ov) &&
              GetLastError() == ERROR_INVALID_LOCK_RANGE,
          "wrapping lock range fails with ERROR_INVALID_LOCK_RANGE");
    ov.Offset = 1;
    check(LockFileEx(h1, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 0xFFFFFFFFu,
                     0xFFFFFFFFu, &ov),
          "lock ending at 2^64 - 1 succeeds");
    SetLastError(0);
    ov.Offset = 0x40000000u;
    check(!LockFileEx(h2, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &ov) &&
              GetLastError() == ERROR_LOCK_VIOLATION,
          "full 64-bit range lock blocks high offset overlap");
    ov.Offset = 1;
    check(UnlockFileEx(h1, 0, 0xFFFFFFFFu, 0xFFFFFFFFu, &ov), "unlock range ending at 2^64 - 1");

    /* Blocking LockFileEx waits until h1 unlocks (verify thread stays blocked before unlock). */
    check(LockFile(h1, 0, 0, 10, 0), "lock before blocking waiter");
    BlockLockCtx bctx = {h2, CreateEventA(NULL, TRUE, FALSE, NULL), FALSE, 0};
    HANDLE th = CreateThread(NULL, 0, block_lock_thread, &bctx, 0, NULL);
    check(th != NULL, "spawn blocking lock thread");

    if (th) {
        WaitForSingleObject(bctx.ready_ev, 5000);
        Sleep(30);
        check(WaitForSingleObject(th, 0) == WAIT_TIMEOUT,
              "blocking LockFileEx is still waiting before unlock");
        check(UnlockFile(h1, 0, 0, 10, 0), "unlock wakes blocking waiter");
        check(WaitForSingleObject(th, 5000) == WAIT_OBJECT_0 && bctx.ok,
              "blocking LockFileEx acquired lock after unlock");
        CloseHandle(th);
    }

    if (bctx.ready_ev) {
        CloseHandle(bctx.ready_ev);
    }

    /* Closing a handle while a thread is blocked in LockFileEx on it wakes that thread cleanly. */
    HANDLE h_wait = CreateFileA(path, GENERIC_READ | GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    check(h_wait != INVALID_HANDLE_VALUE, "open h_wait for close-while-waiting");

    if (h_wait != INVALID_HANDLE_VALUE) {
        check(LockFile(h1, 0, 0, 10, 0), "lock before close-while-waiting");
        BlockLockCtx cctx = {h_wait, CreateEventA(NULL, TRUE, FALSE, NULL), TRUE, 0};

        HANDLE cth = CreateThread(NULL, 0, block_lock_thread, &cctx, 0, NULL);
        if (cth) {
            WaitForSingleObject(cctx.ready_ev, 5000);
            Sleep(30);
            check(WaitForSingleObject(cth, 0) == WAIT_TIMEOUT,
                  "waiter blocked before handle close");
            CloseHandle(h_wait);
            check(WaitForSingleObject(cth, 5000) == WAIT_OBJECT_0 && !cctx.ok &&
                      cctx.err == ERROR_INVALID_HANDLE,
                  "closing waiting handle wakes waiter with ERROR_INVALID_HANDLE");
            CloseHandle(cth);
        } else {
            CloseHandle(h_wait);
        }

        if (cctx.ready_ev) {
            CloseHandle(cctx.ready_ev);
        }

        UnlockFile(h1, 0, 0, 10, 0);
    }

    /* Overlapped LockFileEx must return ERROR_IO_PENDING without blocking, then complete on unlock
     * or CancelIoEx. */
    HANDLE hov = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    check(hov != INVALID_HANDLE_VALUE, "open overlapped handle");

    if (hov != INVALID_HANDLE_VALUE) {
        HANDLE ev = CreateEventA(NULL, TRUE, FALSE, NULL);
        check(LockFile(h1, 0, 0, 10, 0), "lock h1 before overlapped LockFileEx");

        OVERLAPPED aov;
        memset(&aov, 0, sizeof aov);
        aov.Offset = 0;
        aov.hEvent = ev;
        SetLastError(0);
        check(!LockFileEx(hov, LOCKFILE_EXCLUSIVE_LOCK, 0, 10, 0, &aov) &&
                  GetLastError() == ERROR_IO_PENDING,
              "overlapped LockFileEx returns ERROR_IO_PENDING without blocking");
        check(WaitForSingleObject(ev, 0) == WAIT_TIMEOUT,
              "overlapped lock event unsignaled while pending");
        DWORD tr = 0;
        SetLastError(0);
        check(!GetOverlappedResult(hov, &aov, &tr, FALSE) && GetLastError() == ERROR_IO_INCOMPLETE,
              "GetOverlappedResult(FALSE) reports ERROR_IO_INCOMPLETE while pending");

        /* Unlocking h1 on the same thread completes the pending overlapped lock. */
        check(UnlockFile(h1, 0, 0, 10, 0), "unlock h1 completes pending overlapped lock");
        check(WaitForSingleObject(ev, 1000) == WAIT_OBJECT_0,
              "overlapped lock event signaled on completion");
        check(GetOverlappedResult(hov, &aov, &tr, FALSE),
              "GetOverlappedResult succeeds after completion");
        SetLastError(0);
        check(!LockFile(h1, 0, 0, 10, 0) && GetLastError() == ERROR_LOCK_VIOLATION,
              "hov now holds the exclusive lock");
        check(UnlockFileEx(hov, 0, 10, 0, &aov), "unlock hov");

        /* Bind hov to an IOCP: CancelIoEx must post a completion packet, and
           FILE_SKIP_COMPLETION_PORT_ON_SUCCESS must suppress immediate packets. */
        HANDLE iocp = CreateIoCompletionPort(hov, NULL, 0x55AAu, 1);
        check(iocp != NULL, "attach overlapped file to IOCP");
        check(LockFile(h1, 0, 0, 10, 0), "lock h1 before overlapped cancel");
        memset(&aov, 0, sizeof aov);
        aov.Offset = 0;
        aov.hEvent = ev;
        SetLastError(0);
        check(!LockFileEx(hov, LOCKFILE_EXCLUSIVE_LOCK, 0, 10, 0, &aov) &&
                  GetLastError() == ERROR_IO_PENDING,
              "overlapped LockFileEx queued before CancelIoEx");
        check(CancelIoEx(hov, &aov), "CancelIoEx cancels pending lock");
        check(WaitForSingleObject(ev, 1000) == WAIT_OBJECT_0,
              "CancelIoEx signals overlapped event");
        SetLastError(0);
        check(!GetOverlappedResult(hov, &aov, &tr, FALSE) &&
                  GetLastError() == ERROR_OPERATION_ABORTED,
              "cancelled overlapped lock reports ERROR_OPERATION_ABORTED");

        if (iocp) {
            DWORD bytes = 99;
            ULONG_PTR key = 0;
            LPOVERLAPPED out_ov = NULL;
            check(GetQueuedCompletionStatus(iocp, &bytes, &key, &out_ov, 1000) && key == 0x55AAu &&
                      out_ov == &aov,
                  "CancelIoEx posts completion packet to IOCP");
        }

        UnlockFile(h1, 0, 0, 10, 0);

        /* Reusing the cancelled OVERLAPPED (stale STATUS_CANCELLED in Internal)
           for ReadFile must clear Internal so GetOverlappedResult succeeds;
           an EOF ReadFile must store STATUS_END_OF_FILE so GetOverlappedResult
           reports ERROR_HANDLE_EOF instead of TRUE. */
        {
            char rbuf[10] = {0};
            DWORD rd = 0;
            aov.Offset = 0;
            aov.OffsetHigh = 0;
            check(ReadFile(hov, rbuf, 5, &rd, &aov) && rd == 5,
                  "ReadFile reusing cancelled OVERLAPPED succeeds");
            DWORD got_tr = 0;
            check(GetOverlappedResult(hov, &aov, &got_tr, FALSE) && got_tr == 5,
                  "GetOverlappedResult after ReadFile reuse clears stale STATUS_CANCELLED");

            aov.Offset = 9999;
            aov.OffsetHigh = 0;
            SetLastError(0);
            check(!ReadFile(hov, rbuf, 5, &rd, &aov) && GetLastError() == ERROR_HANDLE_EOF,
                  "ReadFile past EOF fails with ERROR_HANDLE_EOF");
            SetLastError(0);
            check(!GetOverlappedResult(hov, &aov, &got_tr, FALSE) &&
                      GetLastError() == ERROR_HANDLE_EOF,
                  "GetOverlappedResult after EOF ReadFile fails with ERROR_HANDLE_EOF");

            /* Overlapped ReadFile on a locked range must store STATUS_FILE_LOCK_CONFLICT
               so GetOverlappedResult also reports ERROR_LOCK_VIOLATION. */
            check(LockFile(h1, 0, 0, 10, 0), "lock h1 before overlapped locked ReadFile");
            aov.Offset = 0;
            aov.OffsetHigh = 0;
            SetLastError(0);
            check(!ReadFile(hov, rbuf, 5, &rd, &aov) && GetLastError() == ERROR_LOCK_VIOLATION,
                  "overlapped ReadFile on locked range fails with ERROR_LOCK_VIOLATION");
            SetLastError(0);
            check(!GetOverlappedResult(hov, &aov, &got_tr, FALSE) &&
                      GetLastError() == ERROR_LOCK_VIOLATION,
                  "GetOverlappedResult after locked ReadFile reports ERROR_LOCK_VIOLATION");
            UnlockFile(h1, 0, 0, 10, 0);
        }

        if (iocp) {
            /* Without skip flag: immediate lock and granted pending lock both post to IOCP. */
            memset(&aov, 0, sizeof aov);
            aov.Offset = 0;
            check(LockFileEx(hov, LOCKFILE_EXCLUSIVE_LOCK, 0, 10, 0, &aov),
                  "immediate overlapped LockFileEx without skip flag succeeds");
            DWORD bytes = 99;
            ULONG_PTR key = 0;
            LPOVERLAPPED out_ov = NULL;
            check(GetQueuedCompletionStatus(iocp, &bytes, &key, &out_ov, 1000) && key == 0x55AAu &&
                      out_ov == &aov,
                  "immediate lock without skip flag posts IOCP packet");
            UnlockFileEx(hov, 0, 10, 0, &aov);

            /* Pending lock granted on unlock posts IOCP packet. */
            check(LockFile(h1, 0, 0, 10, 0), "lock h1 before IOCP grant test");
            memset(&aov, 0, sizeof aov);
            aov.Offset = 0;
            SetLastError(0);
            check(!LockFileEx(hov, LOCKFILE_EXCLUSIVE_LOCK, 0, 10, 0, &aov) &&
                      GetLastError() == ERROR_IO_PENDING,
                  "pending lock queued for IOCP grant");
            UnlockFile(h1, 0, 0, 10, 0);
            bytes = 99;
            key = 0;
            out_ov = NULL;
            check(GetQueuedCompletionStatus(iocp, &bytes, &key, &out_ov, 1000) && key == 0x55AAu &&
                      out_ov == &aov,
                  "granted pending lock posts IOCP packet");
            UnlockFileEx(hov, 0, 10, 0, &aov);

            /* CancelIo cancels pending lock on handle. */
            check(LockFile(h1, 0, 0, 10, 0), "lock h1 before CancelIo test");
            memset(&aov, 0, sizeof aov);
            aov.Offset = 0;
            SetLastError(0);
            check(!LockFileEx(hov, LOCKFILE_EXCLUSIVE_LOCK, 0, 10, 0, &aov) &&
                      GetLastError() == ERROR_IO_PENDING,
                  "pending lock queued before CancelIo");
            check(CancelIo(hov), "CancelIo succeeds on handle with pending lock");
            SetLastError(0);
            check(!GetOverlappedResult(hov, &aov, &tr, FALSE) &&
                      GetLastError() == ERROR_OPERATION_ABORTED,
                  "CancelIo aborts pending lock");
            bytes = 99;
            key = 0;
            out_ov = NULL;
            check(GetQueuedCompletionStatus(iocp, &bytes, &key, &out_ov, 1000) && key == 0x55AAu &&
                      out_ov == &aov,
                  "CancelIo posts IOCP packet");
            UnlockFile(h1, 0, 0, 10, 0);

            check(SetFileCompletionNotificationModes(hov, FILE_SKIP_COMPLETION_PORT_ON_SUCCESS),
                  "SetFileCompletionNotificationModes on file handle");
            memset(&aov, 0, sizeof aov);
            aov.Offset = 0;
            check(LockFileEx(hov, LOCKFILE_EXCLUSIVE_LOCK, 0, 10, 0, &aov),
                  "immediate overlapped LockFileEx succeeds");
            bytes = 0;
            key = 0;
            out_ov = NULL;
            SetLastError(0);
            check(!GetQueuedCompletionStatus(iocp, &bytes, &key, &out_ov, 0) &&
                      GetLastError() == WAIT_TIMEOUT,
                  "FILE_SKIP_COMPLETION_PORT_ON_SUCCESS suppresses IOCP packet on immediate lock");
            UnlockFileEx(hov, 0, 10, 0, &aov);
            CloseHandle(iocp);
        }

        if (ev) {
            CloseHandle(ev);
        }

        CloseHandle(hov);
    }

    /* Inherited FILE_FLAG_OVERLAPPED handle must preserve overlapped mode in child process. */
    {
        SECURITY_ATTRIBUTES sa;
        sa.nLength = sizeof sa;
        sa.lpSecurityDescriptor = NULL;
        sa.bInheritHandle = TRUE;
        HANDLE h_inh =
            CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                        OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
        check(h_inh != INVALID_HANDLE_VALUE, "open inheritable overlapped handle");

        if (h_inh != INVALID_HANDLE_VALUE) {
            check(LockFile(h1, 0, 0, 10, 0), "lock h1 before inherited overlapped child");
            char self_path[MAX_PATH] = {0};
            GetModuleFileNameA(NULL, self_path, sizeof self_path);
            char cmd[MAX_PATH + 128];
            snprintf(cmd, sizeof cmd, "\"%s\" --inherit-ov-lock %llu", self_path,
                     (unsigned long long)(uintptr_t)h_inh);
            STARTUPINFOA si;
            PROCESS_INFORMATION pi;
            memset(&si, 0, sizeof si);
            memset(&pi, 0, sizeof pi);
            si.cb = sizeof si;
            BOOL spawned = CreateProcessA(NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi);
            check(spawned, "spawn inherit-ov-lock child");

            if (spawned) {
                DWORD wr = WaitForSingleObject(pi.hProcess, 5000);
                DWORD ec = 99;

                if (wr == WAIT_OBJECT_0) {
                    GetExitCodeProcess(pi.hProcess, &ec);
                }

                check(wr == WAIT_OBJECT_0 && ec == 0,
                      "inherited overlapped handle returned ERROR_IO_PENDING without blocking");
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
            }

            UnlockFile(h1, 0, 0, 10, 0);
            CloseHandle(h_inh);
        }
    }

    /* Release on CloseHandle without UnlockFile. */
    check(LockFile(h1, 0, 0, 10, 0), "lock before close");
    CloseHandle(h1);
    check(LockFile(h2, 0, 0, 10, 0), "closing holder releases lock");
    check(UnlockFile(h2, 0, 0, 10, 0), "unlock h2 after close-release");

    /* Release on child process exit while holding a lock. */
    const char *pname = "\\\\.\\pipe\\sectest_lock_exit";
    HANDLE hp = CreateNamedPipeA(pname, PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_WAIT, 1, 1024,
                                 1024, 0, NULL);
    check(hp != INVALID_HANDLE_VALUE, "lock-exit pipe");

    if (hp != INVALID_HANDLE_VALUE) {
        char self_path[MAX_PATH] = {0};
        GetModuleFileNameA(NULL, self_path, sizeof self_path);
        char cmd[MAX_PATH + 128];
        snprintf(cmd, sizeof cmd, "\"%s\" --lock-exit %s %s", self_path, path, pname);
        STARTUPINFOA si;
        PROCESS_INFORMATION pi;
        memset(&si, 0, sizeof si);
        memset(&pi, 0, sizeof pi);
        si.cb = sizeof si;
        BOOL spawned = CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
        check(spawned, "spawn lock-exit child");

        if (spawned) {
            BOOL conn = ConnectNamedPipe(hp, NULL) || GetLastError() == ERROR_PIPE_CONNECTED;
            check(conn, "connect lock-exit child");
            char ch = 0;
            DWORD got = 0;
            check(ReadFile(hp, &ch, 1, &got, NULL) && got == 1 && ch == 'L', "child holds lock");
            SetLastError(0);
            check(!LockFile(h2, 0, 0, 10, 0) && GetLastError() == ERROR_LOCK_VIOLATION,
                  "parent blocked while child holds lock");
            WriteFile(hp, "G", 1, &nw, NULL);
            WaitForSingleObject(pi.hProcess, 10000);
            check(LockFile(h2, 0, 0, 10, 0), "child exit releases held lock");
            UnlockFile(h2, 0, 0, 10, 0);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }

        CloseHandle(hp);
    }

    CloseHandle(h2);
    DeleteFileA(path);
    printf("sectest: file locks ok\n");
}

static int run_bigmap_child(const char *path)
{
    const SIZE_T sz = 18u * 1024u * 1024u; /* > 16 MB MAX_FSHM_BYTES */

    HANDLE hf = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            NULL, OPEN_EXISTING, 0, NULL);
    if (hf == INVALID_HANDLE_VALUE) {
        return 30;
    }

    HANDLE hm = CreateFileMappingA(hf, NULL, PAGE_READWRITE, 0, (DWORD)sz, NULL);
    if (!hm) {
        CloseHandle(hf);
        return 31;
    }

    BYTE *p = (BYTE *)MapViewOfFile(hm, FILE_MAP_WRITE, 0, 0, sz);
    if (!p) {
        CloseHandle(hm);
        CloseHandle(hf);
        return 32;
    }

    /* Write a separate page via WriteFile while the 18 MB private view is mapped;
       untouched pages of the view must NOT overwrite this on exit. */
    LARGE_INTEGER off_untouched;
    off_untouched.QuadPart = 10ll * 4096ll;

    DWORD nw = 0;
    if (!SetFilePointerEx(hf, off_untouched, NULL, FILE_BEGIN) ||
        !WriteFile(hf, "UNTOUCHED_PAGE!!", 16, &nw, NULL) || nw != 16) {
        return 33;
    }

    memcpy(p + 0, "BIGMAP_START_OK!", 16);
    memcpy(p + (16u * 1024u * 1024u + 4096u), "PAST_16MB_MARK!!", 16);
    memcpy(p + (sz - 16u), "BIGMAP_TAIL_END!", 16);

    /* Make the dirty start page read-only via VirtualProtect: PTE_D must survive. */
    DWORD old_prot = 0;
    if (!VirtualProtect(p, 4096, PAGE_READONLY, &old_prot)) {
        return 34;
    }

    /* Intentionally exit WITHOUT UnmapViewOfFile or FlushViewOfFile. */
    ExitProcess(0);
}

static void test_big_mapping_exit_writeback(void)
{
    const char *path = "C:\\sectest_bigmap.tmp";
    const DWORD sz = 18u * 1024u * 1024u;
    HANDLE hf = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    check(hf != INVALID_HANDLE_VALUE, "bigmap create file");

    if (hf == INVALID_HANDLE_VALUE) {
        return;
    }

    LARGE_INTEGER li;
    li.QuadPart = (LONGLONG)sz;
    check(SetFilePointerEx(hf, li, NULL, FILE_BEGIN) && SetEndOfFile(hf), "bigmap extend to 18 MB");
    CloseHandle(hf);

    char self_path[MAX_PATH] = {0};
    GetModuleFileNameA(NULL, self_path, sizeof self_path);
    char cmd[MAX_PATH + 128];
    snprintf(cmd, sizeof cmd, "\"%s\" --bigmap-child %s", self_path, path);
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    memset(&pi, 0, sizeof pi);
    si.cb = sizeof si;
    BOOL spawned = CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
    check(spawned, "spawn bigmap child");

    if (spawned) {
        WaitForSingleObject(pi.hProcess, 15000);
        DWORD ec = 99;
        GetExitCodeProcess(pi.hProcess, &ec);
        check(ec == 0, "bigmap child exited cleanly");
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }

    hf = CreateFileA(path, GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
    check(hf != INVALID_HANDLE_VALUE, "bigmap reopen after child exit");

    if (hf != INVALID_HANDLE_VALUE) {
        char buf[16];
        DWORD nr = 0;
        memset(buf, 0, sizeof buf);
        check(ReadFile(hf, buf, 16, &nr, NULL) && nr == 16 &&
                  memcmp(buf, "BIGMAP_START_OK!", 16) == 0,
              "bigmap start marker persisted on exit");

        li.QuadPart = 10ll * 4096ll;
        memset(buf, 0, sizeof buf);
        check(SetFilePointerEx(hf, li, NULL, FILE_BEGIN) && ReadFile(hf, buf, 16, &nr, NULL) &&
                  nr == 16 && memcmp(buf, "UNTOUCHED_PAGE!!", 16) == 0,
              "bigmap untouched page WriteFile preserved on exit");

        li.QuadPart = (LONGLONG)(16u * 1024u * 1024u + 4096u);
        memset(buf, 0, sizeof buf);
        check(SetFilePointerEx(hf, li, NULL, FILE_BEGIN) && ReadFile(hf, buf, 16, &nr, NULL) &&
                  nr == 16 && memcmp(buf, "PAST_16MB_MARK!!", 16) == 0,
              "bigmap >16 MB marker persisted on exit");

        li.QuadPart = (LONGLONG)(sz - 16u);
        memset(buf, 0, sizeof buf);
        check(SetFilePointerEx(hf, li, NULL, FILE_BEGIN) && ReadFile(hf, buf, 16, &nr, NULL) &&
                  nr == 16 && memcmp(buf, "BIGMAP_TAIL_END!", 16) == 0,
              "bigmap tail marker persisted on exit");
        CloseHandle(hf);
    }

    /* ReadFile (DMA/zero-copy) directly into a >16 MB private view must mark
       destination pages dirty so FlushViewOfFile / UnmapViewOfFile persist them. */
    const char *src_path = "C:\\sectest_dma_src.tmp";
    HANDLE hsrc =
        CreateFileA(src_path, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    check(hsrc != INVALID_HANDLE_VALUE, "bigmap create DMA source file");

    if (hsrc != INVALID_HANDLE_VALUE) {
        DWORD nw = 0, nr = 0;
        WriteFile(hsrc, "DMA_TO_VIEW_OK!!", 16, &nw, NULL);
        SetFilePointer(hsrc, 0, NULL, FILE_BEGIN);

        HANDLE hbig =
            CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        HANDLE hmap = hbig != INVALID_HANDLE_VALUE
                          ? CreateFileMappingA(hbig, NULL, PAGE_READWRITE, 0, sz, NULL)
                          : NULL;
        BYTE *view = hmap ? (BYTE *)MapViewOfFile(hmap, FILE_MAP_WRITE, 0, 0, sz) : NULL;
        check(view != NULL, "bigmap map for ReadFile-into-view test");

        if (view) {
            check(ReadFile(hsrc, view + 20u * 4096u, 16, &nr, NULL) && nr == 16,
                  "ReadFile directly into >16 MB private view");
            check(FlushViewOfFile(view + 20u * 4096u, 4096),
                  "FlushViewOfFile after ReadFile into view");
            check(UnmapViewOfFile(view), "UnmapViewOfFile >16 MB view");
        }

        if (hmap) {
            CloseHandle(hmap);
        }

        if (hbig != INVALID_HANDLE_VALUE) {
            CloseHandle(hbig);
        }

        CloseHandle(hsrc);
        DeleteFileA(src_path);

        HANDLE hchk = CreateFileA(path, GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (hchk != INVALID_HANDLE_VALUE) {
            char vbuf[16] = {0};
            li.QuadPart = 20ll * 4096ll;
            check(SetFilePointerEx(hchk, li, NULL, FILE_BEGIN) &&
                      ReadFile(hchk, vbuf, 16, &nr, NULL) && nr == 16 &&
                      memcmp(vbuf, "DMA_TO_VIEW_OK!!", 16) == 0,
                  "ReadFile into >16 MB private view persisted after flush/unmap");
            CloseHandle(hchk);
        }
    }

    /* Partial last page (>16 MB + 100 bytes) flushed via FlushViewOfFile must be
       marked clean so a later WriteFile to that page is not overwritten on unmap. */
    {
        const char *ppath = "C:\\sectest_bigpartial.tmp";
        const DWORD psz = 18u * 1024u * 1024u + 100u;
        HANDLE hp = CreateFileA(ppath, GENERIC_READ | GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, CREATE_ALWAYS, 0, NULL);
        check(hp != INVALID_HANDLE_VALUE, "bigmap partial create file");

        if (hp != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER pli;
            pli.QuadPart = (LONGLONG)psz;
            check(SetFilePointerEx(hp, pli, NULL, FILE_BEGIN) && SetEndOfFile(hp),
                  "bigmap partial extend to 18 MB + 100");
            HANDLE hpm = CreateFileMappingA(hp, NULL, PAGE_READWRITE, 0, psz, NULL);
            BYTE *pv = hpm ? (BYTE *)MapViewOfFile(hpm, FILE_MAP_WRITE, 0, 0, psz) : NULL;
            check(pv != NULL, "bigmap partial map view");

            if (pv) {
                memcpy(pv + (18u * 1024u * 1024u), "OLD_FLUSHED_DATA", 16);
                check(FlushViewOfFile(pv, 0), "FlushViewOfFile clears partial last page");
                pli.QuadPart = (LONGLONG)(18u * 1024u * 1024u);
                DWORD nw = 0;
                check(SetFilePointerEx(hp, pli, NULL, FILE_BEGIN) &&
                          WriteFile(hp, "NEW_WRITEFILE_OK", 16, &nw, NULL) && nw == 16,
                      "WriteFile updates flushed partial last page");
                check(UnmapViewOfFile(pv), "UnmapViewOfFile after partial-page flush");
            }

            if (hpm) {
                CloseHandle(hpm);
            }

            CloseHandle(hp);

            HANDLE hchk = CreateFileA(ppath, GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
            if (hchk != INVALID_HANDLE_VALUE) {
                char pbuf[16] = {0};
                DWORD nr = 0;
                pli.QuadPart = (LONGLONG)(18u * 1024u * 1024u);
                check(SetFilePointerEx(hchk, pli, NULL, FILE_BEGIN) &&
                          ReadFile(hchk, pbuf, 16, &nr, NULL) && nr == 16 &&
                          memcmp(pbuf, "NEW_WRITEFILE_OK", 16) == 0,
                      "flushed partial last page did not overwrite newer WriteFile on unmap");
                CloseHandle(hchk);
            }

            DeleteFileA(ppath);
        }
    }

    DeleteFileA(path);
    printf("sectest: >16 MB mapping exit writeback ok\n");
}

static void test_private_profile_ini(void)
{
    const WCHAR *path = L"C:\\sectest_cfg.ini";
    DeleteFileW(path);

    WCHAR out[256];
    SetLastError(0);
    DWORD n = GetPrivateProfileStringW(L"General", L"Mode", L"fallback", out, 256, path);
    check(n == 8 && wcscmp(out, L"fallback") == 0 && GetLastError() == ERROR_FILE_NOT_FOUND,
          "INI missing file returns default and sets ERROR_FILE_NOT_FOUND");

    check(WritePrivateProfileStringW(L"General", L"Mode", L"Fast", path), "INI write General.Mode");
    check(WritePrivateProfileStringW(L"General", L"Quoted", L"\"hello world\"", path),
          "INI write General.Quoted");
    check(WritePrivateProfileStringW(L"Video", L"Width", L"1920", path), "INI write Video.Width");
    check(WritePrivateProfileStringW(L"Video", L"Height", L"1080", path), "INI write Video.Height");

    /* Case-insensitive section and key lookup + quote stripping. */
    n = GetPrivateProfileStringW(L"general", L"MODE", L"bad", out, 256, path);
    check(n == 4 && wcscmp(out, L"Fast") == 0, "INI read case-insensitive");
    n = GetPrivateProfileStringW(L"General", L"Quoted", L"bad", out, 256, path);
    check(n == 11 && wcscmp(out, L"hello world") == 0, "INI strips matching quotes");

    /* Update existing key in place without disturbing siblings. */
    check(WritePrivateProfileStringW(L"General", L"Mode", L"Safe", path),
          "INI update General.Mode");
    n = GetPrivateProfileStringW(L"General", L"Mode", L"bad", out, 256, path);
    check(n == 4 && wcscmp(out, L"Safe") == 0, "INI updated value read back");
    n = GetPrivateProfileStringW(L"Video", L"Width", L"bad", out, 256, path);
    check(n == 4 && wcscmp(out, L"1920") == 0, "INI sibling section intact");

    /* Enumerate sections and keys (double-NUL terminated). */
    memset(out, 0x55, sizeof out);
    n = GetPrivateProfileStringW(NULL, NULL, L"", out, 256, path);
    check(n == 14 && wcscmp(out, L"General") == 0 && wcscmp(out + 8, L"Video") == 0 && out[14] == 0,
          "INI enumerate sections");
    memset(out, 0x55, sizeof out);
    n = GetPrivateProfileStringW(L"Video", NULL, L"", out, 256, path);
    check(n == 13 && wcscmp(out, L"Width") == 0 && wcscmp(out + 6, L"Height") == 0 && out[13] == 0,
          "INI enumerate keys");

    /* Delete single key. */
    check(WritePrivateProfileStringW(L"Video", L"Width", NULL, path), "INI delete key");
    n = GetPrivateProfileStringW(L"Video", L"Width", L"gone", out, 256, path);
    check(n == 4 && wcscmp(out, L"gone") == 0, "INI deleted key returns default");
    n = GetPrivateProfileStringW(L"Video", L"Height", L"gone", out, 256, path);
    check(n == 4 && wcscmp(out, L"1080") == 0, "INI remaining key intact");

    /* Delete whole section. */
    check(WritePrivateProfileStringW(L"Video", NULL, NULL, path), "INI delete section");
    n = GetPrivateProfileStringW(L"Video", L"Height", L"gone2", out, 256, path);
    check(n == 5 && wcscmp(out, L"gone2") == 0, "INI deleted section returns default");
    n = GetPrivateProfileStringW(L"General", L"Mode", L"gone", out, 256, path);
    check(n == 4 && wcscmp(out, L"Safe") == 0, "INI other section survives section delete");

    /* System-protected path must fail honestly with ERROR_ACCESS_DENIED. */
    SetLastError(0);
    check(!WritePrivateProfileStringW(L"S", L"K", L"V", L"C:\\PetraOS\\system\\ro_fail.ini") &&
              GetLastError() == ERROR_ACCESS_DENIED,
          "INI write to protected system path fails with ERROR_ACCESS_DENIED");

    /* Oversized (>64 KB) INI file must be refused without truncating it. */
    {
        const WCHAR *big_ini = L"C:\\sectest_big.ini";
        HANDLE hb = CreateFileW(big_ini, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
        check(hb != INVALID_HANDLE_VALUE, "create >64 KB INI");

        if (hb != INVALID_HANDLE_VALUE) {
            const char *hdr = "[Sec]\r\nKey=Old\r\n";
            DWORD nw = 0;
            WriteFile(hb, hdr, (DWORD)strlen(hdr), &nw, NULL);
            char pad[1024];
            memset(pad, 'x', sizeof pad);
            pad[0] = ';';
            pad[1022] = '\r';
            pad[1023] = '\n';
            for (int i = 0; i < 70; i++) {
                WriteFile(hb, pad, sizeof pad, &nw, NULL);
            }
            CloseHandle(hb);

            SetLastError(0);
            check(!WritePrivateProfileStringW(L"Sec", L"Key", L"New", big_ini) &&
                      GetLastError() == ERROR_NOT_ENOUGH_MEMORY,
                  "INI refuses writing file >64 KB");

            HANDLE hc = CreateFileW(big_ini, GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
            LARGE_INTEGER fsz;
            fsz.QuadPart = 0;
            check(hc != INVALID_HANDLE_VALUE && GetFileSizeEx(hc, &fsz) && fsz.QuadPart > 70000ll,
                  "INI >64 KB file was not truncated");

            if (hc != INVALID_HANDLE_VALUE) {
                CloseHandle(hc);
            }

            DeleteFileW(big_ini);
        }
    }

    /* UTF-16LE BOM INI file preserves encoding and non-ASCII Unicode characters across writes. */
    {
        const WCHAR *u16_ini = L"C:\\sectest_u16.ini";
        HANDLE hu = CreateFileW(u16_ini, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
        check(hu != INVALID_HANDLE_VALUE, "create UTF-16LE INI");

        if (hu != INVALID_HANDLE_VALUE) {
            WORD bom = 0xFEFFu;
            const WCHAR content[] = L"[Uni]\r\nKeep=caf\u00E9_\u65E5\u672C\u8A9E\r\n";
            DWORD nw = 0;
            WriteFile(hu, &bom, 2, &nw, NULL);
            WriteFile(hu, content, (DWORD)(wcslen(content) * sizeof(WCHAR)), &nw, NULL);
            CloseHandle(hu);

            check(WritePrivateProfileStringW(L"Uni", L"Added", L"\u00FCber_\u30C6\u30B9\u30C8",
                                             u16_ini),
                  "UTF-16LE INI write new Unicode key");
            n = GetPrivateProfileStringW(L"Uni", L"Keep", L"bad", out, 256, u16_ini);
            check(n == 8 && wcscmp(out, L"caf\u00E9_\u65E5\u672C\u8A9E") == 0,
                  "UTF-16LE INI preserved existing Unicode key");
            n = GetPrivateProfileStringW(L"Uni", L"Added", L"bad", out, 256, u16_ini);
            check(n == 8 && wcscmp(out, L"\u00FCber_\u30C6\u30B9\u30C8") == 0,
                  "UTF-16LE INI read back new Unicode key");

            HANDLE hc = CreateFileW(u16_ini, GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
            BYTE hdr2[2] = {0, 0};
            DWORD nr = 0;
            check(hc != INVALID_HANDLE_VALUE && ReadFile(hc, hdr2, 2, &nr, NULL) && nr == 2 &&
                      hdr2[0] == 0xFF && hdr2[1] == 0xFE,
                  "UTF-16LE INI preserved UTF-16LE BOM");

            if (hc != INVALID_HANDLE_VALUE) {
                CloseHandle(hc);
            }

            DeleteFileW(u16_ini);
        }
    }

    /* Duplicate key update preserves subsequent duplicate lines, and UTF-8 BOM is preserved. */
    {
        const WCHAR *dup_ini = L"C:\\sectest_dup.ini";
        HANDLE hd = CreateFileW(dup_ini, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
        check(hd != INVALID_HANDLE_VALUE, "create UTF-8 BOM duplicate-key INI");

        if (hd != INVALID_HANDLE_VALUE) {
            const BYTE raw[] = {0xEF, 0xBB, 0xBF, '[',  'S', ']', '\r', '\n', 'P', 'a', 't',  'h',
                                '=',  'a',  '\r', '\n', 'P', 'a', 't',  'h',  '=', 'b', '\r', '\n'};
            DWORD nw = 0;
            WriteFile(hd, raw, sizeof raw, &nw, NULL);
            CloseHandle(hd);

            check(WritePrivateProfileStringW(L"S", L"Path", L"c", dup_ini),
                  "update first duplicate key");
            HANDLE hr = CreateFileW(dup_ini, GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
            char txt[128] = {0};
            DWORD nr = 0;
            check(hr != INVALID_HANDLE_VALUE && ReadFile(hr, txt, sizeof txt - 1, &nr, NULL) &&
                      nr >= 20,
                  "read back duplicate-key INI");

            if (hr != INVALID_HANDLE_VALUE) {
                CloseHandle(hr);
            }

            check((BYTE)txt[0] == 0xEF && (BYTE)txt[1] == 0xBB && (BYTE)txt[2] == 0xBF,
                  "UTF-8 BOM preserved on INI write");
            check(strstr(txt + 3, "Path=c\r\n") != NULL && strstr(txt + 3, "Path=b\r\n") != NULL,
                  "duplicate key update preserves second matching line");
            DeleteFileW(dup_ini);
        }
    }

    /* Long lpDefault (>1024 chars) and long written value (>4096 chars) round-trip intact. */
    {
        static WCHAR long_def[1504];
        static WCHAR long_val[5004];
        static WCHAR long_out[5008];
        for (int i = 0; i < 1500; i++) {
            long_def[i] = (WCHAR)('A' + (i % 26));
        }
        long_def[1500] = 0;
        for (int i = 0; i < 5000; i++) {
            long_val[i] = (WCHAR)('a' + (i % 26));
        }
        long_val[5000] = 0;

        DWORD dn =
            GetPrivateProfileStringW(L"NoSuchSec", L"NoSuchKey", long_def, long_out, 5008, path);
        check(dn == 1500 && wcscmp(long_out, long_def) == 0,
              "INI lpDefault >1024 chars returned intact");
        check(WritePrivateProfileStringW(L"LongSec", L"BigVal", long_val, path),
              "INI write value >4096 chars");
        DWORD vn = GetPrivateProfileStringW(L"LongSec", L"BigVal", L"bad", long_out, 5008, path);
        check(vn == 5000 && wcscmp(long_out, long_val) == 0,
              "INI read back value >4096 chars intact");
    }

    DeleteFileW(path);
    printf("sectest: PrivateProfileStringW ok\n");
}

static int run_inherit_ov_lock_child(HANDLE h)
{
    HANDLE ev = CreateEventA(NULL, TRUE, FALSE, NULL);
    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    ov.Offset = 0;
    ov.hEvent = ev;
    SetLastError(0);
    BOOL ok = LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK, 0, 10, 0, &ov);
    DWORD err = GetLastError();

    int rc = (!ok && err == ERROR_IO_PENDING) ? 0 : 40;
    if (rc == 0) {
        if (!CancelIoEx(h, &ov)) {
            rc = 41;
        }
    }

    if (ev) {
        CloseHandle(ev);
    }

    CloseHandle(h);
    return rc;
}

static void test_dpapi_and_crypt_memory(void)
{
    HMODULE hcr = LoadLibraryA("crypt32.dll");
    check(hcr != NULL, "DPAPI load crypt32.dll");
    typedef BOOL(WINAPI * CryptProtectData_t)(DATA_BLOB *, LPCWSTR, DATA_BLOB *, PVOID, PVOID,
                                              DWORD, DATA_BLOB *);
    typedef BOOL(WINAPI * CryptUnprotectData_t)(DATA_BLOB *, LPWSTR *, DATA_BLOB *, PVOID, PVOID,
                                                DWORD, DATA_BLOB *);
    typedef BOOL(WINAPI * CryptProtectMemory_t)(LPVOID, DWORD, DWORD);
    typedef BOOL(WINAPI * CryptUnprotectMemory_t)(LPVOID, DWORD, DWORD);
    CryptProtectData_t pProt =
        hcr ? (CryptProtectData_t)GetProcAddress(hcr, "CryptProtectData") : NULL;
    CryptUnprotectData_t pUnprot =
        hcr ? (CryptUnprotectData_t)GetProcAddress(hcr, "CryptUnprotectData") : NULL;
    CryptProtectMemory_t pMemProt =
        hcr ? (CryptProtectMemory_t)GetProcAddress(hcr, "CryptProtectMemory") : NULL;
    CryptUnprotectMemory_t pMemUnprot =
        hcr ? (CryptUnprotectMemory_t)GetProcAddress(hcr, "CryptUnprotectMemory") : NULL;
    check(pProt && pUnprot && pMemProt && pMemUnprot, "crypt32 DPAPI exports resolved");

    if (!pProt || !pUnprot || !pMemProt || !pMemUnprot) {
        return;
    }

    const char secret[] = "PetraOS-DPAPI-Secret-Token-2026!";
    const char ent_ok[] = "AppEntropy-1";
    const char ent_bad[] = "AppEntropy-2";
    DATA_BLOB in_b = {(DWORD)sizeof(secret), (BYTE *)secret};
    DATA_BLOB ent1 = {(DWORD)sizeof(ent_ok), (BYTE *)ent_ok};
    DATA_BLOB ent2 = {(DWORD)sizeof(ent_bad), (BYTE *)ent_bad};
    DATA_BLOB out1 = {0, NULL}, out2 = {0, NULL};

    check(pProt(&in_b, L"BraveSafeStorage", &ent1, NULL, NULL, 0, &out1) && out1.pbData &&
              out1.cbData > in_b.cbData,
          "CryptProtectData encrypts payload");
    check(pProt(&in_b, L"BraveSafeStorage", &ent1, NULL, NULL, 0, &out2) && out2.pbData &&
              out2.cbData == out1.cbData,
          "CryptProtectData second call succeeds");

    if (out1.pbData && out2.pbData) {
        /* Ciphertext must not contain plaintext and must differ across calls (random nonce). */
        int found_plain = 0;
        for (DWORD i = 0; i + in_b.cbData <= out1.cbData; i++) {
            if (memcmp(out1.pbData + i, secret, in_b.cbData) == 0) {
                found_plain = 1;
            }
        }
        check(!found_plain, "CryptProtectData ciphertext does not contain plaintext");
        check(memcmp(out1.pbData, out2.pbData, out1.cbData) != 0,
              "CryptProtectData uses fresh random nonce per call");

        /* Valid decrypt restores exact plaintext and description. */
        DATA_BLOB dec = {0, NULL};
        LPWSTR desc = NULL;
        check(pUnprot(&out1, &desc, &ent1, NULL, NULL, 0, &dec) && dec.cbData == in_b.cbData &&
                  dec.pbData && memcmp(dec.pbData, secret, in_b.cbData) == 0 && desc != NULL &&
                  wcscmp(desc, L"BraveSafeStorage") == 0,
              "CryptUnprotectData restores plaintext and description");

        if (dec.pbData) {
            LocalFree(dec.pbData);
        }

        if (desc) {
            LocalFree(desc);
        }

        /* Wrong entropy must fail with ERROR_INVALID_DATA. */
        DATA_BLOB bad_dec = {0, NULL};
        SetLastError(0);
        check(!pUnprot(&out1, NULL, &ent2, NULL, NULL, 0, &bad_dec) &&
                  GetLastError() == ERROR_INVALID_DATA,
              "CryptUnprotectData rejects wrong entropy");

        /* Tampering any ciphertext byte must fail authentication. */
        out1.pbData[out1.cbData - 1] ^= 0x01;
        SetLastError(0);
        check(!pUnprot(&out1, NULL, &ent1, NULL, NULL, 0, &bad_dec) &&
                  GetLastError() == ERROR_INVALID_DATA,
              "CryptUnprotectData rejects tampered ciphertext");
    }

    if (out1.pbData) {
        LocalFree(out1.pbData);
    }

    if (out2.pbData) {
        LocalFree(out2.pbData);
    }

    /* Legacy unencrypted blob (no PDP1 header) must still unprotect for backward compatibility. */
    {
        const char legacy[] = "v10-legacy-profile-key";
        DATA_BLOB lin = {(DWORD)sizeof(legacy), (BYTE *)legacy};
        DATA_BLOB lout = {0, NULL};
        check(pUnprot(&lin, NULL, NULL, NULL, NULL, 0, &lout) && lout.cbData == lin.cbData &&
                  lout.pbData && memcmp(lout.pbData, legacy, lin.cbData) == 0,
              "CryptUnprotectData reads legacy unencrypted blob");

        if (lout.pbData) {
            LocalFree(lout.pbData);
        }
    }

    /* Ring-3 must not be able to read C:\PetraOS\dpapi.key directly. */
    SetLastError(0);
    HANDLE hk = CreateFileA("C:\\PetraOS\\dpapi.key", GENERIC_READ, FILE_SHARE_READ, NULL,
                            OPEN_EXISTING, 0, NULL);
    check(hk == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED,
          "dpapi.key is protected from ring-3 reads");

    if (hk != INVALID_HANDLE_VALUE) {
        CloseHandle(hk);
    }

    /* CryptProtectMemory / CryptUnprotectMemory */
    BYTE mbuf[32], orig[32];
    for (int i = 0; i < 32; i++) {
        mbuf[i] = orig[i] = (BYTE)(0x40 + i);
    }
    SetLastError(0);
    check(!pMemProt(mbuf, 17, CRYPTPROTECTMEMORY_SAME_PROCESS) &&
              GetLastError() == ERROR_INVALID_USER_BUFFER,
          "CryptProtectMemory rejects non-16-byte size");
    SetLastError(0);
    check(!pMemProt(mbuf, 32, 0x99u) && GetLastError() == ERROR_INVALID_PARAMETER,
          "CryptProtectMemory rejects unknown flags");
    check(pMemProt(mbuf, 32, CRYPTPROTECTMEMORY_SAME_PROCESS),
          "CryptProtectMemory SAME_PROCESS succeeds");
    check(memcmp(mbuf, orig, 32) != 0, "CryptProtectMemory modifies buffer in place");
    check(pMemUnprot(mbuf, 32, CRYPTPROTECTMEMORY_SAME_PROCESS) && memcmp(mbuf, orig, 32) == 0,
          "CryptUnprotectMemory SAME_PROCESS restores exact plaintext");

    check(pMemProt(mbuf, 32, CRYPTPROTECTMEMORY_CROSS_PROCESS) && memcmp(mbuf, orig, 32) != 0,
          "CryptProtectMemory CROSS_PROCESS modifies buffer");
    check(pMemUnprot(mbuf, 32, CRYPTPROTECTMEMORY_CROSS_PROCESS) && memcmp(mbuf, orig, 32) == 0,
          "CryptUnprotectMemory CROSS_PROCESS restores exact plaintext");

    printf("sectest: DPAPI and CryptProtectMemory ok\n");
}

static char g_ctrl_log[16];
static int g_ctrl_pos = 0;
static BOOL g_ctrl_b_consume = FALSE;

static BOOL WINAPI ctrl_handler_a(DWORD ev)
{
    if (ev == CTRL_C_EVENT && g_ctrl_pos < 15) {
        g_ctrl_log[g_ctrl_pos++] = 'A';
    }

    return TRUE;
}

static BOOL WINAPI ctrl_handler_b(DWORD ev)
{
    if (ev == CTRL_C_EVENT && g_ctrl_pos < 15) {
        g_ctrl_log[g_ctrl_pos++] = 'B';
    }

    return g_ctrl_b_consume;
}

static void test_console_ctrl_handler(void)
{
    /* Invalid handler address must fail with ERROR_NOACCESS. */
    SetLastError(0);
    check(!SetConsoleCtrlHandler((PHANDLER_ROUTINE)(uintptr_t)0x1234, TRUE) &&
              GetLastError() == ERROR_NOACCESS,
          "SetConsoleCtrlHandler rejects invalid address");

    /* NULL + TRUE ignores CTRL_C_EVENT. */
    check(SetConsoleCtrlHandler(NULL, TRUE), "SetConsoleCtrlHandler(NULL, TRUE)");
    check(GenerateConsoleCtrlEvent(CTRL_C_EVENT, 0),
          "GenerateConsoleCtrlEvent ignored when NULL+TRUE");
    check(SetConsoleCtrlHandler(NULL, FALSE), "SetConsoleCtrlHandler(NULL, FALSE)");

    /* Register A then B: LIFO order invokes B first, then A when B returns FALSE. */
    check(SetConsoleCtrlHandler(ctrl_handler_a, TRUE), "register ctrl handler A");
    check(SetConsoleCtrlHandler(ctrl_handler_b, TRUE), "register ctrl handler B");

    memset(g_ctrl_log, 0, sizeof g_ctrl_log);
    g_ctrl_pos = 0;
    g_ctrl_b_consume = FALSE;
    check(GenerateConsoleCtrlEvent(CTRL_C_EVENT, 0), "GenerateConsoleCtrlEvent LIFO fallthrough");
    check(strcmp(g_ctrl_log, "BA") == 0, "ctrl handlers ran in LIFO order BA");

    /* When B returns TRUE, A must not run. */
    memset(g_ctrl_log, 0, sizeof g_ctrl_log);
    g_ctrl_pos = 0;
    g_ctrl_b_consume = TRUE;
    check(GenerateConsoleCtrlEvent(CTRL_C_EVENT, 0), "GenerateConsoleCtrlEvent consumed by B");
    check(strcmp(g_ctrl_log, "B") == 0, "consumed ctrl event stops chain at B");

    /* Remove B; removing again fails with ERROR_INVALID_PARAMETER. */
    check(SetConsoleCtrlHandler(ctrl_handler_b, FALSE), "remove ctrl handler B");
    SetLastError(0);
    check(!SetConsoleCtrlHandler(ctrl_handler_b, FALSE) &&
              GetLastError() == ERROR_INVALID_PARAMETER,
          "removing absent ctrl handler returns ERROR_INVALID_PARAMETER");

    memset(g_ctrl_log, 0, sizeof g_ctrl_log);
    g_ctrl_pos = 0;
    check(GenerateConsoleCtrlEvent(CTRL_C_EVENT, 0),
          "GenerateConsoleCtrlEvent calls remaining handler A");
    check(strcmp(g_ctrl_log, "A") == 0, "only handler A ran after removing B");

    check(SetConsoleCtrlHandler(ctrl_handler_a, FALSE), "remove ctrl handler A");
    printf("sectest: SetConsoleCtrlHandler ok\n");
}

struct SuspendCtx {
    volatile LONG counter;
    volatile LONG stop;
    HANDLE started_ev;
};

static DWORD WINAPI suspend_worker(LPVOID p)
{
    SuspendCtx *ctx = (SuspendCtx *)p;
    SetEvent(ctx->started_ev);
    while (!ctx->stop) {
        InterlockedIncrement(&ctx->counter);
        Sleep(1);
    }
    return 0;
}

static ULONG_PTR g_apc_vals[4];
static volatile LONG g_apc_cnt = 0;

static VOID CALLBACK test_apc_fn(ULONG_PTR arg)
{
    LONG idx = InterlockedIncrement(&g_apc_cnt) - 1;
    if (idx >= 0 && idx < 4) {
        g_apc_vals[idx] = arg;
    }
}

struct ApcWaitCtx {
    HANDLE ready_ev;
    HANDLE block_ev;
    DWORD wait_res;
};

static DWORD WINAPI apc_wait_worker(LPVOID p)
{
    ApcWaitCtx *ctx = (ApcWaitCtx *)p;
    SetEvent(ctx->ready_ev);
    ctx->wait_res = WaitForSingleObjectEx(ctx->block_ev, 5000, TRUE);
    return 0;
}

static void test_suspend_and_apc(void)
{
    /* SuspendThread / ResumeThread including nested count */
    SuspendCtx sctx = {0, 0, CreateEventA(NULL, TRUE, FALSE, NULL)};
    HANDLE th = CreateThread(NULL, 0, suspend_worker, &sctx, 0, NULL);
    check(th != NULL, "create suspend worker");

    if (th) {
        WaitForSingleObject(sctx.started_ev, 5000);
        while (sctx.counter < 3) {
            Sleep(1);
        }

        DWORD prev = SuspendThread(th);
        check(prev == 0, "first SuspendThread returns previous count 0");
        LONG snap1 = sctx.counter;
        Sleep(40);
        check(sctx.counter == snap1, "suspended thread counter stayed frozen");

        prev = SuspendThread(th);
        check(prev == 1, "nested SuspendThread returns previous count 1");
        prev = ResumeThread(th);
        check(prev == 2, "first ResumeThread decrements count 2 -> 1");
        Sleep(30);
        check(sctx.counter == snap1, "thread stays suspended while count == 1");

        prev = ResumeThread(th);
        check(prev == 1, "second ResumeThread resumes thread (1 -> 0)");
        ULONGLONG t0 = GetTickCount64();
        while (sctx.counter <= snap1 + 2 && GetTickCount64() - t0 < 2000) {
            Sleep(2);
        }
        check(sctx.counter > snap1 + 2, "resumed thread resumed advancing counter");

        sctx.stop = 1;
        WaitForSingleObject(th, 5000);
        CloseHandle(th);
    }

    if (sctx.started_ev) {
        CloseHandle(sctx.started_ev);
    }

    /* QueueUserAPC on current thread + SleepEx(0, TRUE) FIFO delivery */
    g_apc_cnt = 0;
    memset(g_apc_vals, 0, sizeof g_apc_vals);
    check(QueueUserAPC(test_apc_fn, GetCurrentThread(), 0x1111u) != 0, "QueueUserAPC #1 on self");
    check(QueueUserAPC(test_apc_fn, GetCurrentThread(), 0x2222u) != 0, "QueueUserAPC #2 on self");
    DWORD sr = SleepEx(0, TRUE);
    check(sr == WAIT_IO_COMPLETION && g_apc_cnt == 2 && g_apc_vals[0] == 0x1111u &&
              g_apc_vals[1] == 0x2222u,
          "SleepEx(0, TRUE) delivered 2 queued APCs in FIFO order");

    /* QueueUserAPC wakes another thread blocked in alertable WaitForSingleObjectEx */
    g_apc_cnt = 0;
    memset(g_apc_vals, 0, sizeof g_apc_vals);
    ApcWaitCtx actx = {CreateEventA(NULL, TRUE, FALSE, NULL), CreateEventA(NULL, TRUE, FALSE, NULL),
                       0};
    HANDLE ath = CreateThread(NULL, 0, apc_wait_worker, &actx, 0, NULL);
    check(ath != NULL, "create alertable wait worker");

    if (ath) {
        WaitForSingleObject(actx.ready_ev, 5000);
        Sleep(20);
        ULONGLONG t0 = GetTickCount64();
        check(QueueUserAPC(test_apc_fn, ath, 0xCAFEu) != 0, "QueueUserAPC to blocked worker");
        DWORD wr = WaitForSingleObject(ath, 3000);
        ULONGLONG dt = GetTickCount64() - t0;
        check(wr == WAIT_OBJECT_0 && dt < 2000 && actx.wait_res == WAIT_IO_COMPLETION &&
                  g_apc_cnt == 1 && g_apc_vals[0] == 0xCAFEu,
              "QueueUserAPC woke alertable WaitForSingleObjectEx with WAIT_IO_COMPLETION");
        CloseHandle(ath);
    }

    if (actx.ready_ev) {
        CloseHandle(actx.ready_ev);
    }

    if (actx.block_ev) {
        CloseHandle(actx.block_ev);
    }

    printf("sectest: SuspendThread and QueueUserAPC ok\n");
}

static void test_security_descriptors(void)
{
    /* Invalid SD / ACL validation must reject bad inputs. */
    check(!IsValidSecurityDescriptor(NULL), "IsValidSecurityDescriptor rejects NULL");
    BYTE bad_sd[64];
    memset(bad_sd, 0, sizeof bad_sd);
    bad_sd[0] = 99;
    check(!IsValidSecurityDescriptor(bad_sd), "IsValidSecurityDescriptor rejects bad revision");
    check(!IsValidAcl(NULL), "IsValidAcl rejects NULL");
    BYTE bad_acl[32];
    memset(bad_acl, 0, sizeof bad_acl);
    bad_acl[0] = 77;
    check(!IsValidAcl((PACL)bad_acl), "IsValidAcl rejects bad revision");

    /* Build real SIDs, ACL, and absolute SD. */
    BYTE sid_world[64], sid_admins[64];
    DWORD cb_w = sizeof sid_world, cb_a = sizeof sid_admins;
    check(CreateWellKnownSid(WinWorldSid, NULL, sid_world, &cb_w), "SD test World SID");
    check(CreateWellKnownSid(WinBuiltinAdministratorsSid, NULL, sid_admins, &cb_a),
          "SD test Admins SID");

    BYTE acl_buf[256];
    PACL acl = (PACL)acl_buf;
    check(InitializeAcl(acl, sizeof acl_buf, ACL_REVISION) && IsValidAcl(acl),
          "InitializeAcl + IsValidAcl");
    check(AddAccessDeniedAce(acl, ACL_REVISION, DELETE, sid_world), "AddAccessDeniedAce");
    check(AddAccessAllowedAceEx(acl, ACL_REVISION, OBJECT_INHERIT_ACE,
                                GENERIC_READ | GENERIC_EXECUTE, sid_admins),
          "AddAccessAllowedAceEx");

    ACL_SIZE_INFORMATION asi;
    memset(&asi, 0, sizeof asi);
    check(GetAclInformation(acl, &asi, sizeof asi, AclSizeInformation) && asi.AceCount == 2,
          "GetAclInformation reports AceCount == 2");

    LPVOID ace0 = NULL, ace1 = NULL;
    check(GetAce(acl, 0, &ace0) && ace0 && ((PACE_HEADER)ace0)->AceType == ACCESS_DENIED_ACE_TYPE &&
              ((PACCESS_DENIED_ACE)ace0)->Mask == DELETE &&
              EqualSid(&((PACCESS_DENIED_ACE)ace0)->SidStart, sid_world),
          "GetAce(0) returns exact ACCESS_DENIED_ACE");
    check(GetAce(acl, 1, &ace1) && ace1 &&
              ((PACE_HEADER)ace1)->AceType == ACCESS_ALLOWED_ACE_TYPE &&
              ((PACE_HEADER)ace1)->AceFlags == OBJECT_INHERIT_ACE &&
              ((PACCESS_ALLOWED_ACE)ace1)->Mask == (GENERIC_READ | GENERIC_EXECUTE) &&
              EqualSid(&((PACCESS_ALLOWED_ACE)ace1)->SidStart, sid_admins),
          "GetAce(1) returns exact ACCESS_ALLOWED_ACE with flags");

    SECURITY_DESCRIPTOR abs_sd;
    check(InitializeSecurityDescriptor(&abs_sd, SECURITY_DESCRIPTOR_REVISION) &&
              IsValidSecurityDescriptor(&abs_sd),
          "InitializeSecurityDescriptor");
    check(SetSecurityDescriptorOwner(&abs_sd, sid_admins, FALSE), "SetSecurityDescriptorOwner");
    check(SetSecurityDescriptorGroup(&abs_sd, sid_world, FALSE), "SetSecurityDescriptorGroup");
    check(SetSecurityDescriptorDacl(&abs_sd, TRUE, acl, FALSE), "SetSecurityDescriptorDacl");

    BOOL present = FALSE, defaulted = TRUE;
    PACL got_dacl = NULL;
    PSID got_owner = NULL;
    check(GetSecurityDescriptorDacl(&abs_sd, &present, &got_dacl, &defaulted) && present &&
              !defaulted && got_dacl == acl,
          "GetSecurityDescriptorDacl round-trip");
    check(GetSecurityDescriptorOwner(&abs_sd, &got_owner, &defaulted) && !defaulted && got_owner &&
              EqualSid(got_owner, sid_admins),
          "GetSecurityDescriptorOwner round-trip");

    /* MakeSelfRelativeSD + GetSecurityDescriptorLength + MakeAbsoluteSD round-trip */
    DWORD rel_sz = 0;
    SetLastError(0);
    check(!MakeSelfRelativeSD(&abs_sd, NULL, &rel_sz) &&
              GetLastError() == ERROR_INSUFFICIENT_BUFFER && rel_sz > 20,
          "MakeSelfRelativeSD size query");
    BYTE rel_buf[512];
    check(rel_sz <= sizeof rel_buf && MakeSelfRelativeSD(&abs_sd, rel_buf, &rel_sz) &&
              IsValidSecurityDescriptor(rel_buf) && GetSecurityDescriptorLength(rel_buf) == rel_sz,
          "MakeSelfRelativeSD + GetSecurityDescriptorLength");
    SECURITY_DESCRIPTOR_CONTROL ctrl = 0;
    DWORD rev = 0;
    check(GetSecurityDescriptorControl(rel_buf, &ctrl, &rev) &&
              (ctrl & (SE_SELF_RELATIVE | SE_DACL_PRESENT)) ==
                  (SE_SELF_RELATIVE | SE_DACL_PRESENT) &&
              rev == SECURITY_DESCRIPTOR_REVISION,
          "GetSecurityDescriptorControl on self-relative SD");

    BYTE abs2_sd[64], dacl2[256], sacl2[64], own2[64], grp2[64];
    DWORD sd2_sz = sizeof abs2_sd, d2_sz = sizeof dacl2, s2_sz = sizeof sacl2, o2_sz = sizeof own2,
          g2_sz = sizeof grp2;
    check(MakeAbsoluteSD(rel_buf, abs2_sd, &sd2_sz, (PACL)dacl2, &d2_sz, (PACL)sacl2, &s2_sz, own2,
                         &o2_sz, grp2, &g2_sz) &&
              IsValidSecurityDescriptor(abs2_sd),
          "MakeAbsoluteSD round-trip");

    /* DeleteAce removes entry 0 leaving entry 1 at index 0. */
    check(DeleteAce(acl, 0) && GetAclInformation(acl, &asi, sizeof asi, AclSizeInformation) &&
              asi.AceCount == 1 && GetAce(acl, 0, &ace0) &&
              ((PACE_HEADER)ace0)->AceType == ACCESS_ALLOWED_ACE_TYPE,
          "DeleteAce shifts remaining ACEs");

    /* MapGenericMask */
    DWORD mask = GENERIC_READ | GENERIC_WRITE | 0x01u;
    GENERIC_MAPPING gm = {0x0010u, 0x0020u, 0x0040u, 0x00FFu};
    MapGenericMask(&mask, &gm);
    check(mask == (0x0010u | 0x0020u | 0x01u), "MapGenericMask maps and clears generic bits");

    /* BuildTrusteeWithSidW + SetEntriesInAclW + BuildSecurityDescriptorW */
    EXPLICIT_ACCESS_W ea;
    memset(&ea, 0, sizeof ea);
    ea.grfAccessPermissions = FILE_GENERIC_READ;
    ea.grfAccessMode = GRANT_ACCESS;
    ea.grfInheritance = NO_INHERITANCE;
    BuildTrusteeWithSidW(&ea.Trustee, sid_world);
    PACL new_acl = NULL;
    check(SetEntriesInAclW(1, &ea, NULL, &new_acl) == ERROR_SUCCESS && new_acl &&
              IsValidAcl(new_acl),
          "SetEntriesInAclW creates valid ACL");

    if (new_acl) {
        LocalFree(new_acl);
    }

    TRUSTEE_W t_own;
    BuildTrusteeWithSidW(&t_own, sid_admins);
    PSECURITY_DESCRIPTOR built_sd = NULL;
    ULONG built_sz = 0;
    check(BuildSecurityDescriptorW(&t_own, NULL, 1, &ea, 0, NULL, NULL, &built_sz, &built_sd) ==
                  ERROR_SUCCESS &&
              built_sd && built_sz >= 20 && IsValidSecurityDescriptor(built_sd),
          "BuildSecurityDescriptorW produces valid self-relative SD");

    if (built_sd) {
        LocalFree(built_sd);
    }

    /* ConvertStringSecurityDescriptorToSecurityDescriptorW via dynamic GetProcAddress too */
    HMODULE hadv = LoadLibraryA("advapi32.dll");
    typedef BOOL(WINAPI * ConvertSddl_t)(LPCWSTR, DWORD, PSECURITY_DESCRIPTOR *, PULONG);
    ConvertSddl_t pSddl = hadv ? (ConvertSddl_t)GetProcAddress(
                                     hadv, "ConvertStringSecurityDescriptorToSecurityDescriptorW")
                               : NULL;
    check(pSddl != NULL,
          "GetProcAddress(advapi32, ConvertStringSecurityDescriptorToSecurityDescriptorW)");

    if (pSddl) {
        PSECURITY_DESCRIPTOR sddl_sd = NULL;
        ULONG sddl_sz = 0;
        check(pSddl(L"O:BAG:SYD:(A;;GA;;;SY)(A;;GRGX;;;WD)", SDDL_REVISION_1, &sddl_sd, &sddl_sz) &&
                  sddl_sd && sddl_sz > 20 && IsValidSecurityDescriptor(sddl_sd),
              "ConvertStringSecurityDescriptorToSecurityDescriptorW parses O:/G:/D: SDDL");

        if (sddl_sd) {
            BOOL dp = FALSE, dd = FALSE;
            PACL sd_dacl = NULL;
            check(GetSecurityDescriptorDacl(sddl_sd, &dp, &sd_dacl, &dd) && dp && sd_dacl &&
                      GetAclInformation(sd_dacl, &asi, sizeof asi, AclSizeInformation) &&
                      asi.AceCount == 2,
                  "SDDL DACL contains 2 parsed ACEs");
            LocalFree(sddl_sd);
        }

        PSECURITY_DESCRIPTOR bad_out = NULL;
        check(!pSddl(L"D:(INVALID_ACE_SYNTAX)", SDDL_REVISION_1, &bad_out, &sddl_sz) &&
                  bad_out == NULL,
              "ConvertStringSecurityDescriptorToSecurityDescriptorW rejects malformed SDDL");
    }

    printf("sectest: security descriptors ok\n");
}

static int run_dll_dir_child(void)
{
    typedef BOOL(WINAPI * SetDefaultDllDirectories_t)(DWORD);
    typedef PVOID(WINAPI * AddDllDirectory_t)(PCWSTR);
    typedef BOOL(WINAPI * RemoveDllDirectory_t)(PVOID);
    HMODULE hk = GetModuleHandleA("kernel32.dll");
    SetDefaultDllDirectories_t pSetDef =
        (SetDefaultDllDirectories_t)GetProcAddress(hk, "SetDefaultDllDirectories");
    AddDllDirectory_t pAddDir = (AddDllDirectory_t)GetProcAddress(hk, "AddDllDirectory");

    RemoveDllDirectory_t pRemDir = (RemoveDllDirectory_t)GetProcAddress(hk, "RemoveDllDirectory");
    if (!pSetDef || !pAddDir || !pRemDir) {
        return 50;
    }

    const char *dir = "C:\\sectest_dlldir";
    const char *dll = "C:\\sectest_dlldir\\cwdonly_test.dll";
    CreateDirectoryA(dir, NULL);

    if (!CopyFileA("C:\\PetraOS\\system\\mylib.dll", dll, FALSE)) {
        return 51;
    }

    if (!SetCurrentDirectoryA(dir)) {
        DeleteFileA(dll);
        RemoveDirectoryA(dir);
        return 52;
    }

    /* Restrict DLL search to SYSTEM32 only: CWD must NOT be searched. */
    if (!pSetDef(LOAD_LIBRARY_SEARCH_SYSTEM32)) {
        DeleteFileA(dll);
        RemoveDirectoryA(dir);
        return 53;
    }

    HMODULE h1 = LoadLibraryA("cwdonly_test.dll");
    if (h1 != NULL) {
        FreeLibrary(h1);
        DeleteFileA(dll);
        RemoveDirectoryA(dir);
        return 54;
    }

    /* Adding dir via AddDllDirectory + enabling USER_DIRS makes it loadable. */
    PVOID cookie = pAddDir(L"C:\\sectest_dlldir");
    if (!cookie) {
        DeleteFileA(dll);
        RemoveDirectoryA(dir);
        return 55;
    }

    if (!pSetDef(LOAD_LIBRARY_SEARCH_USER_DIRS | LOAD_LIBRARY_SEARCH_SYSTEM32)) {
        pRemDir(cookie);
        DeleteFileA(dll);
        RemoveDirectoryA(dir);
        return 56;
    }

    HMODULE h2 = LoadLibraryA("cwdonly_test.dll");
    if (h2 == NULL) {
        pRemDir(cookie);
        DeleteFileA(dll);
        RemoveDirectoryA(dir);
        return 57;
    }

    FreeLibrary(h2);
    pRemDir(cookie);
    SetCurrentDirectoryA("C:\\");
    DeleteFileA(dll);
    RemoveDirectoryA(dir);
    return 0;
}

static void test_dll_dirs_and_mitigations(void)
{
    typedef BOOL(WINAPI * SetDefaultDllDirectories_t)(DWORD);
    typedef BOOL(WINAPI * SetProcessMitigationPolicy_t)(PROCESS_MITIGATION_POLICY, PVOID, SIZE_T);
    HMODULE hk = GetModuleHandleA("kernel32.dll");
    SetDefaultDllDirectories_t pSetDef =
        (SetDefaultDllDirectories_t)GetProcAddress(hk, "SetDefaultDllDirectories");
    SetProcessMitigationPolicy_t pSetMit =
        (SetProcessMitigationPolicy_t)GetProcAddress(hk, "SetProcessMitigationPolicy");
    check(pSetDef && pSetMit, "SetDefaultDllDirectories / SetProcessMitigationPolicy resolved");

    if (!pSetDef || !pSetMit) {
        return;
    }

    /* Invalid flags rejected */
    SetLastError(0);
    check(!pSetDef(0) && GetLastError() == ERROR_INVALID_PARAMETER,
          "SetDefaultDllDirectories(0) fails");
    SetLastError(0);
    check(!pSetDef(0x80000000u) && GetLastError() == ERROR_INVALID_PARAMETER,
          "SetDefaultDllDirectories rejects unknown bits");

    /* SetProcessMitigationPolicy: ProcessDEPPolicy enable succeeds, disable/unsupported fails
     * honestly. */
    PROCESS_MITIGATION_DEP_POLICY dep;
    memset(&dep, 0, sizeof dep);
    dep.Enable = 1;
    check(pSetMit(ProcessDEPPolicy, &dep, sizeof dep),
          "SetProcessMitigationPolicy(ProcessDEPPolicy Enable=1) succeeds");

    dep.Enable = 0;
    SetLastError(0);
    check(!pSetMit(ProcessDEPPolicy, &dep, sizeof dep) && GetLastError() == ERROR_NOT_SUPPORTED,
          "SetProcessMitigationPolicy(ProcessDEPPolicy Enable=0) returns ERROR_NOT_SUPPORTED");

    DWORD dummy = 1;
    SetLastError(0);
    check(!pSetMit(ProcessASLRPolicy, &dummy, sizeof dummy) &&
              GetLastError() == ERROR_NOT_SUPPORTED,
          "SetProcessMitigationPolicy unsupported policy returns ERROR_NOT_SUPPORTED");

    /* Verify CWD blocking in child process so parent DLL search flags stay default. */
    char self_path[MAX_PATH] = {0};
    GetModuleFileNameA(NULL, self_path, sizeof self_path);
    char cmd[MAX_PATH + 64];
    snprintf(cmd, sizeof cmd, "\"%s\" --dll-dir-child", self_path);
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    memset(&pi, 0, sizeof pi);
    si.cb = sizeof si;
    BOOL spawned = CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
    check(spawned, "spawn --dll-dir-child");

    if (spawned) {
        WaitForSingleObject(pi.hProcess, 10000);
        DWORD ec = 99;
        GetExitCodeProcess(pi.hProcess, &ec);
        check(ec == 0, "SetDefaultDllDirectories blocks CWD and honors AddDllDirectory");
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }

    printf("sectest: DLL dirs and mitigations ok\n");
}

int main(int argc, char **argv)
{
    if (argc == 4 && strcmp(argv[1], "--pipe-client") == 0) {
        return run_pipe_client_child(argv[2], (DWORD)strtoul(argv[3], NULL, 10));
    }

    if (argc == 4 && strcmp(argv[1], "--lock-exit") == 0) {
        return run_lock_exit_child(argv[2], argv[3]);
    }

    if (argc == 3 && strcmp(argv[1], "--bigmap-child") == 0) {
        return run_bigmap_child(argv[2]);
    }

    if (argc == 3 && strcmp(argv[1], "--inherit-ov-lock") == 0) {
        return run_inherit_ov_lock_child((HANDLE)(uintptr_t)strtoull(argv[2], NULL, 10));
    }

    if (argc == 2 && strcmp(argv[1], "--dll-dir-child") == 0) {
        return run_dll_dir_child();
    }

    if (argc == 2 && strcmp(argv[1], "--rename-priv") == 0) {
        test_rename_protected_parent();
        printf("sectest: %s\n", g_fail ? "FAIL" : "PASS");
        return g_fail ? 1 : 0;
    }

    test_path_match_spec();
    test_named_pipe_pids();
    test_well_known_sids();
    test_privilege_and_authz();
    test_cert_time_validity();
    test_file_locks();
    test_big_mapping_exit_writeback();
    test_private_profile_ini();
    test_dpapi_and_crypt_memory();
    test_console_ctrl_handler();
    test_suspend_and_apc();
    test_security_descriptors();
    test_dll_dirs_and_mitigations();
    printf("sectest: %s\n", g_fail ? "FAIL" : "PASS");
    return g_fail ? 1 : 0;
}

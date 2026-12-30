/* sectest.cpp -- regression tests for Win32 security, path matching, named-pipe
 * peer PID, well-known SIDs, privilege/authz checks, impersonation, and
 * certificate validity dates. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wincrypt.h>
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
    typedef BOOL (WINAPI *PathMatchSpecW_t)(LPCWSTR, LPCWSTR);
    PathMatchSpecW_t pMatch = hsh ? (PathMatchSpecW_t)GetProcAddress(hsh, "PathMatchSpecW") : NULL;
    check(pMatch != NULL, "shlwapi!PathMatchSpecW");
    if (!pMatch) return;

    check(pMatch(L"report.TXT", L"*.doc; *.txt") != FALSE, "PathMatchSpecW semicolon case-insensitive match");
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
    HANDLE hc = CreateFileA(pipe_name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (hc == INVALID_HANDLE_VALUE) {
        printf("sectest child: CreateFileA failed err=%lu\n", (unsigned long)GetLastError());
        return 10;
    }
    ULONG spid = 0, cpid = 0;
    if (!GetNamedPipeServerProcessId(hc, &spid) || spid != expected_server_pid) {
        printf("sectest child: server pid got=%lu want=%lu err=%lu\n",
               (unsigned long)spid, (unsigned long)expected_server_pid, (unsigned long)GetLastError());
        CloseHandle(hc);
        return 11;
    }
    if (!GetNamedPipeClientProcessId(hc, &cpid) || cpid != GetCurrentProcessId()) {
        printf("sectest child: client pid got=%lu want=%lu err=%lu\n",
               (unsigned long)cpid, (unsigned long)GetCurrentProcessId(), (unsigned long)GetLastError());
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
    HANDLE hs = CreateNamedPipeA(pname, PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_WAIT,
                                 1, 4096, 4096, 0, NULL);
    check(hs != INVALID_HANDLE_VALUE, "CreateNamedPipeA");
    if (hs == INVALID_HANDLE_VALUE) return;

    /* Invalid handle must fail. */
    ULONG pid = 0xDEADBEEFu;
    SetLastError(0);
    check(!GetNamedPipeClientProcessId(INVALID_HANDLE_VALUE, &pid) &&
          GetLastError() == ERROR_INVALID_HANDLE, "GetNamedPipeClientProcessId invalid handle");
    SetLastError(0);
    check(!GetNamedPipeServerProcessId(INVALID_HANDLE_VALUE, &pid) &&
          GetLastError() == ERROR_INVALID_HANDLE, "GetNamedPipeServerProcessId invalid handle");

    /* Unconnected server: client PID fails with ERROR_NOT_FOUND; server PID is ours. */
    SetLastError(0);
    check(!GetNamedPipeClientProcessId(hs, &pid) && GetLastError() == ERROR_NOT_FOUND,
          "GetNamedPipeClientProcessId before connect");
    pid = 0;
    check(GetNamedPipeServerProcessId(hs, &pid) && pid == my_pid,
          "GetNamedPipeServerProcessId before connect");

    /* Spawn a second process with a distinct PID to connect to the pipe. */
    char self_path[MAX_PATH] = { 0 };
    GetModuleFileNameA(NULL, self_path, sizeof self_path);
    char cmd[MAX_PATH + 128];
    snprintf(cmd, sizeof cmd, "\"%s\" --pipe-client %s %lu", self_path, pname, (unsigned long)my_pid);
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
        { WinNullSid,                        0,  1, { 0, 0 },        "WinNullSid" },
        { WinWorldSid,                       1,  1, { 0, 0 },        "WinWorldSid" },
        { WinLocalSid,                       2,  1, { 0, 0 },        "WinLocalSid" },
        { WinCreatorOwnerSid,                3,  1, { 0, 0 },        "WinCreatorOwnerSid" },
        { WinCreatorGroupSid,                3,  1, { 1, 0 },        "WinCreatorGroupSid" },
        { WinNtAuthoritySid,                 5,  0, { 0, 0 },        "WinNtAuthoritySid" },
        { WinDialupSid,                      5,  1, { 1, 0 },        "WinDialupSid" },
        { WinNetworkSid,                     5,  1, { 2, 0 },        "WinNetworkSid" },
        { WinBatchSid,                       5,  1, { 3, 0 },        "WinBatchSid" },
        { WinInteractiveSid,                 5,  1, { 4, 0 },        "WinInteractiveSid" },
        { WinServiceSid,                     5,  1, { 6, 0 },        "WinServiceSid" },
        { WinAnonymousSid,                   5,  1, { 7, 0 },        "WinAnonymousSid" },
        { WinProxySid,                       5,  1, { 8, 0 },        "WinProxySid" },
        { WinSelfSid,                        5,  1, { 10, 0 },       "WinSelfSid" },
        { WinAuthenticatedUserSid,           5,  1, { 11, 0 },       "WinAuthenticatedUserSid" },
        { WinRestrictedCodeSid,              5,  1, { 12, 0 },       "WinRestrictedCodeSid" },
        { WinTerminalServerSid,              5,  1, { 13, 0 },       "WinTerminalServerSid" },
        { WinLocalSystemSid,                 5,  1, { 18, 0 },       "WinLocalSystemSid" },
        { WinLocalServiceSid,                5,  1, { 19, 0 },       "WinLocalServiceSid" },
        { WinNetworkServiceSid,              5,  1, { 20, 0 },       "WinNetworkServiceSid" },
        { WinBuiltinAdministratorsSid,       5,  2, { 32, 544 },     "WinBuiltinAdministratorsSid" },
        { WinBuiltinUsersSid,                5,  2, { 32, 545 },     "WinBuiltinUsersSid" },
        { WinBuiltinGuestsSid,               5,  2, { 32, 546 },     "WinBuiltinGuestsSid" },
        { WinBuiltinPowerUsersSid,           5,  2, { 32, 547 },     "WinBuiltinPowerUsersSid" },
        { WinBuiltinBackupOperatorsSid,      5,  2, { 32, 551 },     "WinBuiltinBackupOperatorsSid" },
        { WinBuiltinReplicatorSid,           5,  2, { 32, 552 },     "WinBuiltinReplicatorSid" },
        { WinBuiltinRemoteDesktopUsersSid,   5,  2, { 32, 555 },     "WinBuiltinRemoteDesktopUsersSid" },
        { WinUntrustedLabelSid,              16, 1, { 0x0000u, 0 },  "WinUntrustedLabelSid" },
        { WinLowLabelSid,                    16, 1, { 0x1000u, 0 },  "WinLowLabelSid" },
        { WinMediumLabelSid,                 16, 1, { 0x2000u, 0 },  "WinMediumLabelSid" },
        { WinHighLabelSid,                   16, 1, { 0x3000u, 0 },  "WinHighLabelSid" },
        { WinSystemLabelSid,                 16, 1, { 0x4000u, 0 },  "WinSystemLabelSid" },
    };

    BYTE world[64], admins[64];
    DWORD cb = sizeof world;
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        BYTE buf[64];
        memset(buf, 0xCC, sizeof buf);
        DWORD want_sz = 8u + 4u * k_cases[i].nsub;
        cb = sizeof buf;
        BOOL ok = CreateWellKnownSid(k_cases[i].type, NULL, buf, &cb);
        int match = ok && cb == want_sz && GetLengthSid(buf) == want_sz &&
                    buf[0] == SID_REVISION && buf[1] == k_cases[i].nsub &&
                    buf[2] == 0 && buf[3] == 0 && buf[4] == 0 && buf[5] == 0 && buf[6] == 0 &&
                    buf[7] == k_cases[i].auth;
        for (BYTE j = 0; match && j < k_cases[i].nsub; j++) {
            if (*GetSidSubAuthority(buf, j) != k_cases[i].sub[j])
                match = 0;
        }
        check(match, k_cases[i].name);
        if (k_cases[i].type == WinWorldSid) memcpy(world, buf, want_sz);
        if (k_cases[i].type == WinBuiltinAdministratorsSid) memcpy(admins, buf, want_sz);
    }

    /* Buffer-too-small query must fail with ERROR_INSUFFICIENT_BUFFER and report exact size. */
    DWORD tiny = 4;
    BYTE tmp[64];
    SetLastError(0);
    check(!CreateWellKnownSid(WinBuiltinAdministratorsSid, NULL, tmp, &tiny) &&
          GetLastError() == ERROR_INSUFFICIENT_BUFFER && tiny == 16,
          "CreateWellKnownSid buffer size query");
    check(!EqualSid(world, admins) && EqualSid(admins, admins), "EqualSid distinguishes Everyone vs Admins");

    /* Valid domain-relative enum value -> ERROR_CALL_NOT_IMPLEMENTED; out-of-range -> ERROR_INVALID_PARAMETER. */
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

    if (tok) CloseHandle(tok);

    HMODULE hauthz = LoadLibraryA("authz.dll");
    check(hauthz != NULL, "load authz.dll");
    typedef BOOL (WINAPI *AuthzAccessCheck_t)(DWORD, PVOID, PVOID, PVOID, PVOID, PVOID, DWORD, PVOID, PVOID);
    AuthzAccessCheck_t pAuthz = hauthz ? (AuthzAccessCheck_t)GetProcAddress(hauthz, "AuthzAccessCheck") : NULL;
    check(pAuthz != NULL, "authz!AuthzAccessCheck");
    if (pAuthz) {
        DWORD granted = 0, err = 0;
        struct { DWORD cnt; DWORD *granted; DWORD *sacl; DWORD *err; } reply = { 1, &granted, NULL, &err };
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
    typedef LONG (WINAPI *CertVerifyTimeValidity_t)(LPFILETIME, PCERT_INFO);
    CertVerifyTimeValidity_t pVerify = hcr ? (CertVerifyTimeValidity_t)GetProcAddress(hcr, "CertVerifyTimeValidity") : NULL;
    check(pVerify != NULL, "crypt32!CertVerifyTimeValidity");
    if (!pVerify) return;

    CERT_INFO ci;
    memset(&ci, 0, sizeof ci);
    /* 100ns ticks since 1601: 2020-01-01 .. 2030-01-01 (approx) */
    const uint64_t t_before = 132223104000000000ull;
    const uint64_t t_after  = 135379296000000000ull;
    ci.NotBefore = make_ft(t_before);
    ci.NotAfter  = make_ft(t_after);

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
    ci.NotAfter  = make_ft(157469184000000000ull); /* ~2100 */
    check(pVerify(NULL, &ci) == 0, "CertVerifyTimeValidity(NULL) valid cert -> 0");
    ci.NotBefore = make_ft(122756256000000000ull); /* ~1990 */
    ci.NotAfter  = make_ft(124333056000000000ull); /* ~1995 */
    check(pVerify(NULL, &ci) == 1, "CertVerifyTimeValidity(NULL) expired cert -> +1");
    ci.NotBefore = make_ft(154313472000000000ull); /* ~2090 */
    ci.NotAfter  = make_ft(157469184000000000ull); /* ~2100 */
    check(pVerify(NULL, &ci) == -1, "CertVerifyTimeValidity(NULL) future cert -> -1");
    printf("sectest: CertVerifyTimeValidity ok\n");
}

static void test_rename_protected_parent(void)
{
    /* Caller added C:\privparent\inner as a privacy-protected prefix. */
    CreateDirectoryA("C:\\privparent", NULL);
    CreateDirectoryA("C:\\privparent\\inner", NULL);
    HANDLE hf = CreateFileA("C:\\privparent\\inner\\doc.txt", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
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

int main(int argc, char **argv)
{
    if (argc == 4 && strcmp(argv[1], "--pipe-client") == 0)
        return run_pipe_client_child(argv[2], (DWORD)strtoul(argv[3], NULL, 10));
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
    printf("sectest: %s\n", g_fail ? "FAIL" : "PASS");
    return g_fail ? 1 : 0;
}

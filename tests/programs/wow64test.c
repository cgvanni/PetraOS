/* wow64test.c -- End-to-end 32-bit (WoW64) verification test for PetraOS.
 * Built with MSVC x86 against PetraOS SysWOW64/ucrtbase.dll + vcruntime140.dll + ntdll.dll.
 */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wincrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>

static int g_failures = 0;

#define CHECK(cond, fmt, ...)                         \
    do {                                              \
        if (!(cond)) {                                \
            printf("FAIL: " fmt "\n", ##__VA_ARGS__); \
            g_failures++;                             \
        }                                             \
    } while (0)

#include "devcompat.h"

static void dc_check(int cond, const char *name)
{
    CHECK(cond, "%s (err=%lu)", name, (unsigned long)GetLastError());
}

/* --------------------------------------------------- Threading test state */

typedef DWORD(__stdcall *pfn_tls_get_t)(void);
typedef void(__stdcall *pfn_tls_set_t)(DWORD);

static CRITICAL_SECTION g_cs;
static SRWLOCK g_srw = SRWLOCK_INIT;
static LONG g_cs_counter = 0;
static LONG g_srw_counter = 0;
static DWORD g_tls_idx = TLS_OUT_OF_INDEXES;
static pfn_tls_get_t g_dll_tls_get = NULL;
static pfn_tls_set_t g_dll_tls_set = NULL;
static volatile LONG g_tls_errors = 0;

static DWORD WINAPI worker_proc(LPVOID param)
{
    DWORD id = (DWORD)(ULONG_PTR)param;
    DWORD tag = 0xA5000000u | id;

    if (!TlsSetValue(g_tls_idx, (LPVOID)(ULONG_PTR)tag)) {
        InterlockedIncrement(&g_tls_errors);
    }

    if (g_dll_tls_get && g_dll_tls_set) {
        DWORD init_v = g_dll_tls_get();
        if (init_v != 0x12345678u) {
            InterlockedIncrement(&g_tls_errors);
        }

        g_dll_tls_set(0xBEEF0000u | id);
    }

    for (int i = 0; i < 200; i++) {
        EnterCriticalSection(&g_cs);
        g_cs_counter++;
        LeaveCriticalSection(&g_cs);

        AcquireSRWLockExclusive(&g_srw);
        g_srw_counter++;
        ReleaseSRWLockExclusive(&g_srw);
    }

    if ((DWORD)(ULONG_PTR)TlsGetValue(g_tls_idx) != tag) {
        InterlockedIncrement(&g_tls_errors);
    }

    if (g_dll_tls_get && g_dll_tls_get() != (0xBEEF0000u | id)) {
        InterlockedIncrement(&g_tls_errors);
    }

    return 100u + id;
}

/* --------------------------------------------------- Helper: run child process */

static int run_child(const char *cmd, DWORD *exit_code_out)
{
    char buf[256];
    strncpy(buf, cmd, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = 0;

    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);

    if (!CreateProcessA(NULL, buf, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        return 0;
    }

    DWORD wr = WaitForSingleObject(pi.hProcess, 15000);
    DWORD ec = 0xFFFFFFFFu;

    if (wr == WAIT_OBJECT_0) {
        GetExitCodeProcess(pi.hProcess, &ec);
    }

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    if (exit_code_out) {
        *exit_code_out = ec;
    }

    return wr == WAIT_OBJECT_0;
}

static volatile ULONG_PTR g_w64_apc_val = 0;
static VOID CALLBACK w64_apc_cb(ULONG_PTR arg) { g_w64_apc_val = arg; }

static volatile LONG g_w64_susp_cnt = 0;
static volatile LONG g_w64_susp_stop = 0;
static HANDLE g_w64_susp_ev = NULL;
static DWORD WINAPI w64_susp_worker(LPVOID p)
{
    (void)p;
    SetEvent(g_w64_susp_ev);
    while (!g_w64_susp_stop) {
        InterlockedIncrement(&g_w64_susp_cnt);
        Sleep(1);
    }
    return 0;
}

/* --------------------------------------------------- Main */

int main(int argc, char **argv)
{
    /* Child mode for CreateProcessA test */
    if (argc >= 3 && strcmp(argv[1], "--child") == 0) {
        int code = atoi(argv[2]);
        printf("wow64child ok code=%d ptr=%u\n", code, (unsigned)sizeof(void *));
        return code;
    }

    /* Fault isolation test mode (writes through NULL in 32-bit mode) */
    if (argc >= 2 && strcmp(argv[1], "--crash") == 0) {
        printf("wow64test: intentional NULL write\n");
        fflush(stdout);
        volatile DWORD *p = (volatile DWORD *)0;
        *p = 0xDEADBEEFu;
        return 0;
    }

    printf("=== wow64test (32-bit x86 PE32) ===\n");

    /* 1. Architecture & WoW64 identification */
    CHECK(sizeof(void *) == 4, "sizeof(void*) = %u (expected 4)", (unsigned)sizeof(void *));
    CHECK(sizeof(SIZE_T) == 4, "sizeof(SIZE_T) = %u (expected 4)", (unsigned)sizeof(SIZE_T));

    BOOL is_wow64 = FALSE;
    CHECK(IsWow64Process(GetCurrentProcess(), &is_wow64) && is_wow64 == TRUE,
          "IsWow64Process failed or returned FALSE (%d)", (int)is_wow64);

    char wow_dir[260] = {0};
    UINT wlen = GetSystemWow64DirectoryA(wow_dir, sizeof(wow_dir));
    CHECK(wlen > 0 && strstr(wow_dir, "SysWOW64") != NULL,
          "GetSystemWow64DirectoryA returned '%s' (len=%u)", wow_dir, wlen);

    SYSTEM_INFO si, nsi;
    memset(&si, 0, sizeof(si));
    memset(&nsi, 0, sizeof(nsi));
    GetSystemInfo(&si);
    GetNativeSystemInfo(&nsi);
    CHECK(si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_INTEL,
          "GetSystemInfo arch=%u (expected INTEL=0)", (unsigned)si.wProcessorArchitecture);
    CHECK(nsi.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64,
          "GetNativeSystemInfo arch=%u (expected AMD64=9)", (unsigned)nsi.wProcessorArchitecture);
    CHECK(si.dwPageSize == 4096, "page size=%lu", (unsigned long)si.dwPageSize);

    char env_arch[64] = {0}, env_w6432[64] = {0};
    GetEnvironmentVariableA("PROCESSOR_ARCHITECTURE", env_arch, sizeof(env_arch));
    GetEnvironmentVariableA("PROCESSOR_ARCHITEW6432", env_w6432, sizeof(env_w6432));
    CHECK(strcmp(env_arch, "x86") == 0, "PROCESSOR_ARCHITECTURE='%s'", env_arch);
    CHECK(strcmp(env_w6432, "AMD64") == 0, "PROCESSOR_ARCHITEW6432='%s'", env_w6432);

    /* 2. Memory, VirtualAlloc / VirtualQuery / Heap / UCRT malloc */
    void *vm = VirtualAlloc(NULL, 65536, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    CHECK(vm != NULL, "VirtualAlloc failed");

    if (vm) {
        DWORD va = (DWORD)(ULONG_PTR)vm;
        CHECK(va >= 0x00010000u && va < 0x7FFF0000u, "VirtualAlloc VA=0x%08lX out of 2GB range",
              (unsigned long)va);
        memset(vm, 0x5A, 65536);
        MEMORY_BASIC_INFORMATION mbi;
        memset(&mbi, 0, sizeof(mbi));
        SIZE_T q = VirtualQuery(vm, &mbi, sizeof(mbi));
        CHECK(q == sizeof(mbi), "VirtualQuery returned %u (expected %u)", (unsigned)q,
              (unsigned)sizeof(mbi));
        CHECK(mbi.BaseAddress == vm && mbi.RegionSize >= 65536 && mbi.State == MEM_COMMIT,
              "VirtualQuery MBI mismatch base=%p sz=%u state=0x%lX", mbi.BaseAddress,
              (unsigned)mbi.RegionSize, (unsigned long)mbi.State);
        DWORD oldp = 0;
        CHECK(VirtualProtect(vm, 4096, PAGE_READONLY, &oldp), "VirtualProtect failed");
        CHECK(VirtualFree(vm, 0, MEM_RELEASE), "VirtualFree failed");
    }

    HANDLE heap = GetProcessHeap();
    CHECK(heap != NULL, "GetProcessHeap returned NULL");
    char *hb = (char *)HeapAlloc(heap, HEAP_ZERO_MEMORY, 128);
    CHECK(hb != NULL && hb[0] == 0 && hb[127] == 0, "HeapAlloc failed");

    if (hb) {
        strcpy(hb, "petra-wow64-heap");
        hb = (char *)HeapReAlloc(heap, 0, hb, 512);
        CHECK(hb != NULL && strcmp(hb, "petra-wow64-heap") == 0, "HeapReAlloc failed");
        CHECK(HeapSize(heap, 0, hb) >= 512, "HeapSize too small");
        CHECK(HeapFree(heap, 0, hb), "HeapFree failed");
    }

    char *mb = (char *)malloc(256);
    CHECK(mb != NULL, "malloc failed");

    if (mb) {
        sprintf(mb, "ucrt-32 %d %.2f", 12345, 3.25);
        CHECK(strcmp(mb, "ucrt-32 12345 3.25") == 0, "sprintf mismatch: '%s'", mb);
        free(mb);
    }

    /* 3. 64-bit integer & FP compiler helpers (crt32_helpers) */
    volatile int64_t a64 = -1000000000000LL;
    volatile int64_t b64 = 37LL;
    CHECK(a64 / b64 == -27027027027LL, "sdiv64 failed");
    CHECK(a64 % b64 == -1LL, "srem64 failed");
    volatile uint64_t ua = 0xF000000012345678ULL;
    volatile uint64_t ub = 1000000ULL;
    CHECK(ua / ub == 17293822569408ULL, "udiv64 failed");
    CHECK((ua >> 36) == 0xF000000ULL, "ushr64 failed");
    volatile double d = (double)a64;
    CHECK((int64_t)d == -1000000000000LL, "ltod3/dtol3 roundtrip failed");
    CHECK(fabs(sqrt(144.0) - 12.0) < 1e-9, "sqrt(144) failed");

    /* 4. Win32 & UCRT File I/O (including 64-bit SetFilePointerEx) */
    const char *tmp_path = "C:\\wow64_io.tmp";
    HANDLE hf = CreateFileA(tmp_path, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, NULL);
    CHECK(hf != INVALID_HANDLE_VALUE, "CreateFileA failed err=%lu", (unsigned long)GetLastError());

    if (hf != INVALID_HANDLE_VALUE) {
        const char msg[] = "Hello32BitPetraOS!";
        DWORD nw = 0, nr = 0;
        CHECK(WriteFile(hf, msg, (DWORD)strlen(msg), &nw, NULL) && nw == strlen(msg),
              "WriteFile failed nw=%lu", (unsigned long)nw);
        LARGE_INTEGER dist, newpos, fsz;
        dist.QuadPart = 5;
        newpos.QuadPart = -1;
        CHECK(SetFilePointerEx(hf, dist, &newpos, FILE_BEGIN) && newpos.QuadPart == 5,
              "SetFilePointerEx failed pos=%lld", (long long)newpos.QuadPart);
        char rbuf[32] = {0};
        CHECK(ReadFile(hf, rbuf, 5, &nr, NULL) && nr == 5 && strcmp(rbuf, "32Bit") == 0,
              "ReadFile failed nr=%lu buf='%s'", (unsigned long)nr, rbuf);
        fsz.QuadPart = 0;
        CHECK(GetFileSizeEx(hf, &fsz) && fsz.QuadPart == (LONGLONG)strlen(msg),
              "GetFileSizeEx failed sz=%lld", (long long)fsz.QuadPart);
        CloseHandle(hf);
        CHECK(DeleteFileA(tmp_path), "DeleteFileA failed");
    }

    FILE *fp = fopen("C:\\wow64_crt.tmp", "wb");
    CHECK(fp != NULL, "fopen write failed");

    if (fp) {
        fprintf(fp, "line=%d\n", 99);
        fclose(fp);
        fp = fopen("C:\\wow64_crt.tmp", "rb");
        CHECK(fp != NULL, "fopen read failed");

        if (fp) {
            char line[64] = {0};
            CHECK(fgets(line, sizeof(line), fp) != NULL && strcmp(line, "line=99\n") == 0,
                  "fgets mismatch: '%s'", line);
            fclose(fp);
        }

        remove("C:\\wow64_crt.tmp");
    }

    /* 5. Dynamic 32-bit DLL loading, relocations, __stdcall/__cdecl, PE32 TLS */
    HMODULE hdll = LoadLibraryA("wow64dll.dll");
    CHECK(hdll != NULL, "LoadLibraryA(wow64dll.dll) failed err=%lu", (unsigned long)GetLastError());

    if (hdll) {
        typedef int(__stdcall * pfn_add_t)(int, int);
        typedef int(__cdecl * pfn_mul_t)(int, int);
        typedef LONG(__stdcall * pfn_cnt_t)(void);
        typedef const char *(__stdcall * pfn_str_t)(void);
        pfn_add_t p_add = (pfn_add_t)GetProcAddress(hdll, "wow64_dll_add");
        pfn_mul_t p_mul = (pfn_mul_t)GetProcAddress(hdll, "wow64_dll_mul");
        pfn_cnt_t p_pa = (pfn_cnt_t)GetProcAddress(hdll, "wow64_dll_proc_attaches");
        pfn_str_t p_str = (pfn_str_t)GetProcAddress(hdll, "wow64_dll_reloc_str");
        g_dll_tls_get = (pfn_tls_get_t)GetProcAddress(hdll, "wow64_dll_tls_get");
        g_dll_tls_set = (pfn_tls_set_t)GetProcAddress(hdll, "wow64_dll_tls_set");

        CHECK(p_add && p_add(17, 25) == 42, "wow64_dll_add failed");
        CHECK(p_mul && p_mul(6, 7) == 42, "wow64_dll_mul failed");
        CHECK(p_pa && p_pa() == 1, "wow64dll DllMain proc attach count != 1");
        CHECK(p_str && strcmp(p_str(), "wow64-reloc-ok") == 0,
              "wow64dll reloc string mismatch: '%s'", p_str ? p_str() : "(null)");
        CHECK(g_dll_tls_get && g_dll_tls_get() == 0x12345678u,
              "wow64dll static TLS initial value mismatch");

        if (g_dll_tls_set) {
            g_dll_tls_set(0xCAFEBABEu);
        }

        CHECK(g_dll_tls_get && g_dll_tls_get() == 0xCAFEBABEu,
              "wow64dll static TLS write mismatch");
    }

    /* 6. Multithreading, CRITICAL_SECTION, SRWLOCK, TLS, WaitForMultipleObjects */
    InitializeCriticalSection(&g_cs);
    g_tls_idx = TlsAlloc();
    CHECK(g_tls_idx != TLS_OUT_OF_INDEXES, "TlsAlloc failed");
    TlsSetValue(g_tls_idx, (LPVOID)0x77777777u);

    HANDLE th[4];
    for (int i = 0; i < 4; i++) {
        DWORD tid = 0;
        th[i] = CreateThread(NULL, 0, worker_proc, (LPVOID)(ULONG_PTR)(i + 1), 0, &tid);
        CHECK(th[i] != NULL && tid != 0, "CreateThread %d failed", i);
    }
    DWORD wr = WaitForMultipleObjects(4, th, TRUE, 15000);
    CHECK(wr == WAIT_OBJECT_0, "WaitForMultipleObjects returned 0x%lX", (unsigned long)wr);
    for (int i = 0; i < 4; i++) {
        DWORD ec = 0;
        CHECK(GetExitCodeThread(th[i], &ec) && ec == (DWORD)(101 + i), "thread %d exit code=%lu", i,
              (unsigned long)ec);
        CloseHandle(th[i]);
    }
    CHECK(g_cs_counter == 800, "CRITICAL_SECTION counter=%ld (expected 800)", (long)g_cs_counter);
    CHECK(g_srw_counter == 800, "SRWLOCK counter=%ld (expected 800)", (long)g_srw_counter);
    CHECK(g_tls_errors == 0, "TLS errors=%ld", (long)g_tls_errors);
    CHECK((DWORD)(ULONG_PTR)TlsGetValue(g_tls_idx) == 0x77777777u, "main thread TLS corrupted");

    if (g_dll_tls_get) {
        CHECK(g_dll_tls_get() == 0xCAFEBABEu, "main thread static PE32 TLS corrupted");
    }

    TlsFree(g_tls_idx);
    DeleteCriticalSection(&g_cs);

    if (hdll) {
        FreeLibrary(hdll);
    }

    /* 7. Time & 64-bit EDX:EAX returns */
    ULONGLONG t1 = GetTickCount64();
    LARGE_INTEGER freq, q1, q2;
    CHECK(QueryPerformanceFrequency(&freq) && freq.QuadPart > 0, "QPF failed");
    CHECK(QueryPerformanceCounter(&q1), "QPC 1 failed");
    Sleep(15);
    ULONGLONG t2 = GetTickCount64();
    CHECK(QueryPerformanceCounter(&q2) && q2.QuadPart >= q1.QuadPart, "QPC monotonic failed");
    CHECK(t2 >= t1, "GetTickCount64 went backwards");
    FILETIME ft;
    memset(&ft, 0, sizeof(ft));
    GetSystemTimeAsFileTime(&ft);
    CHECK(ft.dwLowDateTime != 0 || ft.dwHighDateTime != 0, "GetSystemTimeAsFileTime zero");

    /* 8. Cross-architecture & same-architecture CreateProcessA + DLL rejection + msvcrt32 +
     * GetFullPathNameA */
    {
        char full[260] = {0};
        struct {
            char *fp;
            DWORD guard;
        } out = {NULL, 0x11223344u};
        DWORD n =
            GetFullPathNameA("C:\\PetraOS\\system\\wow64test.exe", sizeof(full), full, &out.fp);
        CHECK(n > 0 && out.fp != NULL && strcmp(out.fp, "wow64test.exe") == 0 &&
                  out.guard == 0x11223344u,
              "GetFullPathNameA failed n=%lu fp='%s' guard=0x%08lX", (unsigned long)n,
              out.fp ? out.fp : "(null)", (unsigned long)out.guard);
    }
    {
        HMODULE bad64 = LoadLibraryA("mylib.dll");
        CHECK(bad64 == NULL, "64-bit DLL mylib.dll unexpectedly loaded in 32-bit process");

        if (bad64) {
            FreeLibrary(bad64);
        }
    }
    {
        HMODULE hmsv = LoadLibraryA("msvcrt.dll");
        CHECK(hmsv != NULL, "LoadLibraryA(msvcrt.dll) 32-bit failed");

        if (hmsv) {
            typedef int(__cdecl * pfn_sn_t)(char *, size_t, const char *, ...);
            pfn_sn_t p_sn = (pfn_sn_t)GetProcAddress(hmsv, "_snprintf");
            char sbuf[64] = {0};
            CHECK(p_sn && p_sn(sbuf, sizeof(sbuf), "msv32=%d", 2026) > 0 &&
                      strcmp(sbuf, "msv32=2026") == 0,
                  "msvcrt32 _snprintf failed: '%s'", sbuf);
            FreeLibrary(hmsv);
        }
    }
    dc_run_all(dc_check);

    /* 8b. 32-bit CertVerifyTimeValidity (x86 CERT_INFO layout differs from x64). */
    {
        HMODULE hcr = LoadLibraryA("crypt32.dll");
        CHECK(hcr != NULL, "LoadLibraryA(crypt32.dll) 32-bit failed");

        if (hcr) {
            typedef LONG(WINAPI * pfn_cert_time_t)(LPFILETIME, PCERT_INFO);
            pfn_cert_time_t p_cv = (pfn_cert_time_t)GetProcAddress(hcr, "CertVerifyTimeValidity");
            CHECK(p_cv != NULL, "crypt32!CertVerifyTimeValidity 32-bit missing");

            if (p_cv) {
                CERT_INFO ci;
                memset(&ci, 0, sizeof ci);
                const uint64_t t_before = 132223104000000000ULL;
                const uint64_t t_after = 135379296000000000ULL;
                ci.NotBefore.dwLowDateTime = (DWORD)(t_before & 0xFFFFFFFFULL);
                ci.NotBefore.dwHighDateTime = (DWORD)(t_before >> 32);
                ci.NotAfter.dwLowDateTime = (DWORD)(t_after & 0xFFFFFFFFULL);
                ci.NotAfter.dwHighDateTime = (DWORD)(t_after >> 32);

                FILETIME t;
                uint64_t v = t_before - 1;
                t.dwLowDateTime = (DWORD)(v & 0xFFFFFFFFULL);
                t.dwHighDateTime = (DWORD)(v >> 32);
                CHECK(p_cv(&t, &ci) == -1, "32-bit CertVerifyTimeValidity before NotBefore != -1");
                t = ci.NotBefore;
                CHECK(p_cv(&t, &ci) == 0, "32-bit CertVerifyTimeValidity at NotBefore != 0");
                v = t_after + 1;
                t.dwLowDateTime = (DWORD)(v & 0xFFFFFFFFULL);
                t.dwHighDateTime = (DWORD)(v >> 32);
                CHECK(p_cv(&t, &ci) == 1, "32-bit CertVerifyTimeValidity after NotAfter != +1");

                /* NULL pTimeToVerify checks against current UTC time. */
                const uint64_t t_old_lo = 122756256000000000ULL;
                const uint64_t t_old_hi = 124333056000000000ULL;
                ci.NotBefore.dwLowDateTime = (DWORD)(t_old_lo & 0xFFFFFFFFULL);
                ci.NotBefore.dwHighDateTime = (DWORD)(t_old_lo >> 32);
                ci.NotAfter.dwLowDateTime = (DWORD)(t_old_hi & 0xFFFFFFFFULL);
                ci.NotAfter.dwHighDateTime = (DWORD)(t_old_hi >> 32);
                CHECK(p_cv(NULL, &ci) == 1, "32-bit CertVerifyTimeValidity(NULL) expired != +1");

                const uint64_t t_wide_lo = 125911584000000000ULL;
                const uint64_t t_wide_hi = 157469184000000000ULL;
                ci.NotBefore.dwLowDateTime = (DWORD)(t_wide_lo & 0xFFFFFFFFULL);
                ci.NotBefore.dwHighDateTime = (DWORD)(t_wide_lo >> 32);
                ci.NotAfter.dwLowDateTime = (DWORD)(t_wide_hi & 0xFFFFFFFFULL);
                ci.NotAfter.dwHighDateTime = (DWORD)(t_wide_hi >> 32);
                CHECK(p_cv(NULL, &ci) == 0, "32-bit CertVerifyTimeValidity(NULL) valid != 0");
            }

            FreeLibrary(hcr);
        }
    }

    /* 8c. 32-bit LockFileEx/UnlockFileEx (x86 OVERLAPPED layout) and PrivateProfileStringW. */
    {
        const char *lpath = "C:\\wow64_lock.tmp";
        HANDLE h1 = CreateFileA(lpath, GENERIC_READ | GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, CREATE_ALWAYS, 0, NULL);
        CHECK(h1 != INVALID_HANDLE_VALUE, "32-bit lock create h1 failed");

        if (h1 != INVALID_HANDLE_VALUE) {
            DWORD nw = 0, nr = 0;
            WriteFile(h1, "0123456789abcdefghij", 20, &nw, NULL);
            HANDLE h2 =
                CreateFileA(lpath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            NULL, OPEN_EXISTING, 0, NULL);
            CHECK(h2 != INVALID_HANDLE_VALUE, "32-bit lock open h2 failed");

            if (h2 != INVALID_HANDLE_VALUE) {
                OVERLAPPED ov;
                memset(&ov, 0, sizeof ov);
                ov.Offset = 8;
                CHECK(LockFileEx(h1, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 8, 0,
                                 &ov),
                      "32-bit LockFileEx [8..16) failed");
                char b[8] = {0};
                SetFilePointer(h2, 8, NULL, FILE_BEGIN);
                SetLastError(0);
                CHECK(!ReadFile(h2, b, 4, &nr, NULL) && GetLastError() == ERROR_LOCK_VIOLATION,
                      "32-bit locked ReadFile did not fail with ERROR_LOCK_VIOLATION");
                SetFilePointer(h2, 0, NULL, FILE_BEGIN);
                CHECK(ReadFile(h2, b, 4, &nr, NULL) && nr == 4 && memcmp(b, "0123", 4) == 0,
                      "32-bit unlocked ReadFile [0..4) failed");
                CHECK(UnlockFileEx(h1, 0, 8, 0, &ov), "32-bit UnlockFileEx [8..16) failed");
                SetFilePointer(h2, 8, NULL, FILE_BEGIN);
                CHECK(ReadFile(h2, b, 4, &nr, NULL) && nr == 4 && memcmp(b, "89ab", 4) == 0,
                      "32-bit ReadFile after unlock failed");

                /* 32-bit pending overlapped LockFileEx + GetOverlappedResult + CancelIoEx. */
                HANDLE hov = CreateFileA(lpath, GENERIC_READ | GENERIC_WRITE,
                                         FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                                         FILE_FLAG_OVERLAPPED, NULL);
                CHECK(hov != INVALID_HANDLE_VALUE, "32-bit open overlapped handle failed");

                if (hov != INVALID_HANDLE_VALUE) {
                    HANDLE ev = CreateEventA(NULL, TRUE, FALSE, NULL);
                    CHECK(LockFile(h1, 0, 0, 8, 0),
                          "32-bit LockFile before overlapped test failed");
                    OVERLAPPED aov;
                    memset(&aov, 0, sizeof aov);
                    aov.Offset = 0;
                    aov.hEvent = ev;
                    SetLastError(0);
                    CHECK(!LockFileEx(hov, LOCKFILE_EXCLUSIVE_LOCK, 0, 8, 0, &aov) &&
                              GetLastError() == ERROR_IO_PENDING,
                          "32-bit overlapped LockFileEx did not return ERROR_IO_PENDING");
                    DWORD tr = 0;
                    SetLastError(0);
                    CHECK(!GetOverlappedResult(hov, &aov, &tr, FALSE) &&
                              GetLastError() == ERROR_IO_INCOMPLETE,
                          "32-bit GetOverlappedResult(FALSE) while pending failed");
                    CHECK(UnlockFile(h1, 0, 0, 8, 0),
                          "32-bit UnlockFile to complete pending lock failed");
                    CHECK(GetOverlappedResult(hov, &aov, &tr, TRUE),
                          "32-bit GetOverlappedResult after unlock failed");
                    CHECK(UnlockFileEx(hov, 0, 8, 0, &aov), "32-bit UnlockFileEx hov failed");

                    CHECK(LockFile(h1, 0, 0, 8, 0), "32-bit LockFile before CancelIoEx failed");
                    memset(&aov, 0, sizeof aov);
                    aov.Offset = 0;
                    aov.hEvent = ev;
                    SetLastError(0);
                    CHECK(!LockFileEx(hov, LOCKFILE_EXCLUSIVE_LOCK, 0, 8, 0, &aov) &&
                              GetLastError() == ERROR_IO_PENDING,
                          "32-bit overlapped LockFileEx before CancelIoEx failed");
                    CHECK(CancelIoEx(hov, &aov), "32-bit CancelIoEx failed");
                    SetLastError(0);
                    CHECK(
                        !GetOverlappedResult(hov, &aov, &tr, FALSE) &&
                            GetLastError() == ERROR_OPERATION_ABORTED,
                        "32-bit cancelled overlapped lock did not report ERROR_OPERATION_ABORTED");
                    UnlockFile(h1, 0, 0, 8, 0);

                    if (ev) {
                        CloseHandle(ev);
                    }

                    CloseHandle(hov);
                }

                CloseHandle(h2);
            }

            CloseHandle(h1);
            DeleteFileA(lpath);
        }

        const WCHAR *ipath = L"C:\\wow64_cfg.ini";
        DeleteFileW(ipath);
        WCHAR ibuf[64] = {0};
        CHECK(WritePrivateProfileStringW(L"App", L"Key", L"Val32", ipath),
              "32-bit WritePrivateProfileStringW failed");
        DWORD n = GetPrivateProfileStringW(L"app", L"KEY", L"bad", ibuf, 64, ipath);
        CHECK(n == 5 && wcscmp(ibuf, L"Val32") == 0, "32-bit GetPrivateProfileStringW mismatch");
        DeleteFileW(ipath);
    }

    /* 8d. 32-bit user-mode security descriptors (advapi32 -> SysWOW64/ntdll),
       SuspendThread/ResumeThread + QueueUserAPC, and CryptProtectMemory. */
    {
        BYTE sid_w[64];
        DWORD cb_w = sizeof sid_w;
        CHECK(CreateWellKnownSid(WinWorldSid, NULL, sid_w, &cb_w),
              "32-bit CreateWellKnownSid failed");
        BYTE acl_buf[128];
        PACL acl = (PACL)acl_buf;
        CHECK(InitializeAcl(acl, sizeof acl_buf, ACL_REVISION) && IsValidAcl(acl),
              "32-bit InitializeAcl failed");
        CHECK(AddAccessAllowedAce(acl, ACL_REVISION, GENERIC_READ, sid_w),
              "32-bit AddAccessAllowedAce failed");
        LPVOID ace = NULL;
        CHECK(GetAce(acl, 0, &ace) && ace && ((PACCESS_ALLOWED_ACE)ace)->Mask == GENERIC_READ,
              "32-bit GetAce failed");
        SECURITY_DESCRIPTOR sd;
        CHECK(InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION) &&
                  IsValidSecurityDescriptor(&sd) &&
                  SetSecurityDescriptorDacl(&sd, TRUE, acl, FALSE),
              "32-bit SD build failed");
        DWORD rsz = 0;
        BYTE rel[256];
        MakeSelfRelativeSD(&sd, NULL, &rsz);
        CHECK(rsz > 20 && rsz <= sizeof rel && MakeSelfRelativeSD(&sd, rel, &rsz) &&
                  GetSecurityDescriptorLength(rel) == rsz && IsValidSecurityDescriptor(rel),
              "32-bit MakeSelfRelativeSD failed");
        HMODULE hadv = LoadLibraryA("advapi32.dll");
        typedef BOOL(WINAPI * pfn_sddl32_t)(LPCWSTR, DWORD, PSECURITY_DESCRIPTOR *, PULONG);
        pfn_sddl32_t p_sddl =
            hadv ? (pfn_sddl32_t)GetProcAddress(
                       hadv, "ConvertStringSecurityDescriptorToSecurityDescriptorW")
                 : NULL;
        CHECK(p_sddl != NULL, "32-bit GetProcAddress(advapi32, ConvertStringSD)");

        if (p_sddl) {
            PSECURITY_DESCRIPTOR ssd = NULL;
            ULONG ssz = 0;
            CHECK(p_sddl(L"D:(A;;GR;;;WD)", 1, &ssd, &ssz) && ssd && IsValidSecurityDescriptor(ssd),
                  "32-bit SDDL conversion failed");

            if (ssd) {
                LocalFree(ssd);
            }

            PSECURITY_DESCRIPTOR bad = NULL;
            CHECK(!p_sddl(L"D:(BAD)", 1, &bad, &ssz) && bad == NULL,
                  "32-bit malformed SDDL accepted");
        }

        /* 32-bit SuspendThread/ResumeThread + QueueUserAPC */
        g_w64_susp_cnt = 0;
        g_w64_susp_stop = 0;
        g_w64_susp_ev = CreateEventA(NULL, TRUE, FALSE, NULL);
        HANDLE sth = CreateThread(NULL, 0, w64_susp_worker, NULL, 0, NULL);
        CHECK(sth != NULL, "32-bit suspend worker create failed");

        if (sth) {
            WaitForSingleObject(g_w64_susp_ev, 5000);
            while (g_w64_susp_cnt < 2) {
                Sleep(1);
            }
            CHECK(SuspendThread(sth) == 0, "32-bit SuspendThread != 0");
            LONG snap = g_w64_susp_cnt;
            Sleep(35);
            CHECK(g_w64_susp_cnt == snap, "32-bit suspended thread advanced");
            CHECK(ResumeThread(sth) == 1, "32-bit ResumeThread != 1");
            ULONGLONG t0 = GetTickCount64();
            while (g_w64_susp_cnt <= snap + 1 && GetTickCount64() - t0 < 2000) {
                Sleep(2);
            }
            CHECK(g_w64_susp_cnt > snap + 1, "32-bit resumed thread did not advance");
            g_w64_susp_stop = 1;
            WaitForSingleObject(sth, 5000);
            CloseHandle(sth);
        }

        if (g_w64_susp_ev) {
            CloseHandle(g_w64_susp_ev);
        }

        g_w64_apc_val = 0;
        CHECK(QueueUserAPC(w64_apc_cb, GetCurrentThread(), 0x13579BDFu) != 0,
              "32-bit QueueUserAPC failed");
        CHECK(SleepEx(0, TRUE) == WAIT_IO_COMPLETION && g_w64_apc_val == 0x13579BDFu,
              "32-bit SleepEx(0, TRUE) APC delivery failed");

        /* 32-bit CryptProtectData / CryptUnprotectData and CryptProtectMemory */
        HMODULE hcr = LoadLibraryA("crypt32.dll");
        typedef BOOL(WINAPI * pfn_cpd_t)(DATA_BLOB *, LPCWSTR, DATA_BLOB *, PVOID, PVOID, DWORD,
                                         DATA_BLOB *);
        typedef BOOL(WINAPI * pfn_cud_t)(DATA_BLOB *, LPWSTR *, DATA_BLOB *, PVOID, PVOID, DWORD,
                                         DATA_BLOB *);
        typedef BOOL(WINAPI * pfn_cpm_t)(LPVOID, DWORD, DWORD);
        pfn_cpd_t p_cpd = hcr ? (pfn_cpd_t)GetProcAddress(hcr, "CryptProtectData") : NULL;
        pfn_cud_t p_cud = hcr ? (pfn_cud_t)GetProcAddress(hcr, "CryptUnprotectData") : NULL;
        pfn_cpm_t p_prot = hcr ? (pfn_cpm_t)GetProcAddress(hcr, "CryptProtectMemory") : NULL;
        pfn_cpm_t p_unprot = hcr ? (pfn_cpm_t)GetProcAddress(hcr, "CryptUnprotectMemory") : NULL;
        CHECK(p_cpd && p_cud && p_prot && p_unprot, "32-bit DPAPI exports missing");

        if (p_cpd && p_cud) {
            const char msg[] = "wow64-dpapi-secret";
            const char ent[] = "ent32";
            DATA_BLOB in_b = {(DWORD)sizeof(msg), (BYTE *)msg};
            DATA_BLOB ent_b = {(DWORD)sizeof(ent), (BYTE *)ent};
            DATA_BLOB enc_b = {0, NULL}, dec_b = {0, NULL};
            LPWSTR desc = NULL;
            CHECK(p_cpd(&in_b, L"Desc32", &ent_b, NULL, NULL, 0, &enc_b) && enc_b.pbData &&
                      enc_b.cbData > in_b.cbData,
                  "32-bit CryptProtectData failed");

            if (enc_b.pbData) {
                CHECK(p_cud(&enc_b, &desc, &ent_b, NULL, NULL, 0, &dec_b) && dec_b.pbData &&
                          dec_b.cbData == in_b.cbData &&
                          memcmp(dec_b.pbData, msg, in_b.cbData) == 0 && desc != NULL &&
                          wcscmp(desc, L"Desc32") == 0,
                      "32-bit CryptUnprotectData round-trip failed");

                if (dec_b.pbData) {
                    LocalFree(dec_b.pbData);
                }

                if (desc) {
                    LocalFree(desc);
                }

                LocalFree(enc_b.pbData);
            }
        }

        if (p_prot && p_unprot) {
            BYTE buf[32], orig[32];
            for (int i = 0; i < 32; i++) {
                buf[i] = orig[i] = (BYTE)(0x30 + i);
            }
            CHECK(p_prot(buf, 32, 0) && memcmp(buf, orig, 32) != 0,
                  "32-bit CryptProtectMemory did not encrypt");
            CHECK(p_unprot(buf, 32, 0) && memcmp(buf, orig, 32) == 0,
                  "32-bit CryptUnprotectMemory did not restore");
        }

        if (hcr) {
            FreeLibrary(hcr);
        }
    }

    /* Call a shared stub (Beep), a named placeholder (GetConsoleWindow),
       a marked stub without a WoW64 descriptor (SetFileApisToOEM), and real
       non-stubs twice each so the harness verifies 32-bit stub logging. */
    Beep(440, 1);
    Beep(440, 1);
    (void)GetConsoleWindow();
    (void)GetConsoleWindow();
    SetConsoleCtrlHandler(NULL, FALSE);
    SetConsoleCtrlHandler(NULL, FALSE);
    SetFileApisToOEM();
    SetFileApisToOEM();
    (void)AreFileApisANSI();
    (void)AreFileApisANSI();
    (void)IsDebuggerPresent();
    (void)IsDebuggerPresent();

    DWORD ec32 = 0, ec64 = 0;
    CHECK(run_child("wow64test.exe --child 77", &ec32) && ec32 == 77,
          "32-bit child CreateProcessA failed ec=%lu", (unsigned long)ec32);
    CHECK(run_child("hello.exe", &ec64) && ec64 == 0,
          "64-bit child CreateProcessA from 32-bit parent failed ec=%lu", (unsigned long)ec64);

    if (g_failures == 0) {
        printf("WOW64TEST PASS\n");
        return 0;
    }

    printf("WOW64TEST FAIL (%d failures)\n", g_failures);
    return 1;
}

/* mdtest.cpp -- Dynamic MSVC CRT (/MD) & Modern Win32 API test for PetraOS.
 *
 * Compiled with /MD /EHsc: imports VCRUNTIME140.dll + api-ms-win-crt-*.dll
 * (routed to PetraOS's ucrtbase.dll + vcruntime140.dll) plus modern Win32 APIs:
 *   - CreatePipe / PeekNamedPipe / ReadFile / WriteFile / GetFileType(PIPE)
 *   - WaitOnAddress / WakeByAddressSingle across 2 threads
 *   - CreateWaitableTimerW / SetWaitableTimer / WaitForSingleObject
 *   - AddVectoredExceptionHandler / RemoveVectoredExceptionHandler
 *   - GetLogicalProcessorInformationEx / K32GetPerformanceInfo
 *   - ProcessPrng (bcryptprimitives.dll), RtlGetVersion (ntdll.dll),
 *     CommandLineToArgvW (shell32.dll), SysAllocStringLen (oleaut32.dll),
 *     CoTaskMemAlloc (ole32/combase), GetProcessMemoryInfo (psapi.dll)
 */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <oleauto.h>
#include <objbase.h>
#include <psapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <setjmp.h>
#include <time.h>
#include <sys/stat.h>
#include <io.h>
#include <typeinfo>
#include <stdexcept>
#include <dwrite_3.h>

static int g_fail = 0;

static void check(int cond, const char *name)
{
    if (!cond) {
        printf("FAIL: %s\n", name);
        g_fail++;
    }
}

/* --- C++ exception + RTTI across vcruntime140.dll --- */
struct Base {
    virtual ~Base() {}
    virtual int id() const { return 1; }
};
struct Derived : Base {
    int id() const override { return 42; }
};
struct VLeft : virtual Base {
    int l = 10;
};
struct VRight : virtual Base {
    int r = 20;
};
struct VDiamond : VLeft, VRight {
    int id() const override { return 99; }
};
struct MyErr {
    int code;
    const char *msg;
};

static char g_dtor_seq[16];
static int g_dtor_len = 0;
struct MdGuard {
    char tag;
    MdGuard(char t) : tag(t) {}
    ~MdGuard()
    {
        if (g_dtor_len < 15) {
            g_dtor_seq[g_dtor_len++] = tag;
            g_dtor_seq[g_dtor_len] = 0;
        }
    }
};

__declspec(noinline) static int thrower(int x)
{
    MdGuard g('3');

    if (x < 0) {
        throw MyErr{-x, "neg"};
    }

    if (x == 0) {
        throw 777;
    }

    return x * 2;
}

__declspec(noinline) static void rethrower(void)
{
    MdGuard g('2');
    try {
        MdGuard g2('I');
        thrower(0);
    } catch (int v) {
        if (v == 777 && g_dtor_len < 15) {
            g_dtor_seq[g_dtor_len++] = 'R';
            g_dtor_seq[g_dtor_len] = 0;
        }

        throw;
    }
}

static jmp_buf g_md_jb;
__declspec(noinline) static void do_md_longjmp(void) { longjmp(g_md_jb, 55); }

static int cmp_int(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }

/* --- WaitOnAddress worker thread --- */
static volatile LONG g_woa_val = 0;
static DWORD WINAPI woa_worker(LPVOID)
{
    Sleep(15);
    InterlockedExchange(&g_woa_val, 77);
    typedef VOID(WINAPI * PFN_Wake)(PVOID);
    HMODULE k32 = GetModuleHandleA("kernel32.dll");

    PFN_Wake pWake = (PFN_Wake)GetProcAddress(k32, "WakeByAddressSingle");
    if (pWake) {
        pWake((PVOID)&g_woa_val);
    }

    return 0;
}

static LONG CALLBACK dummy_veh(PEXCEPTION_POINTERS) { return EXCEPTION_CONTINUE_SEARCH; }

int main(int argc, char **argv)
{
    /* 1. Dynamic UCRT: malloc/realloc/qsort/math/snprintf */
    int *arr = (int *)malloc(8 * sizeof(int));
    check(arr != nullptr, "malloc");
    int init[8] = {9, 2, 7, 1, 5, 8, 3, 4};
    memcpy(arr, init, sizeof(init));
    qsort(arr, 8, sizeof(int), cmp_int);
    check(arr[0] == 1 && arr[7] == 9, "qsort");
    arr = (int *)realloc(arr, 16 * sizeof(int));
    check(arr != nullptr && arr[0] == 1, "realloc");
    free(arr);

    float m = sinf(0.5f) * sinf(0.5f) + cosf(0.5f) * cosf(0.5f);
    check(fabsf(m - 1.0f) < 1e-5f, "sinf/cosf");
    check(fabsf(exp2f(3.0f) - 8.0f) < 1e-5f, "exp2f");
    check(fabsf(powf(2.0f, 5.0f) - 32.0f) < 1e-4f, "powf");

    char sbuf[64];
    int sn = snprintf(sbuf, sizeof(sbuf), "md-%d-%.2f", 140, 3.25);
    check(sn == 11 && strcmp(sbuf, "md-140-3.25") == 0, "snprintf");
    check(snprintf(nullptr, 0, "hello %d %.4f", 42, 3.14159) == 15, "snprintf(NULL,0)");
    char *endp = nullptr;
    double parsed = strtod("-12.75e1", &endp);
    check(fabs(parsed - (-127.5)) < 1e-12 && endp && *endp == 0, "strtod");
    int si = 0;
    double sd = 0.0;
    char sw[16] = {0};
    check(sscanf(" -77 2.5 ok ", "%d %lf %15s", &si, &sd, sw) == 3 && si == -77 &&
              fabs(sd - 2.5) < 1e-9 && strcmp(sw, "ok") == 0,
          "sscanf");
    check(fabs(erf(1.0) - 0.8427007929497149) < 1e-9, "erf(1.0)");
    check(fabs(atan2(1.0, 1.0) - 0.7853981633974483) < 1e-12, "atan2");
    time_t now = time(nullptr);
    struct tm *gtm = gmtime(&now);
    check(gtm != nullptr && gtm->tm_year + 1900 >= 2020, "time/gmtime");
    char tbuf[32] = {0};
    check(gtm && strftime(tbuf, sizeof(tbuf), "%Y-%m-%d", gtm) == 10, "strftime");

    /* 2. C++ EH (FH4 RAII + rethrow + nested catch) + diamond RTTI + bad_cast + setjmp/longjmp */
    g_dtor_len = 0;
    g_dtor_seq[0] = 0;
    int caught = 0;
    try {
        MdGuard g('0');
        thrower(-99);
    } catch (const MyErr &e) {
        if (e.code == 99 && strcmp(e.msg, "neg") == 0) {
            caught = 1;
        }
    }
    check(caught == 1 && strcmp(g_dtor_seq, "30") == 0, "C++ try/catch + RAII (/MD)");

    g_dtor_len = 0;
    g_dtor_seq[0] = 0;
    int rcaught = 0;
    try {
        rethrower();
    } catch (int v) {
        rcaught = (v == 777);
    }
    check(rcaught == 1 && strcmp(g_dtor_seq, "3IR2") == 0, "C++ rethrow + zero double-dtor (/MD)");

    Base *bp = new Derived();
    Derived *dp = dynamic_cast<Derived *>(bp);
    check(dp != nullptr && dp->id() == 42, "dynamic_cast (/MD)");
    delete bp;

    VDiamond vd;
    Base *vbp = &vd;
    VLeft *vlp = dynamic_cast<VLeft *>(vbp);
    VRight *vrp = dynamic_cast<VRight *>(vlp);
    VDiamond *vdp = dynamic_cast<VDiamond *>(vrp);
    check(vlp && vrp && vdp && vdp->id() == 99, "diamond virtual dynamic_cast (/MD)");
    check(typeid(*vbp).name() != nullptr && typeid(*vbp).name()[0] != 0, "typeid().name() (/MD)");
    int bc_caught = 0;
    Base plain_base;
    try {
        (void)dynamic_cast<VDiamond &>(plain_base);
    } catch (const std::bad_cast &) {
        bc_caught = 1;
    }
    check(bc_caught == 1, "std::bad_cast (/MD)");

    volatile int lj_step = 0;

    int lj_r = setjmp(g_md_jb);
    if (lj_r == 0) {
        lj_step = 1;
        do_md_longjmp();
    }

    check(lj_r == 55 && lj_step == 1, "setjmp/longjmp (/MD)");

    /* 2b. Built-in dwrite.dll + unified msvcrt.dll/_iob verification */
    HMODULE hDw = LoadLibraryA("dwrite.dll");
    check(hDw != nullptr, "LoadLibrary(dwrite.dll)");

    if (hDw) {
        typedef HRESULT(WINAPI * PFN_DWriteCreate)(DWRITE_FACTORY_TYPE, REFIID, IUnknown **);
        PFN_DWriteCreate pDw = (PFN_DWriteCreate)GetProcAddress(hDw, "DWriteCreateFactory");
        IDWriteFactory *fac = nullptr;
        HRESULT hr =
            pDw ? pDw(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown **)&fac)
                : E_FAIL;
        check(SUCCEEDED(hr) && fac != nullptr, "DWriteCreateFactory");

        if (fac) {
            IDWriteFontCollection *col = nullptr;
            check(SUCCEEDED(fac->GetSystemFontCollection(&col, FALSE)) && col &&
                      col->GetFontFamilyCount() > 0,
                  "DWrite GetSystemFontCollection");

            if (col) {
                col->Release();
            }

            fac->Release();
        }
    }

    HMODULE hMsv = LoadLibraryA("msvcrt.dll");
    check(hMsv != nullptr, "LoadLibrary(msvcrt.dll)");

    if (hMsv) {
        typedef void *(__cdecl * PFN_iob)(void);
        typedef int(__cdecl * PFN_swprintf2)(wchar_t *, const wchar_t *, ...);
        PFN_iob pIobFn = (PFN_iob)GetProcAddress(hMsv, "__iob_func");
        void *pIobData = (void *)GetProcAddress(hMsv, "_iob");
        check(pIobFn != nullptr && pIobFn() == (void *)stdin && pIobData == (void *)stdin,
              "msvcrt _iob unified with ucrtbase stdin");
        PFN_swprintf2 pSw2 = (PFN_swprintf2)GetProcAddress(hMsv, "swprintf");
        wchar_t wbuf[32] = {0};
        check(pSw2 && pSw2(wbuf, L"%s-%d", L"msv", 42) == 6 && wcscmp(wbuf, L"msv-42") == 0,
              "msvcrt 2-arg swprintf");
    }

    /* 3. Anonymous pipes: CreatePipe + PeekNamedPipe + ReadFile + WriteFile + EOF */
    HANDLE hR = nullptr, hW = nullptr;
    check(CreatePipe(&hR, &hW, nullptr, 0) != 0, "CreatePipe");
    check(GetFileType(hR) == FILE_TYPE_PIPE && GetFileType(hW) == FILE_TYPE_PIPE,
          "GetFileType(PIPE)");
    const char *msg = "hello-pipe-petraos";
    DWORD wr = 0, avail = 0, rd = 0;
    check(WriteFile(hW, msg, (DWORD)strlen(msg), &wr, nullptr) && wr == strlen(msg),
          "Pipe WriteFile");
    char pbuf[32] = {0};
    check(PeekNamedPipe(hR, pbuf, 5, &rd, &avail, nullptr) && rd == 5 && avail == strlen(msg) &&
              memcmp(pbuf, "hello", 5) == 0,
          "PeekNamedPipe");
    char rbuf[32] = {0};
    check(ReadFile(hR, rbuf, sizeof(rbuf), &rd, nullptr) && rd == strlen(msg) &&
              strcmp(rbuf, msg) == 0,
          "Pipe ReadFile");
    CloseHandle(hW);
    BOOL eof_ok = ReadFile(hR, rbuf, sizeof(rbuf), &rd, nullptr);
    check(!eof_ok && GetLastError() == ERROR_BROKEN_PIPE && rd == 0, "Pipe EOF");
    CloseHandle(hR);

    /* 4. WaitOnAddress / WakeByAddressSingle */
    typedef BOOL(WINAPI * PFN_Woa)(volatile VOID *, PVOID, SIZE_T, DWORD);
    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    PFN_Woa pWoa = (PFN_Woa)GetProcAddress(k32, "WaitOnAddress");
    check(pWoa != nullptr, "GetProcAddress(WaitOnAddress)");

    if (pWoa) {
        HANDLE th = CreateThread(nullptr, 0, woa_worker, nullptr, 0, nullptr);
        check(th != nullptr, "CreateThread(woa)");
        LONG cmp = 0;
        while (g_woa_val == 0) {
            if (!pWoa(&g_woa_val, &cmp, sizeof(LONG), 2000)) {
                break;
            }
        }
        check(g_woa_val == 77, "WaitOnAddress/WakeByAddressSingle");

        if (th) {
            WaitForSingleObject(th, 2000);
            CloseHandle(th);
        }
    }

    /* 5. Waitable timer */
    HANDLE hTimer = CreateWaitableTimerW(nullptr, TRUE, nullptr);
    check(hTimer != nullptr, "CreateWaitableTimerW");

    if (hTimer) {
        LARGE_INTEGER due;
        due.QuadPart = -150000LL; /* 15 ms relative */
        check(SetWaitableTimer(hTimer, &due, 0, nullptr, nullptr, FALSE) != 0, "SetWaitableTimer");
        check(WaitForSingleObject(hTimer, 1000) == WAIT_OBJECT_0, "WaitForSingleObject(Timer)");
        CloseHandle(hTimer);
    }

    /* 6. VEH + Topology + PerfInfo */
    PVOID veh = AddVectoredExceptionHandler(1, dummy_veh);
    check(veh != nullptr, "AddVectoredExceptionHandler");

    if (veh) {
        check(RemoveVectoredExceptionHandler(veh) != 0, "RemoveVectoredExceptionHandler");
    }

    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
    check(len >= 48 && GetLastError() == ERROR_INSUFFICIENT_BUFFER,
          "GetLogicalProcessorInformationEx(size)");
    void *topo = malloc(len);
    check(GetLogicalProcessorInformationEx(
              RelationProcessorCore, (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)topo, &len) != 0,
          "GetLogicalProcessorInformationEx");
    free(topo);

    PERFORMANCE_INFORMATION pi = {0};
    pi.cb = sizeof(pi);
    check(K32GetPerformanceInfo(&pi, sizeof(pi)) != 0 && pi.PhysicalTotal > 0,
          "K32GetPerformanceInfo");

    /* 7. ProcessPrng, RtlGetVersion, CommandLineToArgvW, BSTR, CoTaskMem, PSAPI */
    HMODULE hBc = LoadLibraryA("bcryptprimitives.dll");
    check(hBc != nullptr, "LoadLibrary(bcryptprimitives)");

    if (hBc) {
        typedef BOOL(WINAPI * PFN_Prng)(PBYTE, SIZE_T);
        PFN_Prng pPrng = (PFN_Prng)GetProcAddress(hBc, "ProcessPrng");
        BYTE rnd[16] = {0};
        check(pPrng && pPrng(rnd, sizeof(rnd)) != 0, "ProcessPrng");
        int nz = 0;
        for (int i = 0; i < 16; i++) {
            nz |= rnd[i];
        }
        check(nz != 0, "ProcessPrng non-zero");
    }

    HMODULE hNt = LoadLibraryA("ntdll.dll");
    check(hNt != nullptr, "LoadLibrary(ntdll)");

    if (hNt) {
        typedef LONG(WINAPI * PFN_RtlGetVer)(PRTL_OSVERSIONINFOW);
        PFN_RtlGetVer pVer = (PFN_RtlGetVer)GetProcAddress(hNt, "RtlGetVersion");
        RTL_OSVERSIONINFOW vi = {0};
        vi.dwOSVersionInfoSize = sizeof(vi);
        check(pVer && pVer(&vi) == 0 && vi.dwMajorVersion >= 10, "RtlGetVersion >= 10");
    }

    int nargs = 0;
    LPWSTR *wargv = CommandLineToArgvW(L"mdtest.exe \"hello world\" 42", &nargs);
    check(wargv != nullptr && nargs == 3 && wcscmp(wargv[1], L"hello world") == 0,
          "CommandLineToArgvW");

    if (wargv) {
        LocalFree(wargv);
    }

    BSTR bs = SysAllocStringLen(L"PetraOS", 7);
    check(bs != nullptr && SysStringLen(bs) == 7 && wcscmp(bs, L"PetraOS") == 0,
          "SysAllocStringLen/SysStringLen");
    SysFreeString(bs);

    void *cm = CoTaskMemAlloc(64);
    check(cm != nullptr, "CoTaskMemAlloc");
    CoTaskMemFree(cm);

    PROCESS_MEMORY_COUNTERS pmc = {0};
    pmc.cb = sizeof(pmc);
    check(GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc)) != 0 &&
              pmc.WorkingSetSize > 0,
          "GetProcessMemoryInfo");

    /* 8. Optional dynamic-CRT FILE* test on disk if path given */
    if (argc >= 2) {
        FILE *fp = fopen(argv[1], "wb");
        check(fp != nullptr, "fopen(wb)");

        if (fp) {
            fprintf(fp, "dynamic-crt-ok:%d\n", 2026);
            fclose(fp);
        }

        fp = fopen(argv[1], "rb");
        check(fp != nullptr, "fopen(rb)");
        char line[64] = {0};

        if (fp) {
            fgets(line, sizeof(line), fp);
            fclose(fp);
        }

        check(strncmp(line, "dynamic-crt-ok:2026", 19) == 0, "FILE* roundtrip");
        DeleteFileA(argv[1]);
    }

    if (g_fail) {
        printf("mdtest: %d FAILED\n", g_fail);
        return 1;
    }

    printf("mdtest: ALL PASS (/MD dynamic CRT + pipes + timers + VEH + COM/PSAPI)\n");
    return 0;
}

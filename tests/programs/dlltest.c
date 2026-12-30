/* dlltest.c - static DLL import (mylib.dll) + GetModuleHandleA/LoadLibraryA/GetProcAddress at run
 * time. */
#include "mini.h"

__declspec(dllimport) int add(int a, int b);
__declspec(dllimport) const char *greeting(void);
__declspec(dllimport) int greetlen(void);
__declspec(dllimport) int attached(void);

typedef DWORD(WINAPI *tick_fn)(void);
typedef int (*add_fn)(int, int);

void entry(void)
{
    HMODULE k32, lib;
    tick_fn tick;
    add_fn padd;
    DWORD t1, t2;
    int bad = 0;

    outf("dlltest: add(2, 40) = %d\r\n", add(2, 40));
    outf("dlltest: greeting() = \"%s\"\r\n", greeting());
    outf("dlltest: greetlen() = %d\r\n", greetlen());
    outf("dlltest: attached() = %d\r\n", attached());

    if (add(2, 40) != 42 || greetlen() != 21 || attached() != 1) {
        bad = 1;
    }

    k32 = GetModuleHandleA("kernel32.dll");

    tick = k32 ? (tick_fn)GetProcAddress(k32, "GetTickCount") : NULL;
    if (tick) {
        t1 = tick();

        t2 = GetTickCount();
        if (t2 - t1 > 1000) {
            bad = 1;
        }

        outf("dlltest: GetProcAddress(kernel32, \"GetTickCount\") call %s\r\n",
             t2 - t1 <= 1000 ? "ok" : "MISMATCH");
    } else {
        outf("dlltest: GetModuleHandleA/GetProcAddress(kernel32) FAILED (error %lu)\r\n",
             GetLastError());
        bad = 1;
    }

    lib = LoadLibraryA("mylib.dll");

    padd = lib ? (add_fn)GetProcAddress(lib, "add") : NULL;
    if (padd) {
        outf("dlltest: LoadLibraryA(\"mylib.dll\") + GetProcAddress(\"add\")(20, 22) = %d\r\n",
             padd(20, 22));
        outf("dlltest: same module as the static import: %s\r\n",
             (void *)padd == (void *)add ? "yes" : "no");

        if (padd(20, 22) != 42 || (void *)padd != (void *)add) {
            bad = 1;
        }

        FreeLibrary(lib);
    } else {
        outf("dlltest: LoadLibraryA/GetProcAddress(mylib) FAILED (error %lu)\r\n", GetLastError());
        bad = 1;
    }

    out(bad ? "dlltest: FAIL\r\n" : "dlltest: all ok\r\n");
    ExitProcess(bad);
}

/* crash.c - prints a line, then writes through a NULL pointer (access violation).
   "crash fastfail" ends with __fastfail(FAST_FAIL_FATAL_APP_EXIT) two calls
   deep instead, as abort() of the static C runtime does. */
#include "mini.h"
#include <intrin.h>

__declspec(noinline) static void fail_fast(void)
{
    out("crash: __fastfail(7)...\r\n");
    __fastfail(7);
}

__declspec(noinline) static void call_fail_fast(void)
{
    fail_fast();
    out("crash: still alive?! (should not happen)\r\n");
}

/* Windows only: makes the process die quietly with exit code 0xC0000005
   instead of invoking Windows Error Reporting.  PetraOS has no exception
   dispatch, so there the fault simply kills the process. */
static LONG WINAPI quiet(EXCEPTION_POINTERS *ep)
{
    (void)ep;
    return EXCEPTION_EXECUTE_HANDLER;
}

void entry(void)
{
    int *volatile p = NULL;
    const char *cl = GetCommandLineA();
    char arg[16];
    next_arg(&cl, arg, sizeof arg);

    if (next_arg(&cl, arg, sizeof arg) && lstrcmpA(arg, "fastfail") == 0) {
        call_fail_fast();
    }

    out("crash: writing through a NULL pointer...\r\n");
    SetUnhandledExceptionFilter(quiet);
    *p = 0x1234;
    out("crash: still alive?! (should not happen)\r\n");
    ExitProcess(0);
}

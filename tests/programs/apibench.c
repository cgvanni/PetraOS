/* apibench.c - calls per second of the Win32 functions that programs call in
   their inner loops: last error, thread id, TLS, FLS, critical sections, SRW
   locks, condition variables, init-once, time, SList and the thread pool.
   Each function is called in batches for about RUN_US microseconds of
   QueryPerformanceCounter time.

   Usage:   apibench
   Output:  apibench: <function>: <n> calls/s       (one line per function)
            apibench: PASS                          (exit 0)
   The numbers depend on the machine; tests/suite/test.py only checks that every
   line is printed. */
#define TEST_NAME "apibench"
#include "ptest.h"

#define RUN_US   200000
#define TP_ITEMS 2000
#define CT       4 /* threads of the contended test */

static volatile u64 sink;
static CRITICAL_SECTION cs;
static SRWLOCK srw = SRWLOCK_INIT;
static CONDITION_VARIABLE cv = CONDITION_VARIABLE_INIT;
static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
static SLIST_HEADER slist;
static SLIST_ENTRY node;
static DWORD tls, fls;

typedef void (*BenchFn)(int n);

/* Calls per second of f, which makes n calls per invocation. */
static u64 rate(BenchFn f)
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
    return calls * 1000000u / t;
}

static void b_getlasterror(int n)
{
    u64 s = 0;
    while (n--) {
        s += GetLastError();
    }
    sink = s;
}
static void b_setlasterror(int n)
{
    while (n--) {
        SetLastError((DWORD)n);
    }
}
static void b_threadid(int n)
{
    u64 s = 0;
    while (n--) {
        s += GetCurrentThreadId();
    }
    sink = s;
}
static void b_tlsget(int n)
{
    u64 s = 0;
    while (n--) {
        s += (u64)TlsGetValue(tls);
    }
    sink = s;
}
static void b_flsget(int n)
{
    u64 s = 0;
    while (n--) {
        s += (u64)FlsGetValue(fls);
    }
    sink = s;
}
static void b_cs(int n)
{
    while (n--) {
        EnterCriticalSection(&cs);
        LeaveCriticalSection(&cs);
    }
}
static void b_srw_x(int n)
{
    while (n--) {
        AcquireSRWLockExclusive(&srw);
        ReleaseSRWLockExclusive(&srw);
    }
}
static void b_srw_s(int n)
{
    while (n--) {
        AcquireSRWLockShared(&srw);
        ReleaseSRWLockShared(&srw);
    }
}
static void b_cv_wake(int n)
{
    while (n--) {
        WakeConditionVariable(&cv);
    }
}
static void b_qpc(int n)
{
    LARGE_INTEGER c;
    u64 s = 0;
    while (n--) {
        QueryPerformanceCounter(&c);
        s += (u64)c.QuadPart;
    }
    sink = s;
}
static void b_tick(int n)
{
    u64 s = 0;
    while (n--) {
        s += GetTickCount64();
    }
    sink = s;
}
static void b_filetime(int n)
{
    FILETIME f;
    u64 s = 0;
    while (n--) {
        GetSystemTimePreciseAsFileTime(&f);
        s += f.dwLowDateTime;
    }
    sink = s;
}
static void b_slist(int n)
{
    while (n--) {
        InterlockedPushEntrySList(&slist, &node);
        InterlockedPopEntrySList(&slist);
    }
}

static BOOL CALLBACK once_fn(PINIT_ONCE o, PVOID p, PVOID *ctx)
{
    (void)o;
    (void)p;
    *ctx = (PVOID)16;
    return TRUE;
}
static void b_initonce(int n)
{
    PVOID c;
    while (n--) {
        InitOnceExecuteOnce(&once, once_fn, NULL, &c);
    }
}

/* Thread pool: TP_ITEMS callbacks per invocation, the last one sets an event. */
static volatile LONG tp_done;
static HANDLE tp_ev;
static void CALLBACK tp_cb(PTP_CALLBACK_INSTANCE i, PVOID p)
{
    (void)i;
    (void)p;

    if (InterlockedIncrement(&tp_done) == TP_ITEMS) {
        SetEvent(tp_ev);
    }
}
static u64 tp_rate(void)
{
    u64 t0 = now_us(), t;
    int i;
    tp_done = 0;
    for (i = 0; i < TP_ITEMS; i++) {
        if (!TrySubmitThreadpoolCallback(tp_cb, NULL, NULL)) {
            die("TrySubmitThreadpoolCallback error %u", GetLastError());
        }
    }

    if (WaitForSingleObject(tp_ev, 60000) != WAIT_OBJECT_0) {
        die("thread pool: %d of %d callbacks ran", tp_done, TP_ITEMS);
    }

    t = now_us() - t0;
    return (u64)TP_ITEMS * 1000000u / (t ? t : 1);
}

/* Critical section with CT threads entering it for RUN_US. */
static volatile LONG ct_stop, ct_inside;
static volatile LONG64 ct_calls;
static DWORD WINAPI ct_fn(void *p)
{
    LONG64 k = 0;
    (void)p;
    while (!ct_stop) {
        EnterCriticalSection(&cs);

        if (ct_inside++) {
            die("contended critical section: two threads inside");
        }

        ct_inside--;
        LeaveCriticalSection(&cs);
        k++;
    }
    InterlockedExchangeAdd64(&ct_calls, k);
    return 0;
}
static u64 ct_rate(void)
{
    HANDLE h[CT];
    u64 t0 = now_us(), t;
    int i;
    for (i = 0; i < CT; i++) {
        if (!(h[i] = CreateThread(NULL, 0, ct_fn, NULL, 0, NULL))) {
            die("CreateThread error %u", GetLastError());
        }
    }
    Sleep(RUN_US / 1000);
    ct_stop = 1;

    if (WaitForMultipleObjects(CT, h, TRUE, 60000) != WAIT_OBJECT_0) {
        die("contended critical section: threads did not end");
    }

    t = now_us() - t0;
    for (i = 0; i < CT; i++) {
        CloseHandle(h[i]);
    }
    return (u64)ct_calls * 1000000u / t;
}

static const struct {
    const char *name;
    BenchFn fn;
} k_bench[] = {
    {"GetLastError", b_getlasterror},
    {"SetLastError", b_setlasterror},
    {"GetCurrentThreadId", b_threadid},
    {"TlsGetValue", b_tlsget},
    {"FlsGetValue", b_flsget},
    {"EnterCriticalSection+LeaveCriticalSection", b_cs},
    {"AcquireSRWLockExclusive+ReleaseSRWLockExclusive", b_srw_x},
    {"AcquireSRWLockShared+ReleaseSRWLockShared", b_srw_s},
    {"WakeConditionVariable (no waiter)", b_cv_wake},
    {"InitOnceExecuteOnce (done)", b_initonce},
    {"QueryPerformanceCounter", b_qpc},
    {"GetTickCount64", b_tick},
    {"GetSystemTimePreciseAsFileTime", b_filetime},
    {"InterlockedPushEntrySList+InterlockedPopEntrySList", b_slist},
};

void entry(void)
{
    int i;
    InitializeCriticalSection(&cs);
    InitializeSListHead(&slist);
    tls = TlsAlloc();
    fls = FlsAlloc(NULL);

    tp_ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (tls == TLS_OUT_OF_INDEXES || fls == FLS_OUT_OF_INDEXES || !tp_ev) {
        die("setup failed, error %u", GetLastError());
    }

    for (i = 0; i < (int)(sizeof k_bench / sizeof k_bench[0]); i++) {
        say("%s: %U calls/s", k_bench[i].name, rate(k_bench[i].fn));
    }
    say("TrySubmitThreadpoolCallback (%d items): %U items/s", TP_ITEMS, tp_rate());
    say("EnterCriticalSection+LeaveCriticalSection, %d threads: %U calls/s", CT, ct_rate());
    pass();
}

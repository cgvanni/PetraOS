/* syncstress.c - many threads contending on the user-mode fast paths of
   kernel32: critical sections (recursion, nesting, TryEnter, the
   CRITICAL_SECTION fields), SRW locks (readers and writers), condition
   variables (queue, broadcast barrier), WaitOnAddress / WakeByAddressSingle /
   WakeByAddressAll, init-once, TLS (also expansion slots), FLS destructors,
   SList, last error, QueryPerformanceCounter order across threads, and the
   thread pool. Every group checks an invariant; every wait that can time out
   has a finite timeout, so a lost wake-up shows up as FAIL, not as a hang.

   Usage:   syncstress [nthreads]      default 2 x processors, clamped to 4..24
   Output:  syncstress: <group> ok      (one line per group)
            syncstress: PASS            (exit 0)  or  syncstress: FAIL <why> (exit 1) */
#define TEST_NAME "syncstress"
#include "ptest.h"

#define MAXT 24
#define TMO  120000 /* ms */

typedef BOOL(WINAPI *WaitOnAddressFn)(volatile VOID *, PVOID, SIZE_T, DWORD);
typedef VOID(WINAPI *WakeByAddressFn)(PVOID);
static WaitOnAddressFn pWaitOnAddress;
static WakeByAddressFn pWakeSingle, pWakeAll;

static int N;
static HANDLE h[MAXT];
static volatile LONG g_err;
static char g_msg[160];

static void werr(const char *f, int a, int b)
{
    if (InterlockedCompareExchange(&g_err, 1, 0) == 0) {
        sfmt(g_msg, sizeof g_msg, f, a, b);
    }
}

static void check(void)
{
    if (g_err) {
        die("%s", g_msg);
    }
}

static void run(LPTHREAD_START_ROUTINE fn, int n, const char *what)
{
    int i;
    for (i = 0; i < n; i++) {
        if (!(h[i] = CreateThread(NULL, 0, fn, (void *)(INT_PTR)i, 0, NULL))) {
            die("CreateThread error %u", GetLastError());
        }
    }

    if (WaitForMultipleObjects((DWORD)n, h, TRUE, TMO) >= (DWORD)n) {
        die("%s: threads did not finish (lost wake-up?)", what);
    }

    for (i = 0; i < n; i++) {
        CloseHandle(h[i]);
    }
    check();
}

static void pause_some(int k)
{
    if (k % 97 == 0) {
        Sleep(0);
    } else if (k % 31 == 0) {
        SwitchToThread();
    } else if (k % 7 == 0) {
        YieldProcessor();
    }
}

/* ---- (a) critical sections: two of them, nested in one order, recursion, TryEnter ---- */
#define KA 20000
static CRITICAL_SECTION csa, csb;
static volatile LONG a_inside, b_inside;
static volatile LONG a_count, b_count;
static DWORD WINAPI a_fn(void *p)
{
    int k;
    DWORD tid = GetCurrentThreadId();
    (void)p;
    for (k = 0; k < KA && !g_err; k++) {
        if (k % 11 == 3) {
            while (!TryEnterCriticalSection(&csa)) {
                YieldProcessor();
            }
        } else {
            EnterCriticalSection(&csa);
        }

        if (k % 32 == 1) {
            EnterCriticalSection(&csa);
        }

        if (a_inside++) {
            werr("critical section A: two threads inside (iteration %d)", k, 0);
        }

        if ((DWORD)(ULONG_PTR)csa.OwningThread != tid) {
            werr("critical section A: OwningThread %d, expected %d",
                 (int)(ULONG_PTR)csa.OwningThread, (int)tid);
        }

        if (csa.RecursionCount != (k % 32 == 1 ? 2 : 1)) {
            werr("critical section A: RecursionCount %d at iteration %d", csa.RecursionCount, k);
        }

        a_count = a_count + 1;

        if (k % 16 == 2) {
            EnterCriticalSection(&csb);

            if (b_inside++) {
                werr("critical section B: two threads inside", 0, 0);
            }

            b_count = b_count + 1;
            b_inside--;
            LeaveCriticalSection(&csb);
        }

        pause_some(k);
        a_inside--;

        if (k % 32 == 1) {
            LeaveCriticalSection(&csa);
        }

        LeaveCriticalSection(&csa);
    }
    return 0;
}

/* ---- (b) SRW lock: readers check x == y while writers change both ---- */
#define KB 6000
static SRWLOCK srw = SRWLOCK_INIT;
static volatile LONG s_readers, s_writer, s_x, s_y, s_nwriters;
static DWORD WINAPI b_fn(void *p)
{
    int k, id = (int)(INT_PTR)p, writer = id % 3 == 0;
    for (k = 0; k < KB && !g_err; k++) {
        if (writer) {
            if (k % 13 == 5) {
                while (!TryAcquireSRWLockExclusive(&srw)) {
                    YieldProcessor();
                }
            } else {
                AcquireSRWLockExclusive(&srw);
            }

            if (s_readers || s_writer++) {
                werr("SRW: writer entered with %d readers inside", s_readers, 0);
            }

            s_x = s_x + 1;
            pause_some(k);
            s_y = s_y + 1;
            s_writer--;
            ReleaseSRWLockExclusive(&srw);
        } else {
            if (k % 13 == 5) {
                while (!TryAcquireSRWLockShared(&srw)) {
                    YieldProcessor();
                }
            } else {
                AcquireSRWLockShared(&srw);
            }

            InterlockedIncrement(&s_readers);

            if (s_writer) {
                werr("SRW: reader entered while a writer is inside", 0, 0);
            }

            if (s_x != s_y) {
                werr("SRW: reader saw x %d y %d", s_x, s_y);
            }

            pause_some(k);
            InterlockedDecrement(&s_readers);
            ReleaseSRWLockShared(&srw);
        }
    }
    return 0;
}

/* ---- (c) condition variables: bounded queue (CS and SRW) and a broadcast barrier ---- */
#define QCAP  4
#define ITEMS 2000
static CRITICAL_SECTION qcs;
static SRWLOCK qsrw = SRWLOCK_INIT;
static CONDITION_VARIABLE notfull, notempty;
static int q_usecs, q_np;
static LONG q_buf[QCAP];
static int q_head, q_count;
static volatile LONG64 q_sum, q_got;

static void q_lock(void)
{
    if (q_usecs) {
        EnterCriticalSection(&qcs);
    } else {
        AcquireSRWLockExclusive(&qsrw);
    }
}
static void q_unlock(void)
{
    if (q_usecs) {
        LeaveCriticalSection(&qcs);
    } else {
        ReleaseSRWLockExclusive(&qsrw);
    }
}
static int q_sleep(CONDITION_VARIABLE *c)
{
    BOOL ok = q_usecs ? SleepConditionVariableCS(c, &qcs, TMO)
                      : SleepConditionVariableSRW(c, &qsrw, TMO, 0);
    if (!ok) {
        werr("SleepConditionVariable failed, error %d (lost wake-up?)", (int)GetLastError(), 0);
    }

    return ok;
}

static void q_put(LONG v, int k)
{
    q_lock();
    while (q_count == QCAP && !g_err) {
        if (!q_sleep(&notfull)) {
            break;
        }
    }
    q_buf[(q_head + q_count) % QCAP] = v;

    if (q_count < QCAP) {
        q_count++;
    }

    q_unlock();

    if (k % 50 == 0) {
        WakeAllConditionVariable(&notempty);
    } else {
        WakeConditionVariable(&notempty);
    }
}

static DWORD WINAPI c_prod(void *p)
{
    int i, id = (int)(INT_PTR)p;
    for (i = 1; i <= ITEMS && !g_err; i++) {
        q_put((id << 16) | i, i);
    }
    return 0;
}

static DWORD WINAPI c_cons(void *p)
{
    int last[MAXT] = {0};
    LONG v;
    (void)p;
    for (;;) {
        q_lock();
        while (q_count == 0) {
            if (!q_sleep(&notempty)) {
                q_unlock();
                return 1;
            }
        }
        v = q_buf[q_head];
        q_head = (q_head + 1) % QCAP;
        q_count--;
        q_unlock();
        WakeConditionVariable(&notfull);

        if (v == 0) {
            return 0;
        }

        if ((v & 0xFFFF) <= last[v >> 16]) {
            werr("queue: producer %d items out of order (%d)", v >> 16, v & 0xFFFF);
        }

        last[v >> 16] = v & 0xFFFF;
        InterlockedExchangeAdd64(&q_sum, v);
        InterlockedIncrement64(&q_got);
    }
}

static void c_queue(int usecs)
{
    int i, nc;
    LONG64 want = 0;
    q_usecs = usecs;
    q_np = N / 2;
    nc = N - q_np;
    q_head = q_count = 0;
    q_sum = q_got = 0;
    for (i = 0; i < q_np; i++) {
        h[i] = CreateThread(NULL, 0, c_prod, (void *)(INT_PTR)i, 0, NULL);
    }
    for (i = 0; i < nc; i++) {
        h[q_np + i] = CreateThread(NULL, 0, c_cons, NULL, 0, NULL);
    }
    for (i = 0; i < N; i++) {
        if (!h[i]) {
            die("CreateThread error %u", GetLastError());
        }
    }

    if (WaitForMultipleObjects((DWORD)q_np, h, TRUE, TMO) >= (DWORD)q_np) {
        die("queue: producers did not finish");
    }

    for (i = 0; i < nc; i++) {
        q_put(0, 1);
    }

    if (WaitForMultipleObjects((DWORD)nc, h + q_np, TRUE, TMO) >= (DWORD)nc) {
        die("queue: consumers did not finish");
    }

    for (i = 0; i < N; i++) {
        CloseHandle(h[i]);
    }
    check();
    for (i = 0; i < q_np; i++) {
        want += (LONG64)ITEMS * ((LONG64)i << 16) + ITEMS * (ITEMS + 1) / 2;
    }

    if (q_got != (LONG64)q_np * ITEMS || q_sum != want) {
        die("queue (%s): got %d items, checksum %D, expected %d / %D", usecs ? "CS" : "SRW",
            (int)q_got, (i64)q_sum, q_np * ITEMS, (i64)want);
    }
}

#define ROUNDS 300
static SRWLOCK bar_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE bar_cv;
static int bar_arrived, bar_gen;
static DWORD WINAPI c_barrier(void *p)
{
    int r;
    (void)p;
    for (r = 0; r < ROUNDS && !g_err; r++) {
        AcquireSRWLockExclusive(&bar_lock);

        if (++bar_arrived == N) {
            bar_arrived = 0;
            bar_gen++;
            WakeAllConditionVariable(&bar_cv);
        } else {
            int g = bar_gen;
            while (g == bar_gen && !g_err) {
                if (!SleepConditionVariableSRW(&bar_cv, &bar_lock, TMO, 0)) {
                    werr("barrier: round %d timed out (error %d)", r, (int)GetLastError());
                    break;
                }
            }
        }

        ReleaseSRWLockExclusive(&bar_lock);
    }
    return 0;
}

/* ---- (d) WaitOnAddress: turn taking with WakeByAddressAll, tokens with WakeByAddressSingle ----
 */
#define TURNS  150
#define TOKENS 400
static volatile LONG turn, tokens, taken;
static DWORD WINAPI d_turn(void *p)
{
    int i, id = (int)(INT_PTR)p;
    for (i = 0; i < TURNS && !g_err; i++) {
        LONG v;
        while ((v = turn) % N != id && !g_err) {
            if (!pWaitOnAddress(&turn, &v, sizeof v, TMO) && GetLastError() == ERROR_TIMEOUT) {
                werr("WaitOnAddress: thread %d waited for turn %d", id, i * N + id);
                break;
            }
        }
        InterlockedIncrement(&turn);
        pWakeAll((PVOID)&turn);
    }
    return 0;
}

static DWORD WINAPI d_consumer(void *p)
{
    (void)p;
    while (!g_err) {
        LONG v = tokens;
        if (v < 0) {
            break; /* all taken: the last taker stored -1 */
        }

        if (v > 0) {
            if (InterlockedCompareExchange(&tokens, v - 1, v) == v &&
                InterlockedIncrement(&taken) == TOKENS) {
                InterlockedExchange(&tokens, -1);
                pWakeAll((PVOID)&tokens);
                break;
            }

            continue;
        }

        if (!pWaitOnAddress(&tokens, &v, sizeof v, TMO) && GetLastError() == ERROR_TIMEOUT) {
            werr("WaitOnAddress: consumer timed out with %d tokens taken", taken, 0);
            break;
        }
    }
    return 0;
}

static void d_tokens(void)
{
    int i, nc = N - 1;
    tokens = taken = 0;
    for (i = 0; i < nc; i++) {
        if (!(h[i] = CreateThread(NULL, 0, d_consumer, NULL, 0, NULL))) {
            die("CreateThread error %u", GetLastError());
        }
    }
    for (i = 0; i < TOKENS; i++) {
        InterlockedIncrement(&tokens);
        pWakeSingle((PVOID)&tokens);

        if (i % 16 == 0) {
            Sleep(0);
        }
    }

    if (WaitForMultipleObjects((DWORD)nc, h, TRUE, TMO) >= (DWORD)nc) {
        die("WakeByAddressSingle: consumers did not finish (%d of %d taken)", taken, TOKENS);
    }

    for (i = 0; i < nc; i++) {
        CloseHandle(h[i]);
    }
    check();

    if (tokens != -1 || taken != TOKENS) {
        die("WakeByAddressSingle: %d taken, token word %d", taken, tokens);
    }
}

/* ---- (e) init-once: one initialisation per object, every thread sees its result ---- */
#define ONCES 40
static INIT_ONCE onces[ONCES], onces2[ONCES];
static volatile LONG once_calls, once_calls2;
static BOOL CALLBACK once_fn(PINIT_ONCE o, PVOID p, PVOID *ctx)
{
    (void)p;
    InterlockedIncrement(&once_calls);
    Sleep(1);
    *ctx = (PVOID)(ULONG_PTR)(0x1000 + 16 * (o - onces));
    return TRUE;
}
static DWORD WINAPI e_fn(void *p)
{
    int i;
    (void)p;
    for (i = 0; i < ONCES && !g_err; i++) {
        PVOID ctx = NULL;
        BOOL pending = FALSE;

        if (!InitOnceExecuteOnce(&onces[i], once_fn, NULL, &ctx)) {
            werr("InitOnceExecuteOnce failed, error %d", (int)GetLastError(), 0);
        }

        if (ctx != (PVOID)(ULONG_PTR)(0x1000 + 16 * i)) {
            werr("InitOnceExecuteOnce: object %d gave context %d", i, (int)(ULONG_PTR)ctx);
        }

        if (!InitOnceBeginInitialize(&onces2[i], 0, &pending, &ctx)) {
            werr("InitOnceBeginInitialize failed, error %d", (int)GetLastError(), 0);
            break;
        }

        if (pending) {
            InterlockedIncrement(&once_calls2);
            Sleep(1);

            if (!InitOnceComplete(&onces2[i], 0, (PVOID)(ULONG_PTR)(0x2000 + 16 * i))) {
                werr("InitOnceComplete failed, error %d", (int)GetLastError(), 0);
            }
        } else if (ctx != (PVOID)(ULONG_PTR)(0x2000 + 16 * i)) {
            werr("InitOnceBeginInitialize: object %d gave context %d", i, (int)(ULONG_PTR)ctx);
        }
    }
    return 0;
}

/* ---- (f) TLS (also expansion slots), FLS destructors, last error ---- */
#define NTLS 70
static DWORD tls[NTLS], fls;
static volatile LONG fls_calls, fls_bad;
static void WINAPI fls_cb(PVOID v)
{
    if ((ULONG_PTR)v < 0x5000 || (ULONG_PTR)v >= 0x5000 + MAXT) {
        InterlockedIncrement(&fls_bad);
    }

    InterlockedIncrement(&fls_calls);
}
static DWORD WINAPI f_fn(void *p)
{
    int i, k, id = (int)(INT_PTR)p;
    for (i = 0; i < NTLS; i++) {
        if (TlsGetValue(tls[i]) != NULL) {
            werr("TLS slot %d not NULL in a new thread", (int)tls[i], 0);
        }

        if (!TlsSetValue(tls[i], (void *)(ULONG_PTR)(id * 1000 + i + 1))) {
            werr("TlsSetValue(%d) failed", (int)tls[i], 0);
        }
    }

    if (FlsGetValue(fls) != NULL) {
        werr("FLS slot not NULL in a new thread", 0, 0);
    }

    if (!FlsSetValue(fls, (void *)(ULONG_PTR)(0x5000 + id))) {
        werr("FlsSetValue failed", 0, 0);
    }

    for (k = 0; k < 200 && !g_err; k++) {
        SetLastError((DWORD)(id * 7 + k));
        pause_some(k + 1);

        if (GetLastError() != (DWORD)(id * 7 + k)) {
            werr("last error of thread %d changed to %d", id, (int)GetLastError());
        }

        i = k % NTLS;
        if (TlsGetValue(tls[i]) != (void *)(ULONG_PTR)(id * 1000 + i + 1)) {
            werr("thread %d lost TLS slot %d", id, (int)tls[i]);
        }

        if (FlsGetValue(fls) != (void *)(ULONG_PTR)(0x5000 + id)) {
            werr("thread %d lost its FLS value", id, 0);
        }
    }
    return 0;
}

/* EnumDisplayMonitors once wrote its RECT over the kernel's bitmap of allocated FLS slots
   and over the pointer GetTickCount64 jumps through: every C runtime in the process lost
   its per-thread data (DB Browser aborted in setlocale). */
static int mon_calls;
static BOOL CALLBACK mon_cb(HMONITOR m, HDC dc, LPRECT r, LPARAM lp)
{
    (void)m;
    (void)dc;

    if (lp == 77 && r && r->left == 0 && r->top == 0 && r->right > 0 && r->bottom > 0) {
        mon_calls++;
    }

    return TRUE;
}
static void fls_after_monitors(void)
{
    void *v = (void *)(ULONG_PTR)0x5001;
    ULONGLONG t0;

    if (!FlsSetValue(fls, v)) {
        die("FlsSetValue failed on the main thread");
    }

    if (!EnumDisplayMonitors(NULL, NULL, mon_cb, 77) || mon_calls != 1) {
        die("EnumDisplayMonitors: %d valid callbacks, expected 1", mon_calls);
    }

    if (FlsGetValue(fls) != v) {
        die("the FLS value is lost after EnumDisplayMonitors");
    }

    if (!FlsSetValue(fls, v)) {
        die("FlsSetValue fails after EnumDisplayMonitors");
    }

    t0 = GetTickCount64();
    if (t0 == 0 || GetTickCount64() < t0) {
        die("GetTickCount64 is wrong after EnumDisplayMonitors");
    }

    say("FLS and GetTickCount64 after EnumDisplayMonitors ok");
}

/* ---- (g) SList: nodes popped by one thread at a time, none lost ---- */
#define NODES 256
#define KG    4000
typedef struct Node {
    SLIST_ENTRY e;
    volatile LONG owner;
} Node;
static __declspec(align(16)) Node nodes[NODES];
static __declspec(align(16)) SLIST_HEADER slist;
static DWORD WINAPI g_fn(void *p)
{
    int k, id = (int)(INT_PTR)p + 1;
    for (k = 0; k < KG && !g_err; k++) {
        Node *n = (Node *)InterlockedPopEntrySList(&slist);
        if (!n) {
            continue;
        }

        if (InterlockedCompareExchange(&n->owner, id, 0) != 0) {
            werr("SList: node %d popped by two threads", (int)(n - nodes), 0);
        }

        pause_some(k);
        n->owner = 0;
        InterlockedPushEntrySList(&slist, &n->e);
    }
    return 0;
}

/* ---- (h) QueryPerformanceCounter: never below a value another thread read earlier ---- */
#define KH 20000
static volatile LONG64 qpc_last;
static DWORD WINAPI h_fn(void *p)
{
    int k;
    (void)p;
    for (k = 0; k < KH && !g_err; k++) {
        LARGE_INTEGER c;
        LONG64 seen = qpc_last, cur;
        QueryPerformanceCounter(&c);

        if (c.QuadPart < seen) {
            werr("QueryPerformanceCounter went back by %d counts", (int)(seen - c.QuadPart), 0);
            break;
        }

        while ((cur = qpc_last) < c.QuadPart &&
               InterlockedCompareExchange64(&qpc_last, c.QuadPart, cur) != cur) {
        }
    }
    return 0;
}

/* ---- (i) thread pool: work objects, simple callbacks, QueueUserWorkItem ---- */
#define TPW    3000
#define TPS    2000
#define TPQ    500
#define MAXIDS 256
static volatile LONG tp_work, tp_simple, tp_queue, tp_running, tp_nids;
static DWORD tp_ids[MAXIDS];
static CRITICAL_SECTION tp_cs;
static HANDLE tp_ev_simple, tp_ev_queue;
static PTP_WORK tp_w;

static void tp_note_thread(void)
{
    DWORD me = GetCurrentThreadId();
    LONG i;
    EnterCriticalSection(&tp_cs);
    for (i = 0; i < tp_nids && tp_ids[i] != me; i++) {
    }

    if (i == tp_nids && tp_nids < MAXIDS) {
        tp_ids[tp_nids++] = me;
    }

    LeaveCriticalSection(&tp_cs);
}
static void CALLBACK tp_work_cb(PTP_CALLBACK_INSTANCE inst, PVOID ctx, PTP_WORK w)
{
    (void)inst;

    if (ctx != (PVOID)0x77 || w != tp_w) {
        werr("work callback: wrong context or work object", 0, 0);
    }

    InterlockedIncrement(&tp_running);
    tp_note_thread();
    InterlockedIncrement(&tp_work);
    InterlockedDecrement(&tp_running);
}
static void CALLBACK tp_simple_cb(PTP_CALLBACK_INSTANCE inst, PVOID ctx)
{
    (void)inst;

    if (ctx != (PVOID)0x55) {
        werr("simple callback: wrong context", 0, 0);
    }

    tp_note_thread();

    if (InterlockedIncrement(&tp_simple) == TPS) {
        SetEvent(tp_ev_simple);
    }
}
static DWORD WINAPI tp_queue_cb(void *ctx)
{
    if (ctx != (PVOID)0x33) {
        werr("QueueUserWorkItem: wrong context", 0, 0);
    }

    tp_note_thread();

    if (InterlockedIncrement(&tp_queue) == TPQ) {
        SetEvent(tp_ev_queue);
    }

    return 0;
}
static DWORD WINAPI tp_submitter(void *p)
{
    int i, id = (int)(INT_PTR)p;
    for (i = id; i < TPW; i += N) {
        SubmitThreadpoolWork(tp_w);
    }
    for (i = id; i < TPS; i += N) {
        if (!TrySubmitThreadpoolCallback(tp_simple_cb, (PVOID)0x55, NULL)) {
            werr("TrySubmitThreadpoolCallback failed, error %d", (int)GetLastError(), 0);
            break;
        }
    }
    for (i = id; i < TPQ; i += N) {
        if (!QueueUserWorkItem(tp_queue_cb, (PVOID)0x33, 0)) {
            werr("QueueUserWorkItem failed, error %d", (int)GetLastError(), 0);
            break;
        }
    }
    return 0;
}

static volatile LONG slow_started, slow_done;
static void CALLBACK tp_slow_cb(PTP_CALLBACK_INSTANCE inst, PVOID ctx, PTP_WORK w)
{
    (void)inst;
    (void)ctx;
    (void)w;
    InterlockedIncrement(&slow_started);
    Sleep(2);
    InterlockedIncrement(&slow_done);
}

static void tp_test(void)
{
    PTP_WORK slow;
    int i;
    InitializeCriticalSection(&tp_cs);
    tp_ev_simple = CreateEventA(NULL, TRUE, FALSE, NULL);
    tp_ev_queue = CreateEventA(NULL, TRUE, FALSE, NULL);

    tp_w = CreateThreadpoolWork(tp_work_cb, (PVOID)0x77, NULL);
    if (!tp_ev_simple || !tp_ev_queue || !tp_w) {
        die("thread pool setup failed, error %u", GetLastError());
    }

    run(tp_submitter, N, "thread pool submitters");
    WaitForThreadpoolWorkCallbacks(tp_w, FALSE);

    if (tp_work != TPW) {
        die("thread pool: %d of %d work callbacks ran before WaitForThreadpoolWorkCallbacks "
            "returned",
            tp_work, TPW);
    }

    if (tp_running) {
        die("thread pool: a work callback still runs after WaitForThreadpoolWorkCallbacks");
    }

    CloseThreadpoolWork(tp_w);

    if (WaitForSingleObject(tp_ev_simple, TMO) != WAIT_OBJECT_0) {
        die("thread pool: %d of %d simple callbacks ran", tp_simple, TPS);
    }

    if (WaitForSingleObject(tp_ev_queue, TMO) != WAIT_OBJECT_0) {
        die("thread pool: %d of %d QueueUserWorkItem callbacks ran", tp_queue, TPQ);
    }

    check();

    if (tp_nids > 64) {
        die("thread pool: %d threads ran %d callbacks (more than 64)", tp_nids, TPW + TPS + TPQ);
    }

    /* cancel: callbacks that have not started are dropped, none runs after the wait */
    slow = CreateThreadpoolWork(tp_slow_cb, NULL, NULL);
    if (!slow) {
        die("CreateThreadpoolWork error %u", GetLastError());
    }

    for (i = 0; i < 200; i++) {
        SubmitThreadpoolWork(slow);
    }
    WaitForThreadpoolWorkCallbacks(slow, TRUE);

    i = slow_done;
    if (slow_started != i) {
        die("thread pool: %d callbacks started but %d finished after a cancelling wait",
            slow_started, i);
    }

    Sleep(50);

    if (slow_started != i) {
        die("thread pool: a cancelled callback ran after WaitForThreadpoolWorkCallbacks(TRUE)");
    }

    CloseThreadpoolWork(slow);
    say("thread pool (%d work, %d simple, %d queued; %d threads; cancel ran %d of 200) ok", TPW,
        TPS, TPQ, tp_nids, i);
}

void entry(void)
{
    SYSTEM_INFO si;
    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    int i;
    PSLIST_ENTRY e;

    GetSystemInfo(&si);

    N = (int)si.dwNumberOfProcessors * 2;
    if (N < 4) {
        N = 4;
    }

    if (N > MAXT) {
        N = MAXT;
    }

    if (get_args() >= 1) {
        u64 v;

        if (!parse_num(g_argv[0], 1, &v) || v < 2 || v > MAXT) {
            die("usage: syncstress [2..24]");
        }

        N = (int)v;
    }

    pWaitOnAddress = (WaitOnAddressFn)GetProcAddress(k32, "WaitOnAddress");
    pWakeSingle = (WakeByAddressFn)GetProcAddress(k32, "WakeByAddressSingle");

    pWakeAll = (WakeByAddressFn)GetProcAddress(k32, "WakeByAddressAll");
    if (!pWaitOnAddress || !pWakeSingle || !pWakeAll) {
        die("WaitOnAddress functions not found");
    }

    say("%d threads on %u processors", N, si.dwNumberOfProcessors);

    InitializeCriticalSection(&csa);
    InitializeCriticalSectionAndSpinCount(&csb, 100);
    run(a_fn, N, "critical sections");

    if (a_count != N * KA || b_count != N * ((KA + 13) / 16)) {
        die("critical sections: counts %d / %d, expected %d / %d", a_count, b_count, N * KA,
            N * ((KA + 13) / 16));
    }

    if (csa.LockCount != -1 || csa.RecursionCount != 0 || csa.OwningThread != NULL) {
        die("free critical section: LockCount %d RecursionCount %d", csa.LockCount,
            csa.RecursionCount);
    }

    DeleteCriticalSection(&csa);
    DeleteCriticalSection(&csb);
    say("critical sections (%d x %d, nested, recursion, TryEnter) ok", N, KA);

    run(b_fn, N, "SRW lock");
    for (i = 0; i < N; i++) {
        if (i % 3 == 0) {
            s_nwriters++;
        }
    }

    if (s_x != s_nwriters * KB || s_y != s_x) {
        die("SRW: x %d y %d, expected %d", s_x, s_y, s_nwriters * KB);
    }

    say("SRW lock (%d writers, %d readers, x %d) ok", s_nwriters, N - s_nwriters, KB);

    InitializeCriticalSection(&qcs);
    InitializeConditionVariable(&notfull);
    InitializeConditionVariable(&notempty);
    c_queue(0);
    c_queue(1);
    InitializeConditionVariable(&bar_cv);
    run(c_barrier, N, "barrier");

    if (bar_gen != ROUNDS) {
        die("barrier: %d rounds, expected %d", bar_gen, ROUNDS);
    }

    say("condition variables (queue with CS and SRW, %d-round barrier) ok", ROUNDS);

    run(d_turn, N, "WaitOnAddress turns");

    if (turn != N * TURNS) {
        die("WaitOnAddress: turn %d, expected %d", turn, N * TURNS);
    }

    d_tokens();
    say("WaitOnAddress (%d turns, %d tokens with WakeByAddressSingle) ok", N * TURNS, TOKENS);

    run(e_fn, N, "init-once");

    if (once_calls != ONCES || once_calls2 != ONCES) {
        die("init-once: %d / %d initialisations, expected %d", once_calls, once_calls2, ONCES);
    }

    say("init-once (%d objects, %d threads) ok", ONCES, N);

    for (i = 0; i < NTLS; i++) {
        if ((tls[i] = TlsAlloc()) == TLS_OUT_OF_INDEXES) {
            die("TlsAlloc %d failed", i);
        }
    }

    if ((fls = FlsAlloc(fls_cb)) == FLS_OUT_OF_INDEXES) {
        die("FlsAlloc failed");
    }

    run(f_fn, N, "TLS");

    if (fls_calls != N || fls_bad) {
        die("FLS: %d destructor calls (%d with a wrong value), expected %d", fls_calls, fls_bad, N);
    }

    fls_after_monitors();
    for (i = 0; i < NTLS; i++) {
        TlsFree(tls[i]);
    }
    FlsFree(fls);
    say("TLS (%d slots), FLS destructors, last error ok", NTLS);

    InitializeSListHead(&slist);
    for (i = 0; i < NODES; i++) {
        InterlockedPushEntrySList(&slist, &nodes[i].e);
    }
    run(g_fn, N, "SList");

    if (QueryDepthSList(&slist) != NODES) {
        die("SList: depth %d, expected %d", QueryDepthSList(&slist), NODES);
    }

    for (i = 0, e = InterlockedFlushSList(&slist); e; e = e->Next) {
        i++;
    }

    if (i != NODES || QueryDepthSList(&slist) != 0) {
        die("SList: %d nodes after the run, expected %d", i, NODES);
    }

    say("SList (%d nodes, %d threads) ok", NODES, N);

    run(h_fn, N, "QueryPerformanceCounter");
    say("QueryPerformanceCounter order across threads ok");

    tp_test();
    pass();
}

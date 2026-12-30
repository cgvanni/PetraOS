/* threads.c - self-checking test of threads and synchronisation objects
   (kernel32 SYNC32_LIST): CreateThread/WaitForMultipleObjects/exit codes,
   Interlocked + critical sections, events, semaphores, mutexes, SRW locks and
   condition variables, TLS, CREATE_SUSPENDED, SwitchToThread/Sleep.

   Usage:   threads [nthreads]      default 2 x processors, clamped to 4..16
   Output:  threads: N threads on M processors
            threads: <what> ok              (one line per group a..i)
            threads: PASS                   (exit 0)  or  threads: FAIL <why> (exit 1)
   Every wait has a finite timeout; a lost wake-up is reported as FAIL. */
#define TEST_NAME "threads"
#include "ptest.h"

#define MAXT 16
#define TMO  20000 /* ms: generous for emulation */

static int N; /* worker threads per test */
static HANDLE h[MAXT + 2];
static volatile LONG g_err; /* first error from a worker wins */
static char g_msg[160];

static void werr(const char *f, int a, int b) /* error inside a worker */
{
    if (InterlockedCompareExchange(&g_err, 1, 0) == 0) {
        sfmt(g_msg, sizeof(g_msg), f, a, b);
    }
}

static void check(void)
{
    if (g_err) {
        die("%s", g_msg);
    }
}

static HANDLE start(LPTHREAD_START_ROUTINE fn, int arg, DWORD flags, DWORD *tid)
{
    HANDLE t = CreateThread(NULL, 0, fn, (void *)(INT_PTR)arg, flags, tid);
    if (!t) {
        die("CreateThread error %u", GetLastError());
    }

    return t;
}

static void wait1(HANDLE o, const char *what)
{
    DWORD r = WaitForSingleObject(o, TMO);
    if (r != WAIT_OBJECT_0) {
        die("%s: wait returned %x (timeout = lost wake-up?)", what, r);
    }
}

/* Start n threads of fn(0..n-1), wait for all, close the handles. */
static void run(LPTHREAD_START_ROUTINE fn, int n, const char *what)
{
    int i;
    DWORD r;
    for (i = 0; i < n; i++) {
        h[i] = start(fn, i, 0, NULL);
    }

    r = WaitForMultipleObjects((DWORD)n, h, TRUE, TMO);
    if (r >= (DWORD)n) {
        die("%s: WaitForMultipleObjects(all) returned %x", what, r);
    }

    for (i = 0; i < n; i++) {
        CloseHandle(h[i]);
    }
    check();
}

static void yield(int i) /* mix of the ways to give up the CPU */
{
    switch (i % 3) {
    case 0: SwitchToThread(); break;
    case 1: Sleep(0); break;
    default: YieldProcessor(); break;
    }
}

/* ---- (a) parameters, exit codes, thread ids ---- */
static volatile DWORD a_seen[MAXT], a_id[MAXT];
static DWORD WINAPI a_fn(void *p)
{
    int i = (int)(INT_PTR)p;
    a_id[i] = GetCurrentThreadId();
    Sleep((DWORD)(i % 3));
    a_seen[i] = (DWORD)i * 3 + 1;
    return 1000u + (DWORD)i * 7;
}

/* ---- (b) interlocked + critical section ---- */
#define K 2000
static volatile LONG b_atomic, b_plain, b_inside;
static CRITICAL_SECTION cs;
static DWORD WINAPI b_fn(void *p)
{
    int k;
    (void)p;
    for (k = 0; k < K; k++) {
        InterlockedIncrement(&b_atomic);

        if (k % 16 == 5 && TryEnterCriticalSection(&cs)) {
            /* got it without blocking */
        } else {
            EnterCriticalSection(&cs);
        }

        if (k % 64 == 7) {
            EnterCriticalSection(&cs); /* recursion */
        }

        if (b_inside++ != 0) {
            werr("critical section: two threads inside", 0, 0);
        }

        b_plain = b_plain + 1;

        if (k % 256 == 9) {
            yield(k); /* switch while holding */
        }

        b_inside--;

        if (k % 64 == 7) {
            LeaveCriticalSection(&cs);
        }

        LeaveCriticalSection(&cs);
    }
    return 0;
}

static HANDLE ev1, ev2;
static DWORD WINAPI b_holder(void *p) /* holds cs until ev2 */
{
    (void)p;
    EnterCriticalSection(&cs);
    SetEvent(ev1);

    if (WaitForSingleObject(ev2, TMO) != WAIT_OBJECT_0) {
        werr("cs holder: lost wake-up", 0, 0);
    }

    LeaveCriticalSection(&cs);
    return 0;
}

/* ---- (c) events ---- */
#define ROUNDS 300
static volatile LONG c_ball, c_ready, c_released;
static HANDLE evgo;
static DWORD WINAPI c_pong(void *p)
{
    int i;
    (void)p;
    for (i = 0; i < ROUNDS; i++) {
        if (WaitForSingleObject(ev1, TMO) != WAIT_OBJECT_0) {
            werr("ping-pong: lost wake-up in round %d", i, 0);
            break;
        }

        if (c_ball != 2 * i) {
            werr("ping-pong: round %d saw ball %d", i, c_ball);
        }

        c_ball = 2 * i + 1;
        SetEvent(ev2);
    }
    return 0;
}

static DWORD WINAPI c_waiter(void *p)
{
    (void)p;
    InterlockedIncrement(&c_ready);

    if (WaitForSingleObject(evgo, TMO) == WAIT_OBJECT_0) {
        InterlockedIncrement(&c_released);
    }

    return 0;
}

/* ---- (d) semaphore ---- */
static HANDLE sem;
static volatile LONG d_inside, d_max;
static DWORD WINAPI d_fn(void *p)
{
    int i;
    LONG n, m;
    (void)p;
    for (i = 0; i < 24; i++) {
        if (WaitForSingleObject(sem, TMO) != WAIT_OBJECT_0) {
            werr("semaphore: wait failed", 0, 0);
            break;
        }

        n = InterlockedIncrement(&d_inside);
        while ((m = d_max) < n && InterlockedCompareExchange(&d_max, n, m) != m) {
        }

        if (i % 12 == 0) {
            Sleep(1);
        } else {
            yield(i);
        }

        InterlockedDecrement(&d_inside);

        if (!ReleaseSemaphore(sem, 1, NULL)) {
            werr("ReleaseSemaphore failed, error %d", (int)GetLastError(), 0);
        }
    }
    return 0;
}

/* ---- (e) mutex ---- */
static HANDLE mtx;
static volatile LONG e_count, e_inside;
static DWORD WINAPI e_holder(void *p)
{
    (void)p;

    if (WaitForSingleObject(mtx, TMO) != WAIT_OBJECT_0) {
        werr("mutex holder: wait failed", 0, 0);
    }

    SetEvent(ev1);

    if (WaitForSingleObject(ev2, TMO) != WAIT_OBJECT_0) {
        werr("mutex holder: lost wake-up", 0, 0);
    }

    ReleaseMutex(mtx);
    return 0;
}

static DWORD WINAPI e_fn(void *p)
{
    int i;
    (void)p;
    for (i = 0; i < 200; i++) {
        if (WaitForSingleObject(mtx, TMO) != WAIT_OBJECT_0) {
            werr("mutex: wait failed", 0, 0);
            break;
        }

        if (e_inside++ != 0) {
            werr("mutex: two threads inside", 0, 0);
        }

        e_count = e_count + 1;

        if (i % 50 == 3) {
            yield(i);
        }

        e_inside--;

        if (!ReleaseMutex(mtx)) {
            werr("ReleaseMutex failed, error %d", (int)GetLastError(), 0);
        }
    }
    return 0;
}

/* ---- (f) bounded queue: SRW lock or critical section + condition variables ---- */
#define QCAP  8
#define ITEMS 500
static SRWLOCK srw;
static CONDITION_VARIABLE notfull, notempty;
static int f_usecs, f_nprod;
static LONG f_q[QCAP];
static int f_head, f_count;
static volatile LONG64 f_sum, f_got;

static void q_lock(void)
{
    if (f_usecs) {
        EnterCriticalSection(&cs);
    } else {
        AcquireSRWLockExclusive(&srw);
    }
}
static void q_unlock(void)
{
    if (f_usecs) {
        LeaveCriticalSection(&cs);
    } else {
        ReleaseSRWLockExclusive(&srw);
    }
}
static int q_sleep(CONDITION_VARIABLE *cv)
{
    BOOL ok = f_usecs ? SleepConditionVariableCS(cv, &cs, TMO)
                      : SleepConditionVariableSRW(cv, &srw, TMO, 0);
    if (!ok) {
        werr("SleepConditionVariable failed, error %d (lost wake-up?)", (int)GetLastError(), 0);
    }

    return ok;
}

static void q_put(LONG v)
{
    q_lock();
    while (f_count == QCAP) {
        if (!q_sleep(&notfull)) {
            break;
        }
    }
    f_q[(f_head + f_count) % QCAP] = v;

    if (f_count < QCAP) {
        f_count++;
    }

    q_unlock();
    WakeConditionVariable(&notempty);
}

static DWORD WINAPI f_prod(void *p)
{
    int i, id = (int)(INT_PTR)p;
    for (i = 1; i <= ITEMS && !g_err; i++) {
        q_put((id << 16) | i);
    }
    return 0;
}

static DWORD WINAPI f_cons(void *p)
{
    int last[MAXT] = {0};
    LONG v;
    (void)p;
    for (;;) {
        q_lock();
        while (f_count == 0) {
            if (!q_sleep(&notempty)) {
                q_unlock();
                return 1;
            }
        }
        v = f_q[f_head];
        f_head = (f_head + 1) % QCAP;
        f_count--;
        q_unlock();
        WakeConditionVariable(&notfull);

        if (v == 0) {
            return 0; /* sentinel */
        }

        if ((v & 0xFFFF) <= last[v >> 16]) {
            werr("queue: producer %d items out of order (%d)", v >> 16, v & 0xFFFF);
        }

        last[v >> 16] = v & 0xFFFF;
        InterlockedExchangeAdd64(&f_sum, v);
        InterlockedIncrement64(&f_got);
    }
}

static void f_run(int usecs)
{
    int i, np = N / 2 ? N / 2 : 1, nc = N - np ? N - np : 1;
    LONG64 want = 0;
    DWORD r;
    f_usecs = usecs;
    f_head = f_count = 0;
    f_sum = f_got = 0;
    for (i = 0; i < np; i++) {
        h[i] = start(f_prod, i, 0, NULL);
    }
    for (i = 0; i < nc; i++) {
        h[np + i] = start(f_cons, i, 0, NULL);
    }

    r = WaitForMultipleObjects((DWORD)np, h, TRUE, TMO);
    if (r >= (DWORD)np) {
        die("queue: producers did not finish (%x)", r);
    }

    for (i = 0; i < nc; i++) {
        q_put(0);
    }

    r = WaitForMultipleObjects((DWORD)nc, h + np, TRUE, TMO);
    if (r >= (DWORD)nc) {
        die("queue: consumers did not finish (%x)", r);
    }

    for (i = 0; i < np + nc; i++) {
        CloseHandle(h[i]);
    }
    check();
    for (i = 0; i < np; i++) {
        want += (LONG64)ITEMS * ((LONG64)i << 16) + ITEMS * (ITEMS + 1) / 2;
    }

    if (f_got != (LONG64)np * ITEMS || f_sum != want) {
        die("queue (%s): got %d items, checksum %D, expected %d / %D", usecs ? "CS" : "SRW",
            (int)f_got, (i64)f_sum, np * ITEMS, (i64)want);
    }
}

/* ---- (g) TLS ---- */
static DWORD slot;
static DWORD WINAPI g_fn(void *p)
{
    int i, id = (int)(INT_PTR)p;
    void *mine = (void *)(INT_PTR)(0x1001 * (id + 1));

    if (TlsGetValue(slot) != NULL) {
        werr("TLS: slot not NULL in new thread %d", id, 0);
    }

    if (!TlsSetValue(slot, mine)) {
        werr("TlsSetValue failed in thread %d", id, 0);
    }

    for (i = 0; i < 20; i++) {
        if (i % 7 == 6) {
            Sleep(1);
        } else {
            yield(i);
        }

        if (TlsGetValue(slot) != mine) {
            werr("TLS: thread %d lost its value after %d yields", id, i);
            break;
        }
    }
    return 0;
}

/* ---- (h) suspended thread ---- */
static volatile LONG h_ran;
static DWORD WINAPI h_fn(void *p)
{
    (void)p;
    h_ran = 1;
    return 77;
}

void entry(void)
{
    SYSTEM_INFO si;
    DWORD r, code, tid[MAXT], prev = 0;
    LONG lprev;
    int i, j;
    u64 t0;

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

        if (!parse_num(g_argv[0], 1, &v) || v < 1 || v > MAXT) {
            die("usage: threads [1..16]");
        }

        N = (int)v;
    }

    say("%d threads on %u processors", N, si.dwNumberOfProcessors);

    /* (a) */
    for (i = 0; i < N; i++) {
        h[i] = start(a_fn, i, 0, &tid[i]);
    }

    r = WaitForMultipleObjects((DWORD)N, h, TRUE, TMO);
    if (r >= (DWORD)N) {
        die("WaitForMultipleObjects(all) returned %x", r);
    }

    for (i = 0; i < N; i++) {
        if (!GetExitCodeThread(h[i], &code)) {
            die("GetExitCodeThread error %u", GetLastError());
        }

        if (code != 1000u + (DWORD)i * 7) {
            die("thread %d exit code %u, expected %u", i, code, 1000u + i * 7);
        }

        if (a_seen[i] != (DWORD)i * 3 + 1) {
            die("thread %d got the wrong parameter", i);
        }

        if (a_id[i] != tid[i] || a_id[i] == GetCurrentThreadId()) {
            die("thread %d: id %u, CreateThread said %u", i, a_id[i], tid[i]);
        }

        for (j = 0; j < i; j++) {
            if (a_id[j] == a_id[i]) {
                die("threads %d and %d have the same id", j, i);
            }
        }
        CloseHandle(h[i]);
    }
    say("create/wait-all/exit codes ok");

    /* (b) */
    InitializeCriticalSection(&cs);
    run(b_fn, N, "interlocked/cs");

    if (b_atomic != N * K) {
        die("InterlockedIncrement total %d, expected %d", b_atomic, N * K);
    }

    if (b_plain != N * K) {
        die("critical section total %d, expected %d (lost updates)", b_plain, N * K);
    }

    if (!TryEnterCriticalSection(&cs) || !TryEnterCriticalSection(&cs)) {
        die("TryEnterCriticalSection on a free/owned cs failed");
    }

    LeaveCriticalSection(&cs);
    LeaveCriticalSection(&cs);
    ev1 = CreateEventA(NULL, FALSE, FALSE, NULL);

    ev2 = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (!ev1 || !ev2) {
        die("CreateEventA error %u", GetLastError());
    }

    h[0] = start(b_holder, 0, 0, NULL);
    wait1(ev1, "cs holder start");

    if (TryEnterCriticalSection(&cs)) {
        die("TryEnterCriticalSection succeeded while another thread holds it");
    }

    SetEvent(ev2);
    wait1(h[0], "cs holder exit");
    CloseHandle(h[0]);

    if (!TryEnterCriticalSection(&cs)) {
        die("TryEnterCriticalSection failed after the holder left");
    }

    LeaveCriticalSection(&cs);
    check();
    say("interlocked + critical section (%d x %d, recursion, try) ok", N, K);

    /* (c) */
    h[0] = start(c_pong, 0, 0, NULL);
    for (i = 0; i < ROUNDS && !g_err; i++) {
        c_ball = 2 * i;
        SetEvent(ev1);
        wait1(ev2, "ping-pong");

        if (c_ball != 2 * i + 1) {
            die("ping-pong: round %d got %d back", i, c_ball);
        }
    }
    wait1(h[0], "ping-pong thread exit");
    CloseHandle(h[0]);

    if (WaitForSingleObject(ev1, 0) != WAIT_TIMEOUT) {
        die("auto-reset event still signalled after a wait");
    }

    evgo = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (!evgo) {
        die("CreateEventA(manual) error %u", GetLastError());
    }

    for (i = 0; i < N; i++) {
        h[i] = start(c_waiter, i, 0, NULL);
    }
    t0 = now_us();
    while (c_ready < N) {
        if (now_us() - t0 > TMO * 1000u) {
            die("waiters did not start");
        }

        Sleep(1);
    }
    Sleep(20);

    if (c_released != 0) {
        die("manual-reset event released a waiter before SetEvent");
    }

    SetEvent(evgo);

    r = WaitForMultipleObjects((DWORD)N, h, TRUE, TMO);
    if (r >= (DWORD)N) {
        die("manual-reset event: waiters not all released (%x)", r);
    }

    for (i = 0; i < N; i++) {
        CloseHandle(h[i]);
    }

    if (c_released != N) {
        die("manual-reset event released %d of %d waiters", c_released, N);
    }

    if (WaitForSingleObject(evgo, 0) != WAIT_OBJECT_0) {
        die("manual-reset event not signalled any more");
    }

    ResetEvent(evgo);

    if (WaitForSingleObject(evgo, 0) != WAIT_TIMEOUT) {
        die("ResetEvent did not reset");
    }

    say("events (auto-reset ping-pong x %d, manual-reset releases %d) ok", ROUNDS, N);

    /* (d) */
    sem = CreateSemaphoreA(NULL, 2, 2, NULL);
    if (!sem) {
        die("CreateSemaphoreA error %u", GetLastError());
    }

    run(d_fn, N, "semaphore");

    if (d_max > 2 || d_max < (N >= 2 ? 2 : 1)) {
        die("semaphore(2): max %d threads inside", d_max);
    }

    SetLastError(0);

    if (ReleaseSemaphore(sem, 1, &lprev) || GetLastError() != ERROR_TOO_MANY_POSTS) {
        die("ReleaseSemaphore above the maximum: not ERROR_TOO_MANY_POSTS (error %u)",
            GetLastError());
    }

    wait1(sem, "semaphore");

    if (!ReleaseSemaphore(sem, 1, &lprev) || lprev != 1) {
        die("ReleaseSemaphore previous count %d, expected 1", lprev);
    }

    say("semaphore (max %d inside) ok", d_max);

    /* (e) */
    mtx = CreateMutexA(NULL, FALSE, NULL);
    if (!mtx) {
        die("CreateMutexA error %u", GetLastError());
    }

    h[0] = start(e_holder, 0, 0, NULL);
    wait1(ev1, "mutex holder start");
    t0 = now_us();
    r = WaitForSingleObject(mtx, 100);
    t0 = now_us() - t0;

    if (r != WAIT_TIMEOUT) {
        die("mutex wait while held returned %x, expected WAIT_TIMEOUT", r);
    }

    if (t0 < 50000) {
        die("100 ms wait timed out after only %U us", t0);
    }

    SetLastError(0);

    if (ReleaseMutex(mtx) || GetLastError() != ERROR_NOT_OWNER) {
        die("ReleaseMutex by non-owner: not ERROR_NOT_OWNER (%u)", GetLastError());
    }

    SetEvent(ev2);
    wait1(mtx, "mutex after release");
    wait1(mtx, "mutex recursive");

    if (!ReleaseMutex(mtx) || !ReleaseMutex(mtx)) {
        die("ReleaseMutex of a recursively owned mutex failed");
    }

    if (ReleaseMutex(mtx)) {
        die("ReleaseMutex succeeded once too often");
    }

    wait1(h[0], "mutex holder exit");
    CloseHandle(h[0]);
    run(e_fn, N, "mutex");

    if (e_count != N * 200) {
        die("mutex-protected total %d, expected %d", e_count, N * 200);
    }

    say("mutex (timeout %U ms, recursion, %d x 200) ok", t0 / 1000, N);

    /* (f) */
    InitializeSRWLock(&srw);
    InitializeConditionVariable(&notfull);
    InitializeConditionVariable(&notempty);

    if (!TryAcquireSRWLockShared(&srw) || !TryAcquireSRWLockShared(&srw)) {
        die("TryAcquireSRWLockShared failed on a shared lock");
    }

    if (TryAcquireSRWLockExclusive(&srw)) {
        die("TryAcquireSRWLockExclusive succeeded while shared");
    }

    ReleaseSRWLockShared(&srw);
    ReleaseSRWLockShared(&srw);

    if (!TryAcquireSRWLockExclusive(&srw)) {
        die("TryAcquireSRWLockExclusive failed on a free lock");
    }

    ReleaseSRWLockExclusive(&srw);
    f_run(0);
    f_run(1);
    say("producer/consumer (SRW and CS + condition variables, %d x %d items) ok", N / 2 ? N / 2 : 1,
        ITEMS);

    /* (g) */
    slot = TlsAlloc();
    if (slot == TLS_OUT_OF_INDEXES) {
        die("TlsAlloc failed");
    }

    if (!TlsSetValue(slot, (void *)0x1234)) {
        die("TlsSetValue failed");
    }

    run(g_fn, N, "tls");

    if (TlsGetValue(slot) != (void *)0x1234) {
        die("TLS value of the main thread changed");
    }

    if (!TlsFree(slot)) {
        die("TlsFree failed");
    }

    slot = TlsAlloc();
    if (slot == TLS_OUT_OF_INDEXES) {
        die("TlsAlloc failed after TlsFree");
    }

    if (TlsGetValue(slot) != NULL) {
        die("re-allocated TLS slot not NULL");
    }

    TlsFree(slot);
    say("TLS ok");

    /* (h) */
    h[0] = start(h_fn, 0, CREATE_SUSPENDED, NULL);
    Sleep(50);

    if (h_ran) {
        die("CREATE_SUSPENDED thread ran before ResumeThread");
    }

    if (!GetExitCodeThread(h[0], &code) || code != STILL_ACTIVE) {
        die("suspended thread: exit code %u, expected STILL_ACTIVE", code);
    }

    if (!SetThreadPriority(h[0], THREAD_PRIORITY_BELOW_NORMAL) ||
        GetThreadPriority(h[0]) != THREAD_PRIORITY_BELOW_NORMAL) {
        die("Set/GetThreadPriority mismatch");
    }

    prev = ResumeThread(h[0]);
    if (prev != 1) {
        die("ResumeThread returned %u, expected 1", prev);
    }

    wait1(h[0], "resumed thread");

    if (!h_ran || !GetExitCodeThread(h[0], &code) || code != 77) {
        die("resumed thread did not run (code %u)", code);
    }

    CloseHandle(h[0]);
    say("CREATE_SUSPENDED + ResumeThread ok");

    /* (i) */
    for (i = 0; i < 3; i++) {
        SwitchToThread();
        Sleep(0);
        Sleep(1);
    }
    t0 = now_us();
    Sleep(30);

    t0 = now_us() - t0;
    if (t0 < 20000) {
        die("Sleep(30) returned after %U us", t0);
    }

    say("SwitchToThread/Sleep(0)/Sleep(1) ok, Sleep(30) took %U ms", t0 / 1000);
    pass();
}

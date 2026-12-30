/* schedtest.c - measures and checks the scheduler as a Windows program sees
   it: Sleep precision, the wake-up latency of a thread while every CPU is
   busy (equal and higher priority), strict thread priorities, thread
   affinity, how often busy threads change CPU, and the cost of creating a
   thread. Times come from QueryPerformanceCounter.

   Usage:   schedtest
   Output:  schedtest: N processors
            schedtest: <measurement>: ... us median ...   (one line per group)
            schedtest: PASS (exit 0)  or  schedtest: FAIL <why> (exit 1) */
#define TEST_NAME "schedtest"
#include "ptest.h"

#define MAXT 64
#define TMO  20000 /* ms: every wait is finite */

static int NCPU;
static int g_failed;
static volatile LONG g_stop;
static volatile LONG64 g_count[MAXT + 1];
static volatile LONG g_moves[MAXT + 1];
static HANDLE g_spin[MAXT + 1];

static void fail_check(const char *f, ...)
{
    va_list ap;
    va_start(ap, f);
    vline("FAIL ", f, ap);
    va_end(ap);
    g_failed = 1;
}

static HANDLE start(LPTHREAD_START_ROUTINE fn, int arg, DWORD flags)
{
    HANDLE t = CreateThread(NULL, 0, fn, (void *)(INT_PTR)arg, flags, NULL);
    if (!t) {
        die("CreateThread error %u", GetLastError());
    }

    return t;
}

static void sort(u64 *v, int n)
{
    for (int i = 1; i < n; i++) {
        for (int j = i; j > 0 && v[j - 1] > v[j]; j--) {
            u64 x = v[j];
            v[j] = v[j - 1];
            v[j - 1] = x;
        }
    }
}

/* Busy thread: counts loop rounds; every 2^18 TSC cycles it asks which CPU
   it runs on and counts the changes. */
static DWORD WINAPI spin_fn(void *p)
{
    int i = (int)(INT_PTR)p;
    DWORD cpu = GetCurrentProcessorNumber();
    u64 next = __rdtsc();
    while (!g_stop) {
        g_count[i]++;

        if (__rdtsc() >= next) {
            DWORD c = GetCurrentProcessorNumber();
            if (c != cpu) {
                g_moves[i]++;
                cpu = c;
            }

            next = __rdtsc() + (1u << 18);
        }
    }
    return 0;
}

/* n busy threads at priority prio (indexes first..first+n-1). */
static void spin_start(int first, int n, int prio)
{
    for (int i = first; i < first + n; i++) {
        g_count[i] = 0;
        g_moves[i] = 0;

        g_spin[i] = start(spin_fn, i, CREATE_SUSPENDED);
        if (!SetThreadPriority(g_spin[i], prio)) {
            die("SetThreadPriority(%d) failed", prio);
        }

        ResumeThread(g_spin[i]);
    }
}

static void spin_stop(int n)
{
    g_stop = 1;
    for (int i = 0; i < n; i++) {
        if (WaitForSingleObject(g_spin[i], TMO) != WAIT_OBJECT_0) {
            die("busy thread %d did not end", i);
        }

        CloseHandle(g_spin[i]);
    }
    g_stop = 0;
}

/* ---- wake-up latency: the time from SetEvent to the waiter running ---- */
#define ROUNDS 40
static HANDLE ev_go, ev_done;
static volatile u64 t_set;
static u64 lat[ROUNDS];

static DWORD WINAPI waiter_fn(void *p)
{
    (void)p;
    for (int i = 0; i < ROUNDS; i++) {
        if (WaitForSingleObject(ev_go, TMO) != WAIT_OBJECT_0) {
            return 1;
        }

        lat[i] = now_us() - t_set;
        SetEvent(ev_done);
    }
    return 0;
}

/* Median wake-up latency of a waiter at priority prio while NCPU busy
   threads of normal priority run. */
static u64 wake_latency(int prio, const char *what)
{
    HANDLE w;
    ev_go = CreateEventA(NULL, FALSE, FALSE, NULL);

    ev_done = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (!ev_go || !ev_done) {
        die("CreateEventA error %u", GetLastError());
    }

    spin_start(0, NCPU, THREAD_PRIORITY_NORMAL);

    w = start(waiter_fn, 0, CREATE_SUSPENDED);
    if (!SetThreadPriority(w, prio)) {
        die("SetThreadPriority(waiter) failed");
    }

    ResumeThread(w);
    Sleep(20);
    for (int i = 0; i < ROUNDS; i++) {
        Sleep(3); /* the busy threads run meanwhile */
        t_set = now_us();
        SetEvent(ev_go);

        if (WaitForSingleObject(ev_done, TMO) != WAIT_OBJECT_0) {
            die("%s: waiter lost a wake-up", what);
        }
    }

    if (WaitForSingleObject(w, TMO) != WAIT_OBJECT_0) {
        die("%s: waiter did not end", what);
    }

    CloseHandle(w);
    spin_stop(NCPU);
    CloseHandle(ev_go);
    CloseHandle(ev_done);
    sort(lat, ROUNDS);
    say("wake-up latency, %s waiter, %d busy threads: %U us median, %U us max", what, NCPU,
        lat[ROUNDS / 2], lat[ROUNDS - 1]);
    return lat[ROUNDS / 2];
}

/* ---- affinity ---- */
static volatile LONG aff_bad, aff_seen;
static DWORD WINAPI aff_fn(void *p)
{
    DWORD want = (DWORD)(INT_PTR)p;
    for (int i = 0; i < 40; i++) {
        u64 end = __rdtsc() + (1u << 20);
        while (__rdtsc() < end) {
        }

        if (GetCurrentProcessorNumber() != want) {
            InterlockedIncrement(&aff_bad);
        }

        InterlockedIncrement(&aff_seen);

        if (i % 4 == 1) {
            Sleep(1);
        } else if (i % 4 == 3) {
            SwitchToThread();
        }
    }
    return 0;
}

static DWORD WINAPI create_fn(void *p) { return (DWORD)(INT_PTR)p; }

static u64 sleep_median(DWORD ms, int n, u64 *mn, u64 *mx)
{
    u64 d[40];
    for (int i = 0; i < n; i++) {
        u64 t = now_us();
        Sleep(ms);
        d[i] = now_us() - t;
    }
    sort(d, n);
    *mn = d[0];
    *mx = d[n - 1];
    return d[n / 2];
}

void entry(void)
{
    SYSTEM_INFO si;
    u64 mn, mx, med, t0;
    GetSystemInfo(&si);

    NCPU = (int)si.dwNumberOfProcessors;
    if (NCPU < 1) {
        NCPU = 1;
    }

    if (NCPU > MAXT) {
        NCPU = MAXT;
    }

    say("%d processors", NCPU);

    /* (a) Sleep precision, idle machine */
    Sleep(1);
    med = sleep_median(1, 40, &mn, &mx);
    say("Sleep(1) x 40: %U us median, %U us min, %U us max", med, mn, mx);

    if (mn < 900) {
        fail_check("Sleep(1) returned after %U us", mn);
    }

    if (med > 2500) {
        fail_check("Sleep(1) median %U us, expected at most 2500 us", med);
    }

    med = sleep_median(5, 20, &mn, &mx);
    say("Sleep(5) x 20: %U us median, %U us min, %U us max", med, mn, mx);

    if (mn < 4900) {
        fail_check("Sleep(5) returned after %U us", mn);
    }

    if (med > 6500) {
        fail_check("Sleep(5) median %U us, expected at most 6500 us", med);
    }

    /* (b) wake-up latency while every CPU is busy */
    med = wake_latency(THREAD_PRIORITY_NORMAL, "normal-priority");
    if (med > 5000) {
        fail_check("normal-priority waiter: median wake-up latency %U us, expected at most 5000 us",
                   med);
    }

    med = wake_latency(THREAD_PRIORITY_HIGHEST, "highest-priority");
    if (med > 2000) {
        fail_check(
            "highest-priority waiter: median wake-up latency %U us, expected at most 2000 us", med);
    }

    /* (c) strict priorities: an idle-priority busy thread gets no CPU while
       NCPU normal ones are busy */
    {
        u64 sum = 0, low;
        HANDLE h = GetCurrentThread();
        spin_start(0, NCPU, THREAD_PRIORITY_NORMAL);
        spin_start(NCPU, 1, THREAD_PRIORITY_IDLE);
        Sleep(500);
        g_stop = 1;
        low = (u64)g_count[NCPU];
        for (int i = 0; i < NCPU; i++) {
            sum += (u64)g_count[i];
        }

        if (WaitForSingleObject(g_spin[NCPU], TMO) != WAIT_OBJECT_0) {
            die("idle-priority thread did not end");
        }

        CloseHandle(g_spin[NCPU]);
        spin_stop(NCPU);
        say("priority: idle-priority busy thread %U rounds, normal ones %U rounds on average", low,
            sum / (u64)NCPU);

        if (low * 4 > sum / (u64)NCPU) {
            fail_check("idle-priority thread ran %U rounds, normal ones %U on average", low,
                       sum / (u64)NCPU);
        }

        if (!SetThreadPriority(h, THREAD_PRIORITY_ABOVE_NORMAL) ||
            GetThreadPriority(h) != THREAD_PRIORITY_ABOVE_NORMAL) {
            fail_check("Set/GetThreadPriority on the current thread");
        }

        SetThreadPriority(h, THREAD_PRIORITY_NORMAL);
    }

    /* (d) affinity: a thread bound to CPU k runs only there, also while
       every CPU is busy; SetThreadAffinityMask returns the previous mask */
    {
        DWORD_PTR all = NCPU >= 64 ? ~(DWORD_PTR)0 : ((DWORD_PTR)1 << NCPU) - 1, prev;
        HANDLE me = GetCurrentThread();
        spin_start(0, NCPU, THREAD_PRIORITY_NORMAL);
        for (int k = 0; k < NCPU; k++) {
            HANDLE t = start(aff_fn, k, CREATE_SUSPENDED);

            prev = SetThreadAffinityMask(t, (DWORD_PTR)1 << k);
            if (prev != all) {
                fail_check("SetThreadAffinityMask returned %X, expected %X", (u64)prev, (u64)all);
            }

            prev = SetThreadAffinityMask(t, (DWORD_PTR)1 << k);
            if (prev != (DWORD_PTR)1 << k) {
                fail_check("SetThreadAffinityMask returned %X, expected %X", (u64)prev,
                           (u64)1 << k);
            }

            ResumeThread(t);

            if (WaitForSingleObject(t, TMO) != WAIT_OBJECT_0) {
                die("thread bound to CPU %d did not end", k);
            }

            CloseHandle(t);
        }
        spin_stop(NCPU);
        prev = SetThreadAffinityMask(me, (DWORD_PTR)1 << (NCPU - 1));
        Sleep(1);

        if (GetCurrentProcessorNumber() != (DWORD)(NCPU - 1)) {
            aff_bad++;
        }

        SetThreadAffinityMask(me, prev);
        say("affinity: %d of %d samples on the wrong CPU", aff_bad, aff_seen + 1);

        if (aff_bad) {
            fail_check("a thread bound to one CPU ran on another (%d times)", aff_bad);
        }
    }

    /* (e) NCPU + 1 busy threads for 1 s: how often a thread changes CPU */
    if (NCPU > 1) {
        LONG moves = 0;
        spin_start(0, NCPU + 1, THREAD_PRIORITY_NORMAL);
        Sleep(1000);
        for (int i = 0; i <= NCPU; i++) {
            moves += g_moves[i];
        }
        spin_stop(NCPU + 1);
        say("%d busy threads on %d CPUs for 1 s: %d CPU changes", NCPU + 1, NCPU, moves);

        if (moves > 10 * NCPU) {
            fail_check("%d CPU changes in 1 s, expected at most %d", moves, 10 * NCPU);
        }
    }

    /* (f) the cost of creating and ending a thread */
    t0 = now_us();
    for (int i = 0; i < 100; i++) {
        HANDLE t = start(create_fn, i, 0);

        DWORD code = 0;
        if (WaitForSingleObject(t, TMO) != WAIT_OBJECT_0 || !GetExitCodeThread(t, &code) ||
            code != (DWORD)i) {
            die("thread %d: wrong exit code %u", i, code);
        }

        CloseHandle(t);
    }
    say("CreateThread + exit + wait: %U us per thread (100 threads)", (now_us() - t0) / 100);

    if (g_failed) {
        ExitProcess(1);
    }

    pass();
}

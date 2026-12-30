/* win32_time.c -- kernel32.dll: time.
 */
#include "win32_int.h"

/* --------------------------------------------------------------- time */
static __declspec(align(4096)) union {
    UserTimePage t;
    u8 pad[PAGE_SIZE];
} s_time_page;
static int s_time_inited;

static int cpu_has_invariant_tsc(void)
{
    int r[4] = {0, 0, 0, 0};
    __cpuid(r, (int)0x80000000u);

    if ((u32)r[0] < 0x80000007u) {
        return 0;
    }

    __cpuid(r, (int)0x80000007u);
    return (r[3] & (1 << 8)) != 0;
}

/* Current UTC wall-clock time as a Windows FILETIME (100 ns ticks since 1601-01-01). */
u64 win32_filetime_now(void) { return (wall_unix_us() + 11644473600000000ull) * 10ull; }

int win32_map_time_page(void)
{
    if (!s_time_inited) {
        u32 flags = 0;
        u64 c1 = 0, mult = 0;
        u64 tsc_hz = cpu_tsc_hz();
        _mm_lfence();
        c1 = __rdtsc();
        u64 t1 = time_us();

        if (cpu_has_invariant_tsc() && cpu_tsc_synced() && tsc_hz >= 1000000ull) {
            /* 1000000ull << 40 fits in 60 bits (no u64 overflow) and gives < 3 ppb error at GHz
             * clocks. */
            mult = (1000000ull << 40) / tsc_hz;
            flags = 1;
        }

        u64 ft = win32_filetime_now();
        s_time_page.t.seq = 1;
        _WriteBarrier();
        s_time_page.t.flags = flags;
        s_time_page.t.tsc0 = c1;
        s_time_page.t.qpc0 = t1;
        s_time_page.t.qpc_freq = 1000000ull;
        s_time_page.t.tsc_mult = mult;
        s_time_page.t.wall_base_ft = ft - t1 * 10ull;
        _WriteBarrier();
        s_time_page.t.seq = 2;
        s_time_inited = 1;
    } else {
        u64 t = time_us();
        u64 ft = win32_filetime_now();
        u32 seq = s_time_page.t.seq;
        s_time_page.t.seq = seq + 1;
        _WriteBarrier();
        s_time_page.t.wall_base_ft = ft - t * 10ull;
        _WriteBarrier();
        s_time_page.t.seq = seq + 2;
    }

    return vm_map_phys(SHARED_TIME_VA, (u64)&s_time_page, 1, PTE_NX | VM_CACHE_WB);
}

/* Return the exact same QPC timestamp (1 MHz) that user-space QueryPerformanceCounter reads
   from s_time_page so kernel-provided QPC fields (e.g. DwmGetCompositionTimingInfo) never
   run ahead of ring-3 QPC(). */
u64 win32_qpc_now(void)
{
    if (s_time_inited && (s_time_page.t.flags & 1u)) {
        _mm_lfence();
        u64 now = __rdtsc();
        u64 tsc0 = s_time_page.t.tsc0;
        u64 dt = (now >= tsc0) ? (now - tsc0) : 0ull;
        u64 hi = 0;
        u64 lo = _umul128(dt, s_time_page.t.tsc_mult, &hi);
        return s_time_page.t.qpc0 + ((hi << 24) | (lo >> 40));
    }

    return time_us();
}

/* Fallback time query for CPUs without an invariant TSC: a[0] = 0 (QPC us), 1 (tick ms), 2
 * (filetime). */
u64 _PetraQueryTime(u64 *a)
{
    if (a[0] == 1) {
        return g_ticks * 1000 / HZ;
    }

    if (a[0] == 2) {
        return win32_filetime_now();
    }

    return time_us();
}

u64 _PetraTick64(u64 *a)
{
    (void)a;
    return g_ticks * 1000 / HZ;
}

u64 GetTickCount64(u64 *a) { return _PetraTick64(a); }

u64 Sleep(u64 *a)
{
    u32 ms = (u32)a[0];
    if (!ms) {
        sched_yield();
        return 0;
    }

    if (ms == INFINITE) {
        for (;;) {
            sched_block((void *)&g_ticks, ~0ull >> 1);
        }
    }

    /* Anchor to time_us() rather than g_ticks so a delayed tick on CPU 0 can
       never make Sleep(ms) return earlier than ms milliseconds. */
    u64 target_us = time_us() + (u64)ms * 1000ull;
    for (;;) {
        u64 now = time_us();
        if (now >= target_us) {
            break;
        }

        u64 rem_ticks = ((target_us - now) * HZ + 999999ull) / 1000000ull;
        if (rem_ticks < 1) {
            rem_ticks = 1;
        }

        sched_block((void *)&g_ticks, rem_ticks);
    }
    return 0;
}

/* GetLocalTime / GetSystemTime(SYSTEMTIME *): the RTC is taken as local time. */
u64 GetLocalTime(u64 *a)
{
    u32 y, mo, d, wd, s = rtc_seconds_today();
    rtc_date(&y, &mo, &d, &wd);
    u16 st[8] = {(u16)y,          (u16)mo,
                 (u16)wd,         (u16)d,
                 (u16)(s / 3600), (u16)(s / 60 % 60),
                 (u16)(s % 60),   (u16)(time_us() / 1000 % 1000)};
    return uput(a[0], st, sizeof st) ? 0 : fail(ERROR_NOACCESS);
}

u64 GetSystemTimes(u64 *a)
{
    u64 scale = 10000000ull / HZ;
    u64 idle = g_idle_ticks * scale;
    u64 kern = g_ticks * scale;
    u64 user = 0;

    if (a[0] && !uput(a[0], &idle, 8)) {
        return fail(ERROR_NOACCESS);
    }

    if (a[1] && !uput(a[1], &kern, 8)) {
        return fail(ERROR_NOACCESS);
    }

    if (a[2] && !uput(a[2], &user, 8)) {
        return fail(ERROR_NOACCESS);
    }

    return 1;
}

/* GetSystemTimeAdjustment(&dwTimeAdjustment, &dwTimeIncrement, &bTimeAdjustmentDisabled). */
u64 GetSystemTimeAdjustment(u64 *a)
{
    u32 inc = 10000000u / HZ; /* 100-ns units per scheduler tick */
    u32 disabled = 1;

    if (!a[0] || !a[1] || !a[2]) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (!uput(a[0], &inc, 4) || !uput(a[1], &inc, 4) || !uput(a[2], &disabled, 4)) {
        return fail(ERROR_NOACCESS);
    }

    return 1;
}

u64 GetProcessHeaps(u64 *a) /* (NumberOfHeaps, ProcessHeaps) */
{
    u32 n = (u32)a[0];
    if (n > 0) {
        if (!a[1] || !uok(a[1], 8, 1)) {
            return fail(ERROR_NOACCESS);
        }

        *(u64 *)a[1] = HEAP_BASE;
    }

    return 1;
}

u64 SetProcessShutdownParameters(u64 *a) /* Pale Moon */
{
    (void)a;
    return 1;
}

/* On 64-bit Windows DEP is permanently enabled; SetProcessDEPPolicy fails with ERROR_NOT_SUPPORTED.
 */
u64 SetProcessDEPPolicy(u64 *a)
{
    (void)a;
    return fail(ERROR_NOT_SUPPORTED);
}

u64 GetProcessDEPPolicy(u64 *a)
{
    u32 flags = PROCESS_DEP_ENABLE, perm = 1;
    if (a[1] && !uput(a[1], &flags, 4)) {
        return fail(ERROR_NOACCESS);
    }

    if (a[2] && !uput(a[2], &perm, 4)) {
        return fail(ERROR_NOACCESS);
    }

    return 1;
}

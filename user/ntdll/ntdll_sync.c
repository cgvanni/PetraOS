/* ntdll_sync.c -- critical sections, SRW locks, condition variables, InitOnce, SLists in user mode.
 */
#include "ntdll_int.h"

/* --------------------------------------------------- User-mode Synchronization */
/* Kernel WaitOnAddress / WakeByAddress* fallbacks live in kernel32 (sync32.c).
   User-mode WaitOnAddress / WakeByAddress* implement a cache-line-padded Dekker
   waiter table + short user-mode spin so uncontended/micro-task wakes avoid the
   kernel syscall & BKL entirely with zero lost wakeups. */
typedef BOOL(WINAPI *PFN_WaitOnAddress)(volatile VOID *, PVOID, SIZE_T, DWORD);
typedef VOID(WINAPI *PFN_WakeByAddress)(PVOID);

extern IMAGE_DOS_HEADER __ImageBase;

#define PEB_TO_STARTUP 0x3800u /* INFO_STARTUP - INFO_PEB (kernel/core/pe.h) */

typedef struct _PETRA_USER_STARTUP_HDR {
    ULONG64 exe_entry;
    ULONG64 exit_thunk;
    ULONG64 image_base;
    ULONG64 ndlls;
    struct {
        ULONG64 entry, base;
    } dll[256];
} PETRA_USER_STARTUP_HDR;

static volatile LONG g_woa_init = 0;
static volatile LONG g_woa_can_skip = 0;
static PFN_WaitOnAddress g_pKWaitOnAddress = NULL;
static PFN_WakeByAddress g_pKWakeByAddressSingle = NULL;
static PFN_WakeByAddress g_pKWakeByAddressAll = NULL;

#define WOA_BUCKETS 256u
typedef struct __declspec(align(64)) _WOA_BUCKET {
    volatile LONG waiters;
    LONG pad[15];
} WOA_BUCKET;
static WOA_BUCKET g_woa_buckets[WOA_BUCKETS];

static __forceinline UINT woa_hash(const volatile VOID *addr)
{
    return (UINT)(((ULONG64)(ULONG_PTR)addr * 0x9E3779B97F4A7C15ULL) >> 56);
}

static __forceinline ULONG64 woa_load(const volatile VOID *addr, SIZE_T sz)
{
    if (sz == 4) {
        return *(const volatile ULONG *)addr;
    }

    if (sz == 8) {
        return *(const volatile ULONG64 *)addr;
    }

    if (sz == 1) {
        return *(const volatile UCHAR *)addr;
    }

    return *(const volatile USHORT *)addr;
}

/* Returns 1 iff ntdll.dll was loaded at process startup (listed in INFO_STARTUP
   before any user code ran), guaranteeing no thread can be blocked in the
   kernel-route _PetraKernelWaitOnAddress without incrementing g_woa_buckets. */
static int ntdll_loaded_at_startup(void)
{
    ULONG64 peb = __readgsqword(TEB_OFF_PEB);
    if (!peb) {
        return 0;
    }

    const PETRA_USER_STARTUP_HDR *us = (const PETRA_USER_STARTUP_HDR *)(peb + PEB_TO_STARTUP);

    ULONG64 n = us->ndlls;
    if (n > 256ULL) {
        return 0;
    }

    ULONG64 self = (ULONG64)(ULONG_PTR)&__ImageBase;
    for (ULONG64 i = 0; i < n; i++) {
        if (us->dll[i].base == self) {
            return 1;
        }
    }
    return 0;
}

static void ensure_woa_procs(void)
{
    if (g_woa_init) {
        return;
    }

    DWORD saved = nt_get_last_error();

    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    if (k32) {
        g_pKWaitOnAddress = (PFN_WaitOnAddress)GetProcAddress(k32, "_PetraKernelWaitOnAddress");
        g_pKWakeByAddressSingle =
            (PFN_WakeByAddress)GetProcAddress(k32, "_PetraKernelWakeByAddressSingle");
        g_pKWakeByAddressAll =
            (PFN_WakeByAddress)GetProcAddress(k32, "_PetraKernelWakeByAddressAll");
    }

    if (ntdll_loaded_at_startup()) {
        _InterlockedExchange(&g_woa_can_skip, 1);
    }

    _InterlockedExchange(&g_woa_init, 1);
    nt_set_last_error(saved);
}

BOOL WINAPI WaitOnAddress(volatile VOID *Address, PVOID CompareAddress, SIZE_T AddressSize,
                          DWORD dwMilliseconds)
{
    if (!Address || !CompareAddress ||
        (AddressSize != 1 && AddressSize != 2 && AddressSize != 4 && AddressSize != 8)) {
        if (!g_woa_init) {
            ensure_woa_procs();
        }

        return g_pKWaitOnAddress
                   ? g_pKWaitOnAddress(Address, CompareAddress, AddressSize, dwMilliseconds)
                   : FALSE;
    }

    ULONG64 cmp_val = woa_load(CompareAddress, AddressSize);
    if (woa_load(Address, AddressSize) != cmp_val) {
        return TRUE;
    }

    if (dwMilliseconds == 0) {
        nt_set_last_error(ERROR_TIMEOUT);
        return FALSE;
    }

    /* Short user-space spin (~300 ns) catches immediate lock handoffs without
       burning CPU on threads that are about to park in a work-stealing pool. */
    for (int i = 0; i < 16; i++) {
        _mm_pause();

        if (woa_load(Address, AddressSize) != cmp_val) {
            return TRUE;
        }
    }

    if (!g_woa_init) {
        ensure_woa_procs();
    }

    if (!g_pKWaitOnAddress) {
        return FALSE;
    }

    volatile LONG *wc = &g_woa_buckets[woa_hash(Address)].waiters;
    _InterlockedIncrement(wc); /* full seq_cst barrier before re-checking *Address */

    if (woa_load(Address, AddressSize) != cmp_val) {
        _InterlockedDecrement(wc);
        return TRUE;
    }

    BOOL ok = g_pKWaitOnAddress(Address, &cmp_val, AddressSize, dwMilliseconds);
    _InterlockedDecrement(wc); /* preserves TEB LastError */
    return ok;
}

VOID WINAPI WakeByAddressSingle(PVOID Address)
{
    if (!Address) {
        return;
    }

    if (!g_woa_init) {
        ensure_woa_procs();
    }

    _mm_mfence(); /* order caller's store to *Address before loading waiters */

    if (g_woa_can_skip && g_woa_buckets[woa_hash(Address)].waiters == 0) {
        return;
    }

    if (g_pKWakeByAddressSingle) {
        g_pKWakeByAddressSingle(Address);
    }
}

VOID WINAPI WakeByAddressAll(PVOID Address)
{
    if (!Address) {
        return;
    }

    if (!g_woa_init) {
        ensure_woa_procs();
    }

    _mm_mfence();

    if (g_woa_can_skip && g_woa_buckets[woa_hash(Address)].waiters == 0) {
        return;
    }

    if (g_pKWakeByAddressAll) {
        g_pKWakeByAddressAll(Address);
    }
}

static __forceinline BOOL woa_wait(volatile VOID *addr, PVOID cmp, SIZE_T sz, DWORD ms)
{
    return WaitOnAddress(addr, cmp, sz, ms);
}

/* Internal sync primitives (CS/SRW/CV/InitOnce) live exclusively in ntdll, so
   their waiters always pass through ntdll's WaitOnAddress and update g_woa_buckets. */
static __forceinline void woa_wake_single(PVOID addr)
{
    if (!addr) {
        return;
    }

    _mm_mfence();

    if (g_woa_buckets[woa_hash(addr)].waiters == 0) {
        return;
    }

    if (!g_woa_init) {
        ensure_woa_procs();
    }

    if (g_pKWakeByAddressSingle) {
        g_pKWakeByAddressSingle(addr);
    }
}

static __forceinline void woa_wake_all(PVOID addr)
{
    if (!addr) {
        return;
    }

    _mm_mfence();

    if (g_woa_buckets[woa_hash(addr)].waiters == 0) {
        return;
    }

    if (!g_woa_init) {
        ensure_woa_procs();
    }

    if (g_pKWakeByAddressAll) {
        g_pKWakeByAddressAll(addr);
    }
}

/* ---- Critical Sections ----
   3-state futex protocol on LockCount:
     -1 = unlocked
      0 = locked, uncontended
      1 = locked, possibly has waiters (owner must call WakeByAddressSingle on leave)
   OwningThread and RecursionCount are only written by the owning thread. */

VOID WINAPI InitializeCriticalSection(LPCRITICAL_SECTION cs)
{
    if (!cs) {
        return;
    }

    cs->DebugInfo = NULL;
    cs->LockCount = -1;
    cs->RecursionCount = 0;
    cs->OwningThread = NULL;
    cs->LockSemaphore = NULL;
    cs->SpinCount = 0;
}

BOOL WINAPI InitializeCriticalSectionAndSpinCount(LPCRITICAL_SECTION cs, DWORD dwSpinCount)
{
    if (!cs) {
        nt_set_last_error(ERROR_NOACCESS);
        return FALSE;
    }

    cs->DebugInfo = NULL;
    cs->LockCount = -1;
    cs->RecursionCount = 0;
    cs->OwningThread = NULL;
    cs->LockSemaphore = NULL;
    cs->SpinCount = (ULONG_PTR)(dwSpinCount & ~(DWORD)RTL_CRITICAL_SECTION_ALL_FLAG_BITS);
    return TRUE;
}

BOOL WINAPI InitializeCriticalSectionEx(LPCRITICAL_SECTION cs, DWORD dwSpinCount, DWORD Flags)
{
    if (Flags & ~(DWORD)RTL_CRITICAL_SECTION_ALL_FLAG_BITS) {
        nt_set_last_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    return InitializeCriticalSectionAndSpinCount(cs, dwSpinCount);
}

DWORD WINAPI SetCriticalSectionSpinCount(LPCRITICAL_SECTION cs, DWORD dwSpinCount)
{
    if (!cs) {
        nt_set_last_error(ERROR_NOACCESS);
        return 0;
    }

    DWORD prev = (DWORD)(cs->SpinCount & ~(DWORD)RTL_CRITICAL_SECTION_ALL_FLAG_BITS);
    cs->SpinCount = (ULONG_PTR)(dwSpinCount & ~(DWORD)RTL_CRITICAL_SECTION_ALL_FLAG_BITS);
    return prev;
}

VOID WINAPI DeleteCriticalSection(LPCRITICAL_SECTION cs)
{
    if (!cs) {
        return;
    }

    cs->DebugInfo = NULL;
    cs->LockCount = -1;
    cs->RecursionCount = 0;
    cs->OwningThread = NULL;
    cs->LockSemaphore = NULL;
    woa_wake_all(&cs->LockCount);
}

VOID WINAPI EnterCriticalSection(LPCRITICAL_SECTION cs)
{
    if (!cs) {
        return;
    }

    HANDLE me = (HANDLE)(ULONG_PTR)__readgsdword(TEB_OFF_TID);
    if (cs->OwningThread == me) {
        cs->RecursionCount++;
        return;
    }

    if (_InterlockedCompareExchange(&cs->LockCount, 0, -1) == -1) {
        cs->OwningThread = me;
        cs->RecursionCount = 1;
        return;
    }

    ULONG_PTR spin = (cs->SpinCount & ~(DWORD)RTL_CRITICAL_SECTION_ALL_FLAG_BITS);
    if (!spin) {
        spin = 200;
    }

    for (ULONG_PTR i = 0; i < spin; i++) {
        if (cs->LockCount == -1 && _InterlockedCompareExchange(&cs->LockCount, 0, -1) == -1) {
            cs->OwningThread = me;
            cs->RecursionCount = 1;
            return;
        }

        _mm_pause();
    }
    for (;;) {
        LONG c = cs->LockCount;
        if (c == -1) {
            if (_InterlockedCompareExchange(&cs->LockCount, 1, -1) == -1) {
                cs->OwningThread = me;
                cs->RecursionCount = 1;
                return;
            }

            continue;
        }

        if (c == 0) {
            if (_InterlockedCompareExchange(&cs->LockCount, 1, 0) != 0) {
                continue;
            }
        }

        LONG expected = 1;
        woa_wait(&cs->LockCount, &expected, sizeof(LONG), INFINITE);
    }
}

BOOL WINAPI TryEnterCriticalSection(LPCRITICAL_SECTION cs)
{
    if (!cs) {
        return FALSE;
    }

    HANDLE me = (HANDLE)(ULONG_PTR)__readgsdword(TEB_OFF_TID);
    if (cs->OwningThread == me) {
        cs->RecursionCount++;
        return TRUE;
    }

    if (_InterlockedCompareExchange(&cs->LockCount, 0, -1) == -1) {
        cs->OwningThread = me;
        cs->RecursionCount = 1;
        return TRUE;
    }

    return FALSE;
}

VOID WINAPI LeaveCriticalSection(LPCRITICAL_SECTION cs)
{
    if (!cs) {
        return;
    }

    HANDLE me = (HANDLE)(ULONG_PTR)__readgsdword(TEB_OFF_TID);
    if (cs->OwningThread != me) {
        return;
    }

    if (--cs->RecursionCount > 0) {
        return;
    }

    cs->OwningThread = NULL;

    if (_InterlockedExchange(&cs->LockCount, -1) == 1) {
        woa_wake_single(&cs->LockCount);
    }
}

/* ---- SRW Locks ----
   64-bit word layout:
     bit 0      : SRW_EXCL (held exclusive)
     bit 1      : SRW_WAIT (one or more waiters sleeping)
     bits 2..31 : active shared readers (30-bit count)
     bits 32..62: waiting exclusive writers (31-bit count) */

#define SRW_EXCL    1ULL
#define SRW_WAIT    2ULL
#define SRW_SH_ONE  4ULL
#define SRW_SH_MASK 0xFFFFFFFCULL
#define SRW_WW_ONE  (1ULL << 32)
#define SRW_WW_MASK 0xFFFFFFFF00000000ULL

VOID WINAPI InitializeSRWLock(PSRWLOCK srw)
{
    if (srw) {
        srw->Ptr = NULL;
    }
}

VOID WINAPI AcquireSRWLockExclusive(PSRWLOCK srw)
{
    if (!srw) {
        return;
    }

    volatile LONG64 *pw = (volatile LONG64 *)&srw->Ptr;
    if (_InterlockedCompareExchange64(pw, (LONG64)SRW_EXCL, 0) == 0) {
        return;
    }

    for (int i = 0; i < 100; i++) {
        ULONG64 w = (ULONG64)*pw;
        if (!(w & (SRW_EXCL | SRW_SH_MASK))) {
            if ((ULONG64)_InterlockedCompareExchange64(pw, (LONG64)(w | SRW_EXCL), (LONG64)w) ==
                w) {
                return;
            }
        }

        _mm_pause();
    }
    _InterlockedExchangeAdd64(pw, (LONG64)SRW_WW_ONE);
    for (;;) {
        ULONG64 w = (ULONG64)*pw;
        if (!(w & (SRW_EXCL | SRW_SH_MASK))) {
            ULONG64 nw = (w - SRW_WW_ONE) | SRW_EXCL;
            if ((ULONG64)_InterlockedCompareExchange64(pw, (LONG64)nw, (LONG64)w) == w) {
                return;
            }

            continue;
        }

        if (!(w & SRW_WAIT)) {
            if ((ULONG64)_InterlockedCompareExchange64(pw, (LONG64)(w | SRW_WAIT), (LONG64)w) !=
                w) {
                continue;
            }

            w |= SRW_WAIT;
        }

        woa_wait(pw, &w, sizeof(ULONG64), INFINITE);
    }
}

BOOLEAN WINAPI TryAcquireSRWLockExclusive(PSRWLOCK srw)
{
    if (!srw) {
        return FALSE;
    }

    volatile LONG64 *pw = (volatile LONG64 *)&srw->Ptr;
    for (;;) {
        ULONG64 w = (ULONG64)*pw;
        if (w & (SRW_EXCL | SRW_SH_MASK)) {
            return FALSE;
        }

        if ((ULONG64)_InterlockedCompareExchange64(pw, (LONG64)(w | SRW_EXCL), (LONG64)w) == w) {
            return TRUE;
        }
    }
}

VOID WINAPI ReleaseSRWLockExclusive(PSRWLOCK srw)
{
    if (!srw) {
        return;
    }

    volatile LONG64 *pw = (volatile LONG64 *)&srw->Ptr;
    if (_InterlockedCompareExchange64(pw, 0, (LONG64)SRW_EXCL) == (LONG64)SRW_EXCL) {
        return;
    }

    for (;;) {
        ULONG64 w = (ULONG64)*pw;
        if (!(w & SRW_EXCL)) {
            return;
        }

        ULONG64 nw = w & ~(SRW_EXCL | SRW_WAIT);
        if ((ULONG64)_InterlockedCompareExchange64(pw, (LONG64)nw, (LONG64)w) == w) {
            if (w & SRW_WAIT) {
                woa_wake_all((PVOID)pw);
            }

            return;
        }
    }
}

VOID WINAPI AcquireSRWLockShared(PSRWLOCK srw)
{
    if (!srw) {
        return;
    }

    volatile LONG64 *pw = (volatile LONG64 *)&srw->Ptr;
    for (int spin = 0;; spin++) {
        ULONG64 w = (ULONG64)*pw;
        if (!(w & (SRW_EXCL | SRW_WW_MASK))) {
            if ((ULONG64)_InterlockedCompareExchange64(pw, (LONG64)(w + SRW_SH_ONE), (LONG64)w) ==
                w) {
                return;
            }

            continue;
        }

        if (spin < 100) {
            _mm_pause();
            continue;
        }

        if (!(w & SRW_WAIT)) {
            if ((ULONG64)_InterlockedCompareExchange64(pw, (LONG64)(w | SRW_WAIT), (LONG64)w) !=
                w) {
                continue;
            }

            w |= SRW_WAIT;
        }

        woa_wait(pw, &w, sizeof(ULONG64), INFINITE);
    }
}

BOOLEAN WINAPI TryAcquireSRWLockShared(PSRWLOCK srw)
{
    if (!srw) {
        return FALSE;
    }

    volatile LONG64 *pw = (volatile LONG64 *)&srw->Ptr;
    for (;;) {
        ULONG64 w = (ULONG64)*pw;
        if (w & (SRW_EXCL | SRW_WW_MASK)) {
            return FALSE;
        }

        if ((ULONG64)_InterlockedCompareExchange64(pw, (LONG64)(w + SRW_SH_ONE), (LONG64)w) == w) {
            return TRUE;
        }
    }
}

VOID WINAPI ReleaseSRWLockShared(PSRWLOCK srw)
{
    if (!srw) {
        return;
    }

    volatile LONG64 *pw = (volatile LONG64 *)&srw->Ptr;
    for (;;) {
        ULONG64 w = (ULONG64)*pw;
        if (!(w & SRW_SH_MASK)) {
            return;
        }

        ULONG64 nw = w - SRW_SH_ONE;
        int wake = 0;

        if (!(nw & SRW_SH_MASK) && (w & SRW_WAIT)) {
            nw &= ~SRW_WAIT;
            wake = 1;
        }

        if ((ULONG64)_InterlockedCompareExchange64(pw, (LONG64)nw, (LONG64)w) == w) {
            if (wake) {
                woa_wake_all((PVOID)pw);
            }

            return;
        }
    }
}

/* ---- Condition Variables ----
   64-bit word layout:
     low  32 bits: sequence counter (bumped by Wake/WakeAll; WaitOnAddress waits on this 4-byte
   word) high 32 bits: active waiter count (fast-path Wake returns immediately when 0) */

VOID WINAPI InitializeConditionVariable(PCONDITION_VARIABLE cv)
{
    if (cv) {
        cv->Ptr = NULL;
    }
}

VOID WINAPI WakeConditionVariable(PCONDITION_VARIABLE cv)
{
    if (!cv) {
        return;
    }

    volatile LONG64 *pw = (volatile LONG64 *)&cv->Ptr;

    ULONG64 cur = (ULONG64)*pw;
    if ((cur >> 32) == 0) {
        return;
    }

    for (;;) {
        if ((cur >> 32) == 0) {
            return;
        }

        ULONG64 nxt = (cur & 0xFFFFFFFF00000000ULL) | ((cur + 1ULL) & 0xFFFFFFFFULL);

        ULONG64 prev = (ULONG64)_InterlockedCompareExchange64(pw, (LONG64)nxt, (LONG64)cur);
        if (prev == cur) {
            break;
        }

        cur = prev;
    }
    woa_wake_single((PVOID)pw);
}

VOID WINAPI WakeAllConditionVariable(PCONDITION_VARIABLE cv)
{
    if (!cv) {
        return;
    }

    volatile LONG64 *pw = (volatile LONG64 *)&cv->Ptr;

    ULONG64 cur = (ULONG64)*pw;
    if ((cur >> 32) == 0) {
        return;
    }

    for (;;) {
        if ((cur >> 32) == 0) {
            return;
        }

        ULONG64 nxt = (cur & 0xFFFFFFFF00000000ULL) | ((cur + 1ULL) & 0xFFFFFFFFULL);

        ULONG64 prev = (ULONG64)_InterlockedCompareExchange64(pw, (LONG64)nxt, (LONG64)cur);
        if (prev == cur) {
            break;
        }

        cur = prev;
    }
    woa_wake_all((PVOID)pw);
}

static BOOL cv_wait_seq(PCONDITION_VARIABLE cv, DWORD seq0, DWORD dwMilliseconds)
{
    volatile LONG *pseq = (volatile LONG *)&cv->Ptr;
    DWORD rem = dwMilliseconds;
    ULONG64 t0 = (dwMilliseconds != INFINITE && dwMilliseconds != 0) ? nt_read_qpc_us(NULL) : 0ULL;
    for (;;) {
        if ((DWORD)*pseq != seq0) {
            return TRUE;
        }

        if (dwMilliseconds == 0) {
            nt_set_last_error(ERROR_TIMEOUT);
            return FALSE;
        }

        if (woa_wait(pseq, &seq0, sizeof(DWORD), rem)) {
            if ((DWORD)*pseq != seq0) {
                return TRUE;
            }
        } else if (nt_get_last_error() == ERROR_TIMEOUT) {
            return FALSE;
        }

        if (dwMilliseconds != INFINITE) {
            ULONG64 elapsed_ms = (nt_read_qpc_us(NULL) - t0) / 1000ULL;
            if (elapsed_ms >= dwMilliseconds) {
                nt_set_last_error(ERROR_TIMEOUT);
                return FALSE;
            }

            rem = dwMilliseconds - (DWORD)elapsed_ms;
        }
    }
}

BOOL WINAPI SleepConditionVariableCS(PCONDITION_VARIABLE cv, PCRITICAL_SECTION cs,
                                     DWORD dwMilliseconds)
{
    if (!cv || !cs) {
        nt_set_last_error(ERROR_NOACCESS);
        return FALSE;
    }

    HANDLE me = (HANDLE)(ULONG_PTR)__readgsdword(TEB_OFF_TID);
    if (cs->OwningThread != me) {
        nt_set_last_error(ERROR_NOT_OWNER);
        return FALSE;
    }

    volatile LONG64 *pw = (volatile LONG64 *)&cv->Ptr;
    ULONG64 snap = (ULONG64)_InterlockedExchangeAdd64(pw, 1LL << 32);
    DWORD seq0 = (DWORD)snap;

    LONG rec = cs->RecursionCount;
    cs->RecursionCount = 1;
    LeaveCriticalSection(cs);

    BOOL ok = cv_wait_seq(cv, seq0, dwMilliseconds);
    DWORD err = ok ? 0 : nt_get_last_error();

    _InterlockedExchangeAdd64(pw, -(1LL << 32));
    EnterCriticalSection(cs);
    cs->RecursionCount = rec;

    if (!ok) {
        nt_set_last_error(err);
    }

    return ok;
}

BOOL WINAPI SleepConditionVariableSRW(PCONDITION_VARIABLE cv, PSRWLOCK srw, DWORD dwMilliseconds,
                                      ULONG Flags)
{
    if (!cv || !srw) {
        nt_set_last_error(ERROR_NOACCESS);
        return FALSE;
    }

    if (Flags & ~(ULONG)CONDITION_VARIABLE_LOCKMODE_SHARED) {
        nt_set_last_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    int shared = (Flags & CONDITION_VARIABLE_LOCKMODE_SHARED) != 0;

    volatile LONG64 *pw = (volatile LONG64 *)&cv->Ptr;
    ULONG64 snap = (ULONG64)_InterlockedExchangeAdd64(pw, 1LL << 32);
    DWORD seq0 = (DWORD)snap;

    if (shared) {
        ReleaseSRWLockShared(srw);
    } else {
        ReleaseSRWLockExclusive(srw);
    }

    BOOL ok = cv_wait_seq(cv, seq0, dwMilliseconds);
    DWORD err = ok ? 0 : nt_get_last_error();

    _InterlockedExchangeAdd64(pw, -(1LL << 32));

    if (shared) {
        AcquireSRWLockShared(srw);
    } else {
        AcquireSRWLockExclusive(srw);
    }

    if (!ok) {
        nt_set_last_error(err);
    }

    return ok;
}

/* ---- InitOnce ----
   Low 2 bits: 0 = uninit, 1 = in progress (no waiters), 3 = in progress (waiters), 2 = done. */
#define IO_STATE_MASK ((1ULL << INIT_ONCE_CTX_RESERVED_BITS) - 1ULL)
#define IO_PENDING    1ULL
#define IO_DONE       2ULL
#define IO_WAITERS    3ULL

VOID WINAPI InitOnceInitialize(PINIT_ONCE once)
{
    if (once) {
        once->Ptr = NULL;
    }
}

BOOL WINAPI InitOnceBeginInitialize(PINIT_ONCE once, DWORD dwFlags, PBOOL fPending,
                                    LPVOID *lpContext)
{
    if (!once || !fPending) {
        nt_set_last_error(ERROR_NOACCESS);
        return FALSE;
    }

    volatile LONG64 *pw = (volatile LONG64 *)&once->Ptr;
    for (;;) {
        ULONG64 v = (ULONG64)*pw;
        if ((v & IO_STATE_MASK) == IO_DONE) {
            *fPending = FALSE;

            if (lpContext) {
                *lpContext = (LPVOID)(v & ~IO_STATE_MASK);
            }

            return TRUE;
        }

        if (dwFlags & INIT_ONCE_CHECK_ONLY) {
            *fPending = FALSE;
            nt_set_last_error(ERROR_INVALID_PARAMETER);
            return FALSE;
        }

        if ((v & IO_STATE_MASK) == 0ULL) {
            if (dwFlags & INIT_ONCE_ASYNC) {
                *fPending = TRUE;
                return TRUE;
            }

            if ((ULONG64)_InterlockedCompareExchange64(pw, (LONG64)IO_PENDING, 0LL) == 0ULL) {
                *fPending = TRUE;
                return TRUE;
            }

            continue;
        }

        if ((v & IO_STATE_MASK) == IO_PENDING) {
            if ((ULONG64)_InterlockedCompareExchange64(pw, (LONG64)IO_WAITERS,
                                                       (LONG64)IO_PENDING) != IO_PENDING) {
                continue;
            }

            v = IO_WAITERS;
        }

        woa_wait(pw, &v, sizeof(ULONG64), INFINITE);
    }
}

BOOL WINAPI InitOnceComplete(PINIT_ONCE once, DWORD dwFlags, LPVOID lpContext)
{
    if (!once) {
        nt_set_last_error(ERROR_NOACCESS);
        return FALSE;
    }

    volatile LONG64 *pw = (volatile LONG64 *)&once->Ptr;
    ULONG64 nv = (dwFlags & INIT_ONCE_INIT_FAILED)
                     ? 0ULL
                     : (((ULONG64)lpContext & ~IO_STATE_MASK) | IO_DONE);

    ULONG64 old = (ULONG64)_InterlockedExchange64(pw, (LONG64)nv);
    if ((old & IO_STATE_MASK) == IO_WAITERS) {
        woa_wake_all((PVOID)pw);
    }

    return TRUE;
}

BOOL WINAPI InitOnceExecuteOnce(PINIT_ONCE once, PINIT_ONCE_FN InitFn, PVOID Parameter,
                                LPVOID *Context)
{
    if (!once) {
        nt_set_last_error(ERROR_NOACCESS);
        return FALSE;
    }

    ULONG64 v = (ULONG64) * (volatile LONG64 *)&once->Ptr;
    if ((v & IO_STATE_MASK) == IO_DONE) {
        if (Context) {
            *Context = (LPVOID)(v & ~IO_STATE_MASK);
        }

        return TRUE;
    }

    BOOL pending = FALSE;
    if (!InitOnceBeginInitialize(once, 0, &pending, Context)) {
        return FALSE;
    }

    if (!pending) {
        return TRUE;
    }

    PVOID ctx = NULL;

    BOOL ok = InitFn ? InitFn(once, Parameter, &ctx) : FALSE;
    if (ok) {
        InitOnceComplete(once, 0, ctx);

        if (Context) {
            *Context = ctx;
        }

        return TRUE;
    }

    InitOnceComplete(once, INIT_ONCE_INIT_FAILED, NULL);
    return FALSE;
}

/* ---- SList (lock-free 128-bit cmpxchg16b) ----
   SLIST_HEADER (16-byte aligned):
     Alignment (qword 0): bits 0..15 = Depth, bits 16..63 = Sequence (48-bit ABA counter)
     Region    (qword 1): head PSLIST_ENTRY pointer */

VOID WINAPI InitializeSListHead(PSLIST_HEADER ListHead)
{
    if (!ListHead) {
        return;
    }

    ListHead->Alignment = 0;
    ListHead->Region = 0;
}

PSLIST_ENTRY WINAPI InterlockedPushEntrySList(PSLIST_HEADER ListHead, PSLIST_ENTRY ListEntry)
{
    if (!ListHead || !ListEntry) {
        return NULL;
    }

    LONG64 cur[2];
    cur[0] = (LONG64)ListHead->Alignment;
    cur[1] = (LONG64)ListHead->Region;
    for (;;) {
        ListEntry->Next = (PSLIST_ENTRY)cur[1];
        ULONG64 depth = (ULONG64)cur[0] & 0xFFFFULL;
        ULONG64 seq = ((ULONG64)cur[0] >> 16) + 1ULL;
        LONG64 new_lo = (LONG64)((seq << 16) | ((depth + 1ULL) & 0xFFFFULL));

        LONG64 new_hi = (LONG64)ListEntry;
        if (_InterlockedCompareExchange128((volatile LONG64 *)ListHead, new_hi, new_lo, cur)) {
            return (PSLIST_ENTRY)cur[1];
        }
    }
}

PSLIST_ENTRY WINAPI InterlockedPopEntrySList(PSLIST_HEADER ListHead)
{
    if (!ListHead) {
        return NULL;
    }

    LONG64 cur[2];
    cur[0] = (LONG64)ListHead->Alignment;
    cur[1] = (LONG64)ListHead->Region;
    for (;;) {
        PSLIST_ENTRY head = (PSLIST_ENTRY)cur[1];
        if (!head) {
            return NULL;
        }

        PSLIST_ENTRY next = head->Next;
        ULONG64 depth = (ULONG64)cur[0] & 0xFFFFULL;
        ULONG64 seq = ((ULONG64)cur[0] >> 16) + 1ULL;
        LONG64 new_lo = (LONG64)((seq << 16) | (depth ? (depth - 1ULL) : 0ULL));

        LONG64 new_hi = (LONG64)next;
        if (_InterlockedCompareExchange128((volatile LONG64 *)ListHead, new_hi, new_lo, cur)) {
            return head;
        }
    }
}

PSLIST_ENTRY WINAPI InterlockedFlushSList(PSLIST_HEADER ListHead)
{
    if (!ListHead) {
        return NULL;
    }

    LONG64 cur[2];
    cur[0] = (LONG64)ListHead->Alignment;
    cur[1] = (LONG64)ListHead->Region;
    for (;;) {
        if (!cur[1]) {
            return NULL;
        }

        ULONG64 seq = ((ULONG64)cur[0] >> 16) + 1ULL;

        LONG64 new_lo = (LONG64)(seq << 16);
        if (_InterlockedCompareExchange128((volatile LONG64 *)ListHead, 0, new_lo, cur)) {
            return (PSLIST_ENTRY)cur[1];
        }
    }
}

USHORT WINAPI QueryDepthSList(PSLIST_HEADER ListHead)
{
    if (!ListHead) {
        return 0;
    }

    return (USHORT)(*(volatile ULONG64 *)&ListHead->Alignment & 0xFFFFULL);
}

/* --------------------------------------------------- Rtl* Synchronization */

LONG NTAPI RtlInitializeCriticalSection(PRTL_CRITICAL_SECTION CriticalSection)
{
    if (!CriticalSection) {
        return STATUS_INVALID_PARAMETER;
    }

    InitializeCriticalSection(CriticalSection);
    return 0;
}

LONG NTAPI RtlInitializeCriticalSectionAndSpinCount(PRTL_CRITICAL_SECTION CriticalSection,
                                                    ULONG SpinCount)
{
    if (!CriticalSection) {
        return STATUS_INVALID_PARAMETER;
    }

    return InitializeCriticalSectionAndSpinCount(CriticalSection, SpinCount) ? 0 : STATUS_NO_MEMORY;
}

LONG NTAPI RtlInitializeCriticalSectionEx(PRTL_CRITICAL_SECTION CriticalSection, ULONG SpinCount,
                                          ULONG Flags)
{
    if (!CriticalSection) {
        return STATUS_INVALID_PARAMETER;
    }

    return InitializeCriticalSectionEx(CriticalSection, SpinCount, Flags)
               ? 0
               : dos_to_ntstatus(GetLastError());
}

LONG NTAPI RtlEnterCriticalSection(PRTL_CRITICAL_SECTION CriticalSection)
{
    if (!CriticalSection) {
        return STATUS_INVALID_PARAMETER;
    }

    EnterCriticalSection(CriticalSection);
    return 0;
}

BOOLEAN NTAPI RtlTryEnterCriticalSection(PRTL_CRITICAL_SECTION CriticalSection)
{
    if (!CriticalSection) {
        return FALSE;
    }

    return (BOOLEAN)(TryEnterCriticalSection(CriticalSection) != 0);
}

LONG NTAPI RtlLeaveCriticalSection(PRTL_CRITICAL_SECTION CriticalSection)
{
    if (!CriticalSection) {
        return STATUS_INVALID_PARAMETER;
    }

    LeaveCriticalSection(CriticalSection);
    return 0;
}

LONG NTAPI RtlDeleteCriticalSection(PRTL_CRITICAL_SECTION CriticalSection)
{
    if (!CriticalSection) {
        return STATUS_INVALID_PARAMETER;
    }

    DeleteCriticalSection(CriticalSection);
    return 0;
}

VOID NTAPI RtlInitializeSRWLock(PRTL_SRWLOCK SRWLock) { InitializeSRWLock(SRWLock); }

VOID NTAPI RtlAcquireSRWLockExclusive(PRTL_SRWLOCK SRWLock) { AcquireSRWLockExclusive(SRWLock); }

VOID NTAPI RtlAcquireSRWLockShared(PRTL_SRWLOCK SRWLock) { AcquireSRWLockShared(SRWLock); }

BOOLEAN NTAPI RtlTryAcquireSRWLockExclusive(PRTL_SRWLOCK SRWLock)
{
    return TryAcquireSRWLockExclusive(SRWLock);
}

BOOLEAN NTAPI RtlTryAcquireSRWLockShared(PRTL_SRWLOCK SRWLock)
{
    return TryAcquireSRWLockShared(SRWLock);
}

VOID NTAPI RtlReleaseSRWLockExclusive(PRTL_SRWLOCK SRWLock) { ReleaseSRWLockExclusive(SRWLock); }

VOID NTAPI RtlReleaseSRWLockShared(PRTL_SRWLOCK SRWLock) { ReleaseSRWLockShared(SRWLock); }

VOID NTAPI RtlInitializeConditionVariable(PRTL_CONDITION_VARIABLE ConditionVariable)
{
    InitializeConditionVariable(ConditionVariable);
}

LONG NTAPI RtlSleepConditionVariableCS(PRTL_CONDITION_VARIABLE ConditionVariable,
                                       PRTL_CRITICAL_SECTION CriticalSection,
                                       PLARGE_INTEGER Timeout)
{
    if (!ConditionVariable || !CriticalSection) {
        return STATUS_INVALID_PARAMETER;
    }

    DWORD ms = nt_timeout_to_ms(Timeout);
    if (SleepConditionVariableCS(ConditionVariable, CriticalSection, ms)) {
        return 0;
    }

    return (GetLastError() == ERROR_TIMEOUT) ? STATUS_TIMEOUT : dos_to_ntstatus(GetLastError());
}

LONG NTAPI RtlSleepConditionVariableSRW(PRTL_CONDITION_VARIABLE ConditionVariable,
                                        PRTL_SRWLOCK SRWLock, PLARGE_INTEGER Timeout, ULONG Flags)
{
    if (!ConditionVariable || !SRWLock) {
        return STATUS_INVALID_PARAMETER;
    }

    DWORD ms = nt_timeout_to_ms(Timeout);
    if (SleepConditionVariableSRW(ConditionVariable, SRWLock, ms, Flags)) {
        return 0;
    }

    return (GetLastError() == ERROR_TIMEOUT) ? STATUS_TIMEOUT : dos_to_ntstatus(GetLastError());
}

VOID NTAPI RtlWakeConditionVariable(PRTL_CONDITION_VARIABLE ConditionVariable)
{
    WakeConditionVariable(ConditionVariable);
}

VOID NTAPI RtlWakeAllConditionVariable(PRTL_CONDITION_VARIABLE ConditionVariable)
{
    WakeAllConditionVariable(ConditionVariable);
}

LONG NTAPI RtlWaitOnAddress(volatile VOID *Address, PVOID CompareAddress, SIZE_T AddressSize,
                            PLARGE_INTEGER Timeout)
{
    if (!Address || !CompareAddress) {
        return STATUS_INVALID_PARAMETER;
    }

    if (AddressSize != 1 && AddressSize != 2 && AddressSize != 4 && AddressSize != 8) {
        return STATUS_INVALID_PARAMETER;
    }

    DWORD ms = nt_timeout_to_ms(Timeout);
    if (WaitOnAddress(Address, CompareAddress, AddressSize, ms)) {
        return 0;
    }

    return (nt_get_last_error() == ERROR_TIMEOUT) ? STATUS_TIMEOUT
                                                  : dos_to_ntstatus(nt_get_last_error());
}

VOID NTAPI RtlWakeAddressSingle(PVOID Address) { WakeByAddressSingle(Address); }

VOID NTAPI RtlWakeAddressAll(PVOID Address) { WakeByAddressAll(Address); }

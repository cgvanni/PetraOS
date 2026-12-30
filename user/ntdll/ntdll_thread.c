/* ntdll_thread.c -- thread data (TEB, TLS, FLS), time, key state, thread pool.
 */
#include "ntdll_int.h"

void *memcpy(void *dst, const void *src, size_t n)
{
    __movsb((BYTE *)dst, (const BYTE *)src, n);
    return dst;
}

void *memset(void *dst, int c, size_t n)
{
    __stosb((BYTE *)dst, (BYTE)c, n);
    return dst;
}

/* --------------------------------------------------- User-mode TEB / TLS / FLS */
#define TEB_OFF_PID          0x40u
#define TEB_OFF_TLS_SLOTS    0x1480u
#define TEB_OFF_TLS_EXP      0x1780u
#define TEB_OFF_FLS_SLOTS    0x1800u
#define PEB_OFF_PROCESS_HEAP 0x30u
#define PEB_TO_FLS_MASK      0x3700u /* INFO_FLS_MASK - INFO_PEB */
#define TLS_SLOTS_COUNT      64u
#define TLS_EXP_SLOTS_COUNT  1024u
#define FLS_SLOTS_COUNT      64u

DWORD WINAPI GetLastError(VOID) { return nt_get_last_error(); }

VOID WINAPI SetLastError(DWORD dwErrCode) { nt_set_last_error(dwErrCode); }

DWORD WINAPI GetCurrentThreadId(VOID) { return __readgsdword(TEB_OFF_TID); }

DWORD WINAPI GetCurrentProcessId(VOID) { return __readgsdword(TEB_OFF_PID); }

HANDLE WINAPI GetCurrentProcess(VOID) { return (HANDLE)(LONG_PTR)-1; }

HANDLE WINAPI GetCurrentThread(VOID) { return NtCurrentThread(); }

HANDLE WINAPI GetProcessHeap(VOID)
{
    ULONG64 peb = __readgsqword(TEB_OFF_PEB);
    return *(HANDLE *)(peb + PEB_OFF_PROCESS_HEAP);
}

PVOID NTAPI RtlGetCurrentPeb(VOID) { return (PVOID)__readgsqword(TEB_OFF_PEB); }

VOID WINAPI GetCurrentThreadStackLimits(PULONG_PTR LowLimit, PULONG_PTR HighLimit)
{
    if (LowLimit) {
        *LowLimit = (ULONG_PTR)__readgsqword(TEB_OFF_STACK_LIMIT);
    }

    if (HighLimit) {
        *HighLimit = (ULONG_PTR)__readgsqword(TEB_OFF_STACK_BASE);
    }
}

LPVOID WINAPI TlsGetValue(DWORD dwTlsIndex)
{
    if (dwTlsIndex < TLS_SLOTS_COUNT) {
        nt_set_last_error(0);
        return (LPVOID)__readgsqword(TEB_OFF_TLS_SLOTS + (ULONG64)dwTlsIndex * 8ULL);
    }

    if (dwTlsIndex < TLS_SLOTS_COUNT + TLS_EXP_SLOTS_COUNT) {
        ULONG64 exp = __readgsqword(TEB_OFF_TLS_EXP);
        nt_set_last_error(0);
        return exp ? ((LPVOID *)exp)[dwTlsIndex - TLS_SLOTS_COUNT] : NULL;
    }

    nt_set_last_error(ERROR_INVALID_PARAMETER);
    return NULL;
}

BOOL WINAPI TlsSetValue(DWORD dwTlsIndex, LPVOID lpTlsValue)
{
    if (dwTlsIndex < TLS_SLOTS_COUNT) {
        __writegsqword(TEB_OFF_TLS_SLOTS + (ULONG64)dwTlsIndex * 8ULL, (ULONG64)lpTlsValue);
        return TRUE;
    }

    if (dwTlsIndex < TLS_SLOTS_COUNT + TLS_EXP_SLOTS_COUNT) {
        ULONG64 exp = __readgsqword(TEB_OFF_TLS_EXP);
        if (!exp) {
            exp = (ULONG64)VirtualAlloc(NULL, TLS_EXP_SLOTS_COUNT * sizeof(LPVOID),
                                        MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            if (!exp) {
                nt_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
                return FALSE;
            }

            __writegsqword(TEB_OFF_TLS_EXP, exp);
        }

        ((LPVOID *)exp)[dwTlsIndex - TLS_SLOTS_COUNT] = lpTlsValue;
        return TRUE;
    }

    nt_set_last_error(ERROR_INVALID_PARAMETER);
    return FALSE;
}

static __forceinline int fls_slot_valid(DWORD idx)
{
    if (idx >= FLS_SLOTS_COUNT) {
        return 0;
    }

    ULONG64 peb = __readgsqword(TEB_OFF_PEB);
    ULONG64 mask = *(volatile ULONG64 *)(peb + PEB_TO_FLS_MASK);
    return (mask >> idx) & 1ULL ? 1 : 0;
}

PVOID WINAPI FlsGetValue(DWORD dwFlsIndex)
{
    if (!fls_slot_valid(dwFlsIndex)) {
        nt_set_last_error(ERROR_INVALID_PARAMETER);
        return NULL;
    }

    nt_set_last_error(0);
    return (PVOID)__readgsqword(TEB_OFF_FLS_SLOTS + (ULONG64)dwFlsIndex * 8ULL);
}

PVOID WINAPI FlsGetValue2(DWORD dwFlsIndex)
{
    if (!fls_slot_valid(dwFlsIndex)) {
        nt_set_last_error(ERROR_INVALID_PARAMETER);
        return NULL;
    }

    return (PVOID)__readgsqword(TEB_OFF_FLS_SLOTS + (ULONG64)dwFlsIndex * 8ULL);
}

BOOL WINAPI FlsSetValue(DWORD dwFlsIndex, PVOID lpFlsData)
{
    if (!fls_slot_valid(dwFlsIndex)) {
        nt_set_last_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    __writegsqword(TEB_OFF_FLS_SLOTS + (ULONG64)dwFlsIndex * 8ULL, (ULONG64)lpFlsData);
    return TRUE;
}

/* --------------------------------------------------- User-mode Time / QPC */
#define USER_TIME_PAGE_VA 0x00007FFD00010000ULL

typedef struct _PETRA_TIME_PAGE {
    volatile ULONG seq;
    ULONG flags; /* bit 0: invariant TSC usable via rdtsc */
    ULONG64 tsc0;
    ULONG64 qpc0;
    ULONG64 qpc_freq;
    ULONG64 tsc_mult; /* (1000000 << 40) / tsc_hz */
    ULONG64 wall_base_ft;
} PETRA_TIME_PAGE;
typedef char petra_time_page_size_assert[sizeof(PETRA_TIME_PAGE) == 48 ? 1 : -1];

typedef ULONG64(WINAPI *PFN_PetraQueryTime)(ULONG64 kind);
static volatile LONG g_qt_init = 0;
static PFN_PetraQueryTime g_pPetraQueryTime = NULL;
static volatile LONG64 g_qpc_last = 0;

static void ensure_qt_proc(void)
{
    if (g_qt_init) {
        return;
    }

    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    if (k32) {
        g_pPetraQueryTime = (PFN_PetraQueryTime)GetProcAddress(k32, "_PetraQueryTime");
    }

    _InterlockedExchange(&g_qt_init, 1);
}

ULONG64 nt_read_qpc_us(ULONG64 *out_wall_base)
{
    const PETRA_TIME_PAGE *tp = (const PETRA_TIME_PAGE *)USER_TIME_PAGE_VA;
    ULONG s1, s2, flags;
    ULONG64 tsc0, qpc0, mult, wbase;
    do {
        while ((s1 = tp->seq) & 1u) {
            _mm_pause();
        }
        _ReadBarrier();
        flags = tp->flags;
        tsc0 = tp->tsc0;
        qpc0 = tp->qpc0;
        mult = tp->tsc_mult;
        wbase = tp->wall_base_ft;
        _ReadBarrier();
        s2 = tp->seq;
    } while (s1 != s2);

    if (flags & 1u) {
        _mm_lfence();
        ULONG64 now = __rdtsc();
        ULONG64 dt = (now >= tsc0) ? (now - tsc0) : 0ULL;
        ULONG64 hi = 0;
        ULONG64 lo = _umul128(dt, mult, &hi);
        ULONG64 us = qpc0 + ((hi << 24) | (lo >> 40));

        ULONG64 cur = (ULONG64)g_qpc_last;
        if (us <= cur) {
            us = cur;
        } else {
            while (us > cur) {
                ULONG64 prev =
                    (ULONG64)_InterlockedCompareExchange64(&g_qpc_last, (LONG64)us, (LONG64)cur);
                if (prev == cur) {
                    break;
                }

                cur = prev;
                if (us <= cur) {
                    us = cur;
                    break;
                }
            }
        }

        if (out_wall_base) {
            *out_wall_base = wbase;
        }

        return us;
    }

    ensure_qt_proc();
    ULONG64 us = g_pPetraQueryTime ? g_pPetraQueryTime(0) : 0ULL;

    if (out_wall_base) {
        *out_wall_base = 0ULL;
    }

    return us;
}

BOOL WINAPI QueryPerformanceCounter(LARGE_INTEGER *lpPerformanceCount)
{
    if (!lpPerformanceCount) {
        nt_set_last_error(ERROR_NOACCESS);
        return FALSE;
    }

    lpPerformanceCount->QuadPart = (LONGLONG)nt_read_qpc_us(NULL);
    return TRUE;
}

BOOL WINAPI QueryPerformanceFrequency(LARGE_INTEGER *lpFrequency)
{
    if (!lpFrequency) {
        nt_set_last_error(ERROR_NOACCESS);
        return FALSE;
    }

    const PETRA_TIME_PAGE *tp = (const PETRA_TIME_PAGE *)USER_TIME_PAGE_VA;
    lpFrequency->QuadPart = (LONGLONG)(tp->qpc_freq ? tp->qpc_freq : 1000000ULL);
    return TRUE;
}

ULONGLONG WINAPI GetTickCount64(VOID)
{
    const PETRA_TIME_PAGE *tp = (const PETRA_TIME_PAGE *)USER_TIME_PAGE_VA;
    if (tp->flags & 1u) {
        return nt_read_qpc_us(NULL) / 1000ULL;
    }

    ensure_qt_proc();
    return g_pPetraQueryTime ? g_pPetraQueryTime(1) : 0ULL;
}

DWORD WINAPI GetTickCount(VOID) { return (DWORD)GetTickCount64(); }

VOID WINAPI GetSystemTimeAsFileTime(LPFILETIME lpSystemTimeAsFileTime)
{
    if (!lpSystemTimeAsFileTime) {
        return;
    }

    const PETRA_TIME_PAGE *tp = (const PETRA_TIME_PAGE *)USER_TIME_PAGE_VA;
    ULONG64 ft;

    if (tp->flags & 1u) {
        ULONG64 wbase = 0;
        ULONG64 us = nt_read_qpc_us(&wbase);
        ft = wbase + us * 10ULL;
    } else {
        ensure_qt_proc();
        ft = g_pPetraQueryTime ? g_pPetraQueryTime(2) : 0ULL;
    }

    lpSystemTimeAsFileTime->dwLowDateTime = (DWORD)(ft & 0xFFFFFFFFULL);
    lpSystemTimeAsFileTime->dwHighDateTime = (DWORD)(ft >> 32);
}

VOID WINAPI GetSystemTimePreciseAsFileTime(LPFILETIME lpSystemTimeAsFileTime)
{
    GetSystemTimeAsFileTime(lpSystemTimeAsFileTime);
}

/* --------------------------------------------------- User-mode key and cursor state */
/* user32 exports that the kernel does not implement resolve here (kernel/core/pe.c).
   The kernel keeps a read-only page at USER_INPUT_PAGE_VA current (UserInputPage
   in kernel/core/pe.h, written by kernel/gui/wm.c): the cursor position and, per
   virtual-key code, held now, toggled, and the number of key-down events. Each
   field is one aligned word, so one load reads a consistent value. The calling
   thread's GetKeyboardState bytes are in its TEB at TEB_OFF_KEY_STATE
   (kernel/gui/user32_message.c writes them when the thread takes input from its queue). */

#define USER_INPUT_PAGE_VA 0x00007FFD00011000ULL
#define TEB_OFF_KEY_STATE  0x800u
#define UKEY_DOWN          0x80000000u
#define UKEY_PRESSES       0x3FFFFFFFu

typedef struct _PETRA_INPUT_PAGE {
    volatile ULONG64 cursor; /* screen x in bits 0-31, y in bits 32-63 */
    volatile ULONG key[256];
} PETRA_INPUT_PAGE;
typedef char petra_input_page_size_assert[sizeof(PETRA_INPUT_PAGE) == 1032 ? 1 : -1];

/* GetAsyncKeyState bit 0 ("pressed since the previous call") is state of the
   caller. Windows keeps it for the whole desktop, so that another program's
   call can take it, and documents that it must not be relied on. Here it is
   kept per process: g_async_seen[vk] holds (key-down count at this process's
   previous GetAsyncKeyState(vk)) | 0x80000000, 0 before the first call, which
   reports no press. Threads of the process share it, as callers do in Windows. */
static volatile LONG g_async_seen[256];

/* The generic key for a left/right one (VK_LSHIFT -> VK_SHIFT, ...): the kernel
   records only the generic codes. */
static __forceinline ULONG vk_generic(ULONG vk)
{
    if (vk == VK_LSHIFT || vk == VK_RSHIFT) {
        return VK_SHIFT;
    }

    if (vk == VK_LCONTROL || vk == VK_RCONTROL) {
        return VK_CONTROL;
    }

    if (vk == VK_LMENU || vk == VK_RMENU) {
        return VK_MENU;
    }

    return vk;
}

SHORT WINAPI GetAsyncKeyState(int vKey)
{
    const PETRA_INPUT_PAGE *ip = (const PETRA_INPUT_PAGE *)USER_INPUT_PAGE_VA;

    ULONG vk = (ULONG)vKey;
    if (vk > 255) {
        return 0;
    }

    vk = vk_generic(vk);
    ULONG k = ip->key[vk];
    LONG now = (LONG)((k & UKEY_PRESSES) | 0x80000000u);

    LONG old = g_async_seen[vk];
    if (old != now) {
        old = _InterlockedExchange(&g_async_seen[vk], now); /* one caller takes the press */
    }

    return (SHORT)(((k & UKEY_DOWN) ? 0x8000 : 0) | (old && old != now ? 1 : 0));
}

SHORT WINAPI GetKeyState(int nVirtKey)
{
    ULONG vk = (ULONG)nVirtKey;
    if (vk > 255) {
        return 0;
    }

    BYTE b = __readgsbyte(TEB_OFF_KEY_STATE + vk_generic(vk));
    return (SHORT)(((b & 0x80) ? 0xFF80 : 0) | (b & 1));
}

BOOL WINAPI GetKeyboardState(PBYTE lpKeyState)
{
    if (!lpKeyState) {
        nt_set_last_error(ERROR_NOACCESS);
        return FALSE;
    }

    for (ULONG i = 0; i < 256; i += 8) {
        *(ULONG64 UNALIGNED *)(lpKeyState + i) = __readgsqword(TEB_OFF_KEY_STATE + i);
    }
    return TRUE;
}

BOOL WINAPI GetCursorPos(LPPOINT lpPoint)
{
    if (!lpPoint) {
        nt_set_last_error(ERROR_NOACCESS);
        return FALSE;
    }

    ULONG64 c = ((const PETRA_INPUT_PAGE *)USER_INPUT_PAGE_VA)->cursor;
    lpPoint->x = (LONG)(ULONG)c;
    lpPoint->y = (LONG)(ULONG)(c >> 32);
    return TRUE;
}

/* --------------------------------------------------- Persistent Thread Pool */
#define TP_KIND_WORK   1
#define TP_KIND_SIMPLE 2
#define TP_KIND_QUEUE  3

typedef struct _PETRA_TP_WORK {
    struct _PETRA_TP_WORK *free_next;
    PTP_WORK_CALLBACK cb;
    PVOID ctx;
    LONG queued;
    LONG running;
    int closing;
    CONDITION_VARIABLE done_cv;
} PETRA_TP_WORK;

typedef struct _PETRA_TP_ITEM {
    struct _PETRA_TP_ITEM *next;
    int kind;
    PETRA_TP_WORK *work;
    PVOID cb;
    PVOID ctx;
} PETRA_TP_ITEM;

static SRWLOCK g_tp_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE g_tp_cv = CONDITION_VARIABLE_INIT;
static INIT_ONCE g_tp_once = INIT_ONCE_STATIC_INIT;
static PETRA_TP_ITEM *g_tp_head = NULL;
static PETRA_TP_ITEM *g_tp_tail = NULL;
static PETRA_TP_ITEM *g_tp_free = NULL;
static PETRA_TP_WORK *g_tp_work_free = NULL;

static DWORD WINAPI tp_worker_proc(LPVOID param)
{
    (void)param;
    for (;;) {
        AcquireSRWLockExclusive(&g_tp_lock);
        while (!g_tp_head) {
            SleepConditionVariableSRW(&g_tp_cv, &g_tp_lock, INFINITE, 0);
        }
        PETRA_TP_ITEM *it = g_tp_head;

        g_tp_head = it->next;
        if (!g_tp_head) {
            g_tp_tail = NULL;
        }

        int kind = it->kind;
        PETRA_TP_WORK *w = it->work;
        PVOID cb = it->cb;
        PVOID ctx = it->ctx;

        if (kind == TP_KIND_WORK && w) {
            w->queued--;
            w->running++;
        }

        it->next = g_tp_free;
        g_tp_free = it;
        ReleaseSRWLockExclusive(&g_tp_lock);

        if (kind == TP_KIND_WORK && w) {
            if (w->cb) {
                w->cb((PTP_CALLBACK_INSTANCE)0x70001ULL, w->ctx, (PTP_WORK)w);
            }

            AcquireSRWLockExclusive(&g_tp_lock);
            w->running--;

            if (w->queued == 0 && w->running == 0) {
                WakeAllConditionVariable(&w->done_cv);

                if (w->closing) {
                    w->free_next = g_tp_work_free;
                    g_tp_work_free = w;
                }
            }

            ReleaseSRWLockExclusive(&g_tp_lock);
        } else if (kind == TP_KIND_SIMPLE) {
            if (cb) {
                ((PTP_SIMPLE_CALLBACK)cb)((PTP_CALLBACK_INSTANCE)0x70001ULL, ctx);
            }
        } else if (kind == TP_KIND_QUEUE) {
            if (cb) {
                ((LPTHREAD_START_ROUTINE)cb)(ctx);
            }
        }
    }
}

static BOOL CALLBACK tp_start_workers(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    (void)once;
    (void)param;
    (void)ctx;
    ULONG64 peb = __readgsqword(TEB_OFF_PEB);

    ULONG n = *(const ULONG *)(peb + 0xB8);
    if (n < 2) {
        n = 2;
    }

    if (n > 16) {
        n = 16;
    }

    for (ULONG i = 0; i < n; i++) {
        HANDLE h = CreateThread(NULL, 0, tp_worker_proc, NULL, 0, NULL);
        if (h) {
            CloseHandle(h);
        }
    }
    return TRUE;
}

static PETRA_TP_ITEM *tp_alloc_item_locked(void)
{
    while (!g_tp_free) {
        ReleaseSRWLockExclusive(&g_tp_lock);
        BYTE *slab = (BYTE *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, 4096);
        AcquireSRWLockExclusive(&g_tp_lock);

        if (!slab) {
            return NULL;
        }

        SIZE_T n = 4096 / sizeof(PETRA_TP_ITEM);
        PETRA_TP_ITEM *arr = (PETRA_TP_ITEM *)slab;
        for (SIZE_T i = 0; i < n; i++) {
            arr[i].next = g_tp_free;
            g_tp_free = &arr[i];
        }
    }
    PETRA_TP_ITEM *it = g_tp_free;
    g_tp_free = it->next;
    return it;
}

PTP_WORK WINAPI CreateThreadpoolWork(PTP_WORK_CALLBACK pfnwk, PVOID pv, PTP_CALLBACK_ENVIRON pcbe)
{
    (void)pcbe;

    if (!pfnwk) {
        nt_set_last_error(ERROR_INVALID_PARAMETER);
        return NULL;
    }

    AcquireSRWLockExclusive(&g_tp_lock);
    while (!g_tp_work_free) {
        ReleaseSRWLockExclusive(&g_tp_lock);
        BYTE *slab = (BYTE *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, 4096);
        AcquireSRWLockExclusive(&g_tp_lock);

        if (!slab) {
            ReleaseSRWLockExclusive(&g_tp_lock);
            nt_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
            return NULL;
        }

        SIZE_T n = 4096 / sizeof(PETRA_TP_WORK);
        PETRA_TP_WORK *arr = (PETRA_TP_WORK *)slab;
        for (SIZE_T i = 0; i < n; i++) {
            arr[i].free_next = g_tp_work_free;
            g_tp_work_free = &arr[i];
        }
    }
    PETRA_TP_WORK *w = g_tp_work_free;
    g_tp_work_free = w->free_next;
    ReleaseSRWLockExclusive(&g_tp_lock);

    w->free_next = NULL;
    w->cb = pfnwk;
    w->ctx = pv;
    w->queued = 0;
    w->running = 0;
    w->closing = 0;
    InitializeConditionVariable(&w->done_cv);
    return (PTP_WORK)w;
}

VOID WINAPI SubmitThreadpoolWork(PTP_WORK pwk)
{
    PETRA_TP_WORK *w = (PETRA_TP_WORK *)pwk;
    if (!w) {
        return;
    }

    InitOnceExecuteOnce(&g_tp_once, tp_start_workers, NULL, NULL);
    AcquireSRWLockExclusive(&g_tp_lock);

    PETRA_TP_ITEM *it = tp_alloc_item_locked();
    if (it) {
        it->next = NULL;
        it->kind = TP_KIND_WORK;
        it->work = w;
        it->cb = NULL;
        it->ctx = NULL;
        w->queued++;

        if (g_tp_tail) {
            g_tp_tail->next = it;
        } else {
            g_tp_head = it;
        }

        g_tp_tail = it;
        WakeConditionVariable(&g_tp_cv);
    }

    ReleaseSRWLockExclusive(&g_tp_lock);
}

VOID WINAPI WaitForThreadpoolWorkCallbacks(PTP_WORK pwk, BOOL fCancelPendingCallbacks)
{
    PETRA_TP_WORK *w = (PETRA_TP_WORK *)pwk;
    if (!w) {
        return;
    }

    AcquireSRWLockExclusive(&g_tp_lock);

    if (fCancelPendingCallbacks && w->queued > 0) {
        PETRA_TP_ITEM *prev = NULL, *cur = g_tp_head;
        while (cur) {
            PETRA_TP_ITEM *nxt = cur->next;

            if (cur->kind == TP_KIND_WORK && cur->work == w) {
                if (prev) {
                    prev->next = nxt;
                } else {
                    g_tp_head = nxt;
                }

                if (g_tp_tail == cur) {
                    g_tp_tail = prev;
                }

                cur->next = g_tp_free;
                g_tp_free = cur;
                w->queued--;
            } else {
                prev = cur;
            }

            cur = nxt;
        }
    }

    while (w->queued > 0 || w->running > 0) {
        SleepConditionVariableSRW(&w->done_cv, &g_tp_lock, INFINITE, 0);
    }
    ReleaseSRWLockExclusive(&g_tp_lock);
}

VOID WINAPI CloseThreadpoolWork(PTP_WORK pwk)
{
    PETRA_TP_WORK *w = (PETRA_TP_WORK *)pwk;
    if (!w) {
        return;
    }

    AcquireSRWLockExclusive(&g_tp_lock);
    w->closing = 1;

    if (w->queued == 0 && w->running == 0) {
        w->free_next = g_tp_work_free;
        g_tp_work_free = w;
    }

    ReleaseSRWLockExclusive(&g_tp_lock);
}

BOOL WINAPI TrySubmitThreadpoolCallback(PTP_SIMPLE_CALLBACK pfns, PVOID pv,
                                        PTP_CALLBACK_ENVIRON pcbe)
{
    (void)pcbe;

    if (!pfns) {
        nt_set_last_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    InitOnceExecuteOnce(&g_tp_once, tp_start_workers, NULL, NULL);
    AcquireSRWLockExclusive(&g_tp_lock);

    PETRA_TP_ITEM *it = tp_alloc_item_locked();
    if (!it) {
        ReleaseSRWLockExclusive(&g_tp_lock);
        nt_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }

    it->next = NULL;
    it->kind = TP_KIND_SIMPLE;
    it->work = NULL;
    it->cb = (PVOID)pfns;
    it->ctx = pv;

    if (g_tp_tail) {
        g_tp_tail->next = it;
    } else {
        g_tp_head = it;
    }

    g_tp_tail = it;
    WakeConditionVariable(&g_tp_cv);
    ReleaseSRWLockExclusive(&g_tp_lock);
    return TRUE;
}

BOOL WINAPI QueueUserWorkItem(LPTHREAD_START_ROUTINE Function, PVOID Context, ULONG Flags)
{
    (void)Flags;

    if (!Function) {
        nt_set_last_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    InitOnceExecuteOnce(&g_tp_once, tp_start_workers, NULL, NULL);
    AcquireSRWLockExclusive(&g_tp_lock);

    PETRA_TP_ITEM *it = tp_alloc_item_locked();
    if (!it) {
        ReleaseSRWLockExclusive(&g_tp_lock);
        nt_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }

    it->next = NULL;
    it->kind = TP_KIND_QUEUE;
    it->work = NULL;
    it->cb = (PVOID)Function;
    it->ctx = Context;

    if (g_tp_tail) {
        g_tp_tail->next = it;
    } else {
        g_tp_head = it;
    }

    g_tp_tail = it;
    WakeConditionVariable(&g_tp_cv);
    ReleaseSRWLockExclusive(&g_tp_lock);
    return TRUE;
}

/* --------------------------------------------------- Win64 Fibers */
#define TEB_OFF_FIBER_DATA 0x20u
#ifndef ERROR_ALREADY_FIBER
#define ERROR_ALREADY_FIBER 1280u
#endif
#ifndef ERROR_NOT_FIBER
#define ERROR_NOT_FIBER 1281u
#endif

typedef struct PetraFiber {
    PVOID data;             /* +0x00: GetFiberData() reads *(PVOID*)gs:[0x20] */
    PVOID stack_alloc;      /* +0x08: VirtualAlloc base, or NULL for thread fiber */
    ULONG64 stack_base;     /* +0x10 */
    ULONG64 stack_limit;    /* +0x18 */
    ULONG64 rbx;            /* +0x20 */
    ULONG64 rbp;            /* +0x28 */
    ULONG64 rdi;            /* +0x30 */
    ULONG64 rsi;            /* +0x38 */
    ULONG64 r12;            /* +0x40 */
    ULONG64 r13;            /* +0x48 */
    ULONG64 r14;            /* +0x50 */
    ULONG64 r15;            /* +0x58 */
    ULONG64 rsp;            /* +0x60 */
    ULONG64 rip;            /* +0x68 */
    ULONG32 mxcsr;          /* +0x70 */
    ULONG32 pad;            /* +0x74 */
    ULONG64 start_fn;       /* +0x78 */
    unsigned char xmm[160]; /* +0x80..+0x11F: xmm6..xmm15 */
} PetraFiber;

typedef char petra_fiber_off_chk
    [(offsetof(PetraFiber, data) == 0x00 && offsetof(PetraFiber, stack_base) == 0x10 &&
      offsetof(PetraFiber, rbx) == 0x20 && offsetof(PetraFiber, rsp) == 0x60 &&
      offsetof(PetraFiber, rip) == 0x68 && offsetof(PetraFiber, mxcsr) == 0x70 &&
      offsetof(PetraFiber, start_fn) == 0x78 && offsetof(PetraFiber, xmm) == 0x80)
         ? 1
         : -1];

extern VOID ntdll_fiber_switch(PetraFiber *from, PetraFiber *to);
extern VOID ntdll_fiber_entry(VOID);

VOID ntdll_fiber_return(VOID) { ExitThread(0); }

BOOL WINAPI IsThreadAFiber(VOID) { return __readgsqword(TEB_OFF_FIBER_DATA) != 0 ? TRUE : FALSE; }

LPVOID WINAPI ConvertThreadToFiberEx(LPVOID lpParameter, DWORD dwFlags)
{
    (void)dwFlags;

    if (__readgsqword(TEB_OFF_FIBER_DATA)) {
        nt_set_last_error(ERROR_ALREADY_FIBER);
        return NULL;
    }

    PetraFiber *f = (PetraFiber *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(PetraFiber));
    if (!f) {
        nt_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }

    f->data = lpParameter;
    f->stack_alloc = NULL;
    f->stack_base = __readgsqword(TEB_OFF_STACK_BASE);
    f->stack_limit = __readgsqword(TEB_OFF_STACK_LIMIT);
    f->mxcsr = INITIAL_MXCSR;
    __writegsqword(TEB_OFF_FIBER_DATA, (ULONG64)f);
    return f;
}

LPVOID WINAPI ConvertThreadToFiber(LPVOID lpParameter)
{
    return ConvertThreadToFiberEx(lpParameter, 0);
}

BOOL WINAPI ConvertFiberToThread(VOID)
{
    PetraFiber *f = (PetraFiber *)__readgsqword(TEB_OFF_FIBER_DATA);
    if (!f) {
        nt_set_last_error(ERROR_NOT_FIBER);
        return FALSE;
    }

    __writegsqword(TEB_OFF_FIBER_DATA, 0);

    if (!f->stack_alloc) {
        HeapFree(GetProcessHeap(), 0, f);
    }

    return TRUE;
}

LPVOID WINAPI CreateFiberEx(SIZE_T dwStackCommitSize, SIZE_T dwStackReserveSize, DWORD dwFlags,
                            LPFIBER_START_ROUTINE lpStartAddress, LPVOID lpParameter)
{
    (void)dwFlags;

    if (!lpStartAddress) {
        nt_set_last_error(ERROR_INVALID_PARAMETER);
        return NULL;
    }

    SIZE_T sz = dwStackReserveSize ? dwStackReserveSize : dwStackCommitSize;
    if (sz < (256u << 10)) {
        sz = (256u << 10);
    }

    sz = (sz + 0xFFFFu) & ~(SIZE_T)0xFFFFu;
    if (sz > (16u << 20)) {
        sz = (16u << 20);
    }

    PVOID stk = VirtualAlloc(NULL, sz, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!stk) {
        nt_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }

    PetraFiber *f = (PetraFiber *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(PetraFiber));
    if (!f) {
        VirtualFree(stk, 0, MEM_RELEASE);
        nt_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }

    f->data = lpParameter;
    f->stack_alloc = stk;
    f->stack_base = (ULONG64)stk + (ULONG64)sz;
    f->stack_limit = (ULONG64)stk;
    f->rsp = f->stack_base - 0x20ull; /* 16-aligned + 32B shadow space for call */
    f->rip = (ULONG64)(void *)ntdll_fiber_entry;
    f->mxcsr = INITIAL_MXCSR;
    f->start_fn = (ULONG64)(void *)lpStartAddress;
    return f;
}

LPVOID WINAPI CreateFiber(SIZE_T dwStackSize, LPFIBER_START_ROUTINE lpStartAddress,
                          LPVOID lpParameter)
{
    return CreateFiberEx(dwStackSize, dwStackSize, 0, lpStartAddress, lpParameter);
}

VOID WINAPI DeleteFiber(LPVOID lpFiber)
{
    if (!lpFiber) {
        return;
    }

    PetraFiber *f = (PetraFiber *)lpFiber;

    PetraFiber *cur = (PetraFiber *)__readgsqword(TEB_OFF_FIBER_DATA);
    if (f == cur) {
        __writegsqword(TEB_OFF_FIBER_DATA, 0);
        ExitThread(0);
    }

    if (f->stack_alloc) {
        VirtualFree(f->stack_alloc, 0, MEM_RELEASE);
    }

    HeapFree(GetProcessHeap(), 0, f);
}

VOID WINAPI SwitchToFiber(LPVOID lpFiber)
{
    PetraFiber *cur = (PetraFiber *)__readgsqword(TEB_OFF_FIBER_DATA);

    PetraFiber *to = (PetraFiber *)lpFiber;
    if (!cur || !to || cur == to) {
        return;
    }

    ntdll_fiber_switch(cur, to);
}

/* --------------------------------------------------- RegisterWaitForSingleObject */
/* Implements kernel32!RegisterWaitForSingleObject / UnregisterWait / UnregisterWaitEx
   in ring 3 using a multiplexed pool of waiter threads (up to 63 waits per thread,
   max 8 threads = 504 concurrent waits). Eliminates per-wait thread/event churn on
   Chromium's WSAEventSelect / ObjectWatcher hot paths. */
#ifndef WT_EXECUTEONLYONCE
#define WT_EXECUTEONLYONCE 0x00000008u
#endif
#define PETRA_WAIT_MAGIC 0x50574149u /* 'PWAI' */
#define WPOOL_SLOTS      63
#define WPOOL_MAX_POOLS  8

typedef struct _PetraWaitPool PetraWaitPool;

typedef struct _PetraRegWait {
    ULONG magic;
    volatile LONG refs;
    volatile LONG state; /* 0 = active, 1 = in callback, 2 = done/detached */
    volatile LONG unreg; /* 1 once UnregisterWaitEx was called */
    PetraWaitPool *pool;
    int slot;
    HANDLE hObject;
    WAITORTIMERCALLBACK callback;
    PVOID context;
    ULONG timeout_ms;
    ULONGLONG deadline_ms;
    ULONG flags;
} PetraRegWait;

struct _PetraWaitPool {
    SRWLOCK lock;
    int inited;
    HANDLE hWake;
    HANDLE hThread;
    DWORD tid;
    int count;
    PetraRegWait *slots[WPOOL_SLOTS];
};

extern LONG NTAPI RtlWaitOnAddress(volatile VOID *Address, PVOID CompareAddress, SIZE_T AddressSize,
                                   PLARGE_INTEGER Timeout);
extern VOID NTAPI RtlWakeAddressAll(PVOID Address);

static SRWLOCK g_wpool_init_lock = SRWLOCK_INIT;
static PetraWaitPool g_wpools[WPOOL_MAX_POOLS];

static void petra_wait_release(PetraRegWait *w)
{
    if (_InterlockedDecrement(&w->refs) == 0) {
        w->magic = 0;
        HeapFree(GetProcessHeap(), 0, w);
    }
}

static void wpool_detach_locked(PetraWaitPool *p, PetraRegWait *w)
{
    int idx = w->slot;
    if (idx >= 0 && idx < WPOOL_SLOTS && p->slots[idx] == w) {
        p->slots[idx] = NULL;
        p->count--;
        w->slot = -1;
        petra_wait_release(w); /* drop pool's ref */
    }
}

static DWORD WINAPI petra_wpool_proc(LPVOID arg)
{
    PetraWaitPool *p = (PetraWaitPool *)arg;
    p->tid = GetCurrentThreadId();
    HANDLE hs[WPOOL_SLOTS + 1];
    PetraRegWait *ws[WPOOL_SLOTS + 1];

    for (;;) {
        AcquireSRWLockExclusive(&p->lock);
        hs[0] = p->hWake;
        ws[0] = NULL;
        int n = 1;
        ULONGLONG now = GetTickCount64();
        ULONGLONG min_rem = ~0ULL;
        for (int i = 0; i < WPOOL_SLOTS; i++) {
            PetraRegWait *w = p->slots[i];
            if (!w || w->state != 0 || w->unreg) {
                continue;
            }

            if (w->deadline_ms != ~0ULL) {
                ULONGLONG rem = (w->deadline_ms > now) ? (w->deadline_ms - now) : 0ULL;
                if (rem < min_rem) {
                    min_rem = rem;
                }
            }

            _InterlockedIncrement(&w->refs);
            hs[n] = w->hObject;
            ws[n] = w;
            n++;
        }
        ReleaseSRWLockExclusive(&p->lock);

        DWORD wait_ms = (min_rem == ~0ULL)
                            ? INFINITE
                            : (min_rem > 0x7FFFFFFFULL ? 0x7FFFFFFFu : (DWORD)min_rem);
        DWORD r = WaitForMultipleObjects((DWORD)n, hs, FALSE, wait_ms);

        if (r >= WAIT_OBJECT_0 + 1 && r < WAIT_OBJECT_0 + (DWORD)n) {
            PetraRegWait *w = ws[r - WAIT_OBJECT_0];
            WAITORTIMERCALLBACK cb = NULL;
            PVOID ctx = NULL;
            int one_shot = 0;
            AcquireSRWLockExclusive(&p->lock);

            if (w->state == 0 && !w->unreg) {
                w->state = 1;
                cb = w->callback;
                ctx = w->context;

                one_shot = (w->flags & WT_EXECUTEONLYONCE) != 0;
                if (one_shot) {
                    wpool_detach_locked(p, w);
                }
            }

            ReleaseSRWLockExclusive(&p->lock);

            if (cb) {
                cb(ctx, FALSE);
                AcquireSRWLockExclusive(&p->lock);

                if (one_shot || w->unreg) {
                    wpool_detach_locked(p, w);
                    w->state = 2;
                    RtlWakeAddressAll((PVOID)&w->state);
                } else {
                    w->deadline_ms =
                        (w->timeout_ms == INFINITE) ? ~0ULL : (GetTickCount64() + w->timeout_ms);
                    w->state = 0;
                }

                ReleaseSRWLockExclusive(&p->lock);
            }
        } else if (r == WAIT_TIMEOUT) {
            ULONGLONG tnow = GetTickCount64();
            for (int i = 1; i < n; i++) {
                PetraRegWait *w = ws[i];
                WAITORTIMERCALLBACK cb = NULL;
                PVOID ctx = NULL;
                int one_shot = 0;
                AcquireSRWLockExclusive(&p->lock);

                if (w->state == 0 && !w->unreg && w->deadline_ms != ~0ULL &&
                    w->deadline_ms <= tnow) {
                    w->state = 1;
                    cb = w->callback;
                    ctx = w->context;

                    one_shot = (w->flags & WT_EXECUTEONLYONCE) != 0;
                    if (one_shot) {
                        wpool_detach_locked(p, w);
                    }
                }

                ReleaseSRWLockExclusive(&p->lock);

                if (cb) {
                    cb(ctx, TRUE);
                    AcquireSRWLockExclusive(&p->lock);

                    if (one_shot || w->unreg) {
                        wpool_detach_locked(p, w);
                        w->state = 2;
                        RtlWakeAddressAll((PVOID)&w->state);
                    } else {
                        w->deadline_ms = (w->timeout_ms == INFINITE)
                                             ? ~0ULL
                                             : (GetTickCount64() + w->timeout_ms);
                        w->state = 0;
                    }

                    ReleaseSRWLockExclusive(&p->lock);
                }
            }
        } else if (r == WAIT_FAILED) {
            /* Drop any closed/invalid wait handles so the pool never spins. */
            for (int i = 1; i < n; i++) {
                PetraRegWait *w = ws[i];
                if (WaitForSingleObject(w->hObject, 0) == WAIT_FAILED) {
                    AcquireSRWLockExclusive(&p->lock);

                    if (w->state == 0) {
                        wpool_detach_locked(p, w);
                        w->state = 2;
                        RtlWakeAddressAll((PVOID)&w->state);
                    }

                    ReleaseSRWLockExclusive(&p->lock);
                }
            }
            Sleep(1);
        }

        for (int i = 1; i < n; i++) {
            petra_wait_release(ws[i]);
        }
    }
    return 0;
}

static PetraWaitPool *wpool_acquire_slot(PetraRegWait *w)
{
    AcquireSRWLockExclusive(&g_wpool_init_lock);
    for (int pi = 0; pi < WPOOL_MAX_POOLS; pi++) {
        PetraWaitPool *p = &g_wpools[pi];
        if (!p->inited) {
            p->lock = (SRWLOCK)SRWLOCK_INIT;

            p->hWake = CreateEventW(NULL, FALSE, FALSE, NULL);
            if (!p->hWake) {
                ReleaseSRWLockExclusive(&g_wpool_init_lock);
                return NULL;
            }

            p->count = 0;
            p->inited = 1;

            p->hThread = CreateThread(NULL, 65536, petra_wpool_proc, p, 0, &p->tid);
            if (!p->hThread) {
                CloseHandle(p->hWake);
                p->hWake = NULL;
                p->inited = 0;
                ReleaseSRWLockExclusive(&g_wpool_init_lock);
                return NULL;
            }
        }

        AcquireSRWLockExclusive(&p->lock);

        if (p->count < WPOOL_SLOTS) {
            for (int i = 0; i < WPOOL_SLOTS; i++) {
                if (!p->slots[i]) {
                    w->pool = p;
                    w->slot = i;
                    p->slots[i] = w;
                    p->count++;
                    ReleaseSRWLockExclusive(&p->lock);
                    ReleaseSRWLockExclusive(&g_wpool_init_lock);
                    SetEvent(p->hWake);
                    return p;
                }
            }
        }

        ReleaseSRWLockExclusive(&p->lock);
    }
    ReleaseSRWLockExclusive(&g_wpool_init_lock);
    return NULL;
}

BOOL WINAPI RegisterWaitForSingleObject(PHANDLE phNewWaitObject, HANDLE hObject,
                                        WAITORTIMERCALLBACK Callback, PVOID Context,
                                        ULONG dwMilliseconds, ULONG dwFlags)
{
    if (!phNewWaitObject || !hObject || hObject == INVALID_HANDLE_VALUE || !Callback) {
        nt_set_last_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    *phNewWaitObject = NULL;

    PetraRegWait *w =
        (PetraRegWait *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(PetraRegWait));
    if (!w) {
        nt_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }

    w->magic = PETRA_WAIT_MAGIC;
    w->refs = 2; /* 1 for UnregisterWaitEx, 1 for pool slot */
    w->state = 0;
    w->unreg = 0;
    w->slot = -1;
    w->hObject = hObject;
    w->callback = Callback;
    w->context = Context;
    w->timeout_ms = dwMilliseconds;
    w->deadline_ms = (dwMilliseconds == INFINITE) ? ~0ULL : (GetTickCount64() + dwMilliseconds);
    w->flags = dwFlags;

    if (!wpool_acquire_slot(w)) {
        HeapFree(GetProcessHeap(), 0, w);
        nt_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }

    *phNewWaitObject = (HANDLE)w;
    return TRUE;
}

BOOL WINAPI UnregisterWaitEx(HANDLE WaitHandle, HANDLE CompletionEvent)
{
    if (!WaitHandle) {
        nt_set_last_error(ERROR_INVALID_HANDLE);
        return FALSE;
    }

    PetraRegWait *w = (PetraRegWait *)WaitHandle;
    if (w->magic != PETRA_WAIT_MAGIC) {
        nt_set_last_error(ERROR_INVALID_HANDLE);
        return FALSE;
    }

    PetraWaitPool *p = w->pool;
    int need_wait = 0;

    if (p) {
        AcquireSRWLockExclusive(&p->lock);
        w->unreg = 1;

        if (w->state == 0) {
            wpool_detach_locked(p, w);
            w->state = 2;
        } else if (w->state == 1) {
            need_wait = 1;
        }

        ReleaseSRWLockExclusive(&p->lock);

        if (p->hWake) {
            SetEvent(p->hWake);
        }
    }

    if (need_wait && CompletionEvent != NULL && p && GetCurrentThreadId() != p->tid) {
        for (;;) {
            LONG st = w->state;
            if (st == 2) {
                break;
            }

            RtlWaitOnAddress((PVOID)&w->state, &st, sizeof(LONG), NULL);
        }
    }

    if (CompletionEvent && CompletionEvent != INVALID_HANDLE_VALUE) {
        SetEvent(CompletionEvent);
    }

    petra_wait_release(w);
    return TRUE;
}

BOOL WINAPI UnregisterWait(HANDLE WaitHandle) { return UnregisterWaitEx(WaitHandle, NULL); }

/* --------------------------------------------------- CreateTimerQueueTimer */
#define PETRA_TQT_MAGIC 0x50545154u /* 'PTQT' */

typedef struct _PetraTqTimer {
    volatile LONG magic; /* cleared by DeleteTimerQueueTimer */
    volatile LONG refs;  /* the timer thread and the caller's handle */
    volatile LONG stop;
    volatile LONG in_cb;
    volatile LONG changed;
    DWORD tid; /* set by the timer thread before any callback */
    HANDLE hWake;
    WAITORTIMERCALLBACK callback;
    PVOID param;
    volatile ULONG due_ms;
    volatile ULONG period_ms;
    ULONG flags;
    PVOID volatile done; /* NULL, the completion event, or TQT_EXITED */
} PetraTqTimer;

#define TQT_EXITED ((PVOID)(LONG_PTR) - 1)

static void petra_tqt_release(PetraTqTimer *t)
{
    if (_InterlockedDecrement(&t->refs) == 0) {
        CloseHandle(t->hWake);
        HeapFree(GetProcessHeap(), 0, t);
    }
}

static DWORD WINAPI petra_tqt_proc(LPVOID arg)
{
    PetraTqTimer *t = (PetraTqTimer *)arg;
    t->tid = GetCurrentThreadId();
    ULONG wait_ms = t->due_ms;
    while (!t->stop) {
        DWORD r = WaitForSingleObject(t->hWake, wait_ms);

        if (t->stop) {
            break;
        }

        if (r == WAIT_OBJECT_0) {
            /* Two changes in a row can leave a wake-up without a change. */
            if (_InterlockedExchange(&t->changed, 0)) {
                wait_ms = t->due_ms;
            }

            continue;
        }

        if (r != WAIT_TIMEOUT) {
            break;
        }

        _InterlockedExchange(&t->in_cb, 1);

        if (!t->stop) {
            t->callback(t->param, TRUE);
        }

        _InterlockedExchange(&t->in_cb, 0);

        if (t->period_ms == 0 || (t->flags & WT_EXECUTEONLYONCE)) {
            break;
        }

        wait_ms = t->period_ms;
    }

    PVOID ev = _InterlockedExchangePointer(&t->done, TQT_EXITED);
    if (ev) {
        SetEvent((HANDLE)ev);
    }

    RtlWakeAddressAll((PVOID)&t->done);
    petra_tqt_release(t);
    return 0;
}

BOOL WINAPI CreateTimerQueueTimer(PHANDLE phNewTimer, HANDLE TimerQueue,
                                  WAITORTIMERCALLBACK Callback, PVOID Parameter, DWORD DueTime,
                                  DWORD Period, ULONG Flags)
{
    (void)TimerQueue;

    if (!phNewTimer || !Callback) {
        nt_set_last_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    *phNewTimer = NULL;

    PetraTqTimer *t =
        (PetraTqTimer *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(PetraTqTimer));
    if (!t) {
        nt_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }

    t->magic = PETRA_TQT_MAGIC;
    t->refs = 2;
    t->hWake = CreateEventW(NULL, FALSE, FALSE, NULL);
    t->callback = Callback;
    t->param = Parameter;
    t->due_ms = DueTime;
    t->period_ms = Period;
    t->flags = Flags;

    if (!t->hWake) {
        HeapFree(GetProcessHeap(), 0, t);
        return FALSE;
    }

    /* The callback can run, and delete the timer, before CreateThread returns:
       store the handle first and leave t alone afterwards. */
    *phNewTimer = (HANDLE)t;
    DWORD tid;

    HANDLE th = CreateThread(NULL, 65536, petra_tqt_proc, t, 0, &tid);
    if (!th) {
        *phNewTimer = NULL;
        CloseHandle(t->hWake);
        HeapFree(GetProcessHeap(), 0, t);
        return FALSE;
    }

    CloseHandle(th);
    return TRUE;
}

BOOL WINAPI ChangeTimerQueueTimer(HANDLE TimerQueue, HANDLE Timer, ULONG DueTime, ULONG Period)
{
    (void)TimerQueue;

    PetraTqTimer *t = (PetraTqTimer *)Timer;
    if (!t || t->magic != PETRA_TQT_MAGIC) {
        nt_set_last_error(ERROR_INVALID_HANDLE);
        return FALSE;
    }

    t->due_ms = DueTime;
    t->period_ms = Period;
    _InterlockedExchange(&t->changed, 1);
    SetEvent(t->hWake);
    return TRUE;
}

/* CompletionEvent: INVALID_HANDLE_VALUE waits for a running callback; an event
   is set once no callback runs any more; NULL does neither. As in Windows, the
   last two fail with ERROR_IO_PENDING while a callback is running, although
   the timer is deleted. */
BOOL WINAPI DeleteTimerQueueTimer(HANDLE TimerQueue, HANDLE Timer, HANDLE CompletionEvent)
{
    (void)TimerQueue;

    PetraTqTimer *t = (PetraTqTimer *)Timer;
    if (!t || _InterlockedCompareExchange(&t->magic, 0, PETRA_TQT_MAGIC) != PETRA_TQT_MAGIC) {
        nt_set_last_error(ERROR_INVALID_HANDLE);
        return FALSE;
    }

    BOOL pending = FALSE;
    _InterlockedExchange(&t->stop, 1);
    SetEvent(t->hWake);

    if (CompletionEvent == INVALID_HANDLE_VALUE) {
        while (GetCurrentThreadId() != t->tid) {
            PVOID cur = t->done;
            if (cur == TQT_EXITED) {
                break;
            }

            RtlWaitOnAddress((PVOID)&t->done, &cur, sizeof cur, NULL);
        }
    } else {
        pending = t->in_cb != 0;

        if (CompletionEvent &&
            _InterlockedCompareExchangePointer(&t->done, CompletionEvent, NULL) == TQT_EXITED) {
            SetEvent(CompletionEvent);
        }
    }

    petra_tqt_release(t);

    if (pending) {
        nt_set_last_error(ERROR_IO_PENDING);
        return FALSE;
    }

    return TRUE;
}

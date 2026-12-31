/* ntdll32.c -- Independently written 32-bit SysWOW64 ntdll.dll for PetraOS WoW64.
 *
 * Compiled for x86 (/nodefaultlib) linking only x86 kernel32.lib.
 * Provides Ring-3 TEB32/PEB32 accessors, TLS/FLS, QPC/Tick/FileTime,
 * Heap/Local/Global allocators, CRITICAL_SECTION, SRWLOCK, CONDITION_VARIABLE,
 * InitOnce, SList, WaitOnAddress/WakeByAddress*, key/cursor state, rect
 * helpers, and common Rtl* / Nt* routines.
 */
#define WIN32_LEAN_AND_MEAN
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
typedef LONG NTSTATUS;
#include <ntstatus.h>
#include <intrin.h>
#include <stdint.h>
#include <stddef.h>

#pragma warning(disable : 4100 4273 4733)
#pragma function(memcpy, memset)
#undef RtlMoveMemory
#undef RtlCopyMemory
#undef RtlZeroMemory
#undef RtlFillMemory
#undef RtlEqualMemory

int _fltused = 1;

/* TEB32 / PEB32 offsets (must match kernel/core/pe.h & kernel/core/proc.c) */
#define TEB32_OFF_STACK_BASE  0x04u
#define TEB32_OFF_STACK_LIMIT 0x08u
#define TEB32_OFF_SELF        0x18u
#define TEB32_OFF_PID         0x20u
#define TEB32_OFF_TID         0x24u
#define TEB32_OFF_PEB         0x30u
#define TEB32_OFF_LAST_ERROR  0x34u
#define TEB32_OFF_KEY_STATE   0x800u
#define TEB32_OFF_TLS_SLOTS   0xE10u
#define TEB32_OFF_TLS_EXP     0xF94u
#define TEB32_OFF_FLS_SLOTS   0x1000u

#define PEB32_OFF_PROCESS_HEAP 0x18u
#define PEB32_TO_FLS_MASK      0x3700u /* INFO_FLS_MASK - INFO_PEB */

#define TLS_SLOTS_COUNT     64u
#define TLS_EXP_SLOTS_COUNT 1024u
#define FLS_SLOTS_COUNT     64u

#define WOW64_TIME_PAGE_VA  0x7F010000u
#define WOW64_INPUT_PAGE_VA 0x7F011000u

#define UKEY_DOWN                 0x80000000u
#define UKEY_PRESSES              0x3FFFFFFFu
#define NtCurrentThread()         ((HANDLE)(LONG_PTR) - 2)
#define FILE_WRITE_TO_END_OF_FILE 0xFFFFFFFFu

typedef struct _PETRA_TIME_PAGE {
    volatile ULONG seq;
    ULONG flags;
    ULONG64 tsc0;
    ULONG64 qpc0;
    ULONG64 qpc_freq;
    ULONG64 tsc_mult;
    ULONG64 wall_base_ft;
} PETRA_TIME_PAGE;

typedef struct _PETRA_INPUT_PAGE {
    volatile ULONG64 cursor;
    volatile ULONG key[256];
} PETRA_INPUT_PAGE;

typedef struct _PETRA_UNICODE_STRING {
    USHORT Length;
    USHORT MaximumLength;
    PWSTR Buffer;
} PETRA_UNICODE_STRING, *PPETRA_UNICODE_STRING;

typedef struct _PETRA_ANSI_STRING {
    USHORT Length;
    USHORT MaximumLength;
    PSTR Buffer;
} PETRA_ANSI_STRING, *PPETRA_ANSI_STRING;

/* --------------------------------------------------- Memory intrinsics */

void *__cdecl memcpy(void *dst, const void *src, size_t n)
{
    __movsb((BYTE *)dst, (const BYTE *)src, n);
    return dst;
}

void *__cdecl memset(void *dst, int c, size_t n)
{
    __stosb((BYTE *)dst, (BYTE)c, n);
    return dst;
}

VOID NTAPI RtlMoveMemory(VOID *dst, const VOID *src, SIZE_T n)
{
    BYTE *d = (BYTE *)dst;

    const BYTE *s = (const BYTE *)src;
    if (d == s || n == 0) {
        return;
    }

    if (d < s || d >= s + n) {
        __movsb(d, s, n);
    } else {
        d += n;
        s += n;
        while (n--) {
            *--d = *--s;
        }
    }
}

VOID NTAPI RtlCopyMemory(VOID *dst, const VOID *src, SIZE_T n)
{
    __movsb((BYTE *)dst, (const BYTE *)src, n);
}

VOID NTAPI RtlZeroMemory(VOID *dst, SIZE_T n) { __stosb((BYTE *)dst, 0, n); }

VOID NTAPI RtlFillMemory(VOID *dst, SIZE_T n, BYTE fill) { __stosb((BYTE *)dst, fill, n); }

SIZE_T NTAPI RtlCompareMemory(const VOID *a, const VOID *b, SIZE_T n)
{
    const BYTE *pa = (const BYTE *)a, *pb = (const BYTE *)b;
    SIZE_T i = 0;
    while (i < n && pa[i] == pb[i]) {
        i++;
    }
    return i;
}

BOOLEAN NTAPI RtlEqualMemory(const VOID *a, const VOID *b, SIZE_T n)
{
    return RtlCompareMemory(a, b, n) == n ? TRUE : FALSE;
}

/* --------------------------------------------------- TEB32 / PEB32 / TLS / FLS */

static __forceinline DWORD teb_get_last_error(void) { return __readfsdword(TEB32_OFF_LAST_ERROR); }

static __forceinline void teb_set_last_error(DWORD err)
{
    __writefsdword(TEB32_OFF_LAST_ERROR, err);
}

DWORD WINAPI GetLastError(VOID) { return teb_get_last_error(); }
VOID WINAPI SetLastError(DWORD err) { teb_set_last_error(err); }
DWORD NTAPI RtlGetLastWin32Error(VOID) { return teb_get_last_error(); }
VOID NTAPI RtlSetLastWin32Error(DWORD err) { teb_set_last_error(err); }

DWORD WINAPI GetCurrentThreadId(VOID) { return __readfsdword(TEB32_OFF_TID); }
DWORD WINAPI GetCurrentProcessId(VOID) { return __readfsdword(TEB32_OFF_PID); }
HANDLE WINAPI GetCurrentProcess(VOID) { return (HANDLE)(LONG_PTR)-1; }
HANDLE WINAPI GetCurrentThread(VOID) { return NtCurrentThread(); }

PVOID NTAPI RtlGetCurrentPeb(VOID) { return (PVOID)(ULONG_PTR)__readfsdword(TEB32_OFF_PEB); }

HANDLE WINAPI GetProcessHeap(VOID)
{
    DWORD peb = __readfsdword(TEB32_OFF_PEB);
    return peb ? *(HANDLE *)(ULONG_PTR)(peb + PEB32_OFF_PROCESS_HEAP) : NULL;
}

VOID WINAPI GetCurrentThreadStackLimits(PULONG_PTR LowLimit, PULONG_PTR HighLimit)
{
    if (LowLimit) {
        *LowLimit = (ULONG_PTR)__readfsdword(TEB32_OFF_STACK_LIMIT);
    }

    if (HighLimit) {
        *HighLimit = (ULONG_PTR)__readfsdword(TEB32_OFF_STACK_BASE);
    }
}

LPVOID WINAPI TlsGetValue(DWORD idx)
{
    if (idx < TLS_SLOTS_COUNT) {
        teb_set_last_error(0);
        return (LPVOID)(ULONG_PTR)__readfsdword(TEB32_OFF_TLS_SLOTS + idx * 4u);
    }

    if (idx < TLS_SLOTS_COUNT + TLS_EXP_SLOTS_COUNT) {
        DWORD exp = __readfsdword(TEB32_OFF_TLS_EXP);
        teb_set_last_error(0);
        return exp ? ((LPVOID *)(ULONG_PTR)exp)[idx - TLS_SLOTS_COUNT] : NULL;
    }

    teb_set_last_error(ERROR_INVALID_PARAMETER);
    return NULL;
}

BOOL WINAPI TlsSetValue(DWORD idx, LPVOID val)
{
    if (idx < TLS_SLOTS_COUNT) {
        __writefsdword(TEB32_OFF_TLS_SLOTS + idx * 4u, (DWORD)(ULONG_PTR)val);
        return TRUE;
    }

    if (idx < TLS_SLOTS_COUNT + TLS_EXP_SLOTS_COUNT) {
        DWORD exp = __readfsdword(TEB32_OFF_TLS_EXP);
        if (!exp) {
            LPVOID p = VirtualAlloc(NULL, TLS_EXP_SLOTS_COUNT * sizeof(LPVOID),
                                    MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            if (!p) {
                teb_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
                return FALSE;
            }

            exp = (DWORD)(ULONG_PTR)p;
            __writefsdword(TEB32_OFF_TLS_EXP, exp);
        }

        ((LPVOID *)(ULONG_PTR)exp)[idx - TLS_SLOTS_COUNT] = val;
        return TRUE;
    }

    teb_set_last_error(ERROR_INVALID_PARAMETER);
    return FALSE;
}

static __forceinline int fls_slot_valid(DWORD idx)
{
    if (idx >= FLS_SLOTS_COUNT) {
        return 0;
    }

    DWORD peb = __readfsdword(TEB32_OFF_PEB);
    if (!peb) {
        return 0;
    }

    ULONG64 mask = *(volatile ULONG64 *)(ULONG_PTR)(peb + PEB32_TO_FLS_MASK);
    return ((mask >> idx) & 1ULL) ? 1 : 0;
}

PVOID WINAPI FlsGetValue(DWORD idx)
{
    if (!fls_slot_valid(idx)) {
        teb_set_last_error(ERROR_INVALID_PARAMETER);
        return NULL;
    }

    teb_set_last_error(0);
    return (PVOID)(ULONG_PTR)__readfsdword(TEB32_OFF_FLS_SLOTS + idx * 4u);
}

PVOID WINAPI FlsGetValue2(DWORD idx)
{
    if (!fls_slot_valid(idx)) {
        teb_set_last_error(ERROR_INVALID_PARAMETER);
        return NULL;
    }

    return (PVOID)(ULONG_PTR)__readfsdword(TEB32_OFF_FLS_SLOTS + idx * 4u);
}

BOOL WINAPI FlsSetValue(DWORD idx, PVOID val)
{
    if (!fls_slot_valid(idx)) {
        teb_set_last_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    __writefsdword(TEB32_OFF_FLS_SLOTS + idx * 4u, (DWORD)(ULONG_PTR)val);
    return TRUE;
}

/* --------------------------------------------------- Kernel bridge helpers */

typedef LPVOID(WINAPI *PFN_KHeapAlloc)(HANDLE, DWORD, SIZE_T);
typedef BOOL(WINAPI *PFN_KHeapFree)(HANDLE, DWORD, LPVOID);
typedef LPVOID(WINAPI *PFN_KHeapReAlloc)(HANDLE, DWORD, LPVOID, SIZE_T);
typedef SIZE_T(WINAPI *PFN_KHeapSize)(HANDLE, DWORD, LPCVOID);
typedef BOOL(WINAPI *PFN_KWaitOnAddress)(volatile VOID *, PVOID, SIZE_T, DWORD);
typedef VOID(WINAPI *PFN_KWakeByAddress)(PVOID);
typedef ULONG64(WINAPI *PFN_QueryTime)(DWORD);

static volatile LONG g_k32_init = 0;
static PFN_KHeapAlloc g_pKHeapAlloc = NULL;
static PFN_KHeapFree g_pKHeapFree = NULL;
static PFN_KHeapReAlloc g_pKHeapReAlloc = NULL;
static PFN_KHeapSize g_pKHeapSize = NULL;
static PFN_KWaitOnAddress g_pKWaitOnAddress = NULL;
static PFN_KWakeByAddress g_pKWakeSingle = NULL;
static PFN_KWakeByAddress g_pKWakeAll = NULL;
static PFN_QueryTime g_pQueryTime = NULL;

static void ensure_k32_procs(void)
{
    if (g_k32_init) {
        return;
    }

    DWORD saved = teb_get_last_error();

    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    if (k32) {
        g_pKHeapAlloc = (PFN_KHeapAlloc)GetProcAddress(k32, "_PetraKernelHeapAlloc");
        g_pKHeapFree = (PFN_KHeapFree)GetProcAddress(k32, "_PetraKernelHeapFree");
        g_pKHeapReAlloc = (PFN_KHeapReAlloc)GetProcAddress(k32, "_PetraKernelHeapReAlloc");
        g_pKHeapSize = (PFN_KHeapSize)GetProcAddress(k32, "_PetraKernelHeapSize");
        g_pKWaitOnAddress = (PFN_KWaitOnAddress)GetProcAddress(k32, "_PetraKernelWaitOnAddress");
        g_pKWakeSingle = (PFN_KWakeByAddress)GetProcAddress(k32, "_PetraKernelWakeByAddressSingle");
        g_pKWakeAll = (PFN_KWakeByAddress)GetProcAddress(k32, "_PetraKernelWakeByAddressAll");
        g_pQueryTime = (PFN_QueryTime)GetProcAddress(k32, "_PetraQueryTime");
    }

    _InterlockedExchange(&g_k32_init, 1);
    teb_set_last_error(saved);
}

/* --------------------------------------------------- Time / QPC */

static uint64_t umul128_hi(uint64_t a, uint64_t b, uint64_t *lo_out)
{
    uint64_t a_lo = (uint32_t)a, a_hi = a >> 32;
    uint64_t b_lo = (uint32_t)b, b_hi = b >> 32;
    uint64_t p0 = a_lo * b_lo;
    uint64_t p1 = a_lo * b_hi;
    uint64_t p2 = a_hi * b_lo;
    uint64_t p3 = a_hi * b_hi;
    uint64_t mid = (p0 >> 32) + (uint32_t)p1 + (uint32_t)p2;
    *lo_out = (p0 & 0xFFFFFFFFULL) | (mid << 32);
    return p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);
}

static volatile LONG64 g_qpc_last = 0;

static ULONG64 read_qpc_us(ULONG64 *out_wall_base)
{
    const PETRA_TIME_PAGE *tp = (const PETRA_TIME_PAGE *)(ULONG_PTR)WOW64_TIME_PAGE_VA;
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
        ULONG64 lo = 0;
        ULONG64 hi = umul128_hi(dt, mult, &lo);
        ULONG64 us = qpc0 + ((hi << 24) | (lo >> 40));

        ULONG64 cur = (ULONG64)_InterlockedCompareExchange64(&g_qpc_last, 0, 0);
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

    ensure_k32_procs();
    ULONG64 us = g_pQueryTime ? g_pQueryTime(0) : 0ULL;

    if (out_wall_base) {
        *out_wall_base = 0ULL;
    }

    return us;
}

BOOL WINAPI QueryPerformanceCounter(LARGE_INTEGER *lpPerformanceCount)
{
    if (!lpPerformanceCount) {
        teb_set_last_error(ERROR_NOACCESS);
        return FALSE;
    }

    lpPerformanceCount->QuadPart = (LONGLONG)read_qpc_us(NULL);
    return TRUE;
}

BOOL WINAPI QueryPerformanceFrequency(LARGE_INTEGER *lpFrequency)
{
    if (!lpFrequency) {
        teb_set_last_error(ERROR_NOACCESS);
        return FALSE;
    }

    const PETRA_TIME_PAGE *tp = (const PETRA_TIME_PAGE *)(ULONG_PTR)WOW64_TIME_PAGE_VA;
    lpFrequency->QuadPart = (LONGLONG)(tp->qpc_freq ? tp->qpc_freq : 1000000ULL);
    return TRUE;
}

ULONGLONG WINAPI GetTickCount64(VOID)
{
    const PETRA_TIME_PAGE *tp = (const PETRA_TIME_PAGE *)(ULONG_PTR)WOW64_TIME_PAGE_VA;
    if (tp->flags & 1u) {
        return read_qpc_us(NULL) / 1000ULL;
    }

    ensure_k32_procs();
    return g_pQueryTime ? g_pQueryTime(1) : 0ULL;
}

DWORD WINAPI GetTickCount(VOID) { return (DWORD)GetTickCount64(); }

VOID WINAPI GetSystemTimeAsFileTime(LPFILETIME lpSystemTimeAsFileTime)
{
    if (!lpSystemTimeAsFileTime) {
        return;
    }

    const PETRA_TIME_PAGE *tp = (const PETRA_TIME_PAGE *)(ULONG_PTR)WOW64_TIME_PAGE_VA;
    ULONG64 ft;

    if (tp->flags & 1u) {
        ULONG64 wbase = 0;
        ULONG64 us = read_qpc_us(&wbase);
        ft = wbase + us * 10ULL;
    } else {
        ensure_k32_procs();
        ft = g_pQueryTime ? g_pQueryTime(2) : 0ULL;
    }

    lpSystemTimeAsFileTime->dwLowDateTime = (DWORD)(ft & 0xFFFFFFFFULL);
    lpSystemTimeAsFileTime->dwHighDateTime = (DWORD)(ft >> 32);
}

VOID WINAPI GetSystemTimePreciseAsFileTime(LPFILETIME lpSystemTimeAsFileTime)
{
    GetSystemTimeAsFileTime(lpSystemTimeAsFileTime);
}

LONG NTAPI NtQueryPerformanceCounter(PLARGE_INTEGER Counter, PLARGE_INTEGER Frequency)
{
    if (Counter) {
        QueryPerformanceCounter(Counter);
    }

    if (Frequency) {
        QueryPerformanceFrequency(Frequency);
    }

    return 0;
}

LONG NTAPI NtQuerySystemTime(PLARGE_INTEGER SystemTime)
{
    if (SystemTime) {
        FILETIME ft;
        GetSystemTimeAsFileTime(&ft);
        SystemTime->LowPart = ft.dwLowDateTime;
        SystemTime->HighPart = (LONG)ft.dwHighDateTime;
    }

    return 0;
}

BOOL NTAPI RtlQueryPerformanceCounter(PLARGE_INTEGER Counter)
{
    return QueryPerformanceCounter(Counter);
}

BOOL NTAPI RtlQueryPerformanceFrequency(PLARGE_INTEGER Frequency)
{
    return QueryPerformanceFrequency(Frequency);
}

/* --------------------------------------------------- Heap / Local / Global */

LPVOID WINAPI HeapAlloc(HANDLE hHeap, DWORD dwFlags, SIZE_T dwBytes)
{
    ensure_k32_procs();
    return g_pKHeapAlloc ? g_pKHeapAlloc(hHeap, dwFlags, dwBytes) : NULL;
}

BOOL WINAPI HeapFree(HANDLE hHeap, DWORD dwFlags, LPVOID lpMem)
{
    if (!lpMem) {
        return TRUE;
    }

    ensure_k32_procs();
    return g_pKHeapFree ? g_pKHeapFree(hHeap, dwFlags, lpMem) : FALSE;
}

LPVOID WINAPI HeapReAlloc(HANDLE hHeap, DWORD dwFlags, LPVOID lpMem, SIZE_T dwBytes)
{
    ensure_k32_procs();
    return g_pKHeapReAlloc ? g_pKHeapReAlloc(hHeap, dwFlags, lpMem, dwBytes) : NULL;
}

SIZE_T WINAPI HeapSize(HANDLE hHeap, DWORD dwFlags, LPCVOID lpMem)
{
    ensure_k32_procs();
    return g_pKHeapSize ? g_pKHeapSize(hHeap, dwFlags, lpMem) : (SIZE_T)-1;
}

BOOL WINAPI HeapLock(HANDLE hHeap)
{
    (void)hHeap;
    return TRUE;
}
BOOL WINAPI HeapUnlock(HANDLE hHeap)
{
    (void)hHeap;
    return TRUE;
}

PVOID NTAPI RtlAllocateHeap(PVOID HeapHandle, ULONG Flags, SIZE_T Size)
{
    return HeapAlloc((HANDLE)HeapHandle, Flags, Size);
}

PVOID NTAPI RtlReAllocateHeap(PVOID HeapHandle, ULONG Flags, PVOID BaseAddress, SIZE_T Size)
{
    return HeapReAlloc((HANDLE)HeapHandle, Flags, BaseAddress, Size);
}

BOOLEAN NTAPI RtlFreeHeap(PVOID HeapHandle, ULONG Flags, PVOID BaseAddress)
{
    return HeapFree((HANDLE)HeapHandle, Flags, BaseAddress) ? TRUE : FALSE;
}

SIZE_T NTAPI RtlSizeHeap(PVOID HeapHandle, ULONG Flags, LPCVOID BaseAddress)
{
    return HeapSize((HANDLE)HeapHandle, Flags, BaseAddress);
}

PVOID NTAPI RtlCreateHeap(ULONG Flags, PVOID HeapBase, SIZE_T ReserveSize, SIZE_T CommitSize,
                          PVOID Lock, PVOID Parameters)
{
    (void)Flags;
    (void)HeapBase;
    (void)ReserveSize;
    (void)CommitSize;
    (void)Lock;
    (void)Parameters;
    return (PVOID)GetProcessHeap();
}

PVOID NTAPI RtlDestroyHeap(PVOID HeapHandle)
{
    (void)HeapHandle;
    return NULL;
}

HLOCAL WINAPI LocalAlloc(UINT uFlags, SIZE_T uBytes)
{
    DWORD hf = (uFlags & LMEM_ZEROINIT) ? HEAP_ZERO_MEMORY : 0u;
    return (HLOCAL)HeapAlloc(GetProcessHeap(), hf, uBytes ? uBytes : 1u);
}

HLOCAL WINAPI LocalFree(HLOCAL hMem)
{
    if (!hMem) {
        return NULL;
    }

    return HeapFree(GetProcessHeap(), 0, (LPVOID)hMem) ? NULL : hMem;
}

HLOCAL WINAPI LocalReAlloc(HLOCAL hMem, SIZE_T uBytes, UINT uFlags)
{
    DWORD hf = (uFlags & LMEM_ZEROINIT) ? HEAP_ZERO_MEMORY : 0u;

    if (!hMem) {
        return LocalAlloc(uFlags, uBytes);
    }

    return (HLOCAL)HeapReAlloc(GetProcessHeap(), hf, (LPVOID)hMem, uBytes);
}

SIZE_T WINAPI LocalSize(HLOCAL hMem)
{
    SIZE_T s = hMem ? HeapSize(GetProcessHeap(), 0, (LPCVOID)hMem) : (SIZE_T)-1;
    return s == (SIZE_T)-1 ? 0 : s;
}

LPVOID WINAPI LocalLock(HLOCAL hMem) { return (LPVOID)hMem; }
BOOL WINAPI LocalUnlock(HLOCAL hMem)
{
    (void)hMem;
    return FALSE;
}

HGLOBAL WINAPI GlobalAlloc(UINT uFlags, SIZE_T dwBytes)
{
    DWORD hf = (uFlags & GMEM_ZEROINIT) ? HEAP_ZERO_MEMORY : 0u;
    return (HGLOBAL)HeapAlloc(GetProcessHeap(), hf, dwBytes ? dwBytes : 1u);
}

HGLOBAL WINAPI GlobalFree(HGLOBAL hMem)
{
    if (!hMem) {
        return NULL;
    }

    return HeapFree(GetProcessHeap(), 0, (LPVOID)hMem) ? NULL : hMem;
}

HGLOBAL WINAPI GlobalReAlloc(HGLOBAL hMem, SIZE_T dwBytes, UINT uFlags)
{
    DWORD hf = (uFlags & GMEM_ZEROINIT) ? HEAP_ZERO_MEMORY : 0u;

    if (!hMem) {
        return GlobalAlloc(uFlags, dwBytes);
    }

    return (HGLOBAL)HeapReAlloc(GetProcessHeap(), hf, (LPVOID)hMem, dwBytes);
}

SIZE_T WINAPI GlobalSize(HGLOBAL hMem)
{
    SIZE_T s = hMem ? HeapSize(GetProcessHeap(), 0, (LPCVOID)hMem) : (SIZE_T)-1;
    return s == (SIZE_T)-1 ? 0 : s;
}

LPVOID WINAPI GlobalLock(HGLOBAL hMem) { return (LPVOID)hMem; }
BOOL WINAPI GlobalUnlock(HGLOBAL hMem)
{
    (void)hMem;
    return FALSE;
}

/* --------------------------------------------------- Synchronization */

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

BOOL WINAPI WaitOnAddress(volatile VOID *Address, PVOID CompareAddress, SIZE_T AddressSize,
                          DWORD dwMilliseconds)
{
    if (!Address || !CompareAddress ||
        (AddressSize != 1 && AddressSize != 2 && AddressSize != 4 && AddressSize != 8)) {
        teb_set_last_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    ULONG64 cmp_val = woa_load(CompareAddress, AddressSize);
    if (woa_load(Address, AddressSize) != cmp_val) {
        return TRUE;
    }

    if (dwMilliseconds == 0) {
        teb_set_last_error(ERROR_TIMEOUT);
        return FALSE;
    }

    for (int i = 0; i < 16; i++) {
        _mm_pause();

        if (woa_load(Address, AddressSize) != cmp_val) {
            return TRUE;
        }
    }
    ensure_k32_procs();
    return g_pKWaitOnAddress ? g_pKWaitOnAddress(Address, &cmp_val, AddressSize, dwMilliseconds)
                             : FALSE;
}

VOID WINAPI WakeByAddressSingle(PVOID Address)
{
    ensure_k32_procs();

    if (g_pKWakeSingle) {
        g_pKWakeSingle(Address);
    }
}

VOID WINAPI WakeByAddressAll(PVOID Address)
{
    ensure_k32_procs();

    if (g_pKWakeAll) {
        g_pKWakeAll(Address);
    }
}

LONG NTAPI RtlWaitOnAddress(volatile VOID *Address, PVOID CompareAddress, SIZE_T AddressSize,
                            PLARGE_INTEGER Timeout)
{
    DWORD ms = INFINITE;

    if (Timeout) {
        LONGLONG v = Timeout->QuadPart;
        if (v == 0) {
            ms = 0;
        } else if (v < 0) {
            ms = (DWORD)((-v + 9999LL) / 10000LL);
        } else {
            ms = 0;
        }
    }

    return WaitOnAddress(Address, CompareAddress, AddressSize, ms) ? STATUS_SUCCESS
                                                                   : STATUS_TIMEOUT;
}

VOID NTAPI RtlWakeAddressSingle(PVOID Address) { WakeByAddressSingle(Address); }
VOID NTAPI RtlWakeAddressAll(PVOID Address) { WakeByAddressAll(Address); }

/* CRITICAL_SECTION (32-bit Windows layout: 24 bytes)
   LockCount: -1 = unlocked, 0 = locked uncontended, >0 = locked with waiters. */

BOOL WINAPI InitializeCriticalSectionEx(LPCRITICAL_SECTION cs, DWORD dwSpinCount, DWORD Flags)
{
    (void)Flags;

    if (!cs) {
        return FALSE;
    }

    cs->DebugInfo = NULL;
    cs->LockCount = -1;
    cs->RecursionCount = 0;
    cs->OwningThread = NULL;
    cs->LockSemaphore = NULL;
    cs->SpinCount = dwSpinCount & ~(DWORD)RTL_CRITICAL_SECTION_ALL_FLAG_BITS;
    return TRUE;
}

BOOL WINAPI InitializeCriticalSectionAndSpinCount(LPCRITICAL_SECTION cs, DWORD dwSpinCount)
{
    return InitializeCriticalSectionEx(cs, dwSpinCount, 0);
}

VOID WINAPI InitializeCriticalSection(LPCRITICAL_SECTION cs)
{
    InitializeCriticalSectionEx(cs, 0, 0);
}

DWORD WINAPI SetCriticalSectionSpinCount(LPCRITICAL_SECTION cs, DWORD dwSpinCount)
{
    if (!cs) {
        return 0;
    }

    DWORD old = (DWORD)cs->SpinCount;
    cs->SpinCount = dwSpinCount & ~(DWORD)RTL_CRITICAL_SECTION_ALL_FLAG_BITS;
    return old;
}

BOOL WINAPI TryEnterCriticalSection(LPCRITICAL_SECTION cs)
{
    if (!cs) {
        return FALSE;
    }

    HANDLE self = (HANDLE)(ULONG_PTR)GetCurrentThreadId();
    if (cs->OwningThread == self) {
        cs->RecursionCount++;
        return TRUE;
    }

    if (_InterlockedCompareExchange(&cs->LockCount, 0, -1) == -1) {
        cs->OwningThread = self;
        cs->RecursionCount = 1;
        return TRUE;
    }

    return FALSE;
}

VOID WINAPI EnterCriticalSection(LPCRITICAL_SECTION cs)
{
    if (!cs) {
        return;
    }

    HANDLE self = (HANDLE)(ULONG_PTR)GetCurrentThreadId();
    if (cs->OwningThread == self) {
        cs->RecursionCount++;
        return;
    }

    if (_InterlockedCompareExchange(&cs->LockCount, 0, -1) == -1) {
        cs->OwningThread = self;
        cs->RecursionCount = 1;
        return;
    }

    DWORD spin = (DWORD)cs->SpinCount;
    if (spin > 4000u) {
        spin = 4000u;
    }

    for (DWORD i = 0; i < spin; i++) {
        _mm_pause();

        if (cs->LockCount == -1 && _InterlockedCompareExchange(&cs->LockCount, 0, -1) == -1) {
            cs->OwningThread = self;
            cs->RecursionCount = 1;
            return;
        }
    }
    for (;;) {
        LONG cur = cs->LockCount;
        if (cur == -1) {
            if (_InterlockedCompareExchange(&cs->LockCount, 1, -1) == -1) {
                cs->OwningThread = self;
                cs->RecursionCount = 1;
                return;
            }

            continue;
        }

        /* Mark contended (LockCount = 1) so owner calls WakeByAddressSingle on leave */
        if (cur == 0) {
            if (_InterlockedCompareExchange(&cs->LockCount, 1, 0) != 0) {
                continue;
            }

            cur = 1;
        }

        WaitOnAddress(&cs->LockCount, &cur, sizeof(LONG), INFINITE);
    }
}

VOID WINAPI LeaveCriticalSection(LPCRITICAL_SECTION cs)
{
    if (!cs) {
        return;
    }

    if (--cs->RecursionCount > 0) {
        return;
    }

    cs->OwningThread = NULL;

    LONG prev = _InterlockedExchange(&cs->LockCount, -1);
    if (prev > 0) {
        WakeByAddressSingle(&cs->LockCount);
    }
}

VOID WINAPI DeleteCriticalSection(LPCRITICAL_SECTION cs)
{
    if (!cs) {
        return;
    }

    cs->OwningThread = NULL;
    cs->RecursionCount = 0;
    cs->LockCount = -1;
}

LONG NTAPI RtlInitializeCriticalSection(LPCRITICAL_SECTION cs)
{
    InitializeCriticalSection(cs);
    return 0;
}
LONG NTAPI RtlInitializeCriticalSectionAndSpinCount(LPCRITICAL_SECTION cs, ULONG spin)
{
    InitializeCriticalSectionAndSpinCount(cs, spin);
    return 0;
}
LONG NTAPI RtlInitializeCriticalSectionEx(LPCRITICAL_SECTION cs, ULONG spin, ULONG flags)
{
    InitializeCriticalSectionEx(cs, spin, flags);
    return 0;
}
LONG NTAPI RtlEnterCriticalSection(LPCRITICAL_SECTION cs)
{
    EnterCriticalSection(cs);
    return 0;
}
BOOLEAN NTAPI RtlTryEnterCriticalSection(LPCRITICAL_SECTION cs)
{
    return TryEnterCriticalSection(cs) ? TRUE : FALSE;
}
LONG NTAPI RtlLeaveCriticalSection(LPCRITICAL_SECTION cs)
{
    LeaveCriticalSection(cs);
    return 0;
}
LONG NTAPI RtlDeleteCriticalSection(LPCRITICAL_SECTION cs)
{
    DeleteCriticalSection(cs);
    return 0;
}

/* SRWLOCK (32-bit: 4 bytes)
   Bits: 0 = exclusive, 1 = waiter flag, 2..31 = shared reader count */
#define SRW_EXCL   1L
#define SRW_WAIT   2L
#define SRW_SH_ONE 4L
#define SRW_SH_MSK (~3L)

VOID WINAPI InitializeSRWLock(PSRWLOCK srw)
{
    if (srw) {
        srw->Ptr = NULL;
    }
}

BOOLEAN WINAPI TryAcquireSRWLockExclusive(PSRWLOCK srw)
{
    if (!srw) {
        return FALSE;
    }

    return _InterlockedCompareExchange((volatile LONG *)&srw->Ptr, SRW_EXCL, 0) == 0 ? TRUE : FALSE;
}

VOID WINAPI AcquireSRWLockExclusive(PSRWLOCK srw)
{
    if (!srw) {
        return;
    }

    volatile LONG *p = (volatile LONG *)&srw->Ptr;
    if (_InterlockedCompareExchange(p, SRW_EXCL, 0) == 0) {
        return;
    }

    for (;;) {
        LONG cur = *p;
        if ((cur & ~SRW_WAIT) == 0) {
            if (_InterlockedCompareExchange(p, cur | SRW_EXCL, cur) == cur) {
                return;
            }

            continue;
        }

        if (!(cur & SRW_WAIT)) {
            if (_InterlockedCompareExchange(p, cur | SRW_WAIT, cur) != cur) {
                continue;
            }

            cur |= SRW_WAIT;
        }

        WaitOnAddress(p, &cur, sizeof(LONG), INFINITE);
    }
}

VOID WINAPI ReleaseSRWLockExclusive(PSRWLOCK srw)
{
    if (!srw) {
        return;
    }

    volatile LONG *p = (volatile LONG *)&srw->Ptr;

    LONG prev = _InterlockedExchange(p, 0);
    if (prev & SRW_WAIT) {
        WakeByAddressAll((PVOID)p);
    }
}

BOOLEAN WINAPI TryAcquireSRWLockShared(PSRWLOCK srw)
{
    if (!srw) {
        return FALSE;
    }

    volatile LONG *p = (volatile LONG *)&srw->Ptr;
    for (;;) {
        LONG cur = *p;
        if (cur & SRW_EXCL) {
            return FALSE;
        }

        if (_InterlockedCompareExchange(p, cur + SRW_SH_ONE, cur) == cur) {
            return TRUE;
        }
    }
}

VOID WINAPI AcquireSRWLockShared(PSRWLOCK srw)
{
    if (!srw) {
        return;
    }

    volatile LONG *p = (volatile LONG *)&srw->Ptr;
    for (;;) {
        LONG cur = *p;
        if (!(cur & SRW_EXCL)) {
            if (_InterlockedCompareExchange(p, cur + SRW_SH_ONE, cur) == cur) {
                return;
            }

            continue;
        }

        if (!(cur & SRW_WAIT)) {
            if (_InterlockedCompareExchange(p, cur | SRW_WAIT, cur) != cur) {
                continue;
            }

            cur |= SRW_WAIT;
        }

        WaitOnAddress(p, &cur, sizeof(LONG), INFINITE);
    }
}

VOID WINAPI ReleaseSRWLockShared(PSRWLOCK srw)
{
    if (!srw) {
        return;
    }

    volatile LONG *p = (volatile LONG *)&srw->Ptr;
    for (;;) {
        LONG cur = *p;

        LONG next = cur - SRW_SH_ONE;
        if ((next & SRW_SH_MSK) == 0) {
            next &= ~SRW_WAIT;
        }

        if (_InterlockedCompareExchange(p, next, cur) == cur) {
            if ((cur & SRW_WAIT) && (next & SRW_SH_MSK) == 0) {
                WakeByAddressAll((PVOID)p);
            }

            return;
        }
    }
}

VOID NTAPI RtlInitializeSRWLock(PSRWLOCK srw) { InitializeSRWLock(srw); }
VOID NTAPI RtlAcquireSRWLockExclusive(PSRWLOCK srw) { AcquireSRWLockExclusive(srw); }
VOID NTAPI RtlAcquireSRWLockShared(PSRWLOCK srw) { AcquireSRWLockShared(srw); }
BOOLEAN NTAPI RtlTryAcquireSRWLockExclusive(PSRWLOCK srw)
{
    return TryAcquireSRWLockExclusive(srw);
}
BOOLEAN NTAPI RtlTryAcquireSRWLockShared(PSRWLOCK srw) { return TryAcquireSRWLockShared(srw); }
VOID NTAPI RtlReleaseSRWLockExclusive(PSRWLOCK srw) { ReleaseSRWLockExclusive(srw); }
VOID NTAPI RtlReleaseSRWLockShared(PSRWLOCK srw) { ReleaseSRWLockShared(srw); }

/* CONDITION_VARIABLE (32-bit: 4-byte generation counter) */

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

    _InterlockedIncrement((volatile LONG *)&cv->Ptr);
    WakeByAddressSingle(&cv->Ptr);
}

VOID WINAPI WakeAllConditionVariable(PCONDITION_VARIABLE cv)
{
    if (!cv) {
        return;
    }

    _InterlockedIncrement((volatile LONG *)&cv->Ptr);
    WakeByAddressAll(&cv->Ptr);
}

BOOL WINAPI SleepConditionVariableCS(PCONDITION_VARIABLE cv, PCRITICAL_SECTION cs,
                                     DWORD dwMilliseconds)
{
    if (!cv || !cs) {
        return FALSE;
    }

    LONG gen = *(volatile LONG *)&cv->Ptr;
    LeaveCriticalSection(cs);
    BOOL ok = WaitOnAddress(&cv->Ptr, &gen, sizeof(LONG), dwMilliseconds);
    EnterCriticalSection(cs);
    return ok;
}

BOOL WINAPI SleepConditionVariableSRW(PCONDITION_VARIABLE cv, PSRWLOCK srw, DWORD dwMilliseconds,
                                      ULONG Flags)
{
    if (!cv || !srw) {
        return FALSE;
    }

    LONG gen = *(volatile LONG *)&cv->Ptr;

    int shared = (Flags & CONDITION_VARIABLE_LOCKMODE_SHARED) != 0;
    if (shared) {
        ReleaseSRWLockShared(srw);
    } else {
        ReleaseSRWLockExclusive(srw);
    }

    BOOL ok = WaitOnAddress(&cv->Ptr, &gen, sizeof(LONG), dwMilliseconds);

    if (shared) {
        AcquireSRWLockShared(srw);
    } else {
        AcquireSRWLockExclusive(srw);
    }

    return ok;
}

VOID NTAPI RtlInitializeConditionVariable(PCONDITION_VARIABLE cv)
{
    InitializeConditionVariable(cv);
}
VOID NTAPI RtlWakeConditionVariable(PCONDITION_VARIABLE cv) { WakeConditionVariable(cv); }
VOID NTAPI RtlWakeAllConditionVariable(PCONDITION_VARIABLE cv) { WakeAllConditionVariable(cv); }
LONG NTAPI RtlSleepConditionVariableCS(PCONDITION_VARIABLE cv, PCRITICAL_SECTION cs,
                                       PLARGE_INTEGER Timeout)
{
    DWORD ms = INFINITE;

    if (Timeout && Timeout->QuadPart < 0) {
        ms = (DWORD)((-Timeout->QuadPart + 9999LL) / 10000LL);
    }

    return SleepConditionVariableCS(cv, cs, ms) ? STATUS_SUCCESS : STATUS_TIMEOUT;
}
LONG NTAPI RtlSleepConditionVariableSRW(PCONDITION_VARIABLE cv, PSRWLOCK srw,
                                        PLARGE_INTEGER Timeout, ULONG Flags)
{
    DWORD ms = INFINITE;

    if (Timeout && Timeout->QuadPart < 0) {
        ms = (DWORD)((-Timeout->QuadPart + 9999LL) / 10000LL);
    }

    return SleepConditionVariableSRW(cv, srw, ms, Flags) ? STATUS_SUCCESS : STATUS_TIMEOUT;
}

/* InitOnce (32-bit: 0 = uninit, 1 = pending, 2 = done, or (ctx | 2) for completed) */
#define IO_STATE_MASK ((1L << INIT_ONCE_CTX_RESERVED_BITS) - 1L)
#define IO_PENDING    1L
#define IO_DONE       2L
VOID WINAPI InitOnceInitialize(PINIT_ONCE once)
{
    if (once) {
        once->Ptr = NULL;
    }
}

BOOL WINAPI InitOnceBeginInitialize(LPINIT_ONCE once, DWORD dwFlags, PBOOL fPending,
                                    LPVOID *lpContext)
{
    if (!once || !fPending) {
        teb_set_last_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    volatile LONG *p = (volatile LONG *)&once->Ptr;
    for (;;) {
        LONG cur = *p;
        if ((cur & IO_STATE_MASK) == IO_DONE) {
            *fPending = FALSE;

            if (lpContext) {
                *lpContext = (LPVOID)(ULONG_PTR)(cur & ~IO_STATE_MASK);
            }

            return TRUE;
        }

        if (dwFlags & INIT_ONCE_CHECK_ONLY) {
            *fPending = FALSE;
            teb_set_last_error(ERROR_GEN_FAILURE);
            return FALSE;
        }

        if (cur == 0) {
            if (_InterlockedCompareExchange(p, IO_PENDING, 0) == 0) {
                *fPending = TRUE;
                return TRUE;
            }

            continue;
        }

        WaitOnAddress(p, &cur, sizeof(LONG), INFINITE);
    }
}

BOOL WINAPI InitOnceComplete(LPINIT_ONCE once, DWORD dwFlags, LPVOID lpContext)
{
    if (!once) {
        return FALSE;
    }

    volatile LONG *p = (volatile LONG *)&once->Ptr;

    if (dwFlags & INIT_ONCE_INIT_FAILED) {
        _InterlockedExchange(p, 0);
        WakeByAddressAll((PVOID)p);
        return TRUE;
    }

    LONG val = ((LONG)(ULONG_PTR)lpContext & ~IO_STATE_MASK) | IO_DONE;
    _InterlockedExchange(p, val);
    WakeByAddressAll((PVOID)p);
    return TRUE;
}

BOOL WINAPI InitOnceExecuteOnce(PINIT_ONCE once, PINIT_ONCE_FN InitFn, PVOID Parameter,
                                LPVOID *Context)
{
    BOOL pending = FALSE;
    if (!InitOnceBeginInitialize(once, 0, &pending, Context)) {
        return FALSE;
    }

    if (!pending) {
        return TRUE;
    }

    PVOID ctx = NULL;
    if (InitFn && InitFn(once, Parameter, &ctx)) {
        InitOnceComplete(once, 0, ctx);

        if (Context) {
            *Context = ctx;
        }

        return TRUE;
    }

    InitOnceComplete(once, INIT_ONCE_INIT_FAILED, NULL);
    return FALSE;
}

/* SList (simple lock-protected 32-bit singly-linked list) */
typedef struct _PETRA_SLIST32 {
    PSLIST_ENTRY next;
    WORD depth;
    WORD seq;
} PETRA_SLIST32;
static SRWLOCK g_slist_lock = SRWLOCK_INIT;

VOID WINAPI InitializeSListHead(PSLIST_HEADER ListHead)
{
    if (ListHead) {
        ListHead->Alignment = 0;
    }
}

PSLIST_ENTRY WINAPI InterlockedPushEntrySList(PSLIST_HEADER ListHead, PSLIST_ENTRY ListEntry)
{
    if (!ListHead || !ListEntry) {
        return NULL;
    }

    PETRA_SLIST32 *h = (PETRA_SLIST32 *)ListHead;
    AcquireSRWLockExclusive(&g_slist_lock);
    PSLIST_ENTRY old = h->next;
    ListEntry->Next = old;
    h->next = ListEntry;
    h->depth++;
    h->seq++;
    ReleaseSRWLockExclusive(&g_slist_lock);
    return old;
}

PSLIST_ENTRY WINAPI InterlockedPopEntrySList(PSLIST_HEADER ListHead)
{
    if (!ListHead) {
        return NULL;
    }

    PETRA_SLIST32 *h = (PETRA_SLIST32 *)ListHead;
    AcquireSRWLockExclusive(&g_slist_lock);

    PSLIST_ENTRY e = h->next;
    if (e) {
        h->next = e->Next;
        h->depth--;
        h->seq++;
    }

    ReleaseSRWLockExclusive(&g_slist_lock);
    return e;
}

PSLIST_ENTRY WINAPI InterlockedFlushSList(PSLIST_HEADER ListHead)
{
    if (!ListHead) {
        return NULL;
    }

    PETRA_SLIST32 *h = (PETRA_SLIST32 *)ListHead;
    AcquireSRWLockExclusive(&g_slist_lock);
    PSLIST_ENTRY e = h->next;
    h->next = NULL;
    h->depth = 0;
    h->seq++;
    ReleaseSRWLockExclusive(&g_slist_lock);
    return e;
}

USHORT WINAPI QueryDepthSList(PSLIST_HEADER ListHead)
{
    return ListHead ? ((const PETRA_SLIST32 *)ListHead)->depth : 0;
}

/* --------------------------------------------------- Key & Cursor State */

static volatile LONG g_async_seen[256];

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
    const PETRA_INPUT_PAGE *ip = (const PETRA_INPUT_PAGE *)(ULONG_PTR)WOW64_INPUT_PAGE_VA;

    ULONG vk = (ULONG)vKey;
    if (vk > 255) {
        return 0;
    }

    vk = vk_generic(vk);
    ULONG k = ip->key[vk];
    LONG now = (LONG)((k & UKEY_PRESSES) | 0x80000000u);

    LONG old = g_async_seen[vk];
    if (old != now) {
        old = _InterlockedExchange(&g_async_seen[vk], now);
    }

    return (SHORT)(((k & UKEY_DOWN) ? 0x8000 : 0) | (old && old != now ? 1 : 0));
}

SHORT WINAPI GetKeyState(int nVirtKey)
{
    ULONG vk = (ULONG)nVirtKey;
    if (vk > 255) {
        return 0;
    }

    BYTE b = __readfsbyte(TEB32_OFF_KEY_STATE + vk_generic(vk));
    return (SHORT)(((b & 0x80) ? 0xFF80 : 0) | (b & 1));
}

BOOL WINAPI GetKeyboardState(PBYTE lpKeyState)
{
    if (!lpKeyState) {
        return FALSE;
    }

    DWORD teb = __readfsdword(TEB32_OFF_SELF);
    if (!teb) {
        return FALSE;
    }

    memcpy(lpKeyState, (const VOID *)(ULONG_PTR)(teb + TEB32_OFF_KEY_STATE), 256);
    return TRUE;
}

BOOL WINAPI GetCursorPos(LPPOINT lpPoint)
{
    if (!lpPoint) {
        return FALSE;
    }

    const PETRA_INPUT_PAGE *ip = (const PETRA_INPUT_PAGE *)(ULONG_PTR)WOW64_INPUT_PAGE_VA;
    ULONG64 c = ip->cursor;
    lpPoint->x = (LONG)(ULONG)(c & 0xFFFFFFFFULL);
    lpPoint->y = (LONG)(ULONG)(c >> 32);
    return TRUE;
}

/* --------------------------------------------------- Rect helpers */

BOOL WINAPI SetRect(LPRECT rc, int x1, int y1, int x2, int y2)
{
    if (!rc) {
        return FALSE;
    }

    rc->left = x1;
    rc->top = y1;
    rc->right = x2;
    rc->bottom = y2;
    return TRUE;
}

BOOL WINAPI SetRectEmpty(LPRECT rc) { return SetRect(rc, 0, 0, 0, 0); }

BOOL WINAPI CopyRect(LPRECT dst, const RECT *src)
{
    if (!dst || !src) {
        return FALSE;
    }

    *dst = *src;
    return TRUE;
}

BOOL WINAPI EqualRect(const RECT *a, const RECT *b)
{
    if (!a || !b) {
        return FALSE;
    }

    return a->left == b->left && a->top == b->top && a->right == b->right && a->bottom == b->bottom;
}

BOOL WINAPI IsRectEmpty(const RECT *rc)
{
    if (!rc) {
        return TRUE;
    }

    return rc->left >= rc->right || rc->top >= rc->bottom;
}

BOOL WINAPI OffsetRect(LPRECT rc, int dx, int dy)
{
    if (!rc) {
        return FALSE;
    }

    rc->left += dx;
    rc->right += dx;
    rc->top += dy;
    rc->bottom += dy;
    return TRUE;
}

BOOL WINAPI InflateRect(LPRECT rc, int dx, int dy)
{
    if (!rc) {
        return FALSE;
    }

    rc->left -= dx;
    rc->right += dx;
    rc->top -= dy;
    rc->bottom += dy;
    return TRUE;
}

BOOL WINAPI IntersectRect(LPRECT dst, const RECT *a, const RECT *b)
{
    if (!dst || !a || !b) {
        return FALSE;
    }

    int l = a->left > b->left ? a->left : b->left;
    int t = a->top > b->top ? a->top : b->top;
    int r = a->right < b->right ? a->right : b->right;

    int bo = a->bottom < b->bottom ? a->bottom : b->bottom;
    if (l >= r || t >= bo) {
        SetRectEmpty(dst);
        return FALSE;
    }

    SetRect(dst, l, t, r, bo);
    return TRUE;
}

BOOL WINAPI UnionRect(LPRECT dst, const RECT *a, const RECT *b)
{
    if (!dst || !a || !b) {
        return FALSE;
    }

    if (IsRectEmpty(a)) {
        *dst = *b;
        return !IsRectEmpty(dst);
    }

    if (IsRectEmpty(b)) {
        *dst = *a;
        return !IsRectEmpty(dst);
    }

    dst->left = a->left < b->left ? a->left : b->left;
    dst->top = a->top < b->top ? a->top : b->top;
    dst->right = a->right > b->right ? a->right : b->right;
    dst->bottom = a->bottom > b->bottom ? a->bottom : b->bottom;
    return TRUE;
}

BOOL WINAPI PtInRect(const RECT *rc, POINT pt)
{
    if (!rc) {
        return FALSE;
    }

    return pt.x >= rc->left && pt.x < rc->right && pt.y >= rc->top && pt.y < rc->bottom;
}

/* --------------------------------------------------- Rtl* & Nt* helpers */

static DWORD g_ptr_cookie = 0x5A3C96A5u;

PVOID NTAPI RtlEncodePointer(PVOID Ptr)
{
    return (PVOID)((ULONG_PTR)Ptr ^ (ULONG_PTR)g_ptr_cookie);
}

PVOID NTAPI RtlDecodePointer(PVOID Ptr)
{
    return (PVOID)((ULONG_PTR)Ptr ^ (ULONG_PTR)g_ptr_cookie);
}

LONG NTAPI RtlGetVersion(PRTL_OSVERSIONINFOW lpVersionInformation)
{
    if (!lpVersionInformation) {
        return STATUS_INVALID_PARAMETER;
    }

    lpVersionInformation->dwMajorVersion = 10;
    lpVersionInformation->dwMinorVersion = 0;
    lpVersionInformation->dwBuildNumber = 19045;
    lpVersionInformation->dwPlatformId = VER_PLATFORM_WIN32_NT;
    lpVersionInformation->szCSDVersion[0] = 0;
    return 0;
}

ULONG NTAPI RtlNtStatusToDosError(LONG Status)
{
    if (Status == 0) {
        return 0;
    }

    if (Status == STATUS_ACCESS_VIOLATION) {
        return ERROR_ACCESS_DENIED;
    }

    if (Status == STATUS_INVALID_HANDLE) {
        return ERROR_INVALID_HANDLE;
    }

    if (Status == STATUS_INVALID_PARAMETER) {
        return ERROR_INVALID_PARAMETER;
    }

    if (Status == STATUS_NO_MEMORY) {
        return ERROR_NOT_ENOUGH_MEMORY;
    }

    if (Status == STATUS_ACCESS_DENIED) {
        return ERROR_ACCESS_DENIED;
    }

    if (Status == STATUS_OBJECT_NAME_NOT_FOUND) {
        return ERROR_FILE_NOT_FOUND;
    }

    if (Status == STATUS_OBJECT_PATH_NOT_FOUND) {
        return ERROR_PATH_NOT_FOUND;
    }

    if (Status == STATUS_OBJECT_NAME_COLLISION) {
        return ERROR_ALREADY_EXISTS;
    }

    if (Status == STATUS_TIMEOUT) {
        return ERROR_TIMEOUT;
    }

    return ERROR_GEN_FAILURE;
}

ULONG NTAPI RtlNtStatusToDosErrorNoTeb(LONG Status) { return RtlNtStatusToDosError(Status); }

VOID NTAPI RtlInitUnicodeString(PPETRA_UNICODE_STRING DestinationString, PCWSTR SourceString)
{
    if (!DestinationString) {
        return;
    }

    if (!SourceString) {
        DestinationString->Length = 0;
        DestinationString->MaximumLength = 0;
        DestinationString->Buffer = NULL;
        return;
    }

    SIZE_T n = 0;
    while (SourceString[n] && n < (UNICODE_STRING_MAX_CHARS - 1u)) {
        n++;
    }
    DestinationString->Length = (USHORT)(n * 2u);
    DestinationString->MaximumLength = (USHORT)((n + 1u) * 2u);
    DestinationString->Buffer = (PWSTR)SourceString;
}

VOID NTAPI RtlInitAnsiString(PPETRA_ANSI_STRING DestinationString, PCSTR SourceString)
{
    if (!DestinationString) {
        return;
    }

    if (!SourceString) {
        DestinationString->Length = 0;
        DestinationString->MaximumLength = 0;
        DestinationString->Buffer = NULL;
        return;
    }

    SIZE_T n = 0;
    while (SourceString[n] && n < (SIZE_T)UNICODE_STRING_MAX_BYTES) {
        n++;
    }
    DestinationString->Length = (USHORT)n;
    DestinationString->MaximumLength = (USHORT)(n + 1u);
    DestinationString->Buffer = (PSTR)SourceString;
}

WCHAR NTAPI RtlUpcaseUnicodeChar(WCHAR c)
{
    return (c >= L'a' && c <= L'z') ? (WCHAR)(c - L'a' + L'A') : c;
}

WCHAR NTAPI RtlDowncaseUnicodeChar(WCHAR c)
{
    return (c >= L'A' && c <= L'Z') ? (WCHAR)(c - L'A' + L'a') : c;
}

LONG NTAPI RtlCompareUnicodeString(const PETRA_UNICODE_STRING *a, const PETRA_UNICODE_STRING *b,
                                   BOOLEAN ci)
{
    if (!a || !b) {
        return 0;
    }

    USHORT na = a->Length / 2u, nb = b->Length / 2u;
    USHORT n = na < nb ? na : nb;
    for (USHORT i = 0; i < n; i++) {
        WCHAR ca = ci ? RtlUpcaseUnicodeChar(a->Buffer[i]) : a->Buffer[i];

        WCHAR cb = ci ? RtlUpcaseUnicodeChar(b->Buffer[i]) : b->Buffer[i];
        if (ca != cb) {
            return (LONG)ca - (LONG)cb;
        }
    }
    return (LONG)na - (LONG)nb;
}

BOOLEAN NTAPI RtlEqualUnicodeString(const PETRA_UNICODE_STRING *a, const PETRA_UNICODE_STRING *b,
                                    BOOLEAN ci)
{
    return RtlCompareUnicodeString(a, b, ci) == 0 ? TRUE : FALSE;
}

LONG NTAPI RtlMultiByteToUnicodeN(PWCH UnicodeString, ULONG MaxBytesInUnicodeString,
                                  PULONG BytesInUnicodeString, const CHAR *MultiByteString,
                                  ULONG BytesInMultiByteString)
{
    ULONG max_ch = MaxBytesInUnicodeString / 2u;
    ULONG n = BytesInMultiByteString < max_ch ? BytesInMultiByteString : max_ch;
    for (ULONG i = 0; i < n; i++) {
        UnicodeString[i] = (WCHAR)(BYTE)MultiByteString[i];
    }

    if (BytesInUnicodeString) {
        *BytesInUnicodeString = n * 2u;
    }

    return 0;
}

LONG NTAPI RtlUnicodeToMultiByteN(PCHAR MultiByteString, ULONG MaxBytesInMultiByteString,
                                  PULONG BytesInMultiByteString, PCWCH UnicodeString,
                                  ULONG BytesInUnicodeString)
{
    ULONG n_ch = BytesInUnicodeString / 2u;
    ULONG n = n_ch < MaxBytesInMultiByteString ? n_ch : MaxBytesInMultiByteString;
    for (ULONG i = 0; i < n; i++) {
        MultiByteString[i] = (UnicodeString[i] < 0x100) ? (CHAR)UnicodeString[i] : '?';
    }

    if (BytesInMultiByteString) {
        *BytesInMultiByteString = n;
    }

    return 0;
}

BOOLEAN NTAPI RtlDllShutdownInProgress(VOID) { return FALSE; }

USHORT NTAPI RtlCaptureStackBackTrace(ULONG FramesToSkip, ULONG FramesToCapture, PVOID *BackTrace,
                                      PULONG BackTraceHash)
{
    (void)FramesToSkip;
    (void)FramesToCapture;
    (void)BackTrace;

    if (BackTraceHash) {
        *BackTraceHash = 0;
    }

    return 0;
}

PVOID NTAPI RtlAddVectoredExceptionHandler(ULONG First, PVECTORED_EXCEPTION_HANDLER Handler)
{
    (void)First;
    return (PVOID)Handler;
}

ULONG NTAPI RtlRemoveVectoredExceptionHandler(PVOID Handle)
{
    (void)Handle;
    return 1;
}

LONG NTAPI NtClose(HANDLE h) { return CloseHandle(h) ? 0 : STATUS_INVALID_HANDLE; }

LONG NTAPI NtDelayExecution(BOOLEAN Alertable, PLARGE_INTEGER DelayInterval)
{
    DWORD ms = 0;

    if (DelayInterval && DelayInterval->QuadPart < 0) {
        ms = (DWORD)((-DelayInterval->QuadPart + 9999LL) / 10000LL);
    }

    SleepEx(ms, Alertable);
    return 0;
}

LONG NTAPI NtWaitForSingleObject(HANDLE Handle, BOOLEAN Alertable, PLARGE_INTEGER Timeout)
{
    DWORD ms = INFINITE;

    if (Timeout) {
        if (Timeout->QuadPart == 0) {
            ms = 0;
        } else if (Timeout->QuadPart < 0) {
            ms = (DWORD)((-Timeout->QuadPart + 9999LL) / 10000LL);
        }
    }

    DWORD r = WaitForSingleObjectEx(Handle, ms, Alertable);
    if (r == WAIT_OBJECT_0) {
        return 0;
    }

    if (r == WAIT_TIMEOUT) {
        return STATUS_TIMEOUT;
    }

    return STATUS_INVALID_HANDLE;
}

typedef struct _PETRA_IO_STATUS_BLOCK32 {
    union {
        LONG Status;
        PVOID Pointer;
    };
    ULONG_PTR Information;
} PETRA_IO_STATUS_BLOCK32;

static LONG dos_to_ntstatus32(DWORD e)
{
    switch (e) {
    case ERROR_SUCCESS: return STATUS_SUCCESS;
    case ERROR_FILE_NOT_FOUND: return STATUS_NO_SUCH_FILE;
    case ERROR_PATH_NOT_FOUND: return STATUS_OBJECT_PATH_NOT_FOUND;
    case ERROR_ACCESS_DENIED: return STATUS_ACCESS_DENIED;
    case ERROR_INVALID_HANDLE: return STATUS_INVALID_HANDLE;
    case ERROR_NOT_ENOUGH_MEMORY: return STATUS_NO_MEMORY;
    case ERROR_SHARING_VIOLATION: return STATUS_SHARING_VIOLATION;
    case ERROR_HANDLE_EOF: return STATUS_END_OF_FILE;
    case ERROR_INVALID_PARAMETER: return STATUS_INVALID_PARAMETER;
    case ERROR_BROKEN_PIPE: return STATUS_PIPE_BROKEN;
    case ERROR_DISK_FULL: return STATUS_DISK_FULL;
    case ERROR_PIPE_BUSY: return STATUS_PIPE_BUSY;
    case ERROR_NO_DATA: return STATUS_PIPE_CLOSING;
    case ERROR_PIPE_LISTENING: return STATUS_PIPE_LISTENING;
    case ERROR_OPERATION_ABORTED: return STATUS_CANCELLED;
    case ERROR_IO_PENDING: return STATUS_PENDING;
    case ERROR_NOACCESS: return STATUS_ACCESS_VIOLATION;
    default: return STATUS_UNSUCCESSFUL;
    }
}

/* Needed by 32-bit installers (e.g. VSCode inno_updater.exe) calling ntdll!NtWriteFile/NtReadFile.
 */
LONG NTAPI NtReadFile(HANDLE FileHandle, HANDLE Event, PVOID ApcRoutine, PVOID ApcContext,
                      PETRA_IO_STATUS_BLOCK32 *IoStatusBlock, PVOID Buffer, ULONG Length,
                      PLARGE_INTEGER ByteOffset, PULONG Key)
{
    (void)Key;
    DWORD saved_err = teb_get_last_error();

    DWORD ftype = GetFileType(FileHandle);
    if (ApcRoutine || (ftype == FILE_TYPE_PIPE && (Event || ApcContext))) {
        LONG st = STATUS_NOT_SUPPORTED;

        if (IoStatusBlock) {
            IoStatusBlock->Status = st;
            IoStatusBlock->Information = 0;
        }

        teb_set_last_error(saved_err);
        return st;
    }

    if (Event) {
        ResetEvent(Event);
    }

    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    DWORD got = 0;
    BOOL ok;

    if (ftype == FILE_TYPE_DISK && ByteOffset && ByteOffset->QuadPart >= 0) {
        ov.Offset = ByteOffset->LowPart;
        ov.OffsetHigh = (DWORD)ByteOffset->HighPart;

        ok = ReadFile(FileHandle, Buffer, Length, &got, &ov);
        if (ok) {
            LARGE_INTEGER new_pos;
            new_pos.QuadPart = ByteOffset->QuadPart + (LONGLONG)got;
            SetFilePointerEx(FileHandle, new_pos, NULL, FILE_BEGIN);
        }
    } else {
        ok = ReadFile(FileHandle, Buffer, Length, &got, NULL);
    }

    LONG st;

    if (!ok) {
        st = dos_to_ntstatus32(GetLastError());

        if (IoStatusBlock) {
            IoStatusBlock->Status = st;
            IoStatusBlock->Information = got;
        }
    } else if (Length > 0 && got == 0) {
        st = STATUS_END_OF_FILE;

        if (IoStatusBlock) {
            IoStatusBlock->Status = st;
            IoStatusBlock->Information = 0;
        }
    } else {
        st = 0;

        if (IoStatusBlock) {
            IoStatusBlock->Status = 0;
            IoStatusBlock->Information = got;
        }
    }

    if (Event) {
        SetEvent(Event);
    }

    teb_set_last_error(saved_err);
    return st;
}

LONG NTAPI NtWriteFile(HANDLE FileHandle, HANDLE Event, PVOID ApcRoutine, PVOID ApcContext,
                       PETRA_IO_STATUS_BLOCK32 *IoStatusBlock, PVOID Buffer, ULONG Length,
                       PLARGE_INTEGER ByteOffset, PULONG Key)
{
    (void)Key;
    DWORD saved_err = teb_get_last_error();

    DWORD ftype = GetFileType(FileHandle);
    if (ApcRoutine || (ftype == FILE_TYPE_PIPE && (Event || ApcContext))) {
        LONG st = STATUS_NOT_SUPPORTED;

        if (IoStatusBlock) {
            IoStatusBlock->Status = st;
            IoStatusBlock->Information = 0;
        }

        teb_set_last_error(saved_err);
        return st;
    }

    if (Event) {
        ResetEvent(Event);
    }

    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    DWORD wrote = 0;
    BOOL ok;

    if (ftype == FILE_TYPE_DISK && ByteOffset && ByteOffset->QuadPart == -1LL) {
        ov.Offset = FILE_WRITE_TO_END_OF_FILE;
        ov.OffsetHigh = FILE_WRITE_TO_END_OF_FILE;

        ok = WriteFile(FileHandle, Buffer, Length, &wrote, &ov);
        if (ok) {
            LARGE_INTEGER zero;
            zero.QuadPart = 0;
            SetFilePointerEx(FileHandle, zero, NULL, FILE_END);
        }
    } else if (ftype == FILE_TYPE_DISK && ByteOffset && ByteOffset->QuadPart >= 0) {
        ov.Offset = ByteOffset->LowPart;
        ov.OffsetHigh = (DWORD)ByteOffset->HighPart;

        ok = WriteFile(FileHandle, Buffer, Length, &wrote, &ov);
        if (ok) {
            LARGE_INTEGER new_pos;
            new_pos.QuadPart = ByteOffset->QuadPart + (LONGLONG)wrote;
            SetFilePointerEx(FileHandle, new_pos, NULL, FILE_BEGIN);
        }
    } else {
        ok = WriteFile(FileHandle, Buffer, Length, &wrote, NULL);
    }

    LONG st;

    if (!ok) {
        st = dos_to_ntstatus32(GetLastError());

        if (IoStatusBlock) {
            IoStatusBlock->Status = st;
            IoStatusBlock->Information = wrote;
        }
    } else {
        st = 0;

        if (IoStatusBlock) {
            IoStatusBlock->Status = 0;
            IoStatusBlock->Information = wrote;
        }
    }

    if (Event) {
        SetEvent(Event);
    }

    teb_set_last_error(saved_err);
    return st;
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved)
{
    (void)hinst;
    (void)reserved;

    if (reason == DLL_PROCESS_ATTACH) {
        ensure_k32_procs();
        g_ptr_cookie ^= GetCurrentProcessId() ^ (DWORD)(ULONG_PTR)hinst;
    }

    return TRUE;
}

/* --------------------------------------------------- 32-bit kernel32 compat exports */
/* On 32-bit Windows, kernel32.dll exports these as __stdcall functions (on x64 they
   are compiler intrinsics). pe_ntdll_fallback resolves them straight here in Ring 3. */

LONG WINAPI ntdll32_InterlockedIncrement(volatile LONG *Addend)
{
    return _InterlockedIncrement(Addend);
}

LONG WINAPI ntdll32_InterlockedDecrement(volatile LONG *Addend)
{
    return _InterlockedDecrement(Addend);
}

LONG WINAPI ntdll32_InterlockedExchange(volatile LONG *Target, LONG Value)
{
    return _InterlockedExchange(Target, Value);
}

LONG WINAPI ntdll32_InterlockedCompareExchange(volatile LONG *Destination, LONG Exchange,
                                               LONG Comperand)
{
    return _InterlockedCompareExchange(Destination, Exchange, Comperand);
}

LONG WINAPI ntdll32_InterlockedExchangeAdd(volatile LONG *Addend, LONG Value)
{
    return _InterlockedExchangeAdd(Addend, Value);
}

BOOL WINAPI IsBadReadPtr(const VOID *lp, UINT_PTR ucb)
{
    if (ucb == 0) {
        return FALSE;
    }

    if (!lp) {
        return TRUE;
    }

    MEMORY_BASIC_INFORMATION mbi;

    if (VirtualQuery(lp, &mbi, sizeof(mbi)) < sizeof(mbi)) {
        return TRUE;
    }

    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
        return TRUE;
    }

    return FALSE;
}

BOOL WINAPI IsBadWritePtr(LPVOID lp, UINT_PTR ucb)
{
    if (ucb == 0) {
        return FALSE;
    }

    if (!lp) {
        return TRUE;
    }

    MEMORY_BASIC_INFORMATION mbi;

    if (VirtualQuery(lp, &mbi, sizeof(mbi)) < sizeof(mbi)) {
        return TRUE;
    }

    if (mbi.State != MEM_COMMIT) {
        return TRUE;
    }

    DWORD p = mbi.Protect & 0xFFu;
    if (p == PAGE_READWRITE || p == PAGE_WRITECOPY || p == PAGE_EXECUTE_READWRITE ||
        p == PAGE_EXECUTE_WRITECOPY) {
        return FALSE;
    }

    return TRUE;
}

BOOL WINAPI IsBadCodePtr(FARPROC lpfn) { return IsBadReadPtr((const VOID *)lpfn, 1); }

typedef struct _SEH_REG32 {
    struct _SEH_REG32 *Next;
    PVOID Handler;
} SEH_REG32;

typedef EXCEPTION_DISPOSITION(__cdecl *SEH_HANDLER32)(PEXCEPTION_RECORD ExceptionRecord,
                                                      PVOID EstablisherFrame,
                                                      PCONTEXT ContextRecord,
                                                      PVOID DispatcherContext);

#define SEH_END32           ((SEH_REG32 *)(ULONG_PTR)0xFFFFFFFFu)
#define SEH_UNWINDING       0x02u
#define SEH_EXIT_UNWIND     0x04u
#define SEH_COLLIDED_UNWIND 3

VOID WINAPI RaiseException(DWORD dwExceptionCode, DWORD dwExceptionFlags, DWORD nNumberOfArguments,
                           const ULONG_PTR *lpArguments)
{
    EXCEPTION_RECORD rec;
    CONTEXT ctx;
    PVOID disp_ctx = NULL;

    memset(&rec, 0, sizeof(rec));
    memset(&ctx, 0, sizeof(ctx));
    rec.ExceptionCode = dwExceptionCode;
    rec.ExceptionFlags = dwExceptionFlags & EXCEPTION_NONCONTINUABLE;
    rec.ExceptionAddress = _ReturnAddress();

    if (lpArguments && nNumberOfArguments) {
        if (nNumberOfArguments > EXCEPTION_MAXIMUM_PARAMETERS) {
            nNumberOfArguments = EXCEPTION_MAXIMUM_PARAMETERS;
        }

        rec.NumberParameters = nNumberOfArguments;
        for (DWORD i = 0; i < nNumberOfArguments; i++) {
            rec.ExceptionInformation[i] = lpArguments[i];
        }
    }

    ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    ctx.Eip = (DWORD)(ULONG_PTR)_ReturnAddress();
    /* clang-format off */
    __asm mov ctx.Ebx, ebx __asm mov ctx.Esi, esi __asm mov ctx.Edi, edi __asm mov ctx.Ebp, ebp __asm mov ctx.Esp, esp
        /* clang-format on */

        SEH_REG32 *reg = (SEH_REG32 *)(ULONG_PTR)__readfsdword(0);
    while (reg && reg != SEH_END32) {
        SEH_HANDLER32 fn = (SEH_HANDLER32)reg->Handler;
        if (!fn) {
            break;
        }

        EXCEPTION_DISPOSITION d = fn(&rec, reg, &ctx, &disp_ctx);
        if (d == ExceptionContinueExecution) {
            if (rec.ExceptionFlags & EXCEPTION_NONCONTINUABLE) {
                ExitProcess(STATUS_NONCONTINUABLE_EXCEPTION);
            }

            return;
        }

        if (d != ExceptionContinueSearch) {
            break;
        }

        reg = reg->Next;
    }

    ExitProcess(dwExceptionCode);
}

static PVOID WINAPI rtl_unwind_impl(PVOID TargetFrame, PVOID TargetIp,
                                    PEXCEPTION_RECORD ExceptionRecord, PVOID ReturnValue)
{
    EXCEPTION_RECORD local_rec;
    CONTEXT ctx;
    PVOID disp_ctx = NULL;
    (void)TargetIp;

    if (!ExceptionRecord) {
        memset(&local_rec, 0, sizeof(local_rec));
        local_rec.ExceptionCode = (DWORD)STATUS_UNWIND;
        local_rec.ExceptionAddress = _ReturnAddress();
        ExceptionRecord = &local_rec;
    }

    ExceptionRecord->ExceptionFlags |= SEH_UNWINDING;

    if (!TargetFrame) {
        ExceptionRecord->ExceptionFlags |= SEH_EXIT_UNWIND;
    }

    memset(&ctx, 0, sizeof(ctx));
    ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    ctx.Eax = (DWORD)(ULONG_PTR)ReturnValue;

    SEH_REG32 *reg = (SEH_REG32 *)(ULONG_PTR)__readfsdword(0);
    while (reg && reg != SEH_END32 && (PVOID)reg != TargetFrame) {
        SEH_REG32 *next = reg->Next;
        SEH_HANDLER32 fn = (SEH_HANDLER32)reg->Handler;
        __writefsdword(0, (DWORD)(ULONG_PTR)next);

        if (fn) {
            disp_ctx = NULL;

            EXCEPTION_DISPOSITION d = fn(ExceptionRecord, reg, &ctx, &disp_ctx);
            if ((int)d == SEH_COLLIDED_UNWIND && disp_ctx) {
                reg = (SEH_REG32 *)disp_ctx;
                __writefsdword(0, (DWORD)(ULONG_PTR)reg);
                continue;
            }
        }

        reg = next;
    }
    return ReturnValue;
}

__declspec(naked) VOID NTAPI RtlUnwind(PVOID TargetFrame, PVOID TargetIp,
                                       PEXCEPTION_RECORD ExceptionRecord, PVOID ReturnValue)
{
    __asm {
        push ebp
        mov  ebp, esp
        push ebx
        push esi
        push edi
        push dword ptr [ebp + 20]
        push dword ptr [ebp + 16]
        push dword ptr [ebp + 12]
        push dword ptr [ebp + 8]
        call rtl_unwind_impl
        pop  edi
        pop  esi
        pop  ebx
        mov  ecx, [ebp + 12]
        test ecx, ecx
        jz   short normal_ret
        mov  [ebp + 4], ecx
    normal_ret:
        pop  ebp
        ret  16
    }
}

VOID WINAPI FatalAppExitA(UINT uAction, LPCSTR lpMessageText)
{
    (void)uAction;
    (void)lpMessageText;
    ExitProcess(1);
}

/* --------------------------------------------------- RegisterWaitForSingleObject (32-bit) */
#ifndef WT_EXECUTEONLYONCE
#define WT_EXECUTEONLYONCE 0x00000008u
#endif
#define PETRA_WAIT_MAGIC 0x50574149u
#define WPOOL_SLOTS      63
#define WPOOL_MAX_POOLS  8

typedef struct _PetraWaitPool32 PetraWaitPool32;

typedef struct _PetraRegWait32 {
    ULONG magic;
    volatile LONG refs;
    volatile LONG state;
    volatile LONG unreg;
    PetraWaitPool32 *pool;
    int slot;
    HANDLE hObject;
    WAITORTIMERCALLBACK callback;
    PVOID context;
    ULONG timeout_ms;
    ULONGLONG deadline_ms;
    ULONG flags;
} PetraRegWait32;

struct _PetraWaitPool32 {
    SRWLOCK lock;
    int inited;
    HANDLE hWake;
    HANDLE hThread;
    DWORD tid;
    int count;
    PetraRegWait32 *slots[WPOOL_SLOTS];
};

static SRWLOCK g_wpool32_init_lock = SRWLOCK_INIT;
static PetraWaitPool32 g_wpools32[WPOOL_MAX_POOLS];

static void petra_wait32_release(PetraRegWait32 *w)
{
    if (_InterlockedDecrement(&w->refs) == 0) {
        w->magic = 0;
        HeapFree(GetProcessHeap(), 0, w);
    }
}

static void wpool32_detach_locked(PetraWaitPool32 *p, PetraRegWait32 *w)
{
    int idx = w->slot;
    if (idx >= 0 && idx < WPOOL_SLOTS && p->slots[idx] == w) {
        p->slots[idx] = NULL;
        p->count--;
        w->slot = -1;
        petra_wait32_release(w);
    }
}

static DWORD WINAPI petra_wpool32_proc(LPVOID arg)
{
    PetraWaitPool32 *p = (PetraWaitPool32 *)arg;
    p->tid = GetCurrentThreadId();
    HANDLE hs[WPOOL_SLOTS + 1];
    PetraRegWait32 *ws[WPOOL_SLOTS + 1];

    for (;;) {
        AcquireSRWLockExclusive(&p->lock);
        hs[0] = p->hWake;
        ws[0] = NULL;
        int n = 1;
        ULONGLONG now = GetTickCount64();
        ULONGLONG min_rem = ~0ULL;
        for (int i = 0; i < WPOOL_SLOTS; i++) {
            PetraRegWait32 *w = p->slots[i];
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
            PetraRegWait32 *w = ws[r - WAIT_OBJECT_0];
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
                    wpool32_detach_locked(p, w);
                }
            }

            ReleaseSRWLockExclusive(&p->lock);

            if (cb) {
                cb(ctx, FALSE);
                AcquireSRWLockExclusive(&p->lock);

                if (one_shot || w->unreg) {
                    wpool32_detach_locked(p, w);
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
                PetraRegWait32 *w = ws[i];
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
                        wpool32_detach_locked(p, w);
                    }
                }

                ReleaseSRWLockExclusive(&p->lock);

                if (cb) {
                    cb(ctx, TRUE);
                    AcquireSRWLockExclusive(&p->lock);

                    if (one_shot || w->unreg) {
                        wpool32_detach_locked(p, w);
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
            for (int i = 1; i < n; i++) {
                PetraRegWait32 *w = ws[i];
                if (WaitForSingleObject(w->hObject, 0) == WAIT_FAILED) {
                    AcquireSRWLockExclusive(&p->lock);

                    if (w->state == 0) {
                        wpool32_detach_locked(p, w);
                        w->state = 2;
                        RtlWakeAddressAll((PVOID)&w->state);
                    }

                    ReleaseSRWLockExclusive(&p->lock);
                }
            }
            Sleep(1);
        }

        for (int i = 1; i < n; i++) {
            petra_wait32_release(ws[i]);
        }
    }
    return 0;
}

static PetraWaitPool32 *wpool32_acquire_slot(PetraRegWait32 *w)
{
    AcquireSRWLockExclusive(&g_wpool32_init_lock);
    for (int pi = 0; pi < WPOOL_MAX_POOLS; pi++) {
        PetraWaitPool32 *p = &g_wpools32[pi];
        if (!p->inited) {
            p->lock = (SRWLOCK)SRWLOCK_INIT;

            p->hWake = CreateEventW(NULL, FALSE, FALSE, NULL);
            if (!p->hWake) {
                ReleaseSRWLockExclusive(&g_wpool32_init_lock);
                return NULL;
            }

            p->count = 0;
            p->inited = 1;

            p->hThread = CreateThread(NULL, 65536, petra_wpool32_proc, p, 0, &p->tid);
            if (!p->hThread) {
                CloseHandle(p->hWake);
                p->hWake = NULL;
                p->inited = 0;
                ReleaseSRWLockExclusive(&g_wpool32_init_lock);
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
                    ReleaseSRWLockExclusive(&g_wpool32_init_lock);
                    SetEvent(p->hWake);
                    return p;
                }
            }
        }

        ReleaseSRWLockExclusive(&p->lock);
    }
    ReleaseSRWLockExclusive(&g_wpool32_init_lock);
    return NULL;
}

BOOL WINAPI RegisterWaitForSingleObject(PHANDLE phNewWaitObject, HANDLE hObject,
                                        WAITORTIMERCALLBACK Callback, PVOID Context,
                                        ULONG dwMilliseconds, ULONG dwFlags)
{
    if (!phNewWaitObject || !hObject || hObject == INVALID_HANDLE_VALUE || !Callback) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    *phNewWaitObject = NULL;

    PetraRegWait32 *w =
        (PetraRegWait32 *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(PetraRegWait32));
    if (!w) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }

    w->magic = PETRA_WAIT_MAGIC;
    w->refs = 2;
    w->state = 0;
    w->unreg = 0;
    w->slot = -1;
    w->hObject = hObject;
    w->callback = Callback;
    w->context = Context;
    w->timeout_ms = dwMilliseconds;
    w->deadline_ms = (dwMilliseconds == INFINITE) ? ~0ULL : (GetTickCount64() + dwMilliseconds);
    w->flags = dwFlags;

    if (!wpool32_acquire_slot(w)) {
        HeapFree(GetProcessHeap(), 0, w);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }

    *phNewWaitObject = (HANDLE)w;
    return TRUE;
}

BOOL WINAPI UnregisterWaitEx(HANDLE WaitHandle, HANDLE CompletionEvent)
{
    if (!WaitHandle) {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }

    PetraRegWait32 *w = (PetraRegWait32 *)WaitHandle;
    if (w->magic != PETRA_WAIT_MAGIC) {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }

    PetraWaitPool32 *p = w->pool;
    int need_wait = 0;

    if (p) {
        AcquireSRWLockExclusive(&p->lock);
        w->unreg = 1;

        if (w->state == 0) {
            wpool32_detach_locked(p, w);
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

    petra_wait32_release(w);
    return TRUE;
}

BOOL WINAPI UnregisterWait(HANDLE WaitHandle) { return UnregisterWaitEx(WaitHandle, NULL); }

/* --------------------------------------------------- CreateTimerQueueTimer (32-bit) */
#define PETRA_TQT32_MAGIC 0x50545154u

typedef struct _PetraTqTimer32 {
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
} PetraTqTimer32;

#define TQT_EXITED ((PVOID)(LONG_PTR) - 1)

static void petra_tqt32_release(PetraTqTimer32 *t)
{
    if (_InterlockedDecrement(&t->refs) == 0) {
        CloseHandle(t->hWake);
        HeapFree(GetProcessHeap(), 0, t);
    }
}

static DWORD WINAPI petra_tqt32_proc(LPVOID arg)
{
    PetraTqTimer32 *t = (PetraTqTimer32 *)arg;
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

    WakeByAddressAll((PVOID)&t->done);
    petra_tqt32_release(t);
    return 0;
}

BOOL WINAPI CreateTimerQueueTimer(PHANDLE phNewTimer, HANDLE TimerQueue,
                                  WAITORTIMERCALLBACK Callback, PVOID Parameter, DWORD DueTime,
                                  DWORD Period, ULONG Flags)
{
    (void)TimerQueue;

    if (!phNewTimer || !Callback) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    *phNewTimer = NULL;

    PetraTqTimer32 *t =
        (PetraTqTimer32 *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(PetraTqTimer32));
    if (!t) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }

    t->magic = PETRA_TQT32_MAGIC;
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

    HANDLE th = CreateThread(NULL, 65536, petra_tqt32_proc, t, 0, &tid);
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

    PetraTqTimer32 *t = (PetraTqTimer32 *)Timer;
    if (!t || t->magic != PETRA_TQT32_MAGIC) {
        SetLastError(ERROR_INVALID_HANDLE);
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

    PetraTqTimer32 *t = (PetraTqTimer32 *)Timer;
    if (!t || _InterlockedCompareExchange(&t->magic, 0, PETRA_TQT32_MAGIC) != PETRA_TQT32_MAGIC) {
        SetLastError(ERROR_INVALID_HANDLE);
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

            WaitOnAddress((PVOID)&t->done, &cur, sizeof cur, INFINITE);
        }
    } else {
        pending = t->in_cb != 0;

        if (CompletionEvent &&
            _InterlockedCompareExchangePointer(&t->done, CompletionEvent, NULL) == TQT_EXITED) {
            SetEvent(CompletionEvent);
        }
    }

    petra_tqt32_release(t);

    if (pending) {
        SetLastError(ERROR_IO_PENDING);
        return FALSE;
    }

    return TRUE;
}

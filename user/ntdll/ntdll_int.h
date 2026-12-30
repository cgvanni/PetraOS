/* ntdll_int.h -- shared by the files of ntdll.dll.
 */
/* user-mode x64 table-driven unwinder and exception dispatcher
 * for PetraOS. Compiled as a freestanding PE DLL (/NODEFAULTLIB) linking only
 * against kernel32.dll.
 *
 * Implements the Windows x64 exception ABI:
 *   - RtlPcToFileHeader, RtlLookupFunctionEntry (binary search over PE .pdata)
 *   - RtlVirtualUnwind (all UNWIND_INFO v1/v2 opcodes + chained unwind info)
 *   - RtlRestoreContext (normal restore, STATUS_LONGJUMP, STATUS_UNWIND_CONSOLIDATE)
 *   - RtlUnwindEx, RtlUnwind (two-pass / target unwind + collided unwind)
 *   - RtlDispatchException, RtlRaiseException, RaiseException
 *   - KiUserExceptionDispatcher (entry point for kernel-delivered CPU faults)
 */
#pragma once
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
typedef LONG NTSTATUS;
#include <ntstatus.h>
#include <intrin.h>
#include <emmintrin.h>
#include <stdarg.h>

#pragma warning(disable: 4273)
#define UWOP_EPILOG          6

#define UNW_FLAG_NHANDLER    0x0
#define EXCEPTION_COLLIDED_F    0x40

/* NT file create dispositions, IoStatusBlock info values, and options (winternl.h) */
#define FILE_SUPERSEDE                  0x00000000u
#define FILE_OPEN                       0x00000001u
#define FILE_CREATE                     0x00000002u
#define FILE_OPEN_IF                    0x00000003u
#define FILE_OVERWRITE                  0x00000004u
#define FILE_OVERWRITE_IF               0x00000005u

#define FILE_SUPERSEDED                 0x00000000u
#define FILE_OPENED                     0x00000001u
#define FILE_CREATED                    0x00000002u
#define FILE_OVERWRITTEN                0x00000003u

#define FILE_DIRECTORY_FILE             0x00000001u
#define FILE_SYNCHRONOUS_IO_NONALERT    0x00000020u

#define FILE_DEVICE_IS_MOUNTED          0x00000020u

#define LDR_LOCK_LOADER_LOCK_FLAG_TRY_ONLY               0x00000002u
#define LDR_LOCK_LOADER_LOCK_DISPOSITION_INVALID         0u
#define LDR_LOCK_LOADER_LOCK_DISPOSITION_LOCK_ACQUIRED   1u
#define LDR_LOCK_LOADER_LOCK_DISPOSITION_LOCK_NOT_ACQUIRED 2u
#pragma function(memcpy, memset)
#define TEB_OFF_TID           0x48u
#define TEB_OFF_LAST_ERROR    0x68u

typedef struct _PETRA_UNICODE_STRING {
    USHORT Length;
    USHORT MaximumLength;
    PWSTR  Buffer;
} PETRA_UNICODE_STRING, *PPETRA_UNICODE_STRING;
typedef const PETRA_UNICODE_STRING *PCPETRA_UNICODE_STRING;

typedef struct _PETRA_OBJECT_ATTRIBUTES {
    ULONG                 Length;
    HANDLE                RootDirectory;
    PPETRA_UNICODE_STRING ObjectName;
    ULONG                 Attributes;
    PVOID                 SecurityDescriptor;
    PVOID                 SecurityQualityOfService;
} PETRA_OBJECT_ATTRIBUTES, *PPETRA_OBJECT_ATTRIBUTES;

/* Assembly routines in ntdll_asm.asm */
void RtlCaptureContext(PCONTEXT ContextRecord);

/* ntdll_thread.c */
void *memcpy(void *dst, const void *src, size_t n);
void *memset(void *dst, int c, size_t n);
DWORD WINAPI GetLastError(VOID);
DWORD WINAPI GetCurrentProcessId(VOID);
HANDLE WINAPI GetCurrentProcess(VOID);
HANDLE WINAPI GetProcessHeap(VOID);
ULONG64 nt_read_qpc_us(ULONG64 *out_wall_base);
BOOL WINAPI QueryPerformanceCounter(LARGE_INTEGER *lpPerformanceCount);
BOOL WINAPI QueryPerformanceFrequency(LARGE_INTEGER *lpFrequency);
ULONGLONG WINAPI GetTickCount64(VOID);
VOID WINAPI GetSystemTimeAsFileTime(LPFILETIME lpSystemTimeAsFileTime);

/* ntdll_sync.c */
VOID WINAPI AcquireSRWLockExclusive(PSRWLOCK srw);
VOID WINAPI ReleaseSRWLockExclusive(PSRWLOCK srw);
VOID WINAPI AcquireSRWLockShared(PSRWLOCK srw);
VOID WINAPI ReleaseSRWLockShared(PSRWLOCK srw);
VOID WINAPI InitializeConditionVariable(PCONDITION_VARIABLE cv);
VOID WINAPI WakeConditionVariable(PCONDITION_VARIABLE cv);
VOID WINAPI WakeAllConditionVariable(PCONDITION_VARIABLE cv);
BOOL WINAPI SleepConditionVariableSRW(PCONDITION_VARIABLE cv, PSRWLOCK srw, DWORD dwMilliseconds, ULONG Flags);
BOOL WINAPI InitOnceExecuteOnce(PINIT_ONCE once, PINIT_ONCE_FN InitFn, PVOID Parameter, LPVOID *Context);

/* ntdll_heap.c */
LPVOID WINAPI HeapAlloc(HANDLE hHeap, DWORD dwFlags, SIZE_T dwBytes);
BOOL WINAPI HeapFree(HANDLE hHeap, DWORD dwFlags, LPVOID lpMem);

/* ntdll.c */
PRUNTIME_FUNCTION NTAPI RtlLookupFunctionEntry(DWORD64 ControlPc, PDWORD64 ImageBase, PUNWIND_HISTORY_TABLE HistoryTable);
PEXCEPTION_ROUTINE NTAPI RtlVirtualUnwind(DWORD HandlerType, DWORD64 ImageBase, DWORD64 ControlPc, PRUNTIME_FUNCTION FunctionEntry, PCONTEXT ContextRecord, PVOID *HandlerData, PDWORD64 EstablisherFrame, PKNONVOLATILE_CONTEXT_POINTERS ContextPointers);

/* ntdll_rtl.c */
WCHAR NTAPI RtlUpcaseUnicodeChar(WCHAR SourceCharacter);

/* ntdll_nt.c */
LONG dos_to_ntstatus(DWORD err);
DWORD nt_timeout_to_ms(PLARGE_INTEGER Timeout);

static inline void mcopy(void *dst, const void *src, size_t n)
{
    BYTE *d = (BYTE *)dst;
    const BYTE *s = (const BYTE *)src;
    if (n >= 65536) {
        __movsb(d, s, n);
        return;
    }
    while (n >= 64) {
        __m128i v0 = _mm_loadu_si128((const __m128i *)(s + 0));
        __m128i v1 = _mm_loadu_si128((const __m128i *)(s + 16));
        __m128i v2 = _mm_loadu_si128((const __m128i *)(s + 32));
        __m128i v3 = _mm_loadu_si128((const __m128i *)(s + 48));
        _mm_storeu_si128((__m128i *)(d + 0), v0);
        _mm_storeu_si128((__m128i *)(d + 16), v1);
        _mm_storeu_si128((__m128i *)(d + 32), v2);
        _mm_storeu_si128((__m128i *)(d + 48), v3);
        d += 64; s += 64; n -= 64;
    }
    while (n >= 16) {
        _mm_storeu_si128((__m128i *)d, _mm_loadu_si128((const __m128i *)s));
        d += 16; s += 16; n -= 16;
    }
    while (n >= 8) {
        *(ULONG64 *)d = *(const ULONG64 *)s;
        d += 8; s += 8; n -= 8;
    }
    while (n--) *d++ = *s++;
}

static inline void mzero(void *dst, size_t n)
{
    BYTE *d = (BYTE *)dst;
    if (n >= 65536) {
        __stosb(d, 0, n);
        return;
    }
    __m128i z = _mm_setzero_si128();
    while (n >= 64) {
        _mm_storeu_si128((__m128i *)(d + 0), z);
        _mm_storeu_si128((__m128i *)(d + 16), z);
        _mm_storeu_si128((__m128i *)(d + 32), z);
        _mm_storeu_si128((__m128i *)(d + 48), z);
        d += 64; n -= 64;
    }
    while (n >= 16) {
        _mm_storeu_si128((__m128i *)d, z);
        d += 16; n -= 16;
    }
    while (n >= 8) {
        *(ULONG64 *)d = 0;
        d += 8; n -= 8;
    }
    while (n--) *d++ = 0;
}

static inline void stack_limits(ULONG64 *lo, ULONG64 *hi)
{
    *hi = __readgsqword(0x08);                  /* TEB.StackBase  */
    *lo = __readgsqword(0x10);                  /* TEB.StackLimit */
}

static __forceinline DWORD nt_get_last_error(void) { return __readgsdword(TEB_OFF_LAST_ERROR); }

static __forceinline void  nt_set_last_error(DWORD e) { __writegsdword(TEB_OFF_LAST_ERROR, e); }

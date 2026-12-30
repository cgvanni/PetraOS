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
#include <stddef.h>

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

/* NT pipe constants (WDK ntifs.h) */
#define FILE_PIPE_BYTE_STREAM_TYPE      0x00000000u
#define FILE_PIPE_BYTE_STREAM_MODE      0x00000000u
#define FILE_PIPE_QUEUE_OPERATION       0x00000000u
#define FILE_PIPE_FULL_DUPLEX           0x00000002u
#define FILE_PIPE_LISTENING_STATE       0x00000002u
#define FILE_PIPE_CONNECTED_STATE       0x00000003u
#define FILE_PIPE_CLOSING_STATE         0x00000004u

/* NT pseudo-handle and wait / information class enums (WDK / winternl.h) */
#define NtCurrentThread()               ((HANDLE)(LONG_PTR)-2)

typedef enum _PETRA_WAIT_TYPE {
    WaitAll = 0,
    WaitAny = 1
} PETRA_WAIT_TYPE;

enum {
    SystemBasicInformation     = 0,
    SystemProcessorInformation = 1,
    SystemTimeOfDayInformation = 3
};

enum {
    ProcessBasicInformation   = 0,
    ProcessDebugPort          = 7,
    ProcessWow64Information   = 26,
    ProcessBreakOnTermination = 29,
    ProcessDebugFlags         = 31,
    ProcessExecuteFlags       = 34,
    ProcessCookie             = 36
};

enum {
    ThreadBasicInformation          = 0,
    ThreadTimes                     = 1,
    ThreadQuerySetWin32StartAddress = 9,
    ThreadHideFromDebugger          = 17
};

enum {
    FileFsVolumeInformation    = 1,
    FileFsDeviceInformation    = 4,
    FileFsAttributeInformation = 5
};

enum {
    FileDirectoryInformation       = 1,
    FileFullDirectoryInformation   = 2,
    FileBothDirectoryInformation   = 3,
    FileBasicInformation           = 4,
    FileStandardInformation        = 5,
    FileInternalInformation        = 6,
    FileAccessInformation          = 8,
    FileNameInformation            = 9,
    FileNamesInformation           = 12,
    FileDispositionInformation     = 13,
    FilePositionInformation        = 14,
    FileModeInformation            = 16,
    FileAllInformation             = 18,
    FileAllocationInformation      = 19,
    FileEndOfFileInformation       = 20,
    FilePipeInformation            = 23,
    FilePipeLocalInformation       = 24,
    FileAttributeTagInformation    = 35,
    FileIdBothDirectoryInformation = 37,
    FileIdInformation              = 59,
    FileDispositionInformationEx   = 64
};

enum {
    ObjectBasicInformation = 0,
    ObjectNameInformation  = 1,
    ObjectTypeInformation  = 2
};

enum {
    KeyValueBasicInformation   = 0,
    KeyValueFullInformation    = 1,
    KeyValuePartialInformation = 2
};

/* x64 user virtual address and shared constants (matching kernel/core/kernel.h, pe.h, disk.h) */
#define X64_VALLOC_END        0x0000003000000000ULL
#define X64_MODH_BASE         0x00007FFC00000000ULL
#define USER_MAX              0x00007FFFFFFF0000ULL
#define FS_NAME_MAX           255u
#define UCRT_EPOCH_DIFF_100NS 116444736000000000ULL

#define LDR_LOCK_LOADER_LOCK_FLAG_TRY_ONLY               0x00000002u
#define LDR_LOCK_LOADER_LOCK_DISPOSITION_INVALID         0u
#define LDR_LOCK_LOADER_LOCK_DISPOSITION_LOCK_ACQUIRED   1u
#define LDR_LOCK_LOADER_LOCK_DISPOSITION_LOCK_NOT_ACQUIRED 2u
#pragma function(memcpy, memset)
#define TEB_OFF_STACK_BASE    0x08u
#define TEB_OFF_STACK_LIMIT   0x10u
#define TEB_OFF_TID           0x48u
#define TEB_OFF_PEB           0x60u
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

typedef struct _PETRA_PROCESS_BASIC_INFORMATION {
    ULONG_PTR ExitStatus;
    ULONG_PTR PebBaseAddress;
    ULONG_PTR AffinityMask;
    ULONG_PTR BasePriority;
    ULONG_PTR UniqueProcessId;
    ULONG_PTR InheritedFromUniqueProcessId;
} PETRA_PROCESS_BASIC_INFORMATION;

typedef struct _PETRA_KERNEL_USER_TIMES {
    LARGE_INTEGER CreateTime;
    LARGE_INTEGER ExitTime;
    LARGE_INTEGER KernelTime;
    LARGE_INTEGER UserTime;
} PETRA_KERNEL_USER_TIMES;

typedef struct _PETRA_FILE_FS_VOLUME_INFORMATION {
    LARGE_INTEGER VolumeCreationTime;
    ULONG         VolumeSerialNumber;
    ULONG         VolumeLabelLength;
    BOOLEAN       SupportsObjects;
    WCHAR         VolumeLabel[1];
} PETRA_FILE_FS_VOLUME_INFORMATION;

typedef struct _PETRA_FILE_FS_ATTRIBUTE_INFORMATION {
    ULONG FileSystemAttributes;
    LONG  MaximumComponentNameLength;
    ULONG FileSystemNameLength;
    WCHAR FileSystemName[1];
} PETRA_FILE_FS_ATTRIBUTE_INFORMATION;

typedef struct _PETRA_FILE_BASIC_INFORMATION {
    LARGE_INTEGER CreationTime;
    LARGE_INTEGER LastAccessTime;
    LARGE_INTEGER LastWriteTime;
    LARGE_INTEGER ChangeTime;
    ULONG         FileAttributes;
    ULONG         _pad;
} PETRA_FILE_BASIC_INFORMATION;

typedef struct _PETRA_FILE_STANDARD_INFORMATION {
    LARGE_INTEGER AllocationSize;
    LARGE_INTEGER EndOfFile;
    ULONG         NumberOfLinks;
    BOOLEAN       DeletePending;
    BOOLEAN       Directory;
    USHORT        _pad;
} PETRA_FILE_STANDARD_INFORMATION;

typedef struct _PETRA_FILE_NAME_INFORMATION {
    ULONG FileNameLength;
    WCHAR FileName[1];
} PETRA_FILE_NAME_INFORMATION;

typedef struct _PETRA_FILE_ALL_INFORMATION {
    PETRA_FILE_BASIC_INFORMATION    BasicInformation;
    PETRA_FILE_STANDARD_INFORMATION StandardInformation;
    LARGE_INTEGER                   InternalInformation;
    ULONG                           EaInformation;
    ULONG                           AccessInformation;
    LARGE_INTEGER                   PositionInformation;
    ULONG                           ModeInformation;
    ULONG                           AlignmentInformation;
    PETRA_FILE_NAME_INFORMATION     NameInformation;
} PETRA_FILE_ALL_INFORMATION;

typedef struct _PETRA_FILE_PIPE_LOCAL_INFORMATION {
    ULONG NamedPipeType;
    ULONG NamedPipeConfiguration;
    ULONG MaximumInstances;
    ULONG CurrentInstances;
    ULONG InboundQuota;
    ULONG ReadDataAvailable;
    ULONG OutboundQuota;
    ULONG WriteQuotaAvailable;
    ULONG NamedPipeState;
    ULONG NamedPipeEnd;
} PETRA_FILE_PIPE_LOCAL_INFORMATION;

typedef struct _PETRA_FILE_DIRECTORY_INFORMATION {
    ULONG         NextEntryOffset;
    ULONG         FileIndex;
    LARGE_INTEGER CreationTime;
    LARGE_INTEGER LastAccessTime;
    LARGE_INTEGER LastWriteTime;
    LARGE_INTEGER ChangeTime;
    LARGE_INTEGER EndOfFile;
    LARGE_INTEGER AllocationSize;
    ULONG         FileAttributes;
    ULONG         FileNameLength;
    WCHAR         FileName[1];
} PETRA_FILE_DIRECTORY_INFORMATION;

typedef struct _PETRA_FILE_FULL_DIR_INFORMATION {
    ULONG         NextEntryOffset;
    ULONG         FileIndex;
    LARGE_INTEGER CreationTime;
    LARGE_INTEGER LastAccessTime;
    LARGE_INTEGER LastWriteTime;
    LARGE_INTEGER ChangeTime;
    LARGE_INTEGER EndOfFile;
    LARGE_INTEGER AllocationSize;
    ULONG         FileAttributes;
    ULONG         FileNameLength;
    ULONG         EaSize;
    WCHAR         FileName[1];
} PETRA_FILE_FULL_DIR_INFORMATION;

typedef struct _PETRA_FILE_BOTH_DIR_INFORMATION {
    ULONG         NextEntryOffset;
    ULONG         FileIndex;
    LARGE_INTEGER CreationTime;
    LARGE_INTEGER LastAccessTime;
    LARGE_INTEGER LastWriteTime;
    LARGE_INTEGER ChangeTime;
    LARGE_INTEGER EndOfFile;
    LARGE_INTEGER AllocationSize;
    ULONG         FileAttributes;
    ULONG         FileNameLength;
    ULONG         EaSize;
    CCHAR         ShortNameLength;
    WCHAR         ShortName[12];
    WCHAR         FileName[1];
} PETRA_FILE_BOTH_DIR_INFORMATION;

typedef struct _PETRA_FILE_NAMES_INFORMATION {
    ULONG NextEntryOffset;
    ULONG FileIndex;
    ULONG FileNameLength;
    WCHAR FileName[1];
} PETRA_FILE_NAMES_INFORMATION;

typedef struct _PETRA_FILE_ID_BOTH_DIR_INFORMATION {
    ULONG         NextEntryOffset;
    ULONG         FileIndex;
    LARGE_INTEGER CreationTime;
    LARGE_INTEGER LastAccessTime;
    LARGE_INTEGER LastWriteTime;
    LARGE_INTEGER ChangeTime;
    LARGE_INTEGER EndOfFile;
    LARGE_INTEGER AllocationSize;
    ULONG         FileAttributes;
    ULONG         FileNameLength;
    ULONG         EaSize;
    CCHAR         ShortNameLength;
    WCHAR         ShortName[12];
    LARGE_INTEGER FileId;
    WCHAR         FileName[1];
} PETRA_FILE_ID_BOTH_DIR_INFORMATION;

typedef struct _PETRA_PUBLIC_OBJECT_BASIC_INFORMATION {
    ULONG Attributes;
    ULONG GrantedAccess;
    ULONG HandleCount;
    ULONG PointerCount;
    ULONG Reserved[10];
} PETRA_PUBLIC_OBJECT_BASIC_INFORMATION;

typedef struct _PETRA_PUBLIC_OBJECT_TYPE_INFORMATION {
    PETRA_UNICODE_STRING TypeName;
    ULONG                Reserved[22];
} PETRA_PUBLIC_OBJECT_TYPE_INFORMATION;

typedef struct _PETRA_KEY_VALUE_BASIC_INFORMATION {
    ULONG TitleIndex;
    ULONG Type;
    ULONG NameLength;
    WCHAR Name[1];
} PETRA_KEY_VALUE_BASIC_INFORMATION;

typedef struct _PETRA_KEY_VALUE_FULL_INFORMATION {
    ULONG TitleIndex;
    ULONG Type;
    ULONG DataOffset;
    ULONG DataLength;
    ULONG NameLength;
    WCHAR Name[1];
} PETRA_KEY_VALUE_FULL_INFORMATION;

typedef struct _PETRA_KEY_VALUE_PARTIAL_INFORMATION {
    ULONG TitleIndex;
    ULONG Type;
    ULONG DataLength;
    UCHAR Data[1];
} PETRA_KEY_VALUE_PARTIAL_INFORMATION;

typedef char petra_nt_info_layout_assert[
    (sizeof(PETRA_PROCESS_BASIC_INFORMATION) == 48 &&
     sizeof(PETRA_KERNEL_USER_TIMES) == 32 &&
     offsetof(PETRA_FILE_FS_VOLUME_INFORMATION, VolumeLabel) == 18 &&
     offsetof(PETRA_FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName) == 12 &&
     offsetof(PETRA_FILE_ALL_INFORMATION, StandardInformation) == 0x28 &&
     offsetof(PETRA_FILE_ALL_INFORMATION, InternalInformation) == 0x40 &&
     offsetof(PETRA_FILE_ALL_INFORMATION, PositionInformation) == 0x50 &&
     offsetof(PETRA_FILE_ALL_INFORMATION, NameInformation.FileName) == 0x64 &&
     sizeof(PETRA_FILE_PIPE_LOCAL_INFORMATION) == 40 &&
     offsetof(PETRA_FILE_DIRECTORY_INFORMATION, FileName) == 64 &&
     offsetof(PETRA_FILE_FULL_DIR_INFORMATION, FileName) == 68 &&
     offsetof(PETRA_FILE_BOTH_DIR_INFORMATION, FileName) == 94 &&
     offsetof(PETRA_FILE_NAMES_INFORMATION, FileName) == 12 &&
     offsetof(PETRA_FILE_ID_BOTH_DIR_INFORMATION, FileName) == 104 &&
     sizeof(PETRA_PUBLIC_OBJECT_BASIC_INFORMATION) == 56 &&
     sizeof(PETRA_PUBLIC_OBJECT_TYPE_INFORMATION) == 104 &&
     offsetof(PETRA_KEY_VALUE_BASIC_INFORMATION, Name) == 12 &&
     offsetof(PETRA_KEY_VALUE_FULL_INFORMATION, Name) == 20 &&
     offsetof(PETRA_KEY_VALUE_PARTIAL_INFORMATION, Data) == 12) ? 1 : -1];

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
    *hi = __readgsqword(TEB_OFF_STACK_BASE);    /* TEB.StackBase  */
    *lo = __readgsqword(TEB_OFF_STACK_LIMIT);   /* TEB.StackLimit */
}

static __forceinline DWORD nt_get_last_error(void) { return __readgsdword(TEB_OFF_LAST_ERROR); }

static __forceinline void  nt_set_last_error(DWORD e) { __writegsdword(TEB_OFF_LAST_ERROR, e); }

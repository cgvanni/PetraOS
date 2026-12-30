/* ntdll_nt.c -- Nt functions: system calls with NTSTATUS results.
 */
#include "ntdll_int.h"

/* --------------------------------------------------- NT types & status helpers */
typedef struct _PETRA_IO_STATUS_BLOCK {
    union {
        LONG Status;
        PVOID Pointer;
    };
    ULONG_PTR Information;
} PETRA_IO_STATUS_BLOCK;

LONG dos_to_ntstatus(DWORD err)
{
    switch (err) {
    case ERROR_SUCCESS: return STATUS_SUCCESS;
    case ERROR_FILE_NOT_FOUND: return STATUS_OBJECT_NAME_NOT_FOUND;
    case ERROR_PATH_NOT_FOUND: return STATUS_OBJECT_PATH_NOT_FOUND;
    case ERROR_ACCESS_DENIED: return STATUS_ACCESS_DENIED;
    case ERROR_INVALID_HANDLE: return STATUS_INVALID_HANDLE;
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_OUTOFMEMORY: return STATUS_NO_MEMORY;
    case ERROR_NO_MORE_FILES: return STATUS_NO_MORE_FILES;
    case ERROR_WRITE_PROTECT: return STATUS_MEDIA_WRITE_PROTECTED;
    case ERROR_SHARING_VIOLATION: return STATUS_SHARING_VIOLATION;
    case ERROR_HANDLE_EOF: return STATUS_END_OF_FILE;
    case ERROR_NOT_SUPPORTED: return STATUS_NOT_SUPPORTED;
    case ERROR_FILE_EXISTS:
    case ERROR_ALREADY_EXISTS: return STATUS_OBJECT_NAME_COLLISION;
    case ERROR_INVALID_PARAMETER: return STATUS_INVALID_PARAMETER;
    case ERROR_DISK_FULL: return STATUS_DISK_FULL;
    case ERROR_INSUFFICIENT_BUFFER: return STATUS_BUFFER_TOO_SMALL;
    case ERROR_INVALID_NAME: return STATUS_OBJECT_NAME_INVALID;
    case ERROR_DIR_NOT_EMPTY: return STATUS_DIRECTORY_NOT_EMPTY;
    case ERROR_MORE_DATA: return STATUS_BUFFER_OVERFLOW;
    case ERROR_INVALID_ADDRESS: return STATUS_CONFLICTING_ADDRESSES;
    case ERROR_NOACCESS: return STATUS_ACCESS_VIOLATION;
    case ERROR_TIMEOUT: return STATUS_TIMEOUT;
    case ERROR_IO_PENDING: return STATUS_PENDING;
    case ERROR_BROKEN_PIPE: return STATUS_PIPE_BROKEN;
    case ERROR_OPERATION_ABORTED: return STATUS_CANCELLED;
    case ERROR_PIPE_BUSY: return STATUS_PIPE_BUSY;
    case ERROR_NO_DATA: return STATUS_PIPE_CLOSING;
    case ERROR_PIPE_NOT_CONNECTED: return STATUS_PIPE_DISCONNECTED;
    case ERROR_PIPE_LISTENING: return STATUS_PIPE_LISTENING;
    default: return STATUS_UNSUCCESSFUL;
    }
}

DWORD nt_timeout_to_ms(PLARGE_INTEGER Timeout)
{
    if (!Timeout) {
        return INFINITE;
    }

    LONGLONG q = Timeout->QuadPart;
    if (q == 0) {
        return 0;
    }

    ULONG64 ticks100ns;

    if (q < 0) {
        /* Relative timeout in 100ns units (avoid signed overflow on INT64_MIN). */
        ticks100ns = (ULONG64)(-(q + 1)) + 1ULL;
    } else {
        /* Absolute FILETIME deadline. */
        FILETIME ft;
        GetSystemTimeAsFileTime(&ft);

        ULONG64 now = ((ULONG64)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
        if ((ULONG64)q <= now) {
            return 0;
        }

        ticks100ns = (ULONG64)q - now;
    }

    ULONG64 ms = (ticks100ns + 9999ULL) / 10000ULL;
    return (ms >= INFINITE) ? (INFINITE - 1) : (DWORD)ms;
}

/* --------------------------------------------------- Nt* System Wrappers */

typedef LONG(WINAPI *PFN_RegOpenKeyExW)(HKEY, LPCWSTR, DWORD, REGSAM, PHKEY);
typedef LONG(WINAPI *PFN_RegCreateKeyExW)(HKEY, LPCWSTR, DWORD, LPWSTR, DWORD, REGSAM,
                                          LPSECURITY_ATTRIBUTES, PHKEY, LPDWORD);
typedef LONG(WINAPI *PFN_RegQueryValueExW)(HKEY, LPCWSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
typedef LONG(WINAPI *PFN_RegSetValueExW)(HKEY, LPCWSTR, DWORD, DWORD, const BYTE *, DWORD);
typedef LONG(WINAPI *PFN_RegDeleteKeyW)(HKEY, LPCWSTR);
typedef LONG(WINAPI *PFN_RegCloseKey)(HKEY);

static struct {
    int init;
    PFN_RegOpenKeyExW open_ex;
    PFN_RegCreateKeyExW create_ex;
    PFN_RegQueryValueExW query_val;
    PFN_RegSetValueExW set_val;
    PFN_RegDeleteKeyW del_key;
    PFN_RegCloseKey close_key;
} s_advreg;

static int advreg_init(void)
{
    if (s_advreg.init) {
        return s_advreg.open_ex != NULL;
    }

    s_advreg.init = 1;

    HMODULE h = GetModuleHandleA("advapi32.dll");
    if (!h) {
        h = LoadLibraryA("advapi32.dll");
    }

    if (!h) {
        return 0;
    }

    s_advreg.open_ex = (PFN_RegOpenKeyExW)(void *)GetProcAddress(h, "RegOpenKeyExW");
    s_advreg.create_ex = (PFN_RegCreateKeyExW)(void *)GetProcAddress(h, "RegCreateKeyExW");
    s_advreg.query_val = (PFN_RegQueryValueExW)(void *)GetProcAddress(h, "RegQueryValueExW");
    s_advreg.set_val = (PFN_RegSetValueExW)(void *)GetProcAddress(h, "RegSetValueExW");
    s_advreg.del_key = (PFN_RegDeleteKeyW)(void *)GetProcAddress(h, "RegDeleteKeyW");
    s_advreg.close_key = (PFN_RegCloseKey)(void *)GetProcAddress(h, "RegCloseKey");
    return s_advreg.open_ex != NULL;
}

static void qdir_forget(HANDLE h);

LONG NTAPI NtClose(HANDLE Handle)
{
    qdir_forget(Handle);

    if (CloseHandle(Handle)) {
        return 0;
    }

    if (advreg_init() && s_advreg.close_key && s_advreg.close_key((HKEY)Handle) == 0) {
        return 0;
    }

    return STATUS_INVALID_HANDLE;
}

LONG NTAPI NtDelayExecution(BOOLEAN Alertable, PLARGE_INTEGER DelayInterval)
{
    (void)Alertable;

    if (!DelayInterval) {
        return STATUS_INVALID_PARAMETER;
    }

    Sleep(nt_timeout_to_ms(DelayInterval));
    return 0;
}

LONG NTAPI NtWaitForSingleObject(HANDLE Handle, BOOLEAN Alertable, PLARGE_INTEGER Timeout)
{
    (void)Alertable;
    DWORD ms = nt_timeout_to_ms(Timeout);

    DWORD r = WaitForSingleObject(Handle, ms);
    if (r == WAIT_OBJECT_0) {
        return 0;
    }

    if (r == WAIT_ABANDONED) {
        return STATUS_ABANDONED_WAIT_0;
    }

    if (r == WAIT_TIMEOUT) {
        return STATUS_TIMEOUT;
    }

    return dos_to_ntstatus(GetLastError());
}

LONG NTAPI NtWaitForMultipleObjects(ULONG Count, const HANDLE *Handles, ULONG WaitType,
                                    BOOLEAN Alertable, PLARGE_INTEGER Timeout)
{
    (void)Alertable;

    if (!Count || Count > MAXIMUM_WAIT_OBJECTS || !Handles || WaitType > WaitAny) {
        return STATUS_INVALID_PARAMETER;
    }

    DWORD ms = nt_timeout_to_ms(Timeout);

    DWORD r = WaitForMultipleObjects(Count, Handles, WaitType == WaitAll ? TRUE : FALSE, ms);
    if (r >= WAIT_OBJECT_0 && r < WAIT_OBJECT_0 + Count) {
        return (LONG)r;
    }

    if (r >= WAIT_ABANDONED_0 && r < WAIT_ABANDONED_0 + Count) {
        return (LONG)r;
    }

    if (r == WAIT_TIMEOUT) {
        return STATUS_TIMEOUT;
    }

    return dos_to_ntstatus(GetLastError());
}

static int is_current_process(HANDLE h)
{
    if (h == (HANDLE)(ULONG_PTR)-1) {
        return 1;
    }

    if (!h) {
        return 0;
    }

    DWORD saved = nt_get_last_error();
    DWORD pid = GetProcessId(h);
    nt_set_last_error(saved);
    return pid != 0 && pid == GetCurrentProcessId();
}

LONG NTAPI NtAllocateVirtualMemory(HANDLE ProcessHandle, PVOID *BaseAddress, ULONG_PTR ZeroBits,
                                   PSIZE_T RegionSize, ULONG AllocationType, ULONG Protect)
{
    (void)ZeroBits;

    if (!is_current_process(ProcessHandle)) {
        return STATUS_NOT_IMPLEMENTED;
    }

    if (!BaseAddress || !RegionSize || !*RegionSize) {
        return STATUS_INVALID_PARAMETER;
    }

    SIZE_T req_sz = *RegionSize;

    PVOID p = VirtualAlloc(*BaseAddress, req_sz, AllocationType, Protect);
    if (!p) {
        return dos_to_ntstatus(GetLastError());
    }

    *BaseAddress = p;
    *RegionSize = (req_sz + 0xFFFULL) & ~0xFFFULL;
    return 0;
}

LONG NTAPI NtFreeVirtualMemory(HANDLE ProcessHandle, PVOID *BaseAddress, PSIZE_T RegionSize,
                               ULONG FreeType)
{
    if (!is_current_process(ProcessHandle)) {
        return STATUS_NOT_IMPLEMENTED;
    }

    if (!BaseAddress || !RegionSize || !*BaseAddress) {
        return STATUS_INVALID_PARAMETER;
    }

    SIZE_T sz = (FreeType == MEM_RELEASE) ? 0 : *RegionSize;
    if (!VirtualFree(*BaseAddress, sz, FreeType)) {
        return dos_to_ntstatus(GetLastError());
    }

    return 0;
}

LONG NTAPI NtProtectVirtualMemory(HANDLE ProcessHandle, PVOID *BaseAddress, PSIZE_T RegionSize,
                                  ULONG NewProtect, PULONG OldProtect)
{
    if (!is_current_process(ProcessHandle)) {
        return STATUS_NOT_IMPLEMENTED;
    }

    if (!BaseAddress || !RegionSize || !OldProtect || !*BaseAddress || !*RegionSize) {
        return STATUS_INVALID_PARAMETER;
    }

    ULONG_PTR lo = (ULONG_PTR)*BaseAddress & ~(ULONG_PTR)0xFFF;

    ULONG_PTR hi = ((ULONG_PTR)*BaseAddress + *RegionSize + 0xFFF) & ~(ULONG_PTR)0xFFF;
    if (hi <= lo) {
        return STATUS_INVALID_PARAMETER;
    }

    SIZE_T sz = (SIZE_T)(hi - lo);

    DWORD old_prot = 0;
    if (!VirtualProtect((PVOID)lo, sz, NewProtect, &old_prot)) {
        return dos_to_ntstatus(GetLastError());
    }

    *BaseAddress = (PVOID)lo;
    *RegionSize = sz;
    *OldProtect = old_prot;
    return 0;
}

LONG NTAPI NtQueryVirtualMemory(HANDLE ProcessHandle, PVOID BaseAddress,
                                ULONG MemoryInformationClass, PVOID MemoryInformation,
                                SIZE_T MemoryInformationLength, PSIZE_T ReturnLength)
{
    if (!is_current_process(ProcessHandle)) {
        return STATUS_NOT_IMPLEMENTED;
    }

    if (MemoryInformationClass != 0) { /* MemoryBasicInformation */
        return STATUS_INVALID_INFO_CLASS;
    }

    if (!MemoryInformation) {
        return STATUS_ACCESS_VIOLATION;
    }

    if (MemoryInformationLength < sizeof(MEMORY_BASIC_INFORMATION)) {
        if (ReturnLength) {
            *ReturnLength = sizeof(MEMORY_BASIC_INFORMATION);
        }

        return STATUS_INFO_LENGTH_MISMATCH;
    }

    SIZE_T n = VirtualQuery(BaseAddress, (PMEMORY_BASIC_INFORMATION)MemoryInformation,
                            MemoryInformationLength);
    if (!n) {
        return dos_to_ntstatus(GetLastError());
    }

    if (ReturnLength) {
        *ReturnLength = n;
    }

    return 0;
}

typedef struct _PETRA_SYSTEM_BASIC_INFORMATION {
    ULONG Reserved;
    ULONG TimerResolution;
    ULONG PageSize;
    ULONG NumberOfPhysicalPages;
    ULONG LowestPhysicalPageNumber;
    ULONG HighestPhysicalPageNumber;
    ULONG AllocationGranularity;
    ULONG_PTR MinimumUserModeAddress;
    ULONG_PTR MaximumUserModeAddress;
    ULONG_PTR ActiveProcessorsAffinityMask;
    CHAR NumberOfProcessors;
} PETRA_SYSTEM_BASIC_INFORMATION;

typedef struct _PETRA_SYSTEM_PROCESSOR_INFORMATION {
    USHORT ProcessorArchitecture;
    USHORT ProcessorLevel;
    USHORT ProcessorRevision;
    USHORT MaximumProcessors;
    ULONG ProcessorFeatureBits;
} PETRA_SYSTEM_PROCESSOR_INFORMATION;

typedef struct _PETRA_SYSTEM_TIMEOFDAY_INFORMATION {
    LARGE_INTEGER BootTime;
    LARGE_INTEGER CurrentTime;
    LARGE_INTEGER TimeZoneBias;
    ULONG TimeZoneId;
    ULONG Reserved;
    ULONGLONG BootTimeBias;
    ULONGLONG SleepTimeBias;
} PETRA_SYSTEM_TIMEOFDAY_INFORMATION;

LONG NTAPI NtQuerySystemInformation(ULONG SystemInformationClass, PVOID SystemInformation,
                                    ULONG SystemInformationLength, PULONG ReturnLength)
{
    if (!SystemInformation && SystemInformationLength) {
        return STATUS_ACCESS_VIOLATION;
    }

    if (SystemInformationClass == SystemBasicInformation) {
        ULONG need = sizeof(PETRA_SYSTEM_BASIC_INFORMATION);

        if (ReturnLength) {
            *ReturnLength = need;
        }

        if (SystemInformationLength < need) {
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        SYSTEM_INFO si;
        MEMORYSTATUSEX ms;
        mzero(&si, sizeof si);
        mzero(&ms, sizeof ms);
        ms.dwLength = sizeof ms;
        GetSystemInfo(&si);
        GlobalMemoryStatusEx(&ms);

        PETRA_SYSTEM_BASIC_INFORMATION out;
        mzero(&out, sizeof out);
        ULONG pg = si.dwPageSize ? si.dwPageSize : 4096;
        ULONG npages = (ULONG)(ms.ullTotalPhys / pg);
        out.TimerResolution = 156250;
        out.PageSize = pg;
        out.NumberOfPhysicalPages = npages;
        out.LowestPhysicalPageNumber = 1;
        out.HighestPhysicalPageNumber = npages;
        out.AllocationGranularity = si.dwAllocationGranularity ? si.dwAllocationGranularity : 65536;
        out.MinimumUserModeAddress = (ULONG_PTR)si.lpMinimumApplicationAddress;
        out.MaximumUserModeAddress = (ULONG_PTR)si.lpMaximumApplicationAddress;
        out.ActiveProcessorsAffinityMask = (ULONG_PTR)si.dwActiveProcessorMask;
        out.NumberOfProcessors = (CHAR)(si.dwNumberOfProcessors ? si.dwNumberOfProcessors : 1);
        mcopy(SystemInformation, &out, need);
        return 0;
    }

    if (SystemInformationClass == SystemProcessorInformation) {
        ULONG need = sizeof(PETRA_SYSTEM_PROCESSOR_INFORMATION);

        if (ReturnLength) {
            *ReturnLength = need;
        }

        if (SystemInformationLength < need) {
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        SYSTEM_INFO si;
        mzero(&si, sizeof si);
        GetSystemInfo(&si);

        PETRA_SYSTEM_PROCESSOR_INFORMATION out;
        mzero(&out, sizeof out);
        out.ProcessorArchitecture = si.wProcessorArchitecture;
        out.ProcessorLevel = si.wProcessorLevel;
        out.ProcessorRevision = si.wProcessorRevision;
        out.MaximumProcessors = (USHORT)(si.dwNumberOfProcessors ? si.dwNumberOfProcessors : 1);
        mcopy(SystemInformation, &out, need);
        return 0;
    }

    if (SystemInformationClass == SystemTimeOfDayInformation) {
        ULONG full = sizeof(PETRA_SYSTEM_TIMEOFDAY_INFORMATION);

        if (SystemInformationLength < 32) {
            if (ReturnLength) {
                *ReturnLength = full;
            }

            return STATUS_INFO_LENGTH_MISMATCH;
        }

        FILETIME ft;
        GetSystemTimeAsFileTime(&ft);
        ULONG64 now = ((ULONG64)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
        ULONG64 up100ns = GetTickCount64() * 10000ULL;

        PETRA_SYSTEM_TIMEOFDAY_INFORMATION out;
        mzero(&out, sizeof out);
        out.CurrentTime.QuadPart = (LONGLONG)now;
        out.BootTime.QuadPart = (LONGLONG)(now > up100ns ? (now - up100ns) : 0);
        ULONG copy_len = SystemInformationLength < full ? SystemInformationLength : full;
        mcopy(SystemInformation, &out, copy_len);

        if (ReturnLength) {
            *ReturnLength = copy_len;
        }

        return 0;
    }

    return STATUS_INVALID_INFO_CLASS;
}

LONG NTAPI NtQueryInformationProcess(HANDLE ProcessHandle, ULONG InfoClass, PVOID Info,
                                     ULONG InfoLen, PULONG RetLen)
{
    if (!is_current_process(ProcessHandle)) {
        return STATUS_NOT_IMPLEMENTED;
    }

    if (!Info && InfoLen) {
        return STATUS_ACCESS_VIOLATION;
    }

    if (InfoClass == ProcessBasicInformation) {
        if (RetLen) {
            *RetLen = (ULONG)sizeof(PETRA_PROCESS_BASIC_INFORMATION);
        }

        if (InfoLen < (ULONG)sizeof(PETRA_PROCESS_BASIC_INFORMATION)) {
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        mzero(Info, sizeof(PETRA_PROCESS_BASIC_INFORMATION));
        PETRA_PROCESS_BASIC_INFORMATION *pbi = (PETRA_PROCESS_BASIC_INFORMATION *)Info;
        pbi->PebBaseAddress = __readgsqword(TEB_OFF_PEB);
        pbi->AffinityMask = 1;
        pbi->BasePriority = 8;
        pbi->UniqueProcessId = GetCurrentProcessId();
        return 0;
    }

    if (InfoClass == ProcessDebugPort || InfoClass == ProcessWow64Information) {
        if (RetLen) {
            *RetLen = 8;
        }

        if (InfoLen < 8) {
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        *(ULONG64 *)Info = 0;
        return 0;
    }

    if (InfoClass == ProcessBreakOnTermination || InfoClass == ProcessDebugFlags ||
        InfoClass == ProcessExecuteFlags || InfoClass == ProcessCookie) {
        if (RetLen) {
            *RetLen = 4;
        }

        if (InfoLen < 4) {
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        *(DWORD *)Info =
            (InfoClass == ProcessCookie) ? 0x5A3C9612u : (InfoClass == ProcessDebugFlags ? 1u : 0u);
        return 0;
    }

    return STATUS_NOT_IMPLEMENTED;
}

LONG NTAPI NtSetInformationProcess(HANDLE ProcessHandle, ULONG ProcessInformationClass,
                                   PVOID ProcessInformation, ULONG ProcessInformationLength)
{
    (void)ProcessHandle;
    (void)ProcessInformationClass;
    (void)ProcessInformation;
    (void)ProcessInformationLength;
    return STATUS_NOT_IMPLEMENTED;
}

LONG NTAPI NtQueryInformationThread(HANDLE ThreadHandle, ULONG InfoClass, PVOID Info, ULONG InfoLen,
                                    PULONG RetLen)
{
    if (!Info && InfoLen) {
        return STATUS_ACCESS_VIOLATION;
    }

    int is_self = (ThreadHandle == NtCurrentThread());

    if (InfoClass == ThreadBasicInformation) {
        if (RetLen) {
            *RetLen = 48;
        }

        if (InfoLen < 48) {
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        mzero(Info, 48);
        ULONG64 *q = (ULONG64 *)Info;
        q[1] = is_self ? __readgsqword(0x30) : 0; /* TebBaseAddress */
        q[2] = GetCurrentProcessId();             /* ClientId.UniqueProcess */
        q[3] =
            is_self ? (ULONG64)__readgsdword(TEB_OFF_TID) : 0; /* ClientId.UniqueThread from TEB */
        q[4] = 1;                                              /* AffinityMask */
        return 0;
    }

    if (InfoClass == ThreadTimes) {
        if (RetLen) {
            *RetLen = (ULONG)sizeof(PETRA_KERNEL_USER_TIMES);
        }

        if (InfoLen < (ULONG)sizeof(PETRA_KERNEL_USER_TIMES)) {
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        mzero(Info, sizeof(PETRA_KERNEL_USER_TIMES));
        return 0;
    }

    if (InfoClass == ThreadQuerySetWin32StartAddress) {
        if (RetLen) {
            *RetLen = 8;
        }

        if (InfoLen < 8) {
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        *(ULONG64 *)Info = 0;
        return 0;
    }

    if (InfoClass == ThreadHideFromDebugger) {
        if (RetLen) {
            *RetLen = 1;
        }

        if (InfoLen < 1) {
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        *(unsigned char *)Info = 0;
        return 0;
    }

    return STATUS_NOT_IMPLEMENTED;
}

LONG NTAPI NtQueryVolumeInformationFile(HANDLE FileHandle, PETRA_IO_STATUS_BLOCK *IoStatusBlock,
                                        PVOID FsInformation, ULONG Length, ULONG FsInformationClass)
{
    if (!FsInformation || !IoStatusBlock) {
        return STATUS_INVALID_PARAMETER;
    }

    IoStatusBlock->Information = 0;

    if (FsInformationClass == FileFsVolumeInformation) {
        if (Length < (ULONG)offsetof(PETRA_FILE_FS_VOLUME_INFORMATION, VolumeLabel)) {
            IoStatusBlock->Status = STATUS_INFO_LENGTH_MISMATCH;
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        BY_HANDLE_FILE_INFORMATION bh;
        mzero(&bh, sizeof bh);
        GetFileInformationByHandle(FileHandle, &bh);
        BYTE *b = (BYTE *)FsInformation;
        mzero(b, Length < 32 ? Length : 32);
        *(ULONG *)(b + 8) = bh.dwVolumeSerialNumber ? bh.dwVolumeSerialNumber : 0x50455452u;
        *(ULONG *)(b + 12) = 0; /* VolumeLabelLength */
        b[16] = 0;              /* SupportsObjects */
        IoStatusBlock->Status = 0;
        IoStatusBlock->Information = offsetof(PETRA_FILE_FS_VOLUME_INFORMATION, VolumeLabel);
        return 0;
    }

    if (FsInformationClass == FileFsDeviceInformation) {
        if (Length < 8) {
            IoStatusBlock->Status = STATUS_INFO_LENGTH_MISMATCH;
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        ULONG *u = (ULONG *)FsInformation;
        u[0] = FILE_DEVICE_DISK;
        u[1] = FILE_DEVICE_IS_MOUNTED;
        IoStatusBlock->Status = 0;
        IoStatusBlock->Information = 8;
        return 0;
    }

    if (FsInformationClass == FileFsAttributeInformation) {
        if (Length < (ULONG)offsetof(PETRA_FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName)) {
            IoStatusBlock->Status = STATUS_INFO_LENGTH_MISMATCH;
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        static const WCHAR fsname[5] = {'e', 'x', 'F', 'A', 'T'};
        ULONG *u = (ULONG *)FsInformation;
        u[0] = 0x00000003u; /* FILE_CASE_PRESERVED_NAMES | FILE_UNICODE_ON_DISK */
        u[1] = FS_NAME_MAX; /* MaximumComponentNameLength */
        u[2] = 10u;         /* FileSystemNameLength in bytes */
        ULONG avail = Length - (ULONG)offsetof(PETRA_FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName);

        ULONG cp = avail < 10 ? avail : 10;
        if (cp) {
            mcopy((BYTE *)FsInformation +
                      offsetof(PETRA_FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName),
                  fsname, cp);
        }

        IoStatusBlock->Status = avail < 10 ? STATUS_BUFFER_OVERFLOW : 0;
        IoStatusBlock->Information =
            (ULONG)offsetof(PETRA_FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName) + cp;
        return IoStatusBlock->Status;
    }

    IoStatusBlock->Status = STATUS_INVALID_INFO_CLASS;
    return STATUS_INVALID_INFO_CLASS;
}

LONG NTAPI NtDeviceIoControlFile(HANDLE FileHandle, HANDLE Event, PVOID ApcRoutine,
                                 PVOID ApcContext, PETRA_IO_STATUS_BLOCK *IoStatusBlock,
                                 ULONG IoControlCode, PVOID InputBuffer, ULONG InputBufferLength,
                                 PVOID OutputBuffer, ULONG OutputBufferLength)
{
    (void)FileHandle;
    (void)Event;
    (void)ApcRoutine;
    (void)ApcContext;
    (void)IoControlCode;
    (void)InputBuffer;
    (void)InputBufferLength;
    (void)OutputBuffer;
    (void)OutputBufferLength;

    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_NOT_SUPPORTED;
        IoStatusBlock->Information = 0;
    }

    return STATUS_NOT_SUPPORTED;
}

LONG NTAPI NtFsControlFile(HANDLE FileHandle, HANDLE Event, PVOID ApcRoutine, PVOID ApcContext,
                           PETRA_IO_STATUS_BLOCK *IoStatusBlock, ULONG FsControlCode,
                           PVOID InputBuffer, ULONG InputBufferLength, PVOID OutputBuffer,
                           ULONG OutputBufferLength)
{
    return NtDeviceIoControlFile(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock,
                                 FsControlCode, InputBuffer, InputBufferLength, OutputBuffer,
                                 OutputBufferLength);
}

LONG NTAPI NtQuerySecurityObject(HANDLE Handle, SECURITY_INFORMATION SecurityInformation,
                                 PSECURITY_DESCRIPTOR SecurityDescriptor, ULONG Length,
                                 PULONG LengthNeeded)
{
    (void)Handle;
    (void)SecurityInformation;
    (void)SecurityDescriptor;
    (void)Length;

    if (LengthNeeded) {
        *LengthNeeded = 0;
    }

    return STATUS_NOT_IMPLEMENTED;
}

LONG NTAPI NtSetSecurityObject(HANDLE Handle, SECURITY_INFORMATION SecurityInformation,
                               PSECURITY_DESCRIPTOR SecurityDescriptor)
{
    (void)Handle;
    (void)SecurityInformation;
    (void)SecurityDescriptor;
    return STATUS_NOT_IMPLEMENTED;
}

LONG NTAPI NtQueryEaFile(HANDLE FileHandle, PETRA_IO_STATUS_BLOCK *IoStatusBlock, PVOID Buffer,
                         ULONG Length, BOOLEAN ReturnSingleEntry, PVOID EaList, ULONG EaListLength,
                         PULONG EaIndex, BOOLEAN RestartScan)
{
    (void)FileHandle;
    (void)Buffer;
    (void)Length;
    (void)ReturnSingleEntry;
    (void)EaList;
    (void)EaListLength;
    (void)EaIndex;
    (void)RestartScan;

    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_NO_EAS_ON_FILE;
        IoStatusBlock->Information = 0;
    }

    return STATUS_NO_EAS_ON_FILE;
}

LONG NTAPI NtSetEaFile(HANDLE FileHandle, PETRA_IO_STATUS_BLOCK *IoStatusBlock, PVOID Buffer,
                       ULONG Length)
{
    (void)FileHandle;
    (void)Buffer;
    (void)Length;

    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_NOT_IMPLEMENTED;
        IoStatusBlock->Information = 0;
    }

    return STATUS_NOT_IMPLEMENTED;
}

LONG NTAPI NtCreateNamedPipeFile(PHANDLE FileHandle, ULONG DesiredAccess,
                                 PPETRA_OBJECT_ATTRIBUTES ObjectAttributes,
                                 PETRA_IO_STATUS_BLOCK *IoStatusBlock, ULONG ShareAccess,
                                 ULONG CreateDisposition, ULONG CreateOptions, ULONG NamedPipeType,
                                 ULONG ReadMode, ULONG CompletionMode, ULONG MaximumInstances,
                                 ULONG InboundQuota, ULONG OutboundQuota,
                                 PLARGE_INTEGER DefaultTimeout)
{
    (void)DesiredAccess;
    (void)ObjectAttributes;
    (void)ShareAccess;
    (void)CreateDisposition;
    (void)CreateOptions;
    (void)NamedPipeType;
    (void)ReadMode;
    (void)CompletionMode;
    (void)MaximumInstances;
    (void)InboundQuota;
    (void)OutboundQuota;
    (void)DefaultTimeout;

    if (FileHandle) {
        *FileHandle = NULL;
    }

    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_NOT_IMPLEMENTED;
        IoStatusBlock->Information = 0;
    }

    return STATUS_NOT_IMPLEMENTED;
}

static int wprefix_icase(const WCHAR *s, const WCHAR *pfx, SIZE_T pfx_len)
{
    for (SIZE_T i = 0; i < pfx_len; i++) {
        if (RtlUpcaseUnicodeChar(s[i]) != RtlUpcaseUnicodeChar(pfx[i])) {
            return 0;
        }
    }
    return 1;
}

LONG NTAPI NtCreateFile(PHANDLE FileHandle, ULONG DesiredAccess,
                        PPETRA_OBJECT_ATTRIBUTES ObjectAttributes,
                        PETRA_IO_STATUS_BLOCK *IoStatusBlock, PLARGE_INTEGER AllocationSize,
                        ULONG FileAttributes, ULONG ShareAccess, ULONG CreateDisposition,
                        ULONG CreateOptions, PVOID EaBuffer, ULONG EaLength)
{
    (void)AllocationSize;
    (void)EaBuffer;
    (void)EaLength;

    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_INVALID_PARAMETER;
        IoStatusBlock->Information = 0;
    }

    if (!FileHandle || !ObjectAttributes || !ObjectAttributes->ObjectName ||
        !ObjectAttributes->ObjectName->Buffer) {
        return STATUS_INVALID_PARAMETER;
    }

    *FileHandle = NULL;
    DWORD win32_disp;
    switch (CreateDisposition) {
    case FILE_SUPERSEDE: win32_disp = CREATE_ALWAYS; break;
    case FILE_OPEN: win32_disp = OPEN_EXISTING; break;
    case FILE_CREATE: win32_disp = CREATE_NEW; break;
    case FILE_OPEN_IF: win32_disp = OPEN_ALWAYS; break;
    case FILE_OVERWRITE: win32_disp = TRUNCATE_EXISTING; break;
    case FILE_OVERWRITE_IF: win32_disp = CREATE_ALWAYS; break;
    default: return STATUS_INVALID_PARAMETER;
    }

    WCHAR path[320];
    SIZE_T out_len = 0;

    if (ObjectAttributes->RootDirectory) {
        WCHAR rbuf[304];

        DWORD rn =
            GetFinalPathNameByHandleW(ObjectAttributes->RootDirectory, rbuf, 300, VOLUME_NAME_DOS);
        if (rn > 0 && rn < 300) {
            const WCHAR *rp = rbuf;
            if (rn >= 4 && rp[0] == L'\\' && rp[1] == L'\\' && rp[2] == L'?' && rp[3] == L'\\') {
                rp += 4;
                rn -= 4;
            }

            for (DWORD i = 0; i < rn && out_len + 2 < 320; i++) {
                path[out_len++] = rp[i];
            }

            if (out_len > 0 && path[out_len - 1] != L'\\' && out_len + 1 < 320) {
                path[out_len++] = L'\\';
            }
        }
    }

    const WCHAR *src = ObjectAttributes->ObjectName->Buffer;
    SIZE_T src_len = ObjectAttributes->ObjectName->Length / sizeof(WCHAR);

    if (!ObjectAttributes->RootDirectory) {
        if (src_len >= 4 && src[0] == L'\\' && src[1] == L'?' && src[2] == L'?' &&
            src[3] == L'\\') {
            src += 4;
            src_len -= 4;
        } else if (src_len >= 12 && wprefix_icase(src, L"\\DosDevices\\", 12)) {
            src += 12;
            src_len -= 12;
        } else if (src_len >= 10 && wprefix_icase(src, L"\\Global??\\", 10)) {
            src += 10;
            src_len -= 10;
        }
    }

    if (out_len + src_len >= 320) {
        LONG st = STATUS_NAME_TOO_LONG;

        if (IoStatusBlock) {
            IoStatusBlock->Status = st;
        }

        return st;
    }

    for (SIZE_T i = 0; i < src_len; i++) {
        path[out_len++] = src[i];
    }
    path[out_len] = 0;

    DWORD flags = FileAttributes;

    if (CreateOptions & FILE_DIRECTORY_FILE) {
        flags |= FILE_FLAG_BACKUP_SEMANTICS;
    }

    HANDLE h = CreateFileW(path, DesiredAccess, ShareAccess, NULL, win32_disp, flags, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        LONG st = dos_to_ntstatus(GetLastError());

        if (IoStatusBlock) {
            IoStatusBlock->Status = st;
            IoStatusBlock->Information = 0;
        }

        return st;
    }

    DWORD last = GetLastError();
    ULONG_PTR info = FILE_OPENED;
    switch (CreateDisposition) {
    case FILE_SUPERSEDE:
        info = (last == ERROR_ALREADY_EXISTS) ? FILE_SUPERSEDED : FILE_CREATED;
        break;
    case FILE_OPEN: info = FILE_OPENED; break;
    case FILE_CREATE: info = FILE_CREATED; break;
    case FILE_OPEN_IF: info = (last == ERROR_ALREADY_EXISTS) ? FILE_OPENED : FILE_CREATED; break;
    case FILE_OVERWRITE: info = FILE_OVERWRITTEN; break;
    case FILE_OVERWRITE_IF:
        info = (last == ERROR_ALREADY_EXISTS) ? FILE_OVERWRITTEN : FILE_CREATED;
        break;
    }
    *FileHandle = h;

    if (IoStatusBlock) {
        IoStatusBlock->Status = 0;
        IoStatusBlock->Information = info;
    }

    return 0;
}

LONG NTAPI NtOpenFile(PHANDLE FileHandle, ULONG DesiredAccess,
                      PPETRA_OBJECT_ATTRIBUTES ObjectAttributes,
                      PETRA_IO_STATUS_BLOCK *IoStatusBlock, ULONG ShareAccess, ULONG OpenOptions)
{
    return NtCreateFile(FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock, NULL, 0,
                        ShareAccess, FILE_OPEN, OpenOptions, NULL, 0);
}

typedef BOOL(WINAPI *PFN_PetraQuerySection)(HANDLE, ULONGLONG *, DWORD *, DWORD *);
static PFN_PetraQuerySection s_query_section;

static PFN_PetraQuerySection get_query_section(void)
{
    if (!s_query_section) {
        HMODULE k32 = GetModuleHandleA("kernel32.dll");
        if (k32) {
            s_query_section =
                (PFN_PetraQuerySection)(void *)GetProcAddress(k32, "_PetraQuerySection");
        }
    }

    return s_query_section;
}

LONG NTAPI NtQueryInformationFile(HANDLE FileHandle, PETRA_IO_STATUS_BLOCK *IoStatusBlock,
                                  PVOID FileInformation, ULONG Length, ULONG FileInformationClass)
{
    if (!FileInformation || !IoStatusBlock) {
        return STATUS_INVALID_PARAMETER;
    }

    IoStatusBlock->Information = 0;

    if (FileInformationClass == FileBasicInformation) {
        if (Length < sizeof(PETRA_FILE_BASIC_INFORMATION)) {
            IoStatusBlock->Status = STATUS_INFO_LENGTH_MISMATCH;
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        BY_HANDLE_FILE_INFORMATION bh;

        if (!GetFileInformationByHandle(FileHandle, &bh)) {
            LONG st = dos_to_ntstatus(GetLastError());
            IoStatusBlock->Status = st;
            return st;
        }

        PETRA_FILE_BASIC_INFORMATION out;
        mzero(&out, sizeof out);
        out.CreationTime.LowPart = bh.ftCreationTime.dwLowDateTime;
        out.CreationTime.HighPart = (LONG)bh.ftCreationTime.dwHighDateTime;
        out.LastAccessTime.LowPart = bh.ftLastAccessTime.dwLowDateTime;
        out.LastAccessTime.HighPart = (LONG)bh.ftLastAccessTime.dwHighDateTime;
        out.LastWriteTime.LowPart = bh.ftLastWriteTime.dwLowDateTime;
        out.LastWriteTime.HighPart = (LONG)bh.ftLastWriteTime.dwHighDateTime;
        out.ChangeTime = out.LastWriteTime;
        out.FileAttributes = bh.dwFileAttributes;
        mcopy(FileInformation, &out, sizeof out);
        IoStatusBlock->Status = 0;
        IoStatusBlock->Information = sizeof out;
        return 0;
    }

    if (FileInformationClass == FileStandardInformation) {
        if (Length < sizeof(PETRA_FILE_STANDARD_INFORMATION)) {
            IoStatusBlock->Status = STATUS_INFO_LENGTH_MISMATCH;
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        BY_HANDLE_FILE_INFORMATION bh;

        if (!GetFileInformationByHandle(FileHandle, &bh)) {
            LONG st = dos_to_ntstatus(GetLastError());
            IoStatusBlock->Status = st;
            return st;
        }

        ULONGLONG sz = ((ULONGLONG)bh.nFileSizeHigh << 32) | bh.nFileSizeLow;
        PETRA_FILE_STANDARD_INFORMATION out;
        mzero(&out, sizeof out);
        out.AllocationSize.QuadPart = (LONGLONG)((sz + 4095ULL) & ~4095ULL);
        out.EndOfFile.QuadPart = (LONGLONG)sz;
        out.NumberOfLinks = bh.nNumberOfLinks ? bh.nNumberOfLinks : 1;
        out.DeletePending = FALSE;
        out.Directory = (bh.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? TRUE : FALSE;
        mcopy(FileInformation, &out, sizeof out);
        IoStatusBlock->Status = 0;
        IoStatusBlock->Information = sizeof out;
        return 0;
    }

    if (FileInformationClass == FileInternalInformation) {
        if (Length < sizeof(LARGE_INTEGER)) {
            IoStatusBlock->Status = STATUS_INFO_LENGTH_MISMATCH;
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        BY_HANDLE_FILE_INFORMATION bh;

        if (!GetFileInformationByHandle(FileHandle, &bh)) {
            LONG st = dos_to_ntstatus(GetLastError());
            IoStatusBlock->Status = st;
            return st;
        }

        LARGE_INTEGER idx;
        idx.LowPart = bh.nFileIndexLow;
        idx.HighPart = (LONG)bh.nFileIndexHigh;
        *(LARGE_INTEGER *)FileInformation = idx;
        IoStatusBlock->Status = 0;
        IoStatusBlock->Information = sizeof idx;
        return 0;
    }

    if (FileInformationClass == FileAccessInformation) {
        if (Length < 4) {
            IoStatusBlock->Status = STATUS_INFO_LENGTH_MISMATCH;
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        DWORD acc = FILE_GENERIC_READ | FILE_GENERIC_WRITE;

        PFN_PetraQuerySection qs = get_query_section();
        if (FileHandle && qs) {
            ULONGLONG sz = 0;
            DWORD attr = 0, sacc = 0;
            qs(FileHandle, &sz, &attr, &sacc);

            if (sacc) {
                acc = sacc;
            }
        }

        *(ULONG *)FileInformation = acc;
        IoStatusBlock->Status = 0;
        IoStatusBlock->Information = 4;
        return 0;
    }

    if (FileInformationClass == FileNameInformation) {
        if (Length < sizeof(ULONG)) {
            IoStatusBlock->Status = STATUS_INFO_LENGTH_MISMATCH;
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        WCHAR wbuf[304];

        DWORD n = GetFinalPathNameByHandleW(FileHandle, wbuf, 300, VOLUME_NAME_NONE);
        if (!n || n >= 300) {
            LONG st = dos_to_ntstatus(GetLastError());
            IoStatusBlock->Status = st;
            return st;
        }

        ULONG name_bytes = n * sizeof(WCHAR);
        *(ULONG *)FileInformation = name_bytes;
        ULONG avail = Length - sizeof(ULONG);

        ULONG to_copy = name_bytes < avail ? name_bytes : avail;
        if (to_copy) {
            mcopy((BYTE *)FileInformation + sizeof(ULONG), wbuf, to_copy);
        }

        if (avail < name_bytes) {
            IoStatusBlock->Status = STATUS_BUFFER_OVERFLOW;
            IoStatusBlock->Information = sizeof(ULONG) + to_copy;
            return STATUS_BUFFER_OVERFLOW;
        }

        IoStatusBlock->Status = 0;
        IoStatusBlock->Information = sizeof(ULONG) + name_bytes;
        return 0;
    }

    if (FileInformationClass == FilePositionInformation) {
        if (Length < sizeof(LARGE_INTEGER)) {
            IoStatusBlock->Status = STATUS_INFO_LENGTH_MISMATCH;
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        LARGE_INTEGER zero;
        LARGE_INTEGER pos;
        zero.QuadPart = 0;
        pos.QuadPart = 0;

        if (!SetFilePointerEx(FileHandle, zero, &pos, FILE_CURRENT)) {
            LONG st = dos_to_ntstatus(GetLastError());
            IoStatusBlock->Status = st;
            return st;
        }

        *(LARGE_INTEGER *)FileInformation = pos;
        IoStatusBlock->Status = 0;
        IoStatusBlock->Information = sizeof pos;
        return 0;
    }

    if (FileInformationClass == FileModeInformation) {
        if (Length < 4) {
            IoStatusBlock->Status = STATUS_INFO_LENGTH_MISMATCH;
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        DWORD mode = FILE_SYNCHRONOUS_IO_NONALERT;

        PFN_PetraQuerySection qs = get_query_section();
        if (FileHandle && qs) {
            ULONGLONG sz = 0;
            DWORD attr = 0, sacc = 0;
            qs(FileHandle, &sz, &attr, &sacc);

            if (attr == 1u) {
                mode = 0u; /* overlapped pipe */
            }
        }

        *(ULONG *)FileInformation = mode;
        IoStatusBlock->Status = 0;
        IoStatusBlock->Information = 4;
        return 0;
    }

    if (FileInformationClass == FileAllInformation) {
        if (Length < (ULONG)offsetof(PETRA_FILE_ALL_INFORMATION, NameInformation.FileName)) {
            IoStatusBlock->Status = STATUS_INFO_LENGTH_MISMATCH;
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        BY_HANDLE_FILE_INFORMATION bh;

        if (!GetFileInformationByHandle(FileHandle, &bh)) {
            LONG st = dos_to_ntstatus(GetLastError());
            IoStatusBlock->Status = st;
            return st;
        }

        BYTE *b = (BYTE *)FileInformation;
        mzero(b, offsetof(PETRA_FILE_ALL_INFORMATION, NameInformation.FileName));
        /* +0x00 BasicInformation (40 bytes) */
        PETRA_FILE_BASIC_INFORMATION *bi = (PETRA_FILE_BASIC_INFORMATION *)(b + 0x00);
        bi->CreationTime.LowPart = bh.ftCreationTime.dwLowDateTime;
        bi->CreationTime.HighPart = (LONG)bh.ftCreationTime.dwHighDateTime;
        bi->LastAccessTime.LowPart = bh.ftLastAccessTime.dwLowDateTime;
        bi->LastAccessTime.HighPart = (LONG)bh.ftLastAccessTime.dwHighDateTime;
        bi->LastWriteTime.LowPart = bh.ftLastWriteTime.dwLowDateTime;
        bi->LastWriteTime.HighPart = (LONG)bh.ftLastWriteTime.dwHighDateTime;
        bi->ChangeTime = bi->LastWriteTime;
        bi->FileAttributes = bh.dwFileAttributes;
        /* +0x28 StandardInformation (24 bytes) */
        ULONGLONG sz = ((ULONGLONG)bh.nFileSizeHigh << 32) | bh.nFileSizeLow;
        PETRA_FILE_STANDARD_INFORMATION *si =
            (PETRA_FILE_STANDARD_INFORMATION *)(b + offsetof(PETRA_FILE_ALL_INFORMATION,
                                                             StandardInformation));
        si->AllocationSize.QuadPart = (LONGLONG)((sz + 4095ULL) & ~4095ULL);
        si->EndOfFile.QuadPart = (LONGLONG)sz;
        si->NumberOfLinks = bh.nNumberOfLinks ? bh.nNumberOfLinks : 1;
        si->DeletePending = FALSE;
        si->Directory = (bh.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? TRUE : FALSE;
        /* +0x40 InternalInformation (8 bytes) */
        LARGE_INTEGER *ii =
            (LARGE_INTEGER *)(b + offsetof(PETRA_FILE_ALL_INFORMATION, InternalInformation));
        ii->LowPart = bh.nFileIndexLow;
        ii->HighPart = (LONG)bh.nFileIndexHigh;
        /* +0x48 EaSize=0, +0x4C AccessFlags */
        *(ULONG *)(b + 0x4C) = FILE_GENERIC_READ;
        /* +0x50 CurrentByteOffset */
        LARGE_INTEGER zero, pos;
        zero.QuadPart = 0;
        pos.QuadPart = 0;

        if (SetFilePointerEx(FileHandle, zero, &pos, FILE_CURRENT)) {
            *(LARGE_INTEGER *)(b + offsetof(PETRA_FILE_ALL_INFORMATION, PositionInformation)) = pos;
        }

        /* +0x60 FileNameInformation */
        WCHAR wbuf[304];
        DWORD n = GetFinalPathNameByHandleW(FileHandle, wbuf, 300, VOLUME_NAME_NONE);
        ULONG name_bytes = (n && n < 300) ? n * sizeof(WCHAR) : 0;
        *(ULONG *)(b + 0x60) = name_bytes;
        ULONG avail =
            Length - (ULONG)offsetof(PETRA_FILE_ALL_INFORMATION, NameInformation.FileName);

        ULONG to_copy = name_bytes < avail ? name_bytes : avail;
        if (to_copy) {
            mcopy(b + offsetof(PETRA_FILE_ALL_INFORMATION, NameInformation.FileName), wbuf,
                  to_copy);
        }

        if (avail < name_bytes) {
            IoStatusBlock->Status = STATUS_BUFFER_OVERFLOW;
            IoStatusBlock->Information =
                (ULONG)offsetof(PETRA_FILE_ALL_INFORMATION, NameInformation.FileName) + to_copy;
            return STATUS_BUFFER_OVERFLOW;
        }

        IoStatusBlock->Status = 0;
        IoStatusBlock->Information =
            (ULONG)offsetof(PETRA_FILE_ALL_INFORMATION, NameInformation.FileName) + name_bytes;
        return 0;
    }

    if (FileInformationClass == FilePipeInformation) {
        if (Length < 8) {
            IoStatusBlock->Status = STATUS_INFO_LENGTH_MISMATCH;
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        DWORD flags = 0;
        if (!GetNamedPipeInfo(FileHandle, &flags, NULL, NULL, NULL)) {
            LONG st = dos_to_ntstatus(GetLastError());
            IoStatusBlock->Status = st;
            return st;
        }

        ULONG *u = (ULONG *)FileInformation;
        u[0] = FILE_PIPE_BYTE_STREAM_MODE;
        u[1] = FILE_PIPE_QUEUE_OPERATION;
        IoStatusBlock->Status = 0;
        IoStatusBlock->Information = 8;
        return 0;
    }

    if (FileInformationClass == FilePipeLocalInformation) {
        if (Length < (ULONG)sizeof(PETRA_FILE_PIPE_LOCAL_INFORMATION)) {
            IoStatusBlock->Status = STATUS_INFO_LENGTH_MISMATCH;
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        DWORD flags = 0, out_sz = 0, in_sz = 0, max_inst = 0;
        if (!GetNamedPipeInfo(FileHandle, &flags, &out_sz, &in_sz, &max_inst)) {
            LONG st = dos_to_ntstatus(GetLastError());
            IoStatusBlock->Status = st;
            return st;
        }

        DWORD avail = 0;
        ULONG state = FILE_PIPE_CONNECTED_STATE;

        if (!PeekNamedPipe(FileHandle, NULL, 0, NULL, &avail, NULL)) {
            DWORD err = GetLastError();
            if (err == ERROR_PIPE_LISTENING) {
                state = FILE_PIPE_LISTENING_STATE;
                avail = 0;
            } else if (err == ERROR_BROKEN_PIPE || err == ERROR_PIPE_NOT_CONNECTED) {
                state = FILE_PIPE_CLOSING_STATE;
                avail = 0;
            }
        }

        PETRA_FILE_PIPE_LOCAL_INFORMATION *pi =
            (PETRA_FILE_PIPE_LOCAL_INFORMATION *)FileInformation;
        pi->NamedPipeType = FILE_PIPE_BYTE_STREAM_TYPE;
        pi->NamedPipeConfiguration = FILE_PIPE_FULL_DUPLEX;
        pi->MaximumInstances = max_inst ? max_inst : PIPE_UNLIMITED_INSTANCES;
        pi->CurrentInstances =
            (state == FILE_PIPE_LISTENING_STATE || state == FILE_PIPE_CONNECTED_STATE) ? 1u : 0u;
        pi->InboundQuota = in_sz ? in_sz : 65536u;
        pi->ReadDataAvailable = avail;
        pi->OutboundQuota = out_sz ? out_sz : 65536u;
        pi->WriteQuotaAvailable = out_sz ? out_sz : 65536u;
        pi->NamedPipeState = state;
        pi->NamedPipeEnd = (flags & 1u) ? 1u : 0u;
        IoStatusBlock->Status = 0;
        IoStatusBlock->Information = sizeof(PETRA_FILE_PIPE_LOCAL_INFORMATION);
        return 0;
    }

    if (FileInformationClass == FileAttributeTagInformation) {
        if (Length < 8) {
            IoStatusBlock->Status = STATUS_INFO_LENGTH_MISMATCH;
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        BY_HANDLE_FILE_INFORMATION bh;

        if (!GetFileInformationByHandle(FileHandle, &bh)) {
            LONG st = dos_to_ntstatus(GetLastError());
            IoStatusBlock->Status = st;
            return st;
        }

        ULONG *u = (ULONG *)FileInformation;
        u[0] = bh.dwFileAttributes;
        u[1] = 0; /* ReparseTag */
        IoStatusBlock->Status = 0;
        IoStatusBlock->Information = 8;
        return 0;
    }

    if (FileInformationClass == FileIdInformation) {
        if (Length < 24) {
            IoStatusBlock->Status = STATUS_INFO_LENGTH_MISMATCH;
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        BY_HANDLE_FILE_INFORMATION bh;

        if (!GetFileInformationByHandle(FileHandle, &bh)) {
            LONG st = dos_to_ntstatus(GetLastError());
            IoStatusBlock->Status = st;
            return st;
        }

        BYTE *b = (BYTE *)FileInformation;
        mzero(b, 24);
        *(ULONGLONG *)(b + 0) = bh.dwVolumeSerialNumber;
        *(ULONG *)(b + 8) = bh.nFileIndexLow;
        *(ULONG *)(b + 12) = bh.nFileIndexHigh;
        IoStatusBlock->Status = 0;
        IoStatusBlock->Information = 24;
        return 0;
    }

    if (FileInformationClass == 0x7001u) { /* FilePetraOpenSerialInformation (8 bytes) */
        if (Length < 8) {
            IoStatusBlock->Status = STATUS_INFO_LENGTH_MISMATCH;
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        ULONGLONG ser = 0;
        if (!GetFileInformationByHandleEx(FileHandle, (FILE_INFO_BY_HANDLE_CLASS)0x7001u, &ser,
                                          sizeof ser)) {
            LONG st = dos_to_ntstatus(GetLastError());
            IoStatusBlock->Status = st;
            return st;
        }

        *(ULONGLONG *)FileInformation = ser;
        IoStatusBlock->Status = 0;
        IoStatusBlock->Information = sizeof ser;
        return 0;
    }

    IoStatusBlock->Status = STATUS_INVALID_INFO_CLASS;
    return STATUS_INVALID_INFO_CLASS;
}

LONG NTAPI NtSetInformationFile(HANDLE FileHandle, PETRA_IO_STATUS_BLOCK *IoStatusBlock,
                                PVOID FileInformation, ULONG Length, ULONG FileInformationClass)
{
    if (!FileInformation || !IoStatusBlock) {
        return STATUS_INVALID_PARAMETER;
    }

    IoStatusBlock->Information = 0;

    if (FileInformationClass == FileBasicInformation) {
        if (Length < sizeof(PETRA_FILE_BASIC_INFORMATION)) {
            IoStatusBlock->Status = STATUS_INFO_LENGTH_MISMATCH;
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        if (!SetFileInformationByHandle(FileHandle, FileBasicInfo, FileInformation, Length)) {
            LONG st = dos_to_ntstatus(GetLastError());
            IoStatusBlock->Status = st;
            return st;
        }

        IoStatusBlock->Status = 0;
        return 0;
    }

    if (FileInformationClass == FileDispositionInformation ||
        FileInformationClass == FileDispositionInformationEx) {
        ULONG minsz = (FileInformationClass == FileDispositionInformationEx) ? 4u : 1u;
        if (Length < minsz) {
            IoStatusBlock->Status = STATUS_INFO_LENGTH_MISMATCH;
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        FILE_INFO_BY_HANDLE_CLASS cls = (FileInformationClass == FileDispositionInformationEx)
                                            ? FileDispositionInfoEx
                                            : FileDispositionInfo;
        if (!SetFileInformationByHandle(FileHandle, cls, FileInformation, Length)) {
            LONG st = dos_to_ntstatus(GetLastError());
            IoStatusBlock->Status = st;
            return st;
        }

        IoStatusBlock->Status = 0;
        return 0;
    }

    if (FileInformationClass == FilePositionInformation) {
        if (Length < sizeof(LARGE_INTEGER)) {
            IoStatusBlock->Status = STATUS_INFO_LENGTH_MISMATCH;
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        if (!SetFilePointerEx(FileHandle, *(const LARGE_INTEGER *)FileInformation, NULL,
                              FILE_BEGIN)) {
            LONG st = dos_to_ntstatus(GetLastError());
            IoStatusBlock->Status = st;
            return st;
        }

        IoStatusBlock->Status = 0;
        return 0;
    }

    if (FileInformationClass == FileAllocationInformation) {
        if (Length < sizeof(LARGE_INTEGER)) {
            IoStatusBlock->Status = STATUS_INFO_LENGTH_MISMATCH;
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        if (!SetFileInformationByHandle(FileHandle, FileAllocationInfo, FileInformation, Length)) {
            LONG st = dos_to_ntstatus(GetLastError());
            IoStatusBlock->Status = st;
            return st;
        }

        IoStatusBlock->Status = 0;
        return 0;
    }

    if (FileInformationClass == FileEndOfFileInformation) {
        if (Length < sizeof(LARGE_INTEGER)) {
            IoStatusBlock->Status = STATUS_INFO_LENGTH_MISMATCH;
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        if (!SetFileInformationByHandle(FileHandle, FileEndOfFileInfo, FileInformation, Length)) {
            LONG st = dos_to_ntstatus(GetLastError());
            IoStatusBlock->Status = st;
            return st;
        }

        IoStatusBlock->Status = 0;
        return 0;
    }

    IoStatusBlock->Status = STATUS_INVALID_INFO_CLASS;
    return STATUS_INVALID_INFO_CLASS;
}

typedef struct {
    HANDLE dir_h;
    ULONGLONG serial;
    HANDLE find_h;
    WIN32_FIND_DATAW pend;
    int has_pend;
    int done;
    WCHAR path[264];
    WCHAR pat[304];
} QDirSlot;

#define MAX_QDIR 64
static SRWLOCK s_qdir_lock = SRWLOCK_INIT;
static QDirSlot s_qdir[MAX_QDIR];
static int s_qdir_evict;

static void qdir_forget(HANDLE h)
{
    if (!h || h == INVALID_HANDLE_VALUE) {
        return;
    }

    AcquireSRWLockExclusive(&s_qdir_lock);
    for (int i = 0; i < MAX_QDIR; i++) {
        if (s_qdir[i].dir_h == h) {
            if (s_qdir[i].find_h && s_qdir[i].find_h != INVALID_HANDLE_VALUE) {
                FindClose(s_qdir[i].find_h);
            }

            mzero(&s_qdir[i], sizeof s_qdir[i]);
        }
    }
    ReleaseSRWLockExclusive(&s_qdir_lock);
}

static int wstr_eq(const WCHAR *a, const WCHAR *b)
{
    while (*a && *b && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static ULONG qdir_header_size(ULONG cls)
{
    switch (cls) {
    case FileDirectoryInformation:
        return (ULONG)offsetof(PETRA_FILE_DIRECTORY_INFORMATION, FileName);
    case FileFullDirectoryInformation:
        return (ULONG)offsetof(PETRA_FILE_FULL_DIR_INFORMATION, FileName);
    case FileBothDirectoryInformation:
        return (ULONG)offsetof(PETRA_FILE_BOTH_DIR_INFORMATION, FileName);
    case FileNamesInformation: return (ULONG)offsetof(PETRA_FILE_NAMES_INFORMATION, FileName);
    case FileIdBothDirectoryInformation:
        return (ULONG)offsetof(PETRA_FILE_ID_BOTH_DIR_INFORMATION, FileName);
    default: return 0u;
    }
}

static void qdir_fill_entry(BYTE *dst, ULONG cls, const WIN32_FIND_DATAW *fd, ULONG name_bytes)
{
    ULONG hdr = qdir_header_size(cls);
    mzero(dst, hdr);

    if (cls == FileNamesInformation) {
        *(ULONG *)(dst + offsetof(PETRA_FILE_NAMES_INFORMATION, FileNameLength)) = name_bytes;
        mcopy(dst + offsetof(PETRA_FILE_NAMES_INFORMATION, FileName), fd->cFileName, name_bytes);
        return;
    }

    /* Common prefix for classes 1, 2, 3, 37:
       +0 NextEntryOffset, +4 FileIndex, +8 CreationTime, +16 LastAccessTime,
       +24 LastWriteTime, +32 ChangeTime, +40 EndOfFile, +48 AllocationSize,
       +56 FileAttributes, +60 FileNameLength */
    ULONGLONG fsz = ((ULONGLONG)fd->nFileSizeHigh << 32) | fd->nFileSizeLow;
    *(ULONG *)(dst + 8) = fd->ftCreationTime.dwLowDateTime;
    *(ULONG *)(dst + 12) = fd->ftCreationTime.dwHighDateTime;
    *(ULONG *)(dst + 16) = fd->ftLastAccessTime.dwLowDateTime;
    *(ULONG *)(dst + 20) = fd->ftLastAccessTime.dwHighDateTime;
    *(ULONG *)(dst + 24) = fd->ftLastWriteTime.dwLowDateTime;
    *(ULONG *)(dst + 28) = fd->ftLastWriteTime.dwHighDateTime;
    *(ULONG *)(dst + 32) = fd->ftLastWriteTime.dwLowDateTime;
    *(ULONG *)(dst + 36) = fd->ftLastWriteTime.dwHighDateTime;
    *(ULONGLONG *)(dst + 40) = fsz;
    *(ULONGLONG *)(dst + 48) = (fsz + 4095ULL) & ~4095ULL;
    *(ULONG *)(dst + 56) = fd->dwFileAttributes;
    *(ULONG *)(dst + 60) = name_bytes;
    mcopy(dst + hdr, fd->cFileName, name_bytes);
}

LONG NTAPI NtQueryDirectoryFile(HANDLE FileHandle, HANDLE Event, PVOID ApcRoutine, PVOID ApcContext,
                                PETRA_IO_STATUS_BLOCK *IoStatusBlock, PVOID FileInformation,
                                ULONG Length, ULONG FileInformationClass, BOOLEAN ReturnSingleEntry,
                                PCPETRA_UNICODE_STRING FileName, BOOLEAN RestartScan)
{
    (void)ApcRoutine;
    (void)ApcContext;

    if (!FileInformation || !IoStatusBlock) {
        return STATUS_INVALID_PARAMETER;
    }

    IoStatusBlock->Information = 0;

    ULONG hdr = qdir_header_size(FileInformationClass);
    if (!hdr) {
        IoStatusBlock->Status = STATUS_INVALID_INFO_CLASS;
        return STATUS_INVALID_INFO_CLASS;
    }

    WCHAR raw[304];

    DWORD plen = GetFinalPathNameByHandleW(FileHandle, raw, MAX_PATH, VOLUME_NAME_DOS);
    if (!plen || plen >= MAX_PATH) {
        LONG st = dos_to_ntstatus(GetLastError());
        IoStatusBlock->Status = st;
        return st;
    }

    const WCHAR *base = raw;

    if (plen >= 4 && raw[0] == '\\' && raw[1] == '\\' && raw[2] == '?' && raw[3] == '\\') {
        base = raw + 4;
        plen -= 4;
    }

    WCHAR pattern[304];
    mcopy(pattern, base, plen * sizeof(WCHAR));

    DWORD pos = plen;
    if (pos && pattern[pos - 1] != '\\' && pattern[pos - 1] != '/') {
        pattern[pos++] = '\\';
    }

    int has_fname = (FileName && FileName->Buffer && FileName->Length >= 2);
    if (has_fname) {
        DWORD fl = FileName->Length / sizeof(WCHAR);
        if (pos + fl >= 300) {
            fl = 300 - pos;
        }

        mcopy(pattern + pos, FileName->Buffer, fl * sizeof(WCHAR));
        pos += fl;
    } else {
        pattern[pos++] = '*';
    }

    pattern[pos] = 0;

    ULONGLONG serial = 0;
    {
        PETRA_IO_STATUS_BLOCK qiosb;
        mzero(&qiosb, sizeof qiosb);
        DWORD saved_err = nt_get_last_error();

        if (NtQueryInformationFile(FileHandle, &qiosb, &serial, sizeof serial, 0x7001u) != 0) {
            serial = 0;
        }

        nt_set_last_error(saved_err);
    }

    AcquireSRWLockExclusive(&s_qdir_lock);
    int idx = -1, free_idx = -1;
    for (int i = 0; i < MAX_QDIR; i++) {
        if (!s_qdir[i].dir_h) {
            if (free_idx < 0) {
                free_idx = i;
            }

            continue;
        }

        if (s_qdir[i].dir_h == FileHandle) {
            if (serial != 0) {
                if (s_qdir[i].serial == serial) {
                    idx = i;
                    break;
                }

                /* Same handle value with a different open_serial: prior handle was closed. */
                if (s_qdir[i].find_h && s_qdir[i].find_h != INVALID_HANDLE_VALUE) {
                    FindClose(s_qdir[i].find_h);
                }

                mzero(&s_qdir[i], sizeof s_qdir[i]);

                if (free_idx < 0) {
                    free_idx = i;
                }
            } else if (s_qdir[i].serial == 0 && wstr_eq(s_qdir[i].path, base)) {
                idx = i;
                break;
            }
        }
    }

    if (idx < 0) {
        if (free_idx >= 0) {
            idx = free_idx;
        } else {
            /* Table full: reclaim stale closed/reused handles first, then completed slots, else
             * round-robin. */
            DWORD saved_err = nt_get_last_error();
            int dead_idx = -1, done_idx = -1;
            for (int i = 0; i < MAX_QDIR; i++) {
                int dead = (s_qdir[i].dir_h && GetFileType(s_qdir[i].dir_h) == FILE_TYPE_UNKNOWN);
                if (!dead && s_qdir[i].dir_h && s_qdir[i].serial != 0) {
                    ULONGLONG cur_ser = 0;
                    if (!GetFileInformationByHandleEx(s_qdir[i].dir_h,
                                                      (FILE_INFO_BY_HANDLE_CLASS)0x7001u, &cur_ser,
                                                      sizeof cur_ser) ||
                        cur_ser != s_qdir[i].serial) {
                        dead = 1;
                    }
                }

                if (dead) {
                    if (s_qdir[i].find_h && s_qdir[i].find_h != INVALID_HANDLE_VALUE) {
                        FindClose(s_qdir[i].find_h);
                    }

                    mzero(&s_qdir[i], sizeof s_qdir[i]);

                    if (dead_idx < 0) {
                        dead_idx = i;
                    }
                } else if (s_qdir[i].done && done_idx < 0) {
                    done_idx = i;
                }
            }
            nt_set_last_error(saved_err);

            if (dead_idx >= 0) {
                idx = dead_idx;
            } else if (done_idx >= 0) {
                idx = done_idx;
            } else {
                idx = s_qdir_evict;
                s_qdir_evict = (s_qdir_evict + 1) % MAX_QDIR;
            }
        }

        if (s_qdir[idx].find_h && s_qdir[idx].find_h != INVALID_HANDLE_VALUE) {
            FindClose(s_qdir[idx].find_h);
        }

        mzero(&s_qdir[idx], sizeof s_qdir[idx]);
        s_qdir[idx].dir_h = FileHandle;
        s_qdir[idx].serial = serial;
    }

    QDirSlot *sl = &s_qdir[idx];
    if (RestartScan || !sl->path[0] || !wstr_eq(sl->path, base) ||
        (has_fname && sl->pat[0] && !wstr_eq(sl->pat, pattern))) {
        if (sl->find_h && sl->find_h != INVALID_HANDLE_VALUE) {
            FindClose(sl->find_h);
        }

        sl->find_h = INVALID_HANDLE_VALUE;
        sl->has_pend = 0;
        sl->done = 0;
        DWORD bl = plen < 263 ? plen : 263;
        mcopy(sl->path, base, bl * sizeof(WCHAR));
        sl->path[bl] = 0;
        mcopy(sl->pat, pattern, (pos + 1) * sizeof(WCHAR));

        sl->find_h = FindFirstFileW(pattern, &sl->pend);
        if (sl->find_h == INVALID_HANDLE_VALUE) {
            mzero(sl, sizeof *sl);
            ReleaseSRWLockExclusive(&s_qdir_lock);
            IoStatusBlock->Status = STATUS_NO_SUCH_FILE;
            return STATUS_NO_SUCH_FILE;
        }

        sl->has_pend = 1;
    }

    if (sl->done) {
        /* Keep slot with done=1 so subsequent queries on the same open handle
           continue returning STATUS_NO_MORE_FILES until RestartScan or close. */
        if (sl->find_h && sl->find_h != INVALID_HANDLE_VALUE) {
            FindClose(sl->find_h);
            sl->find_h = INVALID_HANDLE_VALUE;
        }

        ReleaseSRWLockExclusive(&s_qdir_lock);

        if (Event) {
            SetEvent(Event);
        }

        IoStatusBlock->Status = STATUS_NO_MORE_FILES;
        return STATUS_NO_MORE_FILES;
    }

    BYTE *out = (BYTE *)FileInformation;
    ULONG off = 0, last_off = 0;
    int count = 0;
    for (;;) {
        if (!sl->has_pend) {
            if (!FindNextFileW(sl->find_h, &sl->pend)) {
                FindClose(sl->find_h);
                sl->find_h = INVALID_HANDLE_VALUE;
                sl->done = 1;
                break;
            }

            sl->has_pend = 1;
        }

        ULONG nlen = 0;
        while (sl->pend.cFileName[nlen]) {
            nlen++;
        }
        ULONG nbytes = nlen * sizeof(WCHAR);
        ULONG esz = hdr + nbytes;
        ULONG aligned_off = (off + 7u) & ~7u;

        if (count > 0) {
            if (aligned_off + esz > Length) {
                break;
            }

            *(ULONG *)(out + last_off) = aligned_off - last_off;
            off = aligned_off;
        } else if (esz > Length) {
            ReleaseSRWLockExclusive(&s_qdir_lock);
            IoStatusBlock->Status = STATUS_BUFFER_OVERFLOW;
            return STATUS_BUFFER_OVERFLOW;
        }

        qdir_fill_entry(out + off, FileInformationClass, &sl->pend, nbytes);
        last_off = off;
        off += esz;
        count++;
        sl->has_pend = 0;

        if (ReturnSingleEntry) {
            break;
        }
    }

    if (count == 0) {
        if (sl->find_h && sl->find_h != INVALID_HANDLE_VALUE) {
            FindClose(sl->find_h);
            sl->find_h = INVALID_HANDLE_VALUE;
        }

        sl->done = 1;
    }

    ReleaseSRWLockExclusive(&s_qdir_lock);

    if (Event) {
        SetEvent(Event);
    }

    if (count == 0) {
        IoStatusBlock->Status = STATUS_NO_MORE_FILES;
        return STATUS_NO_MORE_FILES;
    }

    IoStatusBlock->Status = 0;
    IoStatusBlock->Information = off;
    return 0;
}

LONG NTAPI NtQueryObject(HANDLE Handle, ULONG ObjectInformationClass, PVOID ObjectInformation,
                         ULONG ObjectInformationLength, PULONG ReturnLength)
{
    if (!ObjectInformation && ObjectInformationLength) {
        return STATUS_ACCESS_VIOLATION;
    }

    if (ObjectInformationClass == ObjectBasicInformation) {
        if (ReturnLength) {
            *ReturnLength = (ULONG)sizeof(PETRA_PUBLIC_OBJECT_BASIC_INFORMATION);
        }

        if (ObjectInformationLength < (ULONG)sizeof(PETRA_PUBLIC_OBJECT_BASIC_INFORMATION)) {
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        mzero(ObjectInformation, sizeof(PETRA_PUBLIC_OBJECT_BASIC_INFORMATION));
        PETRA_PUBLIC_OBJECT_BASIC_INFORMATION *obi =
            (PETRA_PUBLIC_OBJECT_BASIC_INFORMATION *)ObjectInformation;
        DWORD access = FILE_ALL_ACCESS;

        PFN_PetraQuerySection qs = get_query_section();
        if (Handle && qs) {
            ULONGLONG sz = 0;
            DWORD attr = 0, sacc = 0;
            qs(Handle, &sz, &attr, &sacc);

            if (sacc) {
                access = sacc;
            }
        }

        obi->GrantedAccess = access;
        obi->HandleCount = 1;
        obi->PointerCount = 1;
        return 0;
    }

    if (ObjectInformationClass == ObjectTypeInformation) {
        static const WCHAR w_sec[8] = {'S', 'e', 'c', 't', 'i', 'o', 'n', 0};
        static const WCHAR w_file[5] = {'F', 'i', 'l', 'e', 0};
        int is_sec = 0;

        PFN_PetraQuerySection qs = get_query_section();
        if (Handle && qs) {
            ULONGLONG sz = 0;

            DWORD attr = 0, sacc = 0;
            if (qs(Handle, &sz, &attr, &sacc)) {
                is_sec = 1;
            }
        }

        const WCHAR *tn = is_sec ? w_sec : w_file;
        ULONG tlen = is_sec ? 7u : 4u;
        ULONG tbytes = tlen * sizeof(WCHAR);
        ULONG need = (ULONG)sizeof(PETRA_PUBLIC_OBJECT_TYPE_INFORMATION) + tbytes + sizeof(WCHAR);

        if (ReturnLength) {
            *ReturnLength = need;
        }

        if (ObjectInformationLength < need) {
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        mzero(ObjectInformation, need);
        PPETRA_UNICODE_STRING us = (PPETRA_UNICODE_STRING)ObjectInformation;
        PWSTR dst =
            (PWSTR)((BYTE *)ObjectInformation + sizeof(PETRA_PUBLIC_OBJECT_TYPE_INFORMATION));
        mcopy(dst, tn, tbytes + sizeof(WCHAR));
        us->Length = (USHORT)tbytes;
        us->MaximumLength = (USHORT)(tbytes + sizeof(WCHAR));
        us->Buffer = dst;
        return 0;
    }

    if (ObjectInformationClass == ObjectNameInformation) {
        WCHAR wbuf[304];
        DWORD n = 0;

        if (Handle) {
            n = GetFinalPathNameByHandleW(Handle, wbuf, 300, VOLUME_NAME_NONE);
            if (n >= 300) {
                n = 0;
            }
        }

        ULONG str_bytes = n * sizeof(WCHAR);
        ULONG need = sizeof(PETRA_UNICODE_STRING) + (n ? (str_bytes + sizeof(WCHAR)) : 0);

        if (ReturnLength) {
            *ReturnLength = need;
        }

        if (ObjectInformationLength < need) {
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        PPETRA_UNICODE_STRING us = (PPETRA_UNICODE_STRING)ObjectInformation;

        if (n) {
            PWSTR dst = (PWSTR)((BYTE *)ObjectInformation + sizeof(PETRA_UNICODE_STRING));
            mcopy(dst, wbuf, str_bytes);
            dst[n] = 0;
            us->Length = (USHORT)str_bytes;
            us->MaximumLength = (USHORT)(str_bytes + sizeof(WCHAR));
            us->Buffer = dst;
        } else {
            us->Length = 0;
            us->MaximumLength = 0;
            us->Buffer = NULL;
        }

        return 0;
    }

    return STATUS_INVALID_INFO_CLASS;
}

LONG NTAPI NtReadFile(HANDLE FileHandle, HANDLE Event, PVOID ApcRoutine, PVOID ApcContext,
                      PETRA_IO_STATUS_BLOCK *IoStatusBlock, PVOID Buffer, ULONG Length,
                      PLARGE_INTEGER ByteOffset, PULONG Key)
{
    (void)Key;

    DWORD ftype = GetFileType(FileHandle);
    if (ftype == FILE_TYPE_PIPE && (Event || ApcRoutine || ApcContext)) {
        LONG st = STATUS_NOT_SUPPORTED;

        if (IoStatusBlock) {
            IoStatusBlock->Status = st;
            IoStatusBlock->Information = 0;
        }

        return st;
    }

    OVERLAPPED ov;
    mzero(&ov, sizeof ov);
    DWORD got = 0;
    BOOL ok;

    /* Never pass a stack OVERLAPPED for pipes (async/IOCP pipes store lpOverlapped). */
    if (ftype == FILE_TYPE_DISK && ByteOffset && ByteOffset->QuadPart >= 0) {
        ov.Offset = ByteOffset->LowPart;
        ov.OffsetHigh = (DWORD)ByteOffset->HighPart;
        ok = ReadFile(FileHandle, Buffer, Length, &got, &ov);
    } else {
        ok = ReadFile(FileHandle, Buffer, Length, &got, NULL);
    }

    if (!ok) {
        LONG st = dos_to_ntstatus(GetLastError());

        if (IoStatusBlock) {
            IoStatusBlock->Status = st;
            IoStatusBlock->Information = got;
        }

        return st;
    }

    if (IoStatusBlock) {
        IoStatusBlock->Status = 0;
        IoStatusBlock->Information = got;
    }

    return 0;
}

LONG NTAPI NtWriteFile(HANDLE FileHandle, HANDLE Event, PVOID ApcRoutine, PVOID ApcContext,
                       PETRA_IO_STATUS_BLOCK *IoStatusBlock, PVOID Buffer, ULONG Length,
                       PLARGE_INTEGER ByteOffset, PULONG Key)
{
    (void)Key;

    DWORD ftype = GetFileType(FileHandle);
    if (ftype == FILE_TYPE_PIPE && (Event || ApcRoutine || ApcContext)) {
        LONG st = STATUS_NOT_SUPPORTED;

        if (IoStatusBlock) {
            IoStatusBlock->Status = st;
            IoStatusBlock->Information = 0;
        }

        return st;
    }

    OVERLAPPED ov;
    mzero(&ov, sizeof ov);
    DWORD wrote = 0;
    BOOL ok;

    /* Never pass a stack OVERLAPPED for pipes (async/IOCP pipes store lpOverlapped). */
    if (ftype == FILE_TYPE_DISK && ByteOffset && ByteOffset->QuadPart >= 0) {
        ov.Offset = ByteOffset->LowPart;
        ov.OffsetHigh = (DWORD)ByteOffset->HighPart;
        ok = WriteFile(FileHandle, Buffer, Length, &wrote, &ov);
    } else {
        ok = WriteFile(FileHandle, Buffer, Length, &wrote, NULL);
    }

    if (!ok) {
        LONG st = dos_to_ntstatus(GetLastError());

        if (IoStatusBlock) {
            IoStatusBlock->Status = st;
            IoStatusBlock->Information = wrote;
        }

        return st;
    }

    if (IoStatusBlock) {
        IoStatusBlock->Status = 0;
        IoStatusBlock->Information = wrote;
    }

    return 0;
}

/* --------------------------------------------------- NT Registry wrappers */

static int wcs_starts_ci(const WCHAR *s, SIZE_T slen, const WCHAR *pfx)
{
    SIZE_T i = 0;
    while (pfx[i]) {
        if (i >= slen) {
            return 0;
        }

        WCHAR a = s[i], b = pfx[i];
        if (a >= 'A' && a <= 'Z') {
            a = (WCHAR)(a + 32);
        }

        if (b >= 'A' && b <= 'Z') {
            b = (WCHAR)(b + 32);
        }

        if (a != b) {
            return 0;
        }

        i++;
    }
    return 1;
}

static int parse_nt_reg_oa(PVOID oa_ptr, HKEY *out_root, WCHAR *out_sub, SIZE_T sub_cap)
{
    typedef struct {
        ULONG Length;
        HANDLE RootDirectory;
        PPETRA_UNICODE_STRING ObjectName;
        ULONG Attributes;
        PVOID SecurityDescriptor;
        PVOID SecurityQualityOfService;
    } OA;

    const OA *oa = (const OA *)oa_ptr;
    if (!oa || !oa->ObjectName) {
        return 0;
    }

    const WCHAR *buf = oa->ObjectName->Buffer;
    SIZE_T wlen = oa->ObjectName->Length / sizeof(WCHAR);
    while (wlen > 0 && buf && buf[wlen - 1] == 0) {
        wlen--;
    }

    if (oa->RootDirectory) {
        *out_root = (HKEY)oa->RootDirectory;
        while (wlen > 0 && *buf == '\\') {
            buf++;
            wlen--;
        }

        if (wlen >= sub_cap) {
            wlen = sub_cap - 1;
        }

        for (SIZE_T i = 0; i < wlen; i++) {
            out_sub[i] = buf[i];
        }
        out_sub[wlen] = 0;
        return 1;
    }

    if (!buf || !wlen) {
        return 0;
    }

    static const WCHAR k_hklm[] = L"\\Registry\\Machine";
    static const WCHAR k_hku[] = L"\\Registry\\User";
    SIZE_T skip = 0;

    if (wcs_starts_ci(buf, wlen, k_hklm)) {
        *out_root = HKEY_LOCAL_MACHINE;
        skip = 17;
    } else if (wcs_starts_ci(buf, wlen, k_hku)) {
        *out_root = HKEY_CURRENT_USER;

        skip = 14;
        if (skip < wlen && buf[skip] == '\\') {
            skip++;
        }

        /* Skip SID segment like S-1-5-21-... or .Default */
        while (skip < wlen && buf[skip] != '\\') {
            skip++;
        }
    } else {
        return 0;
    }

    while (skip < wlen && buf[skip] == '\\') {
        skip++;
    }

    SIZE_T rem = wlen - skip;
    if (rem >= sub_cap) {
        rem = sub_cap - 1;
    }

    for (SIZE_T i = 0; i < rem; i++) {
        out_sub[i] = buf[skip + i];
    }
    out_sub[rem] = 0;
    return 1;
}

LONG NTAPI RtlFormatCurrentUserKeyPath(PPETRA_UNICODE_STRING CurrentUserKeyPath)
{
    if (!CurrentUserKeyPath) {
        return STATUS_INVALID_PARAMETER;
    }

    static const WCHAR path[] = L"\\Registry\\User\\S-1-5-21-0-0-0-1000";
    USHORT wlen = (USHORT)((sizeof(path) / sizeof(WCHAR)) - 1);
    USHORT blen = (USHORT)(wlen * sizeof(WCHAR));
    USHORT mlen = (USHORT)((wlen + 1) * sizeof(WCHAR));

    WCHAR *buf = (WCHAR *)HeapAlloc(GetProcessHeap(), 0, mlen);
    if (!buf) {
        return STATUS_NO_MEMORY;
    }

    for (USHORT i = 0; i <= wlen; i++) {
        buf[i] = path[i];
    }
    CurrentUserKeyPath->Length = blen;
    CurrentUserKeyPath->MaximumLength = mlen;
    CurrentUserKeyPath->Buffer = buf;
    return 0;
}

LONG NTAPI NtOpenKeyEx(PHANDLE KeyHandle, ULONG DesiredAccess, PVOID ObjectAttributes,
                       ULONG OpenOptions)
{
    (void)OpenOptions;

    if (!KeyHandle || !ObjectAttributes) {
        return STATUS_INVALID_PARAMETER;
    }

    if (!advreg_init() || !s_advreg.open_ex) {
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }

    HKEY root = NULL;
    WCHAR sub[512];

    if (!parse_nt_reg_oa(ObjectAttributes, &root, sub, 512)) {
        return STATUS_OBJECT_PATH_NOT_FOUND;
    }

    HKEY out = NULL;

    LONG r = s_advreg.open_ex(root, sub, 0, (REGSAM)DesiredAccess, &out);
    if (r != 0) {
        return dos_to_ntstatus((DWORD)r);
    }

    *KeyHandle = (HANDLE)out;
    return 0;
}

LONG NTAPI NtOpenKey(PHANDLE KeyHandle, ULONG DesiredAccess, PVOID ObjectAttributes)
{
    return NtOpenKeyEx(KeyHandle, DesiredAccess, ObjectAttributes, 0);
}

LONG NTAPI NtCreateKey(PHANDLE KeyHandle, ULONG DesiredAccess, PVOID ObjectAttributes,
                       ULONG TitleIndex, PPETRA_UNICODE_STRING Class, ULONG CreateOptions,
                       PULONG Disposition)
{
    (void)TitleIndex;
    (void)Class;
    (void)CreateOptions;

    if (!KeyHandle || !ObjectAttributes) {
        return STATUS_INVALID_PARAMETER;
    }

    if (!advreg_init() || !s_advreg.create_ex) {
        return STATUS_ACCESS_DENIED;
    }

    HKEY root = NULL;
    WCHAR sub[512];

    if (!parse_nt_reg_oa(ObjectAttributes, &root, sub, 512)) {
        return STATUS_OBJECT_PATH_NOT_FOUND;
    }

    HKEY out = NULL;
    DWORD disp = 0;

    LONG r = s_advreg.create_ex(root, sub, 0, NULL, 0, (REGSAM)DesiredAccess, NULL, &out, &disp);
    if (r != 0) {
        return dos_to_ntstatus((DWORD)r);
    }

    *KeyHandle = (HANDLE)out;

    if (Disposition) {
        *Disposition = disp;
    }

    return 0;
}

LONG NTAPI NtQueryValueKey(HANDLE KeyHandle, PPETRA_UNICODE_STRING ValueName,
                           ULONG KeyValueInformationClass, PVOID KeyValueInformation, ULONG Length,
                           PULONG ResultLength)
{
    if (!ResultLength) {
        return STATUS_INVALID_PARAMETER;
    }

    if (!advreg_init() || !s_advreg.query_val) {
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }

    WCHAR vname[256];
    SIZE_T vlen = 0;

    if (ValueName && ValueName->Buffer && ValueName->Length) {
        vlen = ValueName->Length / sizeof(WCHAR);
        while (vlen > 0 && ValueName->Buffer[vlen - 1] == 0) {
            vlen--;
        }

        if (vlen >= 255) {
            vlen = 255;
        }

        for (SIZE_T i = 0; i < vlen; i++) {
            vname[i] = ValueName->Buffer[i];
        }
    }

    vname[vlen] = 0;

    DWORD type = 0, cb = 0;

    LONG r = s_advreg.query_val((HKEY)KeyHandle, vname, NULL, &type, NULL, &cb);
    if (r != 0) {
        return dos_to_ntstatus((DWORD)r);
    }

    BYTE *tmp = NULL;

    if (cb > 0) {
        tmp = (BYTE *)HeapAlloc(GetProcessHeap(), 0, cb);
        if (!tmp) {
            return STATUS_NO_MEMORY;
        }

        r = s_advreg.query_val((HKEY)KeyHandle, vname, NULL, &type, tmp, &cb);
        if (r != 0) {
            HeapFree(GetProcessHeap(), 0, tmp);
            return dos_to_ntstatus((DWORD)r);
        }
    }

    LONG st = 0;

    if (KeyValueInformationClass == KeyValuePartialInformation) {
        ULONG need = (ULONG)offsetof(PETRA_KEY_VALUE_PARTIAL_INFORMATION, Data) + cb;
        *ResultLength = need;

        if (Length < (ULONG)offsetof(PETRA_KEY_VALUE_PARTIAL_INFORMATION, Data)) {
            st = STATUS_BUFFER_TOO_SMALL;
        } else {
            ULONG *h = (ULONG *)KeyValueInformation;
            h[0] = 0;
            h[1] = type;
            h[2] = cb;

            ULONG copy = Length - (ULONG)offsetof(PETRA_KEY_VALUE_PARTIAL_INFORMATION, Data);
            if (copy > cb) {
                copy = cb;
            }

            if (copy && tmp) {
                mcopy((BYTE *)KeyValueInformation +
                          offsetof(PETRA_KEY_VALUE_PARTIAL_INFORMATION, Data),
                      tmp, copy);
            }

            if (Length < need) {
                st = STATUS_BUFFER_OVERFLOW;
            }
        }
    } else if (KeyValueInformationClass == KeyValueFullInformation) {
        ULONG nbytes = (ULONG)(vlen * sizeof(WCHAR));
        ULONG doff = ((ULONG)offsetof(PETRA_KEY_VALUE_FULL_INFORMATION, Name) + nbytes + 7u) & ~7u;
        ULONG need = doff + cb;
        *ResultLength = need;

        if (Length < (ULONG)offsetof(PETRA_KEY_VALUE_FULL_INFORMATION, Name)) {
            st = STATUS_BUFFER_TOO_SMALL;
        } else {
            ULONG *h = (ULONG *)KeyValueInformation;
            h[0] = 0;
            h[1] = type;
            h[2] = doff;
            h[3] = cb;
            h[4] = nbytes;

            if (Length >= (ULONG)offsetof(PETRA_KEY_VALUE_FULL_INFORMATION, Name) + nbytes &&
                nbytes) {
                mcopy((BYTE *)KeyValueInformation +
                          offsetof(PETRA_KEY_VALUE_FULL_INFORMATION, Name),
                      vname, nbytes);
            }

            if (Length >= need && cb && tmp) {
                mcopy((BYTE *)KeyValueInformation + doff, tmp, cb);
            } else if (Length < need) {
                st = STATUS_BUFFER_OVERFLOW;
            }
        }
    } else if (KeyValueInformationClass == KeyValueBasicInformation) {
        ULONG nbytes = (ULONG)(vlen * sizeof(WCHAR));
        ULONG need = (ULONG)offsetof(PETRA_KEY_VALUE_BASIC_INFORMATION, Name) + nbytes;
        *ResultLength = need;

        if (Length < (ULONG)offsetof(PETRA_KEY_VALUE_BASIC_INFORMATION, Name)) {
            st = STATUS_BUFFER_TOO_SMALL;
        } else {
            ULONG *h = (ULONG *)KeyValueInformation;
            h[0] = 0;
            h[1] = type;
            h[2] = nbytes;

            if (Length >= need && nbytes) {
                mcopy((BYTE *)KeyValueInformation +
                          offsetof(PETRA_KEY_VALUE_BASIC_INFORMATION, Name),
                      vname, nbytes);
            } else if (Length < need) {
                st = STATUS_BUFFER_OVERFLOW;
            }
        }
    } else {
        st = STATUS_INVALID_INFO_CLASS;
    }

    if (tmp) {
        HeapFree(GetProcessHeap(), 0, tmp);
    }

    return st;
}

LONG NTAPI NtSetValueKey(HANDLE KeyHandle, PPETRA_UNICODE_STRING ValueName, ULONG TitleIndex,
                         ULONG Type, PVOID Data, ULONG DataSize)
{
    (void)TitleIndex;

    if (!advreg_init() || !s_advreg.set_val) {
        return STATUS_ACCESS_DENIED;
    }

    WCHAR vname[256];
    SIZE_T vlen = 0;

    if (ValueName && ValueName->Buffer && ValueName->Length) {
        vlen = ValueName->Length / sizeof(WCHAR);
        while (vlen > 0 && ValueName->Buffer[vlen - 1] == 0) {
            vlen--;
        }

        if (vlen >= 255) {
            vlen = 255;
        }

        for (SIZE_T i = 0; i < vlen; i++) {
            vname[i] = ValueName->Buffer[i];
        }
    }

    vname[vlen] = 0;
    LONG r = s_advreg.set_val((HKEY)KeyHandle, vname, 0, Type, (const BYTE *)Data, DataSize);
    return dos_to_ntstatus((DWORD)r);
}

LONG NTAPI NtDeleteKey(HANDLE KeyHandle)
{
    if (!KeyHandle) {
        return STATUS_INVALID_HANDLE;
    }

    if (!advreg_init() || !s_advreg.del_key) {
        return STATUS_NOT_IMPLEMENTED;
    }

    LONG r = s_advreg.del_key((HKEY)KeyHandle, L"");
    return dos_to_ntstatus((DWORD)r);
}

LONG NTAPI NtQuerySection(HANDLE SectionHandle, ULONG SectionInformationClass,
                          PVOID SectionInformation, SIZE_T SectionInformationLength,
                          PSIZE_T ReturnLength)
{
    if (SectionInformationClass != 0) {
        return STATUS_INVALID_INFO_CLASS; /* SectionBasicInformation only */
    }

    if (!SectionInformation) {
        return STATUS_ACCESS_VIOLATION;
    }

    if (SectionInformationLength < 24) {
        if (ReturnLength) {
            *ReturnLength = 24;
        }

        return STATUS_INFO_LENGTH_MISMATCH;
    }

    PFN_PetraQuerySection qs = get_query_section();
    ULONGLONG sz = 0;

    DWORD attr = SEC_COMMIT;
    if (!qs || !qs(SectionHandle, &sz, &attr, NULL)) {
        return STATUS_INVALID_HANDLE;
    }

    mzero(SectionInformation, 24);
    *(DWORD *)((BYTE *)SectionInformation + 8) = attr;
    *(ULONGLONG *)((BYTE *)SectionInformation + 16) = sz;

    if (ReturnLength) {
        *ReturnLength = 24;
    }

    return 0;
}

LONG NTAPI NtMapViewOfSection(HANDLE SectionHandle, HANDLE ProcessHandle, PVOID *BaseAddress,
                              ULONG_PTR ZeroBits, SIZE_T CommitSize, PLARGE_INTEGER SectionOffset,
                              PSIZE_T ViewSize, ULONG InheritDisposition, ULONG AllocationType,
                              ULONG Win32Protect)
{
    (void)ZeroBits;
    (void)CommitSize;
    (void)InheritDisposition;
    (void)AllocationType;

    if (ProcessHandle != (HANDLE)-1 && ProcessHandle != GetCurrentProcess()) {
        return STATUS_ACCESS_DENIED;
    }

    if (!BaseAddress || !ViewSize) {
        return STATUS_ACCESS_VIOLATION;
    }

    DWORD access = FILE_MAP_READ;

    DWORD prot = Win32Protect & 0xFFu;
    if (prot == PAGE_READWRITE || prot == PAGE_EXECUTE_READWRITE) {
        access = FILE_MAP_WRITE | FILE_MAP_READ;
    } else if (prot == PAGE_WRITECOPY || prot == PAGE_EXECUTE_WRITECOPY) {
        access = FILE_MAP_COPY;
    }

    if (prot == PAGE_EXECUTE || prot == PAGE_EXECUTE_READ || prot == PAGE_EXECUTE_READWRITE ||
        prot == PAGE_EXECUTE_WRITECOPY) {
        access |= FILE_MAP_EXECUTE;
    }

    ULONGLONG raw_off = SectionOffset ? (ULONGLONG)SectionOffset->QuadPart : 0;
    ULONGLONG aligned_off = raw_off & ~0xFFFFULL;
    DWORD off_hi = (DWORD)(aligned_off >> 32);
    DWORD off_lo = (DWORD)(aligned_off & 0xFFFFFFFFULL);
    PVOID req = *BaseAddress;
    SIZE_T vsz = *ViewSize;

    PVOID view = MapViewOfFileEx(SectionHandle, access, off_hi, off_lo, vsz, req);
    if (!view) {
        return dos_to_ntstatus(GetLastError());
    }

    *BaseAddress = view;

    if (SectionOffset) {
        SectionOffset->QuadPart = (LONGLONG)aligned_off;
    }

    if (!vsz) {
        PFN_PetraQuerySection qs = get_query_section();
        ULONGLONG total = 0;

        DWORD attr = 0;
        if (qs && qs(SectionHandle, &total, &attr, NULL) && total > aligned_off) {
            *ViewSize = (SIZE_T)(total - aligned_off);
        } else {
            MEMORY_BASIC_INFORMATION mbi;

            if (VirtualQuery(view, &mbi, sizeof mbi) == sizeof mbi) {
                *ViewSize = mbi.RegionSize;
            }
        }
    }

    return 0;
}

LONG NTAPI NtUnmapViewOfSection(HANDLE ProcessHandle, PVOID BaseAddress)
{
    if (ProcessHandle != (HANDLE)-1 && ProcessHandle != GetCurrentProcess()) {
        return STATUS_ACCESS_DENIED;
    }

    if (!UnmapViewOfFile(BaseAddress)) {
        return dos_to_ntstatus(GetLastError());
    }

    return 0;
}

extern volatile LONG g_ntdll_shutting_down;

BOOLEAN NTAPI RtlDllShutdownInProgress(void)
{
    return (BOOLEAN)(InterlockedCompareExchange(&g_ntdll_shutting_down, 0, 0) != 0);
}

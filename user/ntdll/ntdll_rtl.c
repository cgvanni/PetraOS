/* ntdll_rtl.c -- Rtl functions: strings, versions, PE images, memory, errors, time.
 */
#include "ntdll_int.h"

typedef struct _PETRA_STRING {
    USHORT Length;
    USHORT MaximumLength;
    PCHAR Buffer;
} PETRA_STRING, *PPETRA_STRING;
typedef const PETRA_STRING *PCPETRA_STRING;

/* --------------------------------------------------- Rtl* Strings / NLS / OEM */

WCHAR NTAPI RtlUpcaseUnicodeChar(WCHAR SourceCharacter)
{
    if (SourceCharacter >= L'a' && SourceCharacter <= L'z') {
        return (WCHAR)(SourceCharacter - 32);
    }

    if ((SourceCharacter >= 0x00E0 && SourceCharacter <= 0x00F6) ||
        (SourceCharacter >= 0x00F8 && SourceCharacter <= 0x00FE)) {
        return (WCHAR)(SourceCharacter - 32);
    }

    if (SourceCharacter == 0x00FF) {
        return 0x0178;
    }

    return SourceCharacter;
}

WCHAR NTAPI RtlDowncaseUnicodeChar(WCHAR SourceCharacter)
{
    if (SourceCharacter >= L'A' && SourceCharacter <= L'Z') {
        return (WCHAR)(SourceCharacter + 32);
    }

    if ((SourceCharacter >= 0x00C0 && SourceCharacter <= 0x00D6) ||
        (SourceCharacter >= 0x00D8 && SourceCharacter <= 0x00DE)) {
        return (WCHAR)(SourceCharacter + 32);
    }

    if (SourceCharacter == 0x0178) {
        return 0x00FF;
    }

    return SourceCharacter;
}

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
    while (n < (UNICODE_STRING_MAX_CHARS - 1) && SourceString[n]) {
        n++;
    }
    DestinationString->Length = (USHORT)(n * sizeof(WCHAR));
    DestinationString->MaximumLength = (USHORT)((n + 1) * sizeof(WCHAR));
    DestinationString->Buffer = (PWSTR)SourceString;
}

VOID NTAPI RtlInitAnsiString(PPETRA_STRING DestinationString, const char *SourceString)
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
    while (n < UNICODE_STRING_MAX_BYTES && SourceString[n]) {
        n++;
    }
    DestinationString->Length = (USHORT)n;
    DestinationString->MaximumLength = (USHORT)(n + 1);
    DestinationString->Buffer = (PCHAR)SourceString;
}

LONG NTAPI RtlAnsiStringToUnicodeString(PPETRA_UNICODE_STRING DestinationString,
                                        PCPETRA_STRING SourceString,
                                        BOOLEAN AllocateDestinationString)
{
    if (!DestinationString || !SourceString) {
        return STATUS_INVALID_PARAMETER;
    }

    USHORT src_len = SourceString->Length;
    ULONG wchars = 0;

    if (src_len > 0) {
        if (!SourceString->Buffer) {
            return STATUS_INVALID_PARAMETER;
        }

        int r = MultiByteToWideChar(CP_ACP, 0, SourceString->Buffer, (int)src_len, NULL, 0);
        if (r <= 0) {
            return STATUS_UNSUCCESSFUL;
        }

        wchars = (ULONG)r;
    }

    ULONG byte_len = wchars * sizeof(WCHAR);

    ULONG max_len = (wchars + 1) * sizeof(WCHAR);
    if (max_len > 0xFFFFu) {
        return STATUS_NAME_TOO_LONG;
    }

    if (AllocateDestinationString) {
        PWSTR buf = (PWSTR)HeapAlloc(GetProcessHeap(), 0, max_len);
        if (!buf) {
            return STATUS_NO_MEMORY;
        }

        DestinationString->Buffer = buf;
        DestinationString->MaximumLength = (USHORT)max_len;
    } else {
        if (!DestinationString->Buffer || DestinationString->MaximumLength < (USHORT)max_len) {
            return STATUS_BUFFER_OVERFLOW;
        }
    }

    if (src_len > 0) {
        MultiByteToWideChar(CP_ACP, 0, SourceString->Buffer, (int)src_len,
                            DestinationString->Buffer, (int)wchars);
    }

    DestinationString->Buffer[wchars] = 0;
    DestinationString->Length = (USHORT)byte_len;
    return 0;
}

LONG NTAPI RtlUnicodeStringToAnsiString(PPETRA_STRING DestinationString,
                                        PCPETRA_UNICODE_STRING SourceString,
                                        BOOLEAN AllocateDestinationString)
{
    if (!DestinationString || !SourceString) {
        return STATUS_INVALID_PARAMETER;
    }

    USHORT wchars = SourceString->Length / sizeof(WCHAR);
    ULONG mb_len = 0;

    if (wchars > 0) {
        if (!SourceString->Buffer) {
            return STATUS_INVALID_PARAMETER;
        }

        int r =
            WideCharToMultiByte(CP_ACP, 0, SourceString->Buffer, (int)wchars, NULL, 0, NULL, NULL);
        if (r <= 0) {
            return STATUS_UNSUCCESSFUL;
        }

        mb_len = (ULONG)r;
    }

    ULONG max_len = mb_len + 1;
    if (max_len > 0xFFFFu) {
        return STATUS_NAME_TOO_LONG;
    }

    if (AllocateDestinationString) {
        PCHAR buf = (PCHAR)HeapAlloc(GetProcessHeap(), 0, max_len);
        if (!buf) {
            return STATUS_NO_MEMORY;
        }

        DestinationString->Buffer = buf;
        DestinationString->MaximumLength = (USHORT)max_len;
    } else {
        if (!DestinationString->Buffer || DestinationString->MaximumLength < (USHORT)max_len) {
            return STATUS_BUFFER_OVERFLOW;
        }
    }

    if (wchars > 0) {
        WideCharToMultiByte(CP_ACP, 0, SourceString->Buffer, (int)wchars, DestinationString->Buffer,
                            (int)mb_len, NULL, NULL);
    }

    DestinationString->Buffer[mb_len] = 0;
    DestinationString->Length = (USHORT)mb_len;
    return 0;
}

VOID NTAPI RtlFreeUnicodeString(PPETRA_UNICODE_STRING UnicodeString)
{
    if (!UnicodeString) {
        return;
    }

    if (UnicodeString->Buffer) {
        HeapFree(GetProcessHeap(), 0, UnicodeString->Buffer);
        UnicodeString->Buffer = NULL;
    }

    UnicodeString->Length = 0;
    UnicodeString->MaximumLength = 0;
}

VOID NTAPI RtlFreeAnsiString(PPETRA_STRING AnsiString)
{
    if (!AnsiString) {
        return;
    }

    if (AnsiString->Buffer) {
        HeapFree(GetProcessHeap(), 0, AnsiString->Buffer);
        AnsiString->Buffer = NULL;
    }

    AnsiString->Length = 0;
    AnsiString->MaximumLength = 0;
}

static LONG mb_to_unicode_cp(UINT cp, PWSTR UnicodeString, ULONG MaxBytesInUnicodeString,
                             PULONG BytesInUnicodeString, const char *MultiByteString,
                             ULONG BytesInMultiByteString)
{
    if (BytesInUnicodeString) {
        *BytesInUnicodeString = 0;
    }

    if (!BytesInMultiByteString || MaxBytesInUnicodeString < sizeof(WCHAR)) {
        return 0;
    }

    if (!UnicodeString || !MultiByteString) {
        return STATUS_INVALID_PARAMETER;
    }

    ULONG max_wchars = MaxBytesInUnicodeString / sizeof(WCHAR);
    ULONG n = BytesInMultiByteString < max_wchars ? BytesInMultiByteString : max_wchars;

    int got = MultiByteToWideChar(cp, 0, MultiByteString, (int)n, UnicodeString, (int)max_wchars);
    if (got < 0) {
        got = 0;
    }

    if (BytesInUnicodeString) {
        *BytesInUnicodeString = (ULONG)got * sizeof(WCHAR);
    }

    return 0;
}

static LONG unicode_to_mb_cp(UINT cp, PCHAR MultiByteString, ULONG MaxBytesInMultiByteString,
                             PULONG BytesInMultiByteString, PCWCH UnicodeString,
                             ULONG BytesInUnicodeString)
{
    if (BytesInMultiByteString) {
        *BytesInMultiByteString = 0;
    }

    ULONG wchars = BytesInUnicodeString / sizeof(WCHAR);
    if (!wchars || !MaxBytesInMultiByteString) {
        return 0;
    }

    if (!MultiByteString || !UnicodeString) {
        return STATUS_INVALID_PARAMETER;
    }

    ULONG n = wchars < MaxBytesInMultiByteString ? wchars : MaxBytesInMultiByteString;

    int got = WideCharToMultiByte(cp, 0, UnicodeString, (int)n, MultiByteString,
                                  (int)MaxBytesInMultiByteString, NULL, NULL);
    if (got < 0) {
        got = 0;
    }

    if (BytesInMultiByteString) {
        *BytesInMultiByteString = (ULONG)got;
    }

    return 0;
}

LONG NTAPI RtlMultiByteToUnicodeN(PWSTR UnicodeString, ULONG MaxBytesInUnicodeString,
                                  PULONG BytesInUnicodeString, const char *MultiByteString,
                                  ULONG BytesInMultiByteString)
{
    return mb_to_unicode_cp(CP_ACP, UnicodeString, MaxBytesInUnicodeString, BytesInUnicodeString,
                            MultiByteString, BytesInMultiByteString);
}

LONG NTAPI RtlUnicodeToMultiByteN(PCHAR MultiByteString, ULONG MaxBytesInMultiByteString,
                                  PULONG BytesInMultiByteString, PCWCH UnicodeString,
                                  ULONG BytesInUnicodeString)
{
    return unicode_to_mb_cp(CP_ACP, MultiByteString, MaxBytesInMultiByteString,
                            BytesInMultiByteString, UnicodeString, BytesInUnicodeString);
}

LONG NTAPI RtlUnicodeToOemN(PCHAR OemString, ULONG MaxBytesInOemString, PULONG BytesInOemString,
                            PCWCH UnicodeString, ULONG BytesInUnicodeString)
{
    return unicode_to_mb_cp(CP_OEMCP, OemString, MaxBytesInOemString, BytesInOemString,
                            UnicodeString, BytesInUnicodeString);
}

LONG NTAPI RtlOemToUnicodeN(PWSTR UnicodeString, ULONG MaxBytesInUnicodeString,
                            PULONG BytesInUnicodeString, const char *OemString,
                            ULONG BytesInOemString)
{
    return mb_to_unicode_cp(CP_OEMCP, UnicodeString, MaxBytesInUnicodeString, BytesInUnicodeString,
                            OemString, BytesInOemString);
}

LONG NTAPI RtlCompareUnicodeString(PCPETRA_UNICODE_STRING String1, PCPETRA_UNICODE_STRING String2,
                                   BOOLEAN CaseInSensitive)
{
    USHORT len1 = String1 ? (String1->Length / sizeof(WCHAR)) : 0;
    USHORT len2 = String2 ? (String2->Length / sizeof(WCHAR)) : 0;
    USHORT n = len1 < len2 ? len1 : len2;
    for (USHORT i = 0; i < n; i++) {
        WCHAR c1 = String1->Buffer[i];
        WCHAR c2 = String2->Buffer[i];

        if (CaseInSensitive) {
            c1 = RtlUpcaseUnicodeChar(c1);
            c2 = RtlUpcaseUnicodeChar(c2);
        }

        if (c1 != c2) {
            return (LONG)c1 - (LONG)c2;
        }
    }
    return (LONG)len1 - (LONG)len2;
}

BOOLEAN NTAPI RtlEqualUnicodeString(PCPETRA_UNICODE_STRING String1, PCPETRA_UNICODE_STRING String2,
                                    BOOLEAN CaseInSensitive)
{
    if (!String1 || !String2) {
        return FALSE;
    }

    if (String1->Length != String2->Length) {
        return FALSE;
    }

    return RtlCompareUnicodeString(String1, String2, CaseInSensitive) == 0 ? TRUE : FALSE;
}

/* --------------------------------------------------- Version / PE / Pointer / Stack / Debug */

/* Report Windows 10.0 Build 19045 so modern runtimes (Rust/MSVC/Qt) see Win10+. */
LONG NTAPI RtlGetVersion(PVOID lpVersionInformation)
{
    if (!lpVersionInformation) {
        return STATUS_INVALID_PARAMETER;
    }

    OSVERSIONINFOW *vi = (OSVERSIONINFOW *)lpVersionInformation;

    DWORD sz = vi->dwOSVersionInfoSize;
    if (sz < (DWORD)sizeof(OSVERSIONINFOW)) {
        return STATUS_INVALID_PARAMETER;
    }

    mzero(&vi->dwMajorVersion, sz - (DWORD)sizeof(vi->dwOSVersionInfoSize));
    vi->dwMajorVersion = 10;
    vi->dwMinorVersion = 0;
    vi->dwBuildNumber = 19045;
    vi->dwPlatformId = VER_PLATFORM_WIN32_NT;

    if (sz >= sizeof(OSVERSIONINFOEXW)) {
        ((OSVERSIONINFOEXW *)lpVersionInformation)->wProductType = VER_NT_WORKSTATION;
    }

    return STATUS_SUCCESS;
}

ULONGLONG NTAPI VerSetConditionMask(ULONGLONG ConditionMask, DWORD TypeMask, BYTE Condition)
{
    Condition &= VER_CONDITION_MASK;

    if (!TypeMask || !Condition) {
        return ConditionMask;
    }

    for (int i = 0; i < 8; i++) {
        if (TypeMask & (1u << i)) {
            ConditionMask &=
                ~((ULONGLONG)VER_CONDITION_MASK << (i * VER_NUM_BITS_PER_CONDITION_MASK));
            ConditionMask |= ((ULONGLONG)Condition << (i * VER_NUM_BITS_PER_CONDITION_MASK));
        }
    }
    return ConditionMask;
}

static int ver_cmp_u32(DWORD cur, DWORD req, BYTE cond)
{
    switch (cond) {
    case VER_EQUAL: return cur == req;
    case VER_GREATER: return cur > req;
    case VER_GREATER_EQUAL: return cur >= req;
    case VER_LESS: return cur < req;
    case VER_LESS_EQUAL: return cur <= req;
    default: return 0;
    }
}

LONG NTAPI RtlVerifyVersionInfo(PRTL_OSVERSIONINFOEXW VersionInfo, ULONG TypeMask,
                                ULONGLONG ConditionMask)
{
    if (!VersionInfo || !TypeMask) {
        return STATUS_INVALID_PARAMETER;
    }

    OSVERSIONINFOEXW cur;
    cur.dwOSVersionInfoSize = sizeof(cur);
    RtlGetVersion(&cur);

    /* Non-hierarchical checks first */
    if (TypeMask & VER_PLATFORMID) {
        BYTE c =
            (BYTE)((ConditionMask >> (3 * VER_NUM_BITS_PER_CONDITION_MASK)) & VER_CONDITION_MASK);
        if (!ver_cmp_u32(cur.dwPlatformId, VersionInfo->dwPlatformId, c)) {
            return STATUS_REVISION_MISMATCH;
        }
    }

    if (TypeMask & VER_PRODUCT_TYPE) {
        BYTE c =
            (BYTE)((ConditionMask >> (7 * VER_NUM_BITS_PER_CONDITION_MASK)) & VER_CONDITION_MASK);
        if (!ver_cmp_u32(cur.wProductType, VersionInfo->wProductType, c)) {
            return STATUS_REVISION_MISMATCH;
        }
    }

    if (TypeMask & VER_SUITENAME) {
        BYTE c =
            (BYTE)((ConditionMask >> (6 * VER_NUM_BITS_PER_CONDITION_MASK)) & VER_CONDITION_MASK);
        if (c == VER_AND) {
            if ((cur.wSuiteMask & VersionInfo->wSuiteMask) != VersionInfo->wSuiteMask) {
                return STATUS_REVISION_MISMATCH;
            }
        } else if (c == VER_OR) {
            if ((cur.wSuiteMask & VersionInfo->wSuiteMask) == 0 && VersionInfo->wSuiteMask != 0) {
                return STATUS_REVISION_MISMATCH;
            }
        } else {
            return STATUS_REVISION_MISMATCH;
        }
    }

    /* Hierarchical check across (Major, Minor, BuildNumber, ServicePackMajor, ServicePackMinor) */
    const DWORD masks[5] = {VER_MAJORVERSION, VER_MINORVERSION, VER_BUILDNUMBER,
                            VER_SERVICEPACKMAJOR, VER_SERVICEPACKMINOR};
    const int shifts[5] = {1 * VER_NUM_BITS_PER_CONDITION_MASK, 0 * VER_NUM_BITS_PER_CONDITION_MASK,
                           2 * VER_NUM_BITS_PER_CONDITION_MASK, 5 * VER_NUM_BITS_PER_CONDITION_MASK,
                           4 * VER_NUM_BITS_PER_CONDITION_MASK};
    const DWORD cvals[5] = {cur.dwMajorVersion, cur.dwMinorVersion, cur.dwBuildNumber,
                            cur.wServicePackMajor, cur.wServicePackMinor};
    const DWORD rvals[5] = {VersionInfo->dwMajorVersion, VersionInfo->dwMinorVersion,
                            VersionInfo->dwBuildNumber, VersionInfo->wServicePackMajor,
                            VersionInfo->wServicePackMinor};

    for (int i = 0; i < 5; i++) {
        if (!(TypeMask & masks[i])) {
            continue;
        }

        BYTE cond = (BYTE)((ConditionMask >> shifts[i]) & VER_CONDITION_MASK);
        int has_lower = 0;
        for (int j = i + 1; j < 5; j++) {
            if (TypeMask & masks[j]) {
                has_lower = 1;
                break;
            }
        }

        switch (cond) {
        case VER_EQUAL:
            if (cvals[i] != rvals[i]) {
                return STATUS_REVISION_MISMATCH;
            }

            break;
        case VER_GREATER:
            if (cvals[i] > rvals[i]) {
                return 0;
            }

            if (cvals[i] < rvals[i] || !has_lower) {
                return STATUS_REVISION_MISMATCH;
            }

            break;
        case VER_GREATER_EQUAL:
            if (cvals[i] > rvals[i]) {
                return 0;
            }

            if (cvals[i] < rvals[i]) {
                return STATUS_REVISION_MISMATCH;
            }

            break;
        case VER_LESS:
            if (cvals[i] < rvals[i]) {
                return 0;
            }

            if (cvals[i] > rvals[i] || !has_lower) {
                return STATUS_REVISION_MISMATCH;
            }

            break;
        case VER_LESS_EQUAL:
            if (cvals[i] < rvals[i]) {
                return 0;
            }

            if (cvals[i] > rvals[i]) {
                return STATUS_REVISION_MISMATCH;
            }

            break;
        default: return STATUS_REVISION_MISMATCH;
        }
    }
    return STATUS_SUCCESS;
}

PVOID NTAPI RtlEncodePointer(PVOID Ptr) { return EncodePointer(Ptr); }

PVOID NTAPI RtlDecodePointer(PVOID Ptr) { return DecodePointer(Ptr); }

WORD NTAPI RtlCaptureStackBackTrace(DWORD FramesToSkip, DWORD FramesToCapture, PVOID *BackTrace,
                                    PDWORD BackTraceHash)
{
    if (!BackTrace || !FramesToCapture) {
        return 0;
    }

    CONTEXT ctx;
    ULONG64 slo, shi;
    stack_limits(&slo, &shi);
    RtlCaptureContext(&ctx);

    DWORD captured = 0;
    DWORD hash = 0;
    DWORD frame = 0;

    DWORD max_steps = FramesToSkip + FramesToCapture + 64;
    if (max_steps > 512) {
        max_steps = 512;
    }

    for (DWORD step = 0; step < max_steps && captured < FramesToCapture; step++) {
        ULONG64 prev_rip = ctx.Rip;
        ULONG64 prev_rsp = ctx.Rsp;
        DWORD64 img_base = 0;

        PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(prev_rip, &img_base, NULL);
        if (rf) {
            PVOID hdata = NULL;
            DWORD64 est = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, img_base, prev_rip, rf, &ctx, &hdata, &est, NULL);
        } else {
            if (ctx.Rsp < slo || ctx.Rsp + 8 > shi) {
                break;
            }

            ctx.Rip = *(const ULONG64 *)ctx.Rsp;
            ctx.Rsp += 8;
        }

        if (!ctx.Rip || ctx.Rsp < slo || ctx.Rsp > shi) {
            break;
        }

        if (ctx.Rsp < prev_rsp) {
            break;
        }

        if (frame >= FramesToSkip) {
            BackTrace[captured++] = (PVOID)ctx.Rip;
            hash += (DWORD)(ctx.Rip ^ (ctx.Rip >> 32));
        }

        frame++;
    }

    if (BackTraceHash) {
        *BackTraceHash = hash;
    }

    return (WORD)captured;
}

PIMAGE_NT_HEADERS NTAPI RtlImageNtHeader(PVOID Base)
{
    if (!Base) {
        return NULL;
    }

    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)Base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return NULL;
    }

    if (dos->e_lfanew <= 0 || dos->e_lfanew >= 0x10000000) {
        return NULL;
    }

    PIMAGE_NT_HEADERS nt = (PIMAGE_NT_HEADERS)((BYTE *)Base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) {
        return NULL;
    }

    return nt;
}

PVOID NTAPI RtlImageDirectoryEntryToData(PVOID Base, BOOLEAN MappedAsImage, USHORT DirectoryEntry,
                                         PULONG Size)
{
    if (Size) {
        *Size = 0;
    }

    if (!Base) {
        return NULL;
    }

    if ((ULONG_PTR)Base & 1) {
        Base = (PVOID)((ULONG_PTR)Base & ~(ULONG_PTR)1);
        MappedAsImage = FALSE;
    }

    PIMAGE_NT_HEADERS nt = RtlImageNtHeader(Base);
    if (!nt) {
        return NULL;
    }

    DWORD rva = 0, sz = 0;

    WORD magic = nt->OptionalHeader.Magic;
    if (magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        const IMAGE_NT_HEADERS64 *nt64 = (const IMAGE_NT_HEADERS64 *)nt;
        if (DirectoryEntry >= nt64->OptionalHeader.NumberOfRvaAndSizes) {
            return NULL;
        }

        rva = nt64->OptionalHeader.DataDirectory[DirectoryEntry].VirtualAddress;
        sz = nt64->OptionalHeader.DataDirectory[DirectoryEntry].Size;
    } else if (magic == IMAGE_NT_OPTIONAL_HDR32_MAGIC) {
        const IMAGE_NT_HEADERS32 *nt32 = (const IMAGE_NT_HEADERS32 *)nt;
        if (DirectoryEntry >= nt32->OptionalHeader.NumberOfRvaAndSizes) {
            return NULL;
        }

        rva = nt32->OptionalHeader.DataDirectory[DirectoryEntry].VirtualAddress;
        sz = nt32->OptionalHeader.DataDirectory[DirectoryEntry].Size;
    } else {
        return NULL;
    }

    if (!rva) {
        return NULL;
    }

    if (Size) {
        *Size = sz;
    }

    if (MappedAsImage) {
        return (BYTE *)Base + rva;
    }

    const IMAGE_SECTION_HEADER *sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; i++, sec++) {
        if (rva >= sec->VirtualAddress && rva < sec->VirtualAddress + sec->SizeOfRawData) {
            return (BYTE *)Base + sec->PointerToRawData + (rva - sec->VirtualAddress);
        }
    }
    return NULL;
}

ULONG NTAPI RtlNtStatusToDosError(LONG Status)
{
    /* FACILITY_NTWIN32 / HRESULT_FROM_WIN32 (0x8007xxxx / 0xC007xxxx): embedded Win32 error. */
    if (((DWORD)Status & 0xFFFF0000u) == 0xC0070000u ||
        ((DWORD)Status & 0xFFFF0000u) == 0x80070000u) {
        return (DWORD)Status & 0x0000FFFFu;
    }

    switch ((DWORD)Status) {
    case (DWORD)STATUS_SUCCESS: return ERROR_SUCCESS;
    case (DWORD)STATUS_TIMEOUT: return ERROR_TIMEOUT;
    case (DWORD)STATUS_PENDING: return ERROR_IO_PENDING;
    case (DWORD)STATUS_BUFFER_OVERFLOW: return ERROR_MORE_DATA;
    case (DWORD)STATUS_NO_MORE_FILES: return ERROR_NO_MORE_FILES;
    case (DWORD)STATUS_UNSUCCESSFUL: return ERROR_GEN_FAILURE;
    case (DWORD)STATUS_NOT_IMPLEMENTED: return ERROR_NOT_SUPPORTED;
    case (DWORD)STATUS_INVALID_INFO_CLASS: return ERROR_INVALID_PARAMETER;
    case (DWORD)STATUS_INFO_LENGTH_MISMATCH: return ERROR_INSUFFICIENT_BUFFER;
    case (DWORD)STATUS_ACCESS_VIOLATION: return ERROR_NOACCESS;
    case (DWORD)STATUS_INVALID_HANDLE: return ERROR_INVALID_HANDLE;
    case (DWORD)STATUS_INVALID_PARAMETER: return ERROR_INVALID_PARAMETER;
    case (DWORD)STATUS_NO_SUCH_FILE: return ERROR_FILE_NOT_FOUND;
    case (DWORD)STATUS_END_OF_FILE: return ERROR_HANDLE_EOF;
    case (DWORD)STATUS_NO_MEMORY: return ERROR_NOT_ENOUGH_MEMORY;
    case (DWORD)STATUS_CONFLICTING_ADDRESSES: return ERROR_INVALID_ADDRESS;
    case (DWORD)STATUS_ACCESS_DENIED: return ERROR_ACCESS_DENIED;
    case (DWORD)STATUS_BUFFER_TOO_SMALL: return ERROR_INSUFFICIENT_BUFFER;
    case (DWORD)STATUS_OBJECT_NAME_INVALID: return ERROR_INVALID_NAME;
    case (DWORD)STATUS_OBJECT_NAME_NOT_FOUND: return ERROR_FILE_NOT_FOUND;
    case (DWORD)STATUS_OBJECT_NAME_COLLISION: return ERROR_ALREADY_EXISTS;
    case (DWORD)STATUS_OBJECT_PATH_NOT_FOUND: return ERROR_PATH_NOT_FOUND;
    case (DWORD)STATUS_SHARING_VIOLATION: return ERROR_SHARING_VIOLATION;
    case (DWORD)STATUS_NO_EAS_ON_FILE: return ERROR_EAS_NOT_SUPPORTED;
    case (DWORD)STATUS_REVISION_MISMATCH: return ERROR_OLD_WIN_VERSION;
    case (DWORD)STATUS_DISK_FULL: return ERROR_DISK_FULL;
    case (DWORD)STATUS_MEDIA_WRITE_PROTECTED: return ERROR_WRITE_PROTECT;
    case (DWORD)STATUS_PIPE_BUSY: return ERROR_PIPE_BUSY;
    case (DWORD)STATUS_PIPE_DISCONNECTED: return ERROR_PIPE_NOT_CONNECTED;
    case (DWORD)STATUS_PIPE_CLOSING: return ERROR_NO_DATA;
    case (DWORD)STATUS_PIPE_CONNECTED: return ERROR_PIPE_CONNECTED;
    case (DWORD)STATUS_PIPE_LISTENING: return ERROR_PIPE_LISTENING;
    case (DWORD)STATUS_INVALID_READ_MODE: return ERROR_NO_DATA;
    case (DWORD)STATUS_FILE_IS_A_DIRECTORY: return ERROR_ACCESS_DENIED;
    case (DWORD)STATUS_NOT_SUPPORTED: return ERROR_NOT_SUPPORTED;
    case (DWORD)STATUS_DIRECTORY_NOT_EMPTY: return ERROR_DIR_NOT_EMPTY;
    case (DWORD)STATUS_CANCELLED: return ERROR_OPERATION_ABORTED;
    case (DWORD)STATUS_PIPE_BROKEN: return ERROR_BROKEN_PIPE;
    default: return ERROR_MR_MID_NOT_FOUND;
    }
}

LONG NTAPI RtlGetLastNtStatus(void) { return 0; }

ULONG NTAPI RtlNtStatusToDosErrorNoTeb(LONG Status) { return RtlNtStatusToDosError(Status); }

LONG NTAPI RtlAdjustPrivilege(ULONG Privilege, BOOLEAN Enable, BOOLEAN CurrentThread,
                              PBOOLEAN PreviousValue)
{
    (void)Privilege;
    (void)Enable;
    (void)CurrentThread;

    if (PreviousValue) {
        *PreviousValue = FALSE;
    }

    return STATUS_NOT_IMPLEMENTED;
}

BOOLEAN NTAPI RtlDosPathNameToRelativeNtPathName_U(PCWSTR DosFileName,
                                                   PPETRA_UNICODE_STRING NtFileName,
                                                   PWSTR *FilePart, PVOID RelativeName)
{
    if (RelativeName) {
        BYTE *rn = (BYTE *)RelativeName;
        for (int i = 0; i < 32; i++) {
            rn[i] = 0;
        }
    }

    if (FilePart) {
        *FilePart = NULL;
    }

    if (!DosFileName || !NtFileName) {
        return FALSE;
    }

    WCHAR full[300];

    DWORD n = GetFullPathNameW(DosFileName, 296, full, NULL);
    if (!n || n >= 296) {
        return FALSE;
    }

    ULONG total = n + 4;

    WCHAR *buf = (WCHAR *)HeapAlloc(GetProcessHeap(), 0, (SIZE_T)(total + 1) * 2);
    if (!buf) {
        return FALSE;
    }

    buf[0] = L'\\';
    buf[1] = L'?';
    buf[2] = L'?';
    buf[3] = L'\\';
    WCHAR *last_sep = buf + 3;
    for (DWORD i = 0; i < n; i++) {
        WCHAR c = (full[i] == L'/') ? L'\\' : full[i];
        buf[4 + i] = c;

        if (c == L'\\') {
            last_sep = buf + 4 + i;
        }
    }
    buf[total] = 0;
    NtFileName->Length = (USHORT)(total * 2);
    NtFileName->MaximumLength = (USHORT)((total + 1) * 2);
    NtFileName->Buffer = buf;

    if (FilePart && last_sep[1]) {
        *FilePart = last_sep + 1;
    }

    return TRUE;
}

LONG NTAPI RtlGetControlSecurityDescriptor(PSECURITY_DESCRIPTOR SecurityDescriptor,
                                           PSECURITY_DESCRIPTOR_CONTROL Control, PULONG Revision)
{
    if (!SecurityDescriptor) {
        return STATUS_INVALID_PARAMETER;
    }

    const SECURITY_DESCRIPTOR_RELATIVE *sd =
        (const SECURITY_DESCRIPTOR_RELATIVE *)SecurityDescriptor;

    if (Control) {
        *Control = sd->Control;
    }

    if (Revision) {
        *Revision = sd->Revision ? (ULONG)sd->Revision : SECURITY_DESCRIPTOR_REVISION;
    }

    return STATUS_SUCCESS;
}

LONG NTAPI RtlSetControlSecurityDescriptor(PSECURITY_DESCRIPTOR SecurityDescriptor,
                                           SECURITY_DESCRIPTOR_CONTROL ControlBitsOfInterest,
                                           SECURITY_DESCRIPTOR_CONTROL ControlBitsToSet)
{
    if (!SecurityDescriptor) {
        return STATUS_INVALID_PARAMETER;
    }

    SECURITY_DESCRIPTOR_RELATIVE *sd = (SECURITY_DESCRIPTOR_RELATIVE *)SecurityDescriptor;
    sd->Control = (SECURITY_DESCRIPTOR_CONTROL)((sd->Control & ~ControlBitsOfInterest) |
                                                (ControlBitsToSet & ControlBitsOfInterest));
    return STATUS_SUCCESS;
}

LONG NTAPI RtlGetDaclSecurityDescriptor(PSECURITY_DESCRIPTOR SecurityDescriptor,
                                        PBOOLEAN DaclPresent, PACL *Dacl, PBOOLEAN DaclDefaulted)
{
    if (!SecurityDescriptor) {
        return STATUS_INVALID_PARAMETER;
    }

    const SECURITY_DESCRIPTOR_RELATIVE *sd =
        (const SECURITY_DESCRIPTOR_RELATIVE *)SecurityDescriptor;
    BOOLEAN present = (sd->Control & SE_DACL_PRESENT) ? TRUE : FALSE;

    if (DaclPresent) {
        *DaclPresent = present;
    }

    if (present) {
        if (Dacl) {
            if (sd->Control & SE_SELF_RELATIVE) {
                *Dacl = sd->Dacl ? (PACL)((BYTE *)SecurityDescriptor + sd->Dacl) : NULL;
            } else {
                *Dacl = ((const SECURITY_DESCRIPTOR *)SecurityDescriptor)->Dacl;
            }
        }

        if (DaclDefaulted) {
            *DaclDefaulted = (sd->Control & SE_DACL_DEFAULTED) ? TRUE : FALSE;
        }
    } else {
        if (Dacl) {
            *Dacl = NULL;
        }

        if (DaclDefaulted) {
            *DaclDefaulted = FALSE;
        }
    }

    return STATUS_SUCCESS;
}

LONG NTAPI RtlGetSaclSecurityDescriptor(PSECURITY_DESCRIPTOR SecurityDescriptor,
                                        PBOOLEAN SaclPresent, PACL *Sacl, PBOOLEAN SaclDefaulted)
{
    if (!SecurityDescriptor) {
        return STATUS_INVALID_PARAMETER;
    }

    const SECURITY_DESCRIPTOR_RELATIVE *sd =
        (const SECURITY_DESCRIPTOR_RELATIVE *)SecurityDescriptor;
    BOOLEAN present = (sd->Control & SE_SACL_PRESENT) ? TRUE : FALSE;

    if (SaclPresent) {
        *SaclPresent = present;
    }

    if (present) {
        if (Sacl) {
            if (sd->Control & SE_SELF_RELATIVE) {
                *Sacl = sd->Sacl ? (PACL)((BYTE *)SecurityDescriptor + sd->Sacl) : NULL;
            } else {
                *Sacl = ((const SECURITY_DESCRIPTOR *)SecurityDescriptor)->Sacl;
            }
        }

        if (SaclDefaulted) {
            *SaclDefaulted = (sd->Control & SE_SACL_DEFAULTED) ? TRUE : FALSE;
        }
    } else {
        if (Sacl) {
            *Sacl = NULL;
        }

        if (SaclDefaulted) {
            *SaclDefaulted = FALSE;
        }
    }

    return STATUS_SUCCESS;
}

/* Freestanding printf formatter for DbgPrint / DbgPrintEx */
static void dbg_vprint(const char *fmt, va_list ap)
{
    if (!fmt) {
        return;
    }

    char buf[512];
    size_t pos = 0;
    const size_t cap = sizeof(buf) - 1;

    while (*fmt && pos < cap) {
        if (*fmt != '%') {
            buf[pos++] = *fmt++;
            continue;
        }

        fmt++;

        if (*fmt == '%') {
            buf[pos++] = '%';
            fmt++;
            continue;
        }

        char pad = ' ';

        if (*fmt == '0') {
            pad = '0';
            fmt++;
        }

        int width = 0;
        while (*fmt >= '0' && *fmt <= '9') {
            width = width * 10 + (*fmt - '0');
            fmt++;
        }
        int is64 = 0, is_wide = 0;

        if (*fmt == 'l') {
            fmt++;

            if (*fmt == 'l') {
                is64 = 1;
                fmt++;
            } else {
                is_wide = 1;
            }
        } else if (*fmt == 'I' && fmt[1] == '6' && fmt[2] == '4') {
            is64 = 1;
            fmt += 3;
        } else if (*fmt == 'z' || *fmt == 't') {
            is64 = 1;
            fmt++;
        } else if (*fmt == 'w') {
            is_wide = 1;
            fmt++;
        } else if (*fmt == 'h') {
            fmt++;

            if (*fmt == 'h') {
                fmt++;
            }
        }

        char sp = *fmt;
        if (!sp) {
            break;
        }

        fmt++;

        if (sp == 's' || sp == 'S') {
            if (sp == 'S' || is_wide) {
                const WCHAR *ws = va_arg(ap, const WCHAR *);
                if (!ws) {
                    ws = L"(null)";
                }

                while (*ws && pos < cap) {
                    WCHAR wc = *ws++;
                    buf[pos++] = (wc < 0x80) ? (char)wc : '?';
                }
            } else {
                const char *s = va_arg(ap, const char *);
                if (!s) {
                    s = "(null)";
                }

                while (*s && pos < cap) {
                    buf[pos++] = *s++;
                }
            }
        } else if (sp == 'c') {
            int ch = va_arg(ap, int);
            buf[pos++] = (char)ch;
        } else if (sp == 'd' || sp == 'i' || sp == 'u' || sp == 'x' || sp == 'X' || sp == 'p') {
            ULONG64 uv;
            int neg = 0;
            unsigned base = (sp == 'x' || sp == 'X' || sp == 'p') ? 16u : 10u;
            const char *digits = (sp == 'X') ? "0123456789ABCDEF" : "0123456789abcdef";

            if (sp == 'p') {
                uv = (ULONG64)(ULONG_PTR)va_arg(ap, PVOID);

                if (width == 0) {
                    width = 16;
                    pad = '0';
                }
            } else if (sp == 'd' || sp == 'i') {
                LONGLONG sv = is64 ? va_arg(ap, LONGLONG) : (LONGLONG)va_arg(ap, int);
                if (sv < 0) {
                    neg = 1;
                    uv = (ULONG64)(-(sv + 1)) + 1ULL;
                } else {
                    uv = (ULONG64)sv;
                }
            } else {
                uv = is64 ? va_arg(ap, ULONG64) : (ULONG64)va_arg(ap, unsigned int);
            }

            char tmp[24];
            int n = 0;

            if (uv == 0) {
                tmp[n++] = '0';
            } else {
                while (uv) {
                    tmp[n++] = digits[uv % base];
                    uv /= base;
                }
            }

            int total = n + (neg ? 1 : 0);

            if (neg && pad == '0' && pos < cap) {
                buf[pos++] = '-';
                neg = 0;
            }

            while (total < width && pos < cap) {
                buf[pos++] = pad;
                total++;
            }

            if (neg && pos < cap) {
                buf[pos++] = '-';
            }

            while (n > 0 && pos < cap) {
                buf[pos++] = tmp[--n];
            }
        }
    }
    buf[pos] = 0;
    OutputDebugStringA(buf);
}

ULONG __cdecl DbgPrint(const char *Format, ...)
{
    va_list ap;
    va_start(ap, Format);
    dbg_vprint(Format, ap);
    va_end(ap);
    return 0;
}

ULONG __cdecl DbgPrintEx(ULONG ComponentId, ULONG Level, const char *Format, ...)
{
    (void)ComponentId;
    (void)Level;
    va_list ap;
    va_start(ap, Format);
    dbg_vprint(Format, ap);
    va_end(ap);
    return 0;
}

/* --------------------------------------------------- Rtl memory, error & time */
#undef RtlMoveMemory
#undef RtlCopyMemory
#undef RtlZeroMemory
#undef RtlFillMemory
#undef RtlCompareMemory
#undef RtlEqualMemory

VOID NTAPI RtlMoveMemory(VOID *Destination, const VOID *Source, SIZE_T Length)
{
    BYTE *d = (BYTE *)Destination;

    const BYTE *s = (const BYTE *)Source;
    if (!Length || d == s) {
        return;
    }

    if (d < s || d >= s + Length) {
        __movsb(d, s, Length);
    } else {
        for (SIZE_T i = Length; i > 0; i--) {
            d[i - 1] = s[i - 1];
        }
    }
}

VOID NTAPI RtlCopyMemory(VOID *Destination, const VOID *Source, SIZE_T Length)
{
    if (Length) {
        __movsb((BYTE *)Destination, (const BYTE *)Source, Length);
    }
}

VOID NTAPI RtlZeroMemory(VOID *Destination, SIZE_T Length)
{
    if (Length) {
        __stosb((BYTE *)Destination, 0, Length);
    }
}

VOID NTAPI RtlFillMemory(VOID *Destination, SIZE_T Length, UCHAR Fill)
{
    if (Length) {
        __stosb((BYTE *)Destination, Fill, Length);
    }
}

SIZE_T NTAPI RtlCompareMemory(const VOID *Source1, const VOID *Source2, SIZE_T Length)
{
    const BYTE *a = (const BYTE *)Source1;
    const BYTE *b = (const BYTE *)Source2;
    SIZE_T i = 0;
    while (i < Length && a[i] == b[i]) {
        i++;
    }
    return i;
}

BOOLEAN NTAPI RtlEqualMemory(const VOID *Source1, const VOID *Source2, SIZE_T Length)
{
    return (RtlCompareMemory(Source1, Source2, Length) == Length) ? TRUE : FALSE;
}

ULONG NTAPI RtlGetLastWin32Error(VOID) { return nt_get_last_error(); }

VOID NTAPI RtlSetLastWin32Error(ULONG Win32Error) { nt_set_last_error(Win32Error); }

LONG NTAPI NtQueryPerformanceCounter(PLARGE_INTEGER PerformanceCounter,
                                     PLARGE_INTEGER PerformanceFrequency)
{
    if (!PerformanceCounter) {
        return STATUS_ACCESS_VIOLATION;
    }

    if (!QueryPerformanceCounter(PerformanceCounter)) {
        return STATUS_UNSUCCESSFUL;
    }

    if (PerformanceFrequency && !QueryPerformanceFrequency(PerformanceFrequency)) {
        return STATUS_UNSUCCESSFUL;
    }

    return 0;
}

LONG NTAPI NtQuerySystemTime(PLARGE_INTEGER SystemTime)
{
    if (!SystemTime) {
        return STATUS_ACCESS_VIOLATION;
    }

    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    SystemTime->LowPart = ft.dwLowDateTime;
    SystemTime->HighPart = (LONG)ft.dwHighDateTime;
    return 0;
}

BOOLEAN NTAPI RtlQueryPerformanceCounter(PLARGE_INTEGER PerformanceCounter)
{
    if (!PerformanceCounter) {
        return FALSE;
    }

    return QueryPerformanceCounter(PerformanceCounter) ? TRUE : FALSE;
}

BOOLEAN NTAPI RtlQueryPerformanceFrequency(PLARGE_INTEGER PerformanceFrequency)
{
    if (!PerformanceFrequency) {
        return FALSE;
    }

    return QueryPerformanceFrequency(PerformanceFrequency) ? TRUE : FALSE;
}

BOOLEAN NTAPI RtlTimeToSecondsSince1970(const LARGE_INTEGER *Time, PULONG ElapsedSeconds)
{
    const ULONGLONG EPOCH_DIFF_100NS = UCRT_EPOCH_DIFF_100NS;

    if (!Time || !ElapsedSeconds) {
        return FALSE;
    }

    if (Time->QuadPart < 0) {
        return FALSE;
    }

    ULONGLONG t = (ULONGLONG)Time->QuadPart;
    if (t < EPOCH_DIFF_100NS) {
        return FALSE;
    }

    ULONGLONG secs = (t - EPOCH_DIFF_100NS) / 10000000ULL;
    if (secs > 0xFFFFFFFFULL) {
        return FALSE;
    }

    *ElapsedSeconds = (ULONG)secs;
    return TRUE;
}

VOID NTAPI RtlSecondsSince1970ToTime(ULONG ElapsedSeconds, PLARGE_INTEGER Time)
{
    if (!Time) {
        return;
    }

    Time->QuadPart = (LONGLONG)(((ULONGLONG)ElapsedSeconds + 11644473600ULL) * 10000000ULL);
}

BOOLEAN NTAPI RtlCreateUnicodeString(PPETRA_UNICODE_STRING DestinationString, LPCWSTR SourceString)
{
    if (!DestinationString) {
        return FALSE;
    }

    if (!SourceString) {
        DestinationString->Length = 0;
        DestinationString->MaximumLength = 0;
        DestinationString->Buffer = NULL;
        return TRUE;
    }

    ULONG len = 0;
    while (SourceString[len] && len < (UNICODE_STRING_MAX_CHARS - 1)) {
        len++;
    }
    USHORT bytes = (USHORT)(len * 2);
    USHORT maxb = (USHORT)((len + 1) * 2);

    WCHAR *buf = (WCHAR *)HeapAlloc(GetProcessHeap(), 0, maxb);
    if (!buf) {
        return FALSE;
    }

    for (ULONG i = 0; i <= len; i++) {
        buf[i] = SourceString[i];
    }
    DestinationString->Length = bytes;
    DestinationString->MaximumLength = maxb;
    DestinationString->Buffer = buf;
    return TRUE;
}

typedef struct _PETRA_FILE_NET_OPEN_INFO {
    LARGE_INTEGER CreationTime;
    LARGE_INTEGER LastAccessTime;
    LARGE_INTEGER LastWriteTime;
    LARGE_INTEGER ChangeTime;
    LARGE_INTEGER AllocationSize;
    LARGE_INTEGER EndOfFile;
    ULONG FileAttributes;
    ULONG Reserved;
} PETRA_FILE_NET_OPEN_INFO;

LONG NTAPI NtQueryFullAttributesFile(PPETRA_OBJECT_ATTRIBUTES ObjectAttributes,
                                     PETRA_FILE_NET_OPEN_INFO *FileInformation)
{
    if (!ObjectAttributes || !ObjectAttributes->ObjectName || !FileInformation) {
        return STATUS_INVALID_PARAMETER;
    }

    PPETRA_UNICODE_STRING us = ObjectAttributes->ObjectName;
    if (!us->Buffer || us->Length == 0) {
        return STATUS_OBJECT_NAME_INVALID;
    }

    WCHAR path[300];
    ULONG n = us->Length / 2;

    const WCHAR *src = us->Buffer;
    if (n >= 4 && src[0] == L'\\' && src[1] == L'?' && src[2] == L'?' && src[3] == L'\\') {
        src += 4;
        n -= 4;
    }

    if (n >= 299) {
        n = 299;
    }

    for (ULONG i = 0; i < n; i++) {
        path[i] = src[i];
    }
    path[n] = 0;
    WIN32_FILE_ATTRIBUTE_DATA fad;

    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fad)) {
        return dos_to_ntstatus(GetLastError());
    }

    FileInformation->CreationTime.LowPart = fad.ftCreationTime.dwLowDateTime;
    FileInformation->CreationTime.HighPart = (LONG)fad.ftCreationTime.dwHighDateTime;
    FileInformation->LastAccessTime.LowPart = fad.ftLastAccessTime.dwLowDateTime;
    FileInformation->LastAccessTime.HighPart = (LONG)fad.ftLastAccessTime.dwHighDateTime;
    FileInformation->LastWriteTime.LowPart = fad.ftLastWriteTime.dwLowDateTime;
    FileInformation->LastWriteTime.HighPart = (LONG)fad.ftLastWriteTime.dwHighDateTime;
    FileInformation->ChangeTime = FileInformation->LastWriteTime;
    ULONGLONG sz = ((ULONGLONG)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
    FileInformation->EndOfFile.QuadPart = (LONGLONG)sz;
    FileInformation->AllocationSize.QuadPart = (LONGLONG)((sz + 4095ULL) & ~4095ULL);
    FileInformation->FileAttributes = fad.dwFileAttributes;
    FileInformation->Reserved = 0;
    return STATUS_SUCCESS;
}

extern void ntdll_heap_thread_detach(void);

volatile LONG g_ntdll_shutting_down = 0;

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved)
{
    (void)hinst;

    if (reason == DLL_THREAD_DETACH) {
        ntdll_heap_thread_detach();
    } else if (reason == DLL_PROCESS_DETACH && reserved != NULL) {
        InterlockedExchange(&g_ntdll_shutting_down, 1);
    }

    return TRUE;
}

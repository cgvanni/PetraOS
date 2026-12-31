/* win32_table.c -- the system call table g_syscalls, lookup of built-in DLLs and functions,
 * dispatch.
 *
 * Known gaps:
 *   - Stub logging (`win32_log_stub`) logs rows marked `is_stub = 1` in `g_syscalls[]`
 *     (`STUB(...)`, `STUB_UNREVIEWED(...)`, `KS(...)`/`KS_UNREVIEWED(...)`, or
 *     `XS(...)`/`XSU(...)` in `*_LIST`/`*_ORD` macros) once per `(program, dll!fn)` into `dmesg`
 *     (`dmesg_log_line`, ring buffer only so serial stdout is never split) and tracks
 *     up to `STUB_LOG_MAX_PROGS` (64) distinct executable filenames (`Process.name`) per
 *     boot; two binaries with the same filename share one record. `stubs` prints the full
 *     recorded set even if `dmesg` wraps.
 *   - Functions whose fixed/simple return value reflects real PetraOS behaviour stay
 *     unmarked (`is_stub = 0`): `IsDebuggerPresent`, `CheckRemoteDebuggerPresent`,
 *     `AreFileApisANSI`, `SetFileApisToANSI`, `RegCloseKey`, `FlushInstructionCache`,
 *     `LocalUnlock`, `DeleteProcThreadAttributeList`, `DiscardVirtualMemory`,
 *     `UpdateColors`, `SetProcessDEPPolicy`, `GetActiveProcessorGroupCount`,
 *     `GetMaximumProcessorGroupCount`, `GetNumaHighestNodeNumber`, `GetFirmwareType`,
 *     `GetSystemDefaultLCID`, `GetUserDefaultLCID`, `GetSystemDefaultUILanguage`,
 *     `GetUserDefaultUILanguage`, `GetThreadLocale`, `GetThreadUILanguage`,
 *     `GetUserDefaultLangID`, `GetKeyboardLayout`, `GetKeyboardLayoutList`,
 *     `GetKeyboardLayoutNameA/W`, `IsDBCSLeadByte`, `IsDBCSLeadByteEx`,
 *     `WTSGetActiveConsoleSessionId`, `ProcessIdToSessionId`, `GetPriorityClass`,
 *     `IsProcessDPIAware`, `GetDpiForWindow`, `GetDpiForMonitor`,
 *     `GetScaleFactorForMonitor`, `GetCurrentPackageFullName`, `GetPackageFamilyName`,
 *     `GetPackagePathByFullName`, `GetPackagesByPackageFamily`, `NetGetJoinInformation`,
 *     `NetGetAadJoinInformation`, `DwmIsCompositionEnabled`, `MonitorFromWindow/Point/Rect`.
 *   - Ring-3 DLL stubs under `user/` and partially implemented handlers that mostly do
 *     real work (e.g. `GetFileTime`, `CreateBitmap`, `EnumThreadWindows`, `RedrawWindow`,
 *     `GetNumberFormatW`) are not included.
 *   - Placeholder groups that are not implemented:
 *       * Win32 menus (CreateMenu, CreatePopupMenu, SetMenu, AppendMenuA/W, InsertMenu*,
 *         ModifyMenuW, DeleteMenu, RemoveMenu, Get/SetMenuItemInfoW, SetMenuItemBitmaps,
 *         DrawMenuBar, DestroyMenu, LoadMenuW, GetMenu, GetSubMenu, GetMenuItemCount,
 *         GetMenuItemID, GetMenuState, GetMenuStringW, GetMenuBarInfo, CheckMenuItem,
 *         EnableMenuItem, CheckMenuRadioItem, TrackPopupMenu*).
 *       * comctl32 image lists (ImageList_*) and common-control window classes
 *         (ToolbarWindow32, SysTabControl32, msctls_statusbar32, ReBarWindow32,
 *         SysListView32, SysTreeView32), which currently alias built-in controls.
 *       * Icons, bitmaps, carets, and mouse tracking (LoadBitmapW, LoadIconW,
 *         CreateIconIndirect, DrawIconEx, LoadIconWithScaleDown, TrackMouseEvent,
 *         CreateCaret, SetCaretPos, ShowCaret, HideCaret, DestroyCaret).
 *       * Shell execution, color picker, and OLE drag-and-drop (ChooseColorW,
 *         ShellExecuteA/W, ShellExecuteExW, SHFileOperationW, RegisterDragDrop,
 *         RevokeDragDrop, DoDragDrop, DragQueryFileW).
 *       * Unsupported platform features returning documented errors: printing
 *         (PrintDlgW), IME (imm32), uxtheme buffered animations, NTFS alternate
 *         data streams (FindFirstStreamW), Application Restart registration queries,
 *         DwmGetColorizationColor, LockWindowUpdate, and mouse_event.
 */
#include "win32_int.h"
#include "nvgpu.h"

/* Extra NLS/timezone exports defined in nls32.c (pe.h is read-only for this wave). */
u64 CompareStringOrdinal(u64 *a);
u64 FindStringOrdinal(u64 *a);
u64 EnumSystemLocalesA(u64 *a);
u64 GetTimeZoneInformationForYear(u64 *a);
u64 GetDynamicTimeZoneInformation(u64 *a);
u64 GetCPInfoExW(u64 *a);
u64 CompareFileTime(u64 *a);
u64 DosDateTimeToFileTime(u64 *a);
u64 FileTimeToDosDateTime(u64 *a);
u64 GetRestrictedErrorInfo(u64 *a);
u64 PetraCaptureStart(u64 *a);
u64 PetraCaptureFrame(u64 *a);
u64 PetraCaptureAudio(u64 *a);
u64 PetraCaptureStop(u64 *a);
u64 PetraCaptureSetState(u64 *a);
static u64 stub_ret_not_supported(u64 *a)
{
    (void)a;
    return ERROR_NOT_SUPPORTED;
}
static u64 stub_status_not_impl(u64 *a)
{
    (void)a;
    return STATUS_NOT_IMPLEMENTED;
}

/* -------------------------------------------------------------- table */
/* STUB(dll, name, handler, reason): reviewed stub. The compiler enforces that
 * reason is a non-empty string literal ("" reason rejects non-literals and
 * missing arguments; length > 1 rejects "" and L"").
 * STUB_UNREVIEWED(dll, name, handler): existing stub not yet reviewed. */
#define STUB_REASON_OK(reason) \
    ((u8)(1 + 0 * (int)sizeof(char[(sizeof("" reason) / sizeof(("" reason)[0])) > 1 ? 1 : -1])))
#define STUB(dll, name, handler, reason)    {dll, name, handler, STUB_REASON_OK(reason)}
#define STUB_UNREVIEWED(dll, name, handler) {dll, name, handler, 1}

#define K(f)                     {"kernel32.dll", #f, f}
#define KS(f, reason)            STUB("kernel32.dll", #f, f, reason)
#define KS_UNREVIEWED(f)         STUB_UNREVIEWED("kernel32.dll", #f, f)
#define U(f)                     {"user32.dll", #f, f}
#define UE(f)                    {"user32.dll", #f, f},
#define UES(f, reason)           STUB("user32.dll", #f, f, reason),
#define UES_UNREVIEWED(f)        STUB_UNREVIEWED("user32.dll", #f, f),
#define GE(f)                    {"gdi32.dll", #f, f},
#define GES(f, reason)           STUB("gdi32.dll", #f, f, reason),
#define GES_UNREVIEWED(f)        STUB_UNREVIEWED("gdi32.dll", #f, f),
#define KE(f)                    {"kernel32.dll", #f, f},
#define KES(f, reason)           STUB("kernel32.dll", #f, f, reason),
#define KES_UNREVIEWED(f)        STUB_UNREVIEWED("kernel32.dll", #f, f),
#define SK(f)                    K(f),
#define SKS(f, reason)           KS(f, reason),
#define SKS_UNREVIEWED(f)        KS_UNREVIEWED(f),
#define PE(f)                    {"petragpu.dll", #f, f},
#define NVE(f)                   {"petranv.dll", #f, f},
#define SHCOM(n, f)              {"shell32.dll", n, f},
#define SHCOM_STUB(n, f, reason) STUB("shell32.dll", n, f, reason),
#define WSN(f)                   {"ws2_32.dll", #f, f},
#define WSNS(f, reason)          STUB("ws2_32.dll", #f, f, reason),
#define WSNS_UNREVIEWED(f)       STUB_UNREVIEWED("ws2_32.dll", #f, f),
#define WSO(f, n)                {"ws2_32.dll", "#" #n, f},
#define WSOS(f, n, reason)       STUB("ws2_32.dll", "#" #n, f, reason),
#define WSOS_UNREVIEWED(f, n)    STUB_UNREVIEWED("ws2_32.dll", "#" #n, f),
#define WSOCKN(f)                {"wsock32.dll", #f, f},
#define WSOCKNS(f, reason)       STUB("wsock32.dll", #f, f, reason),
#define WSOCKNS_UNREVIEWED(f)    STUB_UNREVIEWED("wsock32.dll", #f, f),
#define WSOCKO(f, n)             {"wsock32.dll", "#" #n, f},
#define WSOCKOS(f, n, reason)    STUB("wsock32.dll", "#" #n, f, reason),
#define WSOCKOS_UNREVIEWED(f, n) STUB_UNREVIEWED("wsock32.dll", "#" #n, f),
#define USPE(f)                  {"usp10.dll", #f, f},
#define DECL_STUB(f, reason)     DECL(f)
USER32_LIST(DECL, DECL_STUB, DECL)
GDI32_LIST(DECL, DECL_STUB, DECL)
USP10_LIST(DECL)
u64 AlphaBlend(u64 *a);
u64 GradientFill(u64 *a);
FILE32_LIST(DECL, DECL_STUB, DECL)
SYNC32_LIST(DECL, DECL_STUB, DECL)
NLS32_LIST(DECL)
PETRAGPU_LIST(DECL)
PETRANV_LIST(DECL)
SOCK32_LIST(DECL, DECL_STUB, DECL)

static u64 stub_ret_a0(u64 *a) { return a[0]; }
static u64 stub_joy_unplugged(u64 *a)
{
    (void)a;
    return JOYERR_UNPLUGGED;
}
static u64 stub_unimplemented_invalid_handle(u64 *a)
{
    (void)a;
    fail(ERROR_CALL_NOT_IMPLEMENTED);
    return INVALID_HANDLE_VAL;
}
static u64 RegOpenKeyA_w(u64 *a)
{
    u64 b[5] = {a[0], a[1], 0, KEY_READ, a[2]};
    return RegOpenKeyExA(b);
}

static u64 OpenFile_w(u64 *a) /* (lpFileName, lpReOpenBuff, uStyle) */
{
    u32 style = (u32)a[2];

    if (!a[0] || !a[1] || !uok(a[1], sizeof(WinOfStruct), 1)) {
        set_err(ERROR_INVALID_PARAMETER);
        return (u64)(u32)-1;
    }

    memset((void *)a[1], 0, sizeof(WinOfStruct));
    *(u8 *)(a[1] + 0) = (u8)sizeof(WinOfStruct);
    char path[OFS_MAXPATHNAME];

    if (ucopy(a[0], 0, path, sizeof path) < 0) {
        set_err(ERROR_INVALID_PARAMETER);
        return (u64)(u32)-1;
    }

    kstrlcpy((char *)(a[1] + WIN_OFF(WinOfStruct, path_name)), path, OFS_MAXPATHNAME);

    if (style & OF_DELETE) {
        u64 da[1] = {a[0]};
        return DeleteFileA(da) ? 0 : (u64)(u32)-1;
    }

    u32 rw = style & (OF_WRITE | OF_READWRITE);
    u32 access = (rw == OF_WRITE)
                     ? GENERIC_WRITE
                     : (rw == OF_READWRITE ? (GENERIC_READ | GENERIC_WRITE) : GENERIC_READ);
    u32 disp = (style & OF_CREATE) ? CREATE_ALWAYS : OPEN_EXISTING;
    u64 ca[7] = {a[0], access, FILE_SHARE_READ | FILE_SHARE_WRITE, 0, disp, FILE_ATTRIBUTE_NORMAL,
                 0};

    u64 h = CreateFileA(ca);
    if (h == INVALID_HANDLE_VAL) {
        u32 le = uok(proc_teb() + TEB_LAST_ERROR, 4, 0)
                     ? *(const u32 *)(proc_teb() + TEB_LAST_ERROR)
                     : ERROR_FILE_NOT_FOUND;
        *(u16 *)(a[1] + 2) = (u16)le;
        return (u64)(u32)-1;
    }

    if (style & OF_EXIST) {
        u64 cl[1] = {h};
        CloseHandle(cl);
        return 0;
    }

    return h;
}

static u64 wsock_async_gethostbyname(u64 *a)
{
    (void)a;
    return 0;
}
static u64 wsock_cancel_async(u64 *a) { return sock_unimpl(a); }
static u64 CharLowerBuffA_w(u64 *a) /* (lpsz, cchLength) */
{
    u32 len = (u32)a[1];
    if (!a[0] || !len || !uok(a[0], len, 1)) {
        return 0;
    }

    u8 *p = (u8 *)a[0];
    for (u32 i = 0; i < len; i++) {
        if (p[i] >= 'A' && p[i] <= 'Z') {
            p[i] = (u8)(p[i] + 32);
        }
    }
    return len;
}

/* Grouped by DLL: built-in DLL i (HMODULE MODH_BASE + i*0x10000) is the
   i-th group. Entry n is reached through thunk SYS_THUNK(n). */
const SysEntry g_syscalls[] = {
    K(ExitProcess),
    K(TerminateProcess),
    K(OpenProcess),
    K(GetExitCodeProcess),
    KS_UNREVIEWED(DebugBreak),
    K(CreateToolhelp32Snapshot),
    K(Process32First),
    K(Process32Next),
    K(Process32FirstW),
    K(Process32NextW),
    K(Module32First),
    K(Module32Next),
    K(Module32FirstW),
    K(Module32NextW),
    K(GetStdHandle),
    K(SetStdHandle),
    K(WriteFile),
    K(ReadFile),
    K(WriteConsoleA),
    K(WriteConsoleW),
    K(ReadConsoleA),
    K(ReadConsoleW),
    K(GetConsoleMode),
    K(SetConsoleMode),
    K(GetConsoleCP),
    K(GetConsoleOutputCP),
    K(SetConsoleOutputCP),
    K(SetConsoleCP),
    K(SetConsoleTitleA),
    K(SetConsoleTitleW),
    K(SetConsoleCtrlHandler),
    K(SetConsoleTextAttribute),
    K(GetConsoleScreenBufferInfo),
    K(SetConsoleCursorPosition),
    K(GetFileType),
    K(CreatePseudoConsole),
    K(ResizePseudoConsole),
    K(ReleasePseudoConsole),
    K(ClosePseudoConsole),
    STUB_UNREVIEWED("kernel32.dll", "IsApiSetImplemented", stub_one),
    K(FlushFileBuffers),
    K(CloseHandle),
    K(DuplicateHandle),
    K(GetCommandLineA),
    K(GetCommandLineW),
    K(GetStartupInfoA),
    K(GetStartupInfoW),
    K(CreateProcessA),
    K(CreateProcessW),
    K(EncodePointer),
    K(DecodePointer),
    K(GetModuleHandleA),
    K(GetModuleHandleW),
    K(GetModuleHandleExA),
    K(GetModuleHandleExW),
    K(GetModuleFileNameA),
    K(GetModuleFileNameW),
    K(LoadLibraryA),
    K(LoadLibraryW),
    K(LoadLibraryExA),
    K(LoadLibraryExW),
    KS_UNREVIEWED(FreeLibrary),
    K(GetProcAddress),
    KS_UNREVIEWED(DelayLoadFailureHook),
    K(ResolveDelayLoadedAPI),
    K(PetraCaptureStart),
    K(PetraCaptureFrame),
    K(PetraCaptureAudio),
    K(PetraCaptureStop),
    K(PetraCaptureSetState),
    K(PetraDiagQuery),
    K(FindResourceA),
    K(FindResourceW),
    K(FindResourceExA),
    K(FindResourceExW),
    K(LoadResource),
    K(LockResource),
    K(SizeofResource),
    KS_UNREVIEWED(FreeResource),
    KS_UNREVIEWED(EnumResourceLanguagesA),
    KS_UNREVIEWED(EnumResourceLanguagesW),
    KS_UNREVIEWED(HeapCreate),
    KS_UNREVIEWED(HeapDestroy),
    KS_UNREVIEWED(HeapValidate),
    KS_UNREVIEWED(HeapCompact),
    KS_UNREVIEWED(HeapQueryInformation),
    KS_UNREVIEWED(HeapSetInformation),
    KS_UNREVIEWED(HeapWalk),
    K(GetProcessHeaps),
    {"kernel32.dll", "_PetraKernelHeapAlloc", HeapAlloc},
    {"kernel32.dll", "_PetraKernelHeapFree", HeapFree},
    {"kernel32.dll", "_PetraKernelHeapReAlloc", HeapReAlloc},
    {"kernel32.dll", "_PetraKernelHeapSize", HeapSize},
    {"kernel32.dll", "_PetraKernelWaitOnAddress", WaitOnAddress},
    {"kernel32.dll", "_PetraKernelWakeByAddressSingle", WakeByAddressSingle},
    {"kernel32.dll", "_PetraKernelWakeByAddressAll", WakeByAddressAll},
    K(FormatMessageA),
    K(FormatMessageW),
    KS_UNREVIEWED(SetThreadErrorMode),
    KS_UNREVIEWED(SetThreadStackGuarantee),
    K(GetProcessTimes),
    KS_UNREVIEWED(GetProcessIoCounters),
    K(K32GetPerformanceInfo),
    {"kernel32.dll", "K32GetProcessMemoryInfo", GetProcessMemoryInfo},
    {"kernel32.dll", "K32GetModuleBaseNameA", GetModuleBaseNameA},
    {"kernel32.dll", "K32GetModuleBaseNameW", GetModuleBaseNameW},
    K(GetCurrentPackageFullName),
    K(GetPackageFamilyName),
    KS_UNREVIEWED(SetProcessPriorityBoost),
    KS_UNREVIEWED(WerGetFlags),
    KS_UNREVIEWED(WerSetFlags),
    KS_UNREVIEWED(SetThreadDescription),
    KS_UNREVIEWED(GetThreadDescription),
    KS_UNREVIEWED(IsProcessInJob),
    {"kernel32.dll", "K32GetModuleFileNameExW", GetModuleFileNameExW},
    K(K32EnumProcessModulesEx),
    {"kernel32.dll", "K32EnumProcessModules", K32EnumProcessModulesEx},
    K(PetraAudioQuery),
    K(PetraAudioControl),
    K(PetraEnumDevices),
    K(PetraDisplayQuery),
    K(PetraDisplaySetMode),
    K(PetraConfigReload),
    K(PetraWifiQuery),
    K(PetraWifiControl),
    K(PetraInstallList),
    K(PetraInstallClaim),
    K(PetraInstallRead),
    K(PetraInstallWrite),
    K(PetraInstallFlush),
    K(PetraInstallRelease),
    K(PetraInstallProbeFw),
    K(PetraInstallPower),
    K(PetraInstallDmesg),
    K(PetraUpdateInfo),
    K(PetraUpdateReadSpare),
    K(PetraUpdateWriteSpare),
    K(PetraUpdateFlushSpare),
    K(PetraUpdateCommit),
    K(PetraUpdateSetState),
    K(PetraUpdateDmesg),
    K(GetSystemDirectoryA),
    K(GetSystemDirectoryW),
    K(GetWindowsDirectoryA),
    K(GetWindowsDirectoryW),
    K(GetSystemWow64DirectoryA),
    K(GetSystemWow64DirectoryW),
    STUB_UNREVIEWED("kernel32.dll", "SetHandleCount", stub_ret_a0),
    K(IsWow64Process),
    KS_UNREVIEWED(GetConsoleWindow),
    K(FlushInstructionCache),
    K(GetLargePageMinimum),
    KS_UNREVIEWED(SetProcessAffinityMask),
    KS_UNREVIEWED(CreateJobObjectW),
    STUB_UNREVIEWED("kernel32.dll", "CreateJobObjectA", CreateJobObjectW),
    STUB_UNREVIEWED("kernel32.dll", "OpenJobObjectA", CreateJobObjectW),
    STUB_UNREVIEWED("kernel32.dll", "OpenJobObjectW", CreateJobObjectW),
    KS_UNREVIEWED(AssignProcessToJobObject),
    KS_UNREVIEWED(SetInformationJobObject),
    KS_UNREVIEWED(QueryInformationJobObject),
    KS_UNREVIEWED(TerminateJobObject),
    K(K32GetModuleInformation),
    K(K32GetMappedFileNameW),
    K(K32QueryWorkingSetEx),
    K(DiscardVirtualMemory),
    KS_UNREVIEWED(PrefetchVirtualMemory),
    KS_UNREVIEWED(GetProcessHandleCount),
    K(SetProcessMitigationPolicy),
    KS_UNREVIEWED(GetThreadPriorityBoost),
    KS_UNREVIEWED(SetThreadPriorityBoost),
    KS_UNREVIEWED(SetThreadInformation),
    K(QueryThreadCycleTime),
    KS_UNREVIEWED(Wow64GetThreadContext),
    K(GetProductInfo),
    K(SetDefaultDllDirectories),
    K(ReplaceFileW),
    K(GetConsoleDisplayMode),
    K(GetFirmwareType),
    K(GetSystemPowerStatus),
    K(ProcessIdToSessionId),
    K(QueryProcessCycleTime),
    KS_UNREVIEWED(GetProcessInformation),
    KS_UNREVIEWED(SetProcessInformation),
    K(GetNamedPipeClientProcessId),
    K(GetNamedPipeServerProcessId),
    K(GetPackagePathByFullName),
    K(GetPackagesByPackageFamily),
    K(GetPrivateProfileStringW),
    K(GetPrivateProfileIntW),
    K(WritePrivateProfileStringW),
    K(K32GetModuleFileNameExA),
    K(QueryFullProcessImageNameA),
    K(QueryDosDeviceW),
    KS_UNREVIEWED(PowerCreateRequest),
    KS_UNREVIEWED(PowerSetRequest),
    KS_UNREVIEWED(PowerClearRequest),
    K(SetFileCompletionNotificationModes),
    K(ReadDirectoryChangesW),
    K(ResolveLocaleName),
    K(GetDateFormatEx),
    K(GetTimeFormatEx),
    K(GetNumberFormatEx),
    K(GetCurrencyFormatEx),
    STUB_UNREVIEWED("kernel32.dll", "PurgeComm", stub_invalid_func),
    K(ExpandEnvironmentStringsA),
    K(ExpandEnvironmentStringsW),
    K(ReadProcessMemory),
    K(VirtualQueryEx),
    K(GetLogicalProcessorInformation),
    K(GetLogicalProcessorInformationEx),
    K(VirtualAlloc),
    K(VirtualFree),
    K(VirtualProtect),
    K(VirtualQuery),
    K(GlobalMemoryStatusEx),
    K(GlobalMemoryStatus),
    K(VirtualAllocEx),
    K(VirtualFreeEx),
    K(VirtualProtectEx),
    K(GetTickCount64),
    K(_PetraTick64),
    K(Sleep),
    K(_PetraQueryTime),
    {"kernel32.dll", "GetLocalTime", GetLocalTime},
    {"kernel32.dll", "GetSystemTime", GetLocalTime},
    K(GetSystemTimes),
    K(GetSystemTimeAdjustment),
    KS_UNREVIEWED(SetProcessShutdownParameters),
    K(SetProcessDEPPolicy),
    K(GetProcessDEPPolicy),
    K(OutputDebugStringA),
    K(OutputDebugStringW),
    K(GetProcessAffinityMask),
    K(IsDebuggerPresent),
    K(IsProcessorFeaturePresent),
    K(GetEnabledXStateFeatures),
    K(GetCurrentProcessorNumber),
    K(GetSystemInfo),
    {"kernel32.dll", "GetNativeSystemInfo", GetSystemInfo},
    K(SetUnhandledExceptionFilter),
    K(UnhandledExceptionFilter),
    K(GetEnvironmentVariableA),
    K(GetEnvironmentVariableW),
    K(SetEnvironmentVariableA),
    K(SetEnvironmentVariableW),
    {"kernel32.dll", "GetEnvironmentStrings", GetEnvironmentStringsA},
    K(GetEnvironmentStringsA),
    K(GetEnvironmentStringsW),
    K(FreeEnvironmentStringsA),
    K(FreeEnvironmentStringsW),
    K(lstrlenA),
    K(lstrcpyA),
    K(lstrcpynA),
    K(lstrcmpA),
    K(lstrcmpiA),
    K(lstrcatA),
    K(lstrlenW),
    K(lstrcpyW),
    K(lstrcpynW),
    K(lstrcmpW),
    K(lstrcmpiW),
    K(lstrcatW),
    K(MultiByteToWideChar),
    K(WideCharToMultiByte),
    KS_UNREVIEWED(DisableThreadLibraryCalls),
    K(CheckRemoteDebuggerPresent),
    K(SetErrorMode),
    K(SetHandleInformation),
    K(SignalObjectAndWait),
    K(GetProcessId),
    K(FlushProcessWriteBuffers),
    K(GetNumaHighestNodeNumber),
    K(WTSGetActiveConsoleSessionId),
    K(VirtualLock),
    KS_UNREVIEWED(VirtualUnlock),
    KS_UNREVIEWED(GetProcessWorkingSetSize),
    KS_UNREVIEWED(SetProcessWorkingSetSize),
    K(GetThreadTimes),
    KS_UNREVIEWED(TerminateThread),
    KS_UNREVIEWED(RtlCaptureStackBackTrace),
    K(GetVersion),
    K(GetVersionExA),
    K(GetVersionExW),
    KS_UNREVIEWED(GetProcessMitigationPolicy),
    KS_UNREVIEWED(RegisterApplicationRestart),
    K(FindNLSString),
    K(FoldStringW),
    KS_UNREVIEWED(OpenSemaphoreW),
    {"kernel32.dll", "IsTextUnicode", IsTextUnicode},
    STUB_UNREVIEWED("kernel32.dll", "OpenProcessToken", OpenProcessToken),
    K(GetUserDefaultLangID),
    {"kernel32.dll", "GetSystemDefaultLangID", GetUserDefaultLangID},
    K(ConvertDefaultLocale),
    K(GlobalFlags),
    K(GlobalHandle),
    K(GetUserGeoID),
    K(GetGeoInfoW),
    K(GetUserPreferredUILanguages),
    K(GetCurrencyFormatW),
    K(TzSpecificLocalTimeToSystemTime),
    K(GetLongPathNameW),
    K(GetVolumeInformationA),
    K(GetVolumeInformationW),
    K(GetVolumeInformationByHandleW),
    K(RaiseFailFastException),
    KS_UNREVIEWED(GetVolumeNameForVolumeMountPointW),
    KS_UNREVIEWED(GetVolumePathNamesForVolumeNameW),
    K(GetLogicalDriveStringsA),
    K(GetTempPath2A),
    K(GetTempPath2W),
    K(GetShortPathNameA),
    K(GetShortPathNameW),
    K(GetComputerNameA),
    K(GetComputerNameW),
    K(GetComputerNameExA),
    K(GetComputerNameExW),
    KS_UNREVIEWED(SetThreadUILanguage),
    K(GetThreadUILanguage),
    K(GetUserDefaultUILanguage),
    K(GetSystemDefaultUILanguage),
    KS_UNREVIEWED(SetThreadPreferredUILanguages),
    K(GetThreadPreferredUILanguages),
    K(GetThreadLocale),
    KS_UNREVIEWED(SetThreadLocale),
    K(ApiSetQueryApiSetPresence),
    K(IsDBCSLeadByte),
    K(IsDBCSLeadByteEx),
    KS_UNREVIEWED(SetFileApisToOEM),
    K(SetFileApisToANSI),
    K(IdnToAscii),
    K(IdnToUnicode),
    K(MulDiv),
    K(CompareStringOrdinal),
    K(FindStringOrdinal),
    K(EnumSystemLocalesA),
    K(GetTimeZoneInformationForYear),
    K(GetDynamicTimeZoneInformation),
    KS_UNREVIEWED(FreeConsole),
    KS_UNREVIEWED(AllocConsole),
    KS_UNREVIEWED(AttachConsole),
    K(InitializeProcThreadAttributeList),
    K(UpdateProcThreadAttribute),
    K(DeleteProcThreadAttributeList),
    STUB_UNREVIEWED("kernel32.dll", "BuildCommDCBW", stub_invalid_func),
    STUB_UNREVIEWED("kernel32.dll", "ClearCommError", stub_invalid_func),
    STUB_UNREVIEWED("kernel32.dll", "EscapeCommFunction", stub_invalid_func),
    STUB_UNREVIEWED("kernel32.dll", "GetCommModemStatus", stub_invalid_func),
    STUB_UNREVIEWED("kernel32.dll", "GetCommState", stub_invalid_func),
    STUB_UNREVIEWED("kernel32.dll", "SetCommState", stub_invalid_func),
    STUB_UNREVIEWED("kernel32.dll", "GetCommTimeouts", stub_invalid_func),
    STUB_UNREVIEWED("kernel32.dll", "SetCommTimeouts", stub_invalid_func),
    K(CreateIoCompletionPort),
    K(GetQueuedCompletionStatus),
    K(GetQueuedCompletionStatusEx),
    K(PostQueuedCompletionStatus),
    KS_UNREVIEWED(OpenFileMappingW),
    STUB_UNREVIEWED("kernel32.dll", "OpenFileMappingA", OpenFileMappingW),
    KS_UNREVIEWED(CreateHardLinkW),
    KS_UNREVIEWED(CreateSymbolicLinkW),
    KS_UNREVIEWED(DeviceIoControl),
    K(CancelIoEx),
    K(GetOverlappedResult),
    KS_UNREVIEWED(ReadFileEx),
    KS_UNREVIEWED(WriteFileEx),
    KS_UNREVIEWED(FindFirstChangeNotificationW),
    KS_UNREVIEWED(FindNextChangeNotification),
    K(FindCloseChangeNotification),
    STUB_UNREVIEWED("kernel32.dll", "CreateTimerQueue", stub_k32_handle),
    STUB_UNREVIEWED("kernel32.dll", "CreateThreadpoolTimer", stub_k32_handle),
    STUB_UNREVIEWED("kernel32.dll", "SetThreadpoolTimer", stub_k32_null),
    STUB_UNREVIEWED("kernel32.dll", "WaitForThreadpoolTimerCallbacks", stub_k32_null),
    STUB_UNREVIEWED("kernel32.dll", "CloseThreadpoolTimer", stub_k32_null),
    STUB_UNREVIEWED("kernel32.dll", "CreateThreadpoolWait", stub_k32_handle),
    STUB_UNREVIEWED("kernel32.dll", "SetThreadpoolWait", stub_k32_null),
    STUB_UNREVIEWED("kernel32.dll", "CloseThreadpoolWait", stub_k32_null),
    STUB_UNREVIEWED("kernel32.dll", "FreeLibraryWhenCallbackReturns", stub_k32_null),
    K(GetProcessGroupAffinity),
    K(GetThreadGroupAffinity),
    KS_UNREVIEWED(SetThreadGroupAffinity),
    K(GetActiveProcessorCount),
    K(GetActiveProcessorGroupCount),
    K(GetMaximumProcessorCount),
    K(GetMaximumProcessorGroupCount),
    K(GetCurrentProcessorNumberEx),
    K(GetNumaNodeProcessorMask),
    K(GetErrorMode),
    K(GetHandleInformation),
    STUB_UNREVIEWED("kernel32.dll", "NeedCurrentDirectoryForExePathA", stub_k32_true),
    STUB_UNREVIEWED("kernel32.dll", "NeedCurrentDirectoryForExePathW", stub_k32_true),
    {"kernel32.dll", "GetSystemWindowsDirectoryA", GetWindowsDirectoryA},
    {"kernel32.dll", "GetSystemWindowsDirectoryW", GetWindowsDirectoryW},
    STUB_UNREVIEWED("kernel32.dll", "SetPriorityClass", stub_k32_true),
    K(GetPriorityClass),
    KS_UNREVIEWED(SetThreadExecutionState),
    K(CompareFileTime),
    K(DosDateTimeToFileTime),
    K(FileTimeToDosDateTime),
    STUB_UNREVIEWED("kernel32.dll", "Beep", stub_k32_true),
    K(CancelIo),
    K(CancelSynchronousIo),
    STUB_UNREVIEWED("kernel32.dll", "VerifyVersionInfoA", stub_k32_true),
    STUB_UNREVIEWED("kernel32.dll", "VerifyVersionInfoW", stub_k32_true),
    K(WriteProcessMemory),
    STUB_UNREVIEWED("kernel32.dll", "BackupRead", stub_not_supported),
    STUB_UNREVIEWED("kernel32.dll", "BackupSeek", stub_not_supported),
    STUB_UNREVIEWED("kernel32.dll", "BeginUpdateResourceW", stub_not_supported),
    STUB_UNREVIEWED("kernel32.dll", "UpdateResourceW", stub_not_supported),
    STUB_UNREVIEWED("kernel32.dll", "EndUpdateResourceW", stub_not_supported),
    STUB_UNREVIEWED("kernel32.dll", "EnumResourceNamesW", stub_not_supported),
    K(GetCPInfoExW),
    {"kernel32.dll", "GetNumberFormatW", GetCurrencyFormatW},
    STUB_UNREVIEWED("kernel32.dll", "PssCaptureSnapshot", stub_err_not_supported),
    STUB_UNREVIEWED("kernel32.dll", "PssQuerySnapshot", stub_err_not_supported),
    STUB_UNREVIEWED("kernel32.dll", "PssFreeSnapshot", stub_err_not_supported),
    K(GlobalAddAtomA),
    K(GlobalAddAtomW),
    K(GlobalFindAtomA),
    K(GlobalFindAtomW),
    K(GlobalDeleteAtom),
    K(GlobalGetAtomNameA),
    K(GlobalGetAtomNameW),
    K(AddAtomA),
    K(AddAtomW),
    K(FindAtomA),
    K(FindAtomW),
    K(DeleteAtom),
    K(GetAtomNameA),
    K(GetAtomNameW),
    STUB_UNREVIEWED("kernel32.dll", "SetLocalTime", stub_k32_true),
    K(QueryFullProcessImageNameW),
    STUB_UNREVIEWED("kernel32.dll", "TransactNamedPipe", stub_unimpl_fail),
    STUB_UNREVIEWED("kernel32.dll", "WerRegisterRuntimeExceptionModule", stub_e_notimpl),
    K(CompareObjectHandles),
    K(QueryInterruptTimePrecise),
    {"kernel32.dll", "QueryUnbiasedInterruptTimePrecise", QueryInterruptTimePrecise},
    STUB_UNREVIEWED("kernel32.dll", "WaitForThreadpoolWaitCallbacks", stub_zero),
    STUB_UNREVIEWED("kernel32.dll", "CreateMemoryResourceNotification", stub_unimpl_fail),
    STUB_UNREVIEWED("kernel32.dll", "QueryMemoryResourceNotification", stub_unimpl_fail),
    {"kernel32.dll", "VirtualAllocExNuma", VirtualAllocEx},
    STUB_UNREVIEWED("kernel32.dll", "GetNumaProcessorNodeEx", stub_unimpl_fail),
    KS_UNREVIEWED(SetThreadIdealProcessorEx),
    STUB_UNREVIEWED("kernel32.dll", "GetThreadIdealProcessorEx", stub_unimpl_fail),
    STUB_UNREVIEWED("kernel32.dll", "InitializeContext", stub_unimpl_fail),
    STUB_UNREVIEWED("kernel32.dll", "LocateXStateFeature", stub_unimpl_fail),
    STUB_UNREVIEWED("kernel32.dll", "SetXStateFeaturesMask", stub_unimpl_fail),
    STUB("kernel32.dll", "FindFirstStreamW", stub_unimplemented_invalid_handle,
         "exFAT has no alternate data streams"),
    STUB("kernel32.dll", "GetApplicationRestartSettings", stub_e_notimpl,
         "no application restart manager"),
    STUB("kernel32.dll", "UnregisterApplicationRestart", stub_e_notimpl,
         "no application restart manager"),
    {"kernel32.dll", "OpenFile", OpenFile_w},
    FILE32_LIST(KE, KES, KES_UNREVIEWED) SYNC32_LIST(SK, SKS, SKS_UNREVIEWED) NLS32_LIST(KE)
        U(wsprintfA),
    U(wvsprintfA),
    USER32_LIST(UE, UES, UES_UNREVIEWED){"user32.dll", "SendMessageTimeoutA", SendMessageTimeoutW},
    {"user32.dll", "SendMessageTimeoutW", SendMessageTimeoutW},
    {"user32.dll", "EnumDisplaySettingsW", EnumDisplaySettingsW},
    {"user32.dll", "GetWindowDC", GetWindowDC},
    {"user32.dll", "GetDCEx", GetDC},
    STUB_UNREVIEWED("user32.dll", "GetThreadDesktop", GetThreadDesktop),
    STUB_UNREVIEWED("user32.dll", "OpenInputDesktop", OpenInputDesktop),
    STUB_UNREVIEWED("user32.dll", "GetGuiResources", GetGuiResources),
    STUB_UNREVIEWED("user32.dll", "GetClipboardSequenceNumber", GetClipboardSequenceNumber),
    STUB_UNREVIEWED("user32.dll", "AllowSetForegroundWindow", stub_one),
    STUB_UNREVIEWED("user32.dll", "SetProcessDPIAware", stub_one),
    STUB_UNREVIEWED("user32.dll", "AddClipboardFormatListener", stub_one),
    STUB_UNREVIEWED("user32.dll", "RemoveClipboardFormatListener", stub_one),
    STUB_UNREVIEWED("user32.dll", "CloseDesktop", stub_one),
    STUB_UNREVIEWED("user32.dll", "CloseWindowStation", stub_one),
    STUB_UNREVIEWED("user32.dll", "CreateDesktopW", GetThreadDesktop),
    STUB_UNREVIEWED("user32.dll", "CreateWindowStationW", GetThreadDesktop),
    STUB_UNREVIEWED("user32.dll", "SetProcessWindowStation", stub_one),
    STUB_UNREVIEWED("user32.dll", "SetThreadDesktop", stub_one),
    STUB_UNREVIEWED("user32.dll", "GetShellWindow", stub_zero),
    STUB_UNREVIEWED("user32.dll", "GetLayeredWindowAttributes", stub_zero),
    STUB_UNREVIEWED("user32.dll", "IsWindowArranged", stub_zero),
    STUB_UNREVIEWED("user32.dll", "UnregisterClassA", stub_one),
    STUB_UNREVIEWED("user32.dll", "RegisterHotKey", stub_zero),
    STUB_UNREVIEWED("user32.dll", "UnregisterHotKey", stub_one),
    STUB_UNREVIEWED("user32.dll", "RegisterPointerDeviceNotifications", stub_zero),
    STUB_UNREVIEWED("user32.dll", "RegisterSuspendResumeNotification", GetThreadDesktop),
    STUB_UNREVIEWED("user32.dll", "UnregisterSuspendResumeNotification", stub_one),
    STUB_UNREVIEWED("user32.dll", "DefRawInputProc", stub_zero),
    STUB_UNREVIEWED("user32.dll", "GetPointerDevices", stub_zero),
    STUB_UNREVIEWED("user32.dll", "GetPointerDevice", stub_zero),
    STUB_UNREVIEWED("user32.dll", "GetPointerType", stub_zero),
    STUB_UNREVIEWED("user32.dll", "GetPointerPenInfo", stub_zero),
    STUB_UNREVIEWED("user32.dll", "GetPointerInfo", stub_zero),
    STUB_UNREVIEWED("user32.dll", "GetPointerFrameTouchInfo", stub_zero),
    STUB_UNREVIEWED("user32.dll", "GetPointerFrameTouchInfoHistory", stub_zero),
    STUB_UNREVIEWED("user32.dll", "GetPointerPenInfoHistory", stub_zero),
    STUB_UNREVIEWED("user32.dll", "SkipPointerFrameMessages", stub_zero),
    STUB_UNREVIEWED("user32.dll", "GetPointerDeviceRects", stub_zero),
    STUB_UNREVIEWED("user32.dll", "SetDisplayAutoRotationPreferences", stub_one),
    {"user32.dll", "SetCoalescableTimer", SetTimer},
    STUB_UNREVIEWED("user32.dll", "SetCaretBlinkTime", stub_one),
    STUB_UNREVIEWED("user32.dll", "HiliteMenuItem", stub_one),
    {"user32.dll", "CharPrevExA", CharPrevExA},
    STUB_UNREVIEWED("user32.dll", "ChangeWindowMessageFilter", stub_one),
    STUB_UNREVIEWED("user32.dll", "GetThreadDpiAwarenessContext", GetDpiAwarenessContextStub),
    STUB_UNREVIEWED("user32.dll", "GetWindowDpiAwarenessContext", GetDpiAwarenessContextStub),
    {"user32.dll", "AreDpiAwarenessContextsEqual", AreDpiAwarenessContextsEqual},
    {"user32.dll", "IsValidDpiAwarenessContext", IsValidDpiAwarenessContext},
    STUB_UNREVIEWED("user32.dll", "EnableNonClientDpiScaling", stub_one),
    STUB_UNREVIEWED("user32.dll", "SetProcessDpiAwarenessContext", SetProcessDpiAwarenessContext),
    {"user32.dll", "AdjustWindowRectExForDpi", AdjustWindowRectEx},
    STUB_UNREVIEWED("user32.dll", "GetDisplayConfigBufferSizes", stub_err_not_supported),
    STUB_UNREVIEWED("user32.dll", "QueryDisplayConfig", stub_err_not_supported),
    STUB_UNREVIEWED("user32.dll", "DisplayConfigGetDeviceInfo", stub_err_not_supported),
    STUB_UNREVIEWED("user32.dll", "GetWindowDisplayAffinity", stub_zero),
    STUB_UNREVIEWED("user32.dll", "PrintWindow", stub_zero),
    STUB_UNREVIEWED("user32.dll", "InvertRect", stub_one),
    STUB_UNREVIEWED("user32.dll", "GetMenuInfo", stub_zero),
    STUB_UNREVIEWED("user32.dll", "SetMenuInfo", stub_one),
    STUB_UNREVIEWED("user32.dll", "SetMenuDefaultItem", stub_one),
    STUB_UNREVIEWED("user32.dll", "GetMenuItemInfoA", GetMenuItemInfoW),
    STUB_UNREVIEWED("user32.dll", "SetMenuItemInfoA", stub_one),
    STUB_UNREVIEWED("user32.dll", "InsertMenuItemA", stub_one),
    STUB_UNREVIEWED("user32.dll", "LoadImageA", LoadImageW),
    STUB("user32.dll", "AppendMenuA", stub_unimpl_fail, "no Win32 menu implementation yet"),
    STUB("user32.dll", "GetMenuStringW", stub_unimpl_fail, "no Win32 menu implementation yet"),
    STUB("user32.dll", "GetMenuBarInfo", stub_unimpl_fail, "no Win32 menu implementation yet"),
    STUB("user32.dll", "LockWindowUpdate", stub_unimpl_fail, "window update locking not supported"),
    STUB("user32.dll", "mouse_event", stub_unimpl_fail, "legacy mouse_event not implemented"),
    STUB_UNREVIEWED("user32.dll", "ChangeDisplaySettingsExA", ChangeDisplaySettingsExW),
    STUB_UNREVIEWED("user32.dll", "DdeClientTransaction", stub_zero),
    STUB_UNREVIEWED("user32.dll", "DdeConnect", stub_zero),
    STUB_UNREVIEWED("user32.dll", "DdeCreateStringHandleW", stub_zero),
    STUB_UNREVIEWED("user32.dll", "DdeDisconnect", stub_one),
    STUB_UNREVIEWED("user32.dll", "DdeGetLastError", stub_zero),
    {"user32.dll", "CharLowerBuffA", CharLowerBuffA_w},
    GDI32_LIST(GE, GES, GES_UNREVIEWED){"gdi32.dll", "GdiAlphaBlend", AlphaBlend},
    {"gdi32.dll", "GetObjectType", GetObjectType},
    STUB_UNREVIEWED("gdi32.dll", "SetDIBits", stub_zero),
    STUB_UNREVIEWED("gdi32.dll", "SetDCBrushColor", stub_zero),
    STUB_UNREVIEWED("gdi32.dll", "SetDCPenColor", stub_zero),
    STUB_UNREVIEWED("gdi32.dll", "SetArcDirection", stub_one),
    STUB_UNREVIEWED("gdi32.dll", "CancelDC", stub_one),
    STUB_UNREVIEWED("gdi32.dll", "CreateEnhMetaFileW", stub_zero),
    STUB_UNREVIEWED("gdi32.dll", "CloseEnhMetaFile", stub_zero),
    STUB_UNREVIEWED("gdi32.dll", "DeleteEnhMetaFile", stub_one),
    STUB_UNREVIEWED("gdi32.dll", "EnumEnhMetaFile", stub_zero),
    STUB_UNREVIEWED("gdi32.dll", "GdiComment", stub_one),
    STUB_UNREVIEWED("gdi32.dll", "GetEnhMetaFileBits", stub_zero),
    STUB_UNREVIEWED("gdi32.dll", "GetEnhMetaFileHeader", stub_zero),
    STUB_UNREVIEWED("gdi32.dll", "PlayEnhMetaFile", stub_zero),
    STUB_UNREVIEWED("gdi32.dll", "PlayEnhMetaFileRecord", stub_zero),
    STUB_UNREVIEWED("gdi32.dll", "SetEnhMetaFileBits", stub_zero),
    STUB_UNREVIEWED("gdi32.dll", "D3DKMTCloseAdapter", stub_status_not_impl),
    STUB_UNREVIEWED("gdi32.dll", "D3DKMTCreateDCFromMemory", stub_status_not_impl),
    STUB_UNREVIEWED("gdi32.dll", "D3DKMTCreateDevice", stub_status_not_impl),
    STUB_UNREVIEWED("gdi32.dll", "D3DKMTCreateKeyedMutex2", stub_status_not_impl),
    STUB_UNREVIEWED("gdi32.dll", "D3DKMTDestroyAllocation", stub_status_not_impl),
    STUB_UNREVIEWED("gdi32.dll", "D3DKMTDestroyDCFromMemory", stub_status_not_impl),
    STUB_UNREVIEWED("gdi32.dll", "D3DKMTDestroyDevice", stub_status_not_impl),
    STUB_UNREVIEWED("gdi32.dll", "D3DKMTDestroyKeyedMutex", stub_status_not_impl),
    STUB_UNREVIEWED("gdi32.dll", "D3DKMTDestroySynchronizationObject", stub_status_not_impl),
    STUB_UNREVIEWED("gdi32.dll", "D3DKMTEscape", stub_status_not_impl),
    STUB_UNREVIEWED("gdi32.dll", "D3DKMTOpenAdapterFromLuid", stub_status_not_impl),
    STUB_UNREVIEWED("gdi32.dll", "D3DKMTOpenKeyedMutex", stub_status_not_impl),
    STUB_UNREVIEWED("gdi32.dll", "D3DKMTOpenResource2", stub_status_not_impl),
    STUB_UNREVIEWED("gdi32.dll", "D3DKMTOpenResourceFromNtHandle", stub_status_not_impl),
    STUB_UNREVIEWED("gdi32.dll", "D3DKMTOpenSyncObjectFromNtHandle", stub_status_not_impl),
    STUB_UNREVIEWED("gdi32.dll", "D3DKMTOpenSynchronizationObject", stub_status_not_impl),
    STUB_UNREVIEWED("gdi32.dll", "D3DKMTQueryResourceInfo", stub_status_not_impl),
    STUB_UNREVIEWED("gdi32.dll", "D3DKMTQueryResourceInfoFromNtHandle", stub_status_not_impl),
    STUB_UNREVIEWED("gdi32.dll", "D3DKMTShareObjects", stub_status_not_impl),
    PETRAGPU_LIST(PE) PETRANV_LIST(NVE){"advapi32.dll", "RegOpenKeyA", RegOpenKeyA_w},
    {"advapi32.dll", "RegOpenKeyExA", RegOpenKeyExA},
    {"advapi32.dll", "RegOpenKeyExW", RegOpenKeyExW},
    {"advapi32.dll", "RegCreateKeyExA", RegCreateKeyExA},
    {"advapi32.dll", "RegCreateKeyExW", RegCreateKeyExW},
    {"advapi32.dll", "RegCreateKeyTransactedW", RegCreateKeyTransactedW},
    {"advapi32.dll", "RegOpenKeyTransactedW", RegOpenKeyTransactedW},
    {"advapi32.dll", "RegCreateKeyW", RegCreateKeyW},
    {"advapi32.dll", "RegQueryValueExA", RegQueryValueExA},
    {"advapi32.dll", "RegQueryValueExW", RegQueryValueExW},
    {"advapi32.dll", "RegSetValueExA", RegSetValueExA},
    {"advapi32.dll", "RegSetValueExW", RegSetValueExW},
    {"advapi32.dll", "RegSetKeyValueW", RegSetKeyValueW},
    {"advapi32.dll", "RegGetValueA", RegGetValueA},
    {"advapi32.dll", "RegGetValueW", RegGetValueW},
    {"advapi32.dll", "RegDeleteValueA", RegDeleteValueA},
    {"advapi32.dll", "RegDeleteValueW", RegDeleteValueW},
    {"advapi32.dll", "RegDeleteKeyA", RegDeleteKeyA},
    {"advapi32.dll", "RegDeleteKeyW", RegDeleteKeyW},
    {"advapi32.dll", "RegDeleteKeyExW", RegDeleteKeyExW},
    {"advapi32.dll", "RegDeleteTreeW", RegDeleteTreeW},
    {"advapi32.dll", "RegEnumKeyExA", RegEnumKeyExA},
    {"advapi32.dll", "RegEnumKeyExW", RegEnumKeyExW},
    {"advapi32.dll", "RegEnumKeyA", RegEnumKeyA},
    STUB("advapi32.dll", "RegEnumKeyW", stub_reg_notfound, "legacy 16-bit registry enum wrapper"),
    STUB("advapi32.dll", "RegQueryValueW", stub_reg_notfound,
         "legacy 16-bit registry query wrapper"),
    {"advapi32.dll", "RegEnumValueA", RegEnumValueA},
    {"advapi32.dll", "RegEnumValueW", RegEnumValueW},
    {"advapi32.dll", "RegQueryInfoKeyA", RegQueryInfoKeyA},
    {"advapi32.dll", "RegQueryInfoKeyW", RegQueryInfoKeyW},
    STUB_UNREVIEWED("advapi32.dll", "RegFlushKey", stub_s_ok),
    STUB_UNREVIEWED("advapi32.dll", "RegNotifyChangeKeyValue", RegNotifyChangeKeyValue),
    {"advapi32.dll", "RegCloseKey", RegCloseKey},
    STUB_UNREVIEWED("advapi32.dll", "OpenProcessToken", OpenProcessToken),
    {"advapi32.dll", "GetTokenInformation", GetTokenInformation},
    {"advapi32.dll", "IsValidSid", IsValidSid},
    {"advapi32.dll", "EqualSid", EqualSid},
    {"advapi32.dll", "CopySid", CopySid},
    {"advapi32.dll", "GetLengthSid", GetLengthSid},
    {"advapi32.dll", "GetSidIdentifierAuthority", GetSidIdentifierAuthority},
    {"advapi32.dll", "GetSidSubAuthority", GetSidSubAuthority},
    {"advapi32.dll", "GetSidSubAuthorityCount", GetSidSubAuthorityCount},
    STUB_UNREVIEWED("advapi32.dll", "IsWellKnownSid", stub_zero),
    {"advapi32.dll", "CheckTokenMembership", CheckTokenMembership},
    {"advapi32.dll", "ConvertSidToStringSidA", ConvertSidToStringSidA},
    {"advapi32.dll", "ConvertSidToStringSidW", ConvertSidToStringSidW},
    STUB_UNREVIEWED("advapi32.dll", "LookupPrivilegeValueW", LookupPrivilegeValueW),
    STUB_UNREVIEWED("advapi32.dll", "AdjustTokenPrivileges", AdjustTokenPrivileges),
    STUB_UNREVIEWED("advapi32.dll", "CryptAcquireContextW", CryptAcquireContextW),
    STUB_UNREVIEWED("advapi32.dll", "CryptReleaseContext", CryptReleaseContext),
    {"advapi32.dll", "CryptGenRandom", CryptGenRandom},
    STUB_UNREVIEWED("advapi32.dll", "CryptCreateHash", stub_nte_bad_algid),
    STUB_UNREVIEWED("advapi32.dll", "CryptDestroyHash", stub_one),
    STUB_UNREVIEWED("advapi32.dll", "CryptHashData", stub_nte_bad_algid),
    STUB_UNREVIEWED("advapi32.dll", "CryptGetHashParam", stub_nte_bad_algid),
    {"advapi32.dll", "SystemFunction036", SystemFunction036},
    {"advapi32.dll", "IsTextUnicode", IsTextUnicode},
    {"advapi32.dll", "GetUserNameA", GetUserNameA},
    {"advapi32.dll", "GetUserNameW", GetUserNameW},
    STUB_UNREVIEWED("advapi32.dll", "GetFileSecurityW", stub_unimpl_fail),
    STUB_UNREVIEWED("advapi32.dll", "ImpersonateSelf", stub_unimpl_fail),
    STUB_UNREVIEWED("advapi32.dll", "OpenThreadToken", OpenThreadToken),
    STUB_UNREVIEWED("advapi32.dll", "RevertToSelf", stub_one),
    STUB_UNREVIEWED("advapi32.dll", "EventRegister", EventRegister),
    STUB_UNREVIEWED("advapi32.dll", "EventUnregister", stub_s_ok),
    STUB_UNREVIEWED("advapi32.dll", "EventSetInformation", stub_s_ok),
    STUB_UNREVIEWED("advapi32.dll", "EventWriteTransfer", stub_s_ok),
    STUB_UNREVIEWED("advapi32.dll", "OpenSCManagerA", stub_access_denied),
    STUB_UNREVIEWED("advapi32.dll", "OpenSCManagerW", stub_access_denied),
    STUB("advapi32.dll", "StartServiceW", stub_access_denied, "no Windows service control manager"),
    STUB("advapi32.dll", "ControlService", stub_access_denied,
         "no Windows service control manager"),
    STUB("advapi32.dll", "EnumDependentServicesW", stub_zero, "no Windows service control manager"),
    STUB_UNREVIEWED("advapi32.dll", "OpenServiceA", stub_access_denied),
    STUB_UNREVIEWED("advapi32.dll", "OpenServiceW", stub_access_denied),
    STUB_UNREVIEWED("advapi32.dll", "CloseServiceHandle", stub_one),
    STUB_UNREVIEWED("advapi32.dll", "QueryServiceStatusEx", stub_inv_handle),
    STUB_UNREVIEWED("advapi32.dll", "AccessCheck", stub_unimpl_fail),
    {"advapi32.dll", "AllocateAndInitializeSid", AllocateAndInitializeSid},
    STUB_UNREVIEWED("advapi32.dll", "DeregisterEventSource", stub_one),
    STUB_UNREVIEWED("advapi32.dll", "DuplicateToken", stub_unimpl_fail),
    {"advapi32.dll", "FreeSid", FreeSid},
    STUB_UNREVIEWED("advapi32.dll", "GetEffectiveRightsFromAclW", stub_reg_notfound),
    STUB_UNREVIEWED("advapi32.dll", "GetNamedSecurityInfoW", stub_reg_notfound),
    STUB_UNREVIEWED("advapi32.dll", "LookupAccountSidA", stub_unimpl_fail),
    STUB_UNREVIEWED("advapi32.dll", "LookupAccountSidW", stub_unimpl_fail),
    STUB_UNREVIEWED("advapi32.dll", "RegisterEventSourceW", stub_unimpl_fail),
    STUB_UNREVIEWED("advapi32.dll", "ReportEventW", stub_unimpl_fail),
    STUB_UNREVIEWED("advapi32.dll", "LookupPrivilegeValueA", LookupPrivilegeValueW),
    STUB_UNREVIEWED("advapi32.dll", "LsaNtStatusToWinError", LsaNtStatusToWinError),
    STUB_UNREVIEWED("advapi32.dll", "SetFileSecurityW", stub_one),
    {"advapi32.dll", "CreateWellKnownSid", CreateWellKnownSid},
    STUB_UNREVIEWED("advapi32.dll", "LookupAccountNameW", LookupAccountNameW),
    {"advapi32.dll", "AllocateLocallyUniqueId", AllocateLocallyUniqueId},
    STUB_UNREVIEWED("advapi32.dll", "CreateProcessAsUserW", stub_unimpl_fail),
    STUB_UNREVIEWED("advapi32.dll", "CreateRestrictedToken", stub_unimpl_fail),
    STUB_UNREVIEWED("advapi32.dll", "RegConnectRegistryW", stub_reg_access_denied),
    STUB_UNREVIEWED("advapi32.dll", "RegLoadKeyW", stub_reg_access_denied),
    STUB_UNREVIEWED("advapi32.dll", "RegSaveKeyW", stub_reg_access_denied),
    STUB_UNREVIEWED("advapi32.dll", "RegisterEventSourceA", stub_zero),
    STUB_UNREVIEWED("advapi32.dll", "ReportEventA", stub_unimpl_fail),
    STUB_UNREVIEWED("advapi32.dll", "EventWrite", stub_s_ok),
    STUB_UNREVIEWED("advapi32.dll", "CredReadW", CredReadW),
    STUB_UNREVIEWED("advapi32.dll", "CredWriteW", stub_unimpl_fail),
    STUB_UNREVIEWED("advapi32.dll", "CredDeleteW", CredDeleteW),
    STUB_UNREVIEWED("advapi32.dll", "CredFree", stub_zero),
    STUB_UNREVIEWED("advapi32.dll", "CryptAcquireContextA", CryptAcquireContextW),
    STUB_UNREVIEWED("advapi32.dll", "RegisterTraceGuidsW", RegisterTraceGuidsW), /* Pale Moon */
    STUB_UNREVIEWED("advapi32.dll", "UnregisterTraceGuids", stub_s_ok),          /* Pale Moon */
    STUB_UNREVIEWED("advapi32.dll", "GetTraceLoggerHandle", stub_zero),          /* Pale Moon */
    STUB_UNREVIEWED("advapi32.dll", "TraceEvent", stub_s_ok),                    /* Pale Moon */
    STUB_UNREVIEWED("advapi32.dll", "SetNamedSecurityInfoW", stub_err_unimpl),
    STUB_UNREVIEWED("advapi32.dll", "ImpersonateAnonymousToken", stub_unimpl_fail),
    STUB_UNREVIEWED("advapi32.dll", "CryptImportKey", stub_unimpl_fail),
    STUB_UNREVIEWED("advapi32.dll", "CryptEncrypt", stub_unimpl_fail),
    STUB_UNREVIEWED("advapi32.dll", "CryptDestroyKey", stub_one),
    STUB_UNREVIEWED("advapi32.dll", "BuildExplicitAccessWithNameW", BuildExplicitAccessWithNameW),
    STUB_UNREVIEWED("advapi32.dll", "AddConditionalAce", stub_unimpl_fail),
    STUB_UNREVIEWED("advapi32.dll", "AddMandatoryAce", stub_unimpl_fail),
    STUB_UNREVIEWED("advapi32.dll", "ChangeServiceConfigW", stub_unimpl_fail),
    STUB_UNREVIEWED("advapi32.dll", "ConvertSecurityDescriptorToStringSecurityDescriptorW",
                    stub_unimpl_fail),
    {"advapi32.dll", "ConvertStringSidToSidW", ConvertStringSidToSidW},
    STUB_UNREVIEWED("advapi32.dll", "CreateProcessWithTokenW", stub_unimpl_fail),
    STUB_UNREVIEWED("advapi32.dll", "CryptGetProvParam", stub_unimpl_fail),
    STUB_UNREVIEWED("advapi32.dll", "CryptSetHashParam", stub_unimpl_fail),
    STUB_UNREVIEWED("advapi32.dll", "CryptSignHashW", stub_unimpl_fail),
    STUB_UNREVIEWED("advapi32.dll", "DuplicateTokenEx", stub_unimpl_fail),
    STUB_UNREVIEWED("advapi32.dll", "GetSecurityInfo", stub_err_not_supported),
    STUB_UNREVIEWED("advapi32.dll", "GetTraceEnableFlags", stub_zero),
    STUB_UNREVIEWED("advapi32.dll", "GetTraceEnableLevel", stub_zero),
    STUB("advapi32.dll", "ImpersonateNamedPipeClient", stub_unimpl_fail,
         "BOOL API; pipe client impersonation is not implemented so return FALSE with "
         "ERROR_CALL_NOT_IMPLEMENTED"),
    STUB_UNREVIEWED("advapi32.dll", "LogonUserW", stub_unimpl_fail),
    STUB_UNREVIEWED("advapi32.dll", "LsaAddAccountRights", stub_nt_notsup),
    STUB_UNREVIEWED("advapi32.dll", "LsaClose", stub_s_ok),
    STUB_UNREVIEWED("advapi32.dll", "LsaOpenPolicy", stub_nt_notsup),
    STUB_UNREVIEWED("advapi32.dll", "NotifyServiceStatusChangeW", stub_err_not_supported),
    STUB_UNREVIEWED("advapi32.dll", "QueryServiceConfigW", stub_unimpl_fail),
    STUB_UNREVIEWED("advapi32.dll", "QueryServiceStatus", stub_unimpl_fail),
    STUB_UNREVIEWED("advapi32.dll", "RegDisablePredefinedCache", stub_s_ok),
    STUB_UNREVIEWED("advapi32.dll", "SetSecurityInfo", stub_s_ok),
    STUB_UNREVIEWED("advapi32.dll", "SetThreadToken", stub_one),
    STUB_UNREVIEWED("advapi32.dll", "SetTokenInformation", stub_one),
    {"advapi32.dll", "PrivilegeCheck", PrivilegeCheck},
    STUB_UNREVIEWED("advapi32.dll", "CryptEnumProvidersW", stub_unimpl_fail),
    STUB_UNREVIEWED("advapi32.dll", "CryptDecrypt", stub_unimpl_fail),
    STUB_UNREVIEWED("advapi32.dll", "CryptExportKey", stub_unimpl_fail),
    STUB_UNREVIEWED("advapi32.dll", "CryptGetUserKey", stub_unimpl_fail),
    {"shell32.dll", "CommandLineToArgvW", CommandLineToArgvW},
    STUB_UNREVIEWED("shell32.dll", "DragQueryFileW", DragQueryFileW),
    STUB_UNREVIEWED("shell32.dll", "DragQueryPoint", stub_zero),
    STUB_UNREVIEWED("shell32.dll", "DragFinish", DragFinish),
    {"shell32.dll", "SHGetKnownFolderPath", SHGetKnownFolderPath},
    {"shell32.dll", "SHGetFolderPathA", SHGetFolderPathA},
    {"shell32.dll", "SHGetFolderPathW", SHGetFolderPathW},
    {"shell32.dll", "SHGetDesktopFolder", SHGetDesktopFolder},
    {"shell32.dll", "_PetraShParse", sh_parse_display_name},
    {"shell32.dll", "_PetraShEnum", sh_enum_objects},
    {"shell32.dll", "_PetraShEnumNext", sh_enum_next},
    STUB_UNREVIEWED("shell32.dll", "_PetraShEnumSkip", sh_enum_skip),
    {"shell32.dll", "_PetraShEnumReset", sh_enum_reset},
    {"shell32.dll", "_PetraShBind", sh_bind_to_object},
    {"shell32.dll", "_PetraShCompare", sh_compare_ids},
    {"shell32.dll", "_PetraShAttrs", sh_get_attrs},
    {"shell32.dll", "_PetraShName", sh_get_display_name},
    STUB_UNREVIEWED("shell32.dll", "_PetraShNotImpl", stub_e_notimpl),
    WIN32_SHELL_COM_LIST(SHCOM, SHCOM_STUB){"shell32.dll", "GetDpiForMonitor", GetDpiForMonitor},
    {"shell32.dll", "SHStrDupW", SHStrDupW},
    STUB_UNREVIEWED("shell32.dll", "SHGetKnownFolderIDList", stub_e_notimpl),
    {"shell32.dll", "SHGetSpecialFolderLocation", SHGetSpecialFolderLocation},
    {"shell32.dll", "SHCloneSpecialIDList", SHCloneSpecialIDList},
    {"shell32.dll", "#89", SHCloneSpecialIDList},
    {"shell32.dll", "SHGetFolderLocation", SHGetFolderLocation},
    {"shell32.dll", "SHGetPathFromIDListW", SHGetPathFromIDListW},
    {"shell32.dll", "SHGetPathFromIDListA", SHGetPathFromIDListA},
    {"shell32.dll", "ILFree", CoTaskMemFree},
    STUB_UNREVIEWED("shell32.dll", "DragAcceptFiles", stub_zero),
    STUB_UNREVIEWED("shell32.dll", "SHAddToRecentDocs", stub_zero),
    STUB_UNREVIEWED("shell32.dll", "SHChangeNotify", stub_zero),
    STUB_UNREVIEWED("shell32.dll", "ShellExecuteExW", ShellExecuteExW),
    STUB_UNREVIEWED("shell32.dll", "FindExecutableW", FindExecutableW),
    STUB_UNREVIEWED("shell32.dll", "SHGetFileInfoW", stub_unimpl_fail),
    STUB_UNREVIEWED("shell32.dll", "SHGetStockIconInfo", stub_e_notimpl),
    STUB("shell32.dll", "ExtractIconExA", stub_zero, "no shell icon resource extractor"),
    STUB("shell32.dll", "ExtractIconExW", stub_zero, "no shell icon resource extractor"),
    {"shell32.dll", "SHGetMalloc", SHGetMalloc},
    {"shell32.dll", "SHBrowseForFolderW", SHBrowseForFolderW},
    {"shell32.dll", "SHBrowseForFolderA", SHBrowseForFolderA},
    STUB_UNREVIEWED("shell32.dll", "SHCreateItemFromIDList", stub_e_notimpl),
    {"shell32.dll", "SHCreateItemFromParsingName", SHCreateItemFromParsingName},
    STUB_UNREVIEWED("shell32.dll", "SHFileOperationW", stub_one),
    STUB_UNREVIEWED("shell32.dll", "ShellExecuteW", stub_unimpl_fail),
    STUB_UNREVIEWED("shell32.dll", "Shell_NotifyIconW", stub_unimpl_fail),
    STUB_UNREVIEWED("shell32.dll", "Shell_NotifyIconGetRect", stub_e_notimpl),
    STUB_UNREVIEWED("shell32.dll", "#727", stub_e_notimpl),
    STUB_UNREVIEWED("shell32.dll", "#190", stub_e_notimpl),
    {"shell32.dll", "SHGetSpecialFolderPathW", SHGetSpecialFolderPathW},
    {"shell32.dll", "SetCurrentProcessExplicitAppUserModelID",
     SetCurrentProcessExplicitAppUserModelID},
    {"shell32.dll", "GetCurrentProcessExplicitAppUserModelID",
     GetCurrentProcessExplicitAppUserModelID},
    STUB_UNREVIEWED("shell32.dll", "SHAppBarMessage", stub_zero),
    STUB_UNREVIEWED("shell32.dll", "SHGetPropertyStoreForWindow", stub_e_notimpl),
    {"shell32.dll", "SHQueryUserNotificationState", SHQueryUserNotificationState},
    STUB_UNREVIEWED("shell32.dll", "SHParseDisplayName", stub_e_notimpl),
    STUB_UNREVIEWED("shell32.dll", "SHOpenFolderAndSelectItems", stub_e_notimpl),
    {"shell32.dll", "GetScaleFactorForMonitor", GetScaleFactorForMonitor},
    STUB_UNREVIEWED("shell32.dll", "SetProcessDpiAwareness", stub_s_ok),
    STUB_UNREVIEWED("shell32.dll", "SHCreateAssociationRegistration", stub_e_notimpl),
    STUB_UNREVIEWED("shell32.dll", "SHOpenWithDialog", stub_e_notimpl),
    STUB_UNREVIEWED("shell32.dll", "ShellExecuteA", stub_zero),
    STUB_UNREVIEWED("shell32.dll", "FindExecutableA", stub_zero),
    STUB_UNREVIEWED("shell32.dll", "#2", stub_zero),
    STUB_UNREVIEWED("shell32.dll", "#4", stub_zero),
    STUB_UNREVIEWED("shell32.dll", "#6", stub_e_notimpl),
    STUB_UNREVIEWED("shell32.dll", "SHDefExtractIconW", stub_e_notimpl),
    {"shell32.dll", "SHCreateDirectoryExW", SHCreateDirectoryExW},
    {"shell32.dll", "SHCreateDirectoryExA", SHCreateDirectoryExA},
    {"shell32.dll", "SHCreateDirectory", SHCreateDirectory},
    {"shell32.dll", "#165", SHCreateDirectory},
    STUB_UNREVIEWED("shell32.dll", "#155", stub_zero),
    STUB_UNREVIEWED("shell32.dll", "#680", stub_zero),
    {"shfolder.dll", "SHGetFolderPathW", SHGetFolderPathW},
    {"shfolder.dll", "SHGetFolderPathA", SHGetFolderPathA},
    {"bcryptprimitives.dll", "ProcessPrng", ProcessPrng},
    {"bcryptprimitives.dll", "BCryptGenRandom", BCryptGenRandom},
    STUB_UNREVIEWED("bcryptprimitives.dll", "BCryptOpenAlgorithmProvider",
                    BCryptOpenAlgorithmProvider),
    STUB_UNREVIEWED("bcryptprimitives.dll", "BCryptCloseAlgorithmProvider",
                    BCryptCloseAlgorithmProvider),
    STUB_UNREVIEWED("bcryptprimitives.dll", "BCryptGetProperty", stub_nt_notsup),
    STUB_UNREVIEWED("bcryptprimitives.dll", "BCryptSetProperty", stub_nt_notsup),
    STUB_UNREVIEWED("bcryptprimitives.dll", "BCryptGenerateSymmetricKey", stub_nt_notsup),
    STUB_UNREVIEWED("bcryptprimitives.dll", "BCryptEncrypt", stub_nt_notsup),
    STUB_UNREVIEWED("bcryptprimitives.dll", "BCryptDecrypt", stub_nt_notsup),
    STUB_UNREVIEWED("bcryptprimitives.dll", "BCryptDestroyKey", stub_s_ok),
    STUB_UNREVIEWED("bcryptprimitives.dll", "BCryptCreateHash", stub_nt_notsup),
    STUB_UNREVIEWED("bcryptprimitives.dll", "BCryptHashData", stub_nt_notsup),
    STUB_UNREVIEWED("bcryptprimitives.dll", "BCryptFinishHash", stub_nt_notsup),
    STUB_UNREVIEWED("bcryptprimitives.dll", "BCryptDestroyHash", stub_s_ok),
    STUB_UNREVIEWED("bcryptprimitives.dll", "BCryptFreeBuffer", stub_zero),
    STUB_UNREVIEWED("bcryptprimitives.dll", "BCryptEnumContextFunctions", stub_nt_notsup),
    STUB_UNREVIEWED("bcryptprimitives.dll", "BCryptDeriveKeyPBKDF2", stub_nt_notsup),
    STUB_UNREVIEWED("bcryptprimitives.dll", "BCryptGenerateKeyPair", stub_nt_notsup),
    STUB_UNREVIEWED("bcryptprimitives.dll", "BCryptFinalizeKeyPair", stub_nt_notsup),
    STUB_UNREVIEWED("bcryptprimitives.dll", "BCryptImportKeyPair", stub_nt_notsup),
    STUB_UNREVIEWED("bcryptprimitives.dll", "BCryptExportKey", stub_nt_notsup),
    STUB_UNREVIEWED("bcryptprimitives.dll", "BCryptVerifySignature", stub_nt_notsup),
    STUB_UNREVIEWED("ole32.dll", "CoInitialize", stub_s_ok),
    STUB_UNREVIEWED("ole32.dll", "CoInitializeEx", stub_s_ok),
    STUB("ole32.dll", "CoFreeUnusedLibraries", stub_zero, "no COM DLL cache"),
    STUB("ole32.dll", "CLSIDFromProgID", stub_e_notimpl, "no COM registry ProgID lookup"),
    STUB("ole32.dll", "StgOpenStorageOnILockBytes", stub_e_notimpl, "no OLE structured storage"),
    STUB_UNREVIEWED("ole32.dll", "CoUninitialize", stub_zero),
    STUB_UNREVIEWED("ole32.dll", "OleInitialize", stub_s_ok),
    STUB_UNREVIEWED("ole32.dll", "OleUninitialize", stub_zero),
    {"ole32.dll", "CoCreateInstance", CoCreateInstance},
    {"ole32.dll", "CoCreateGuid", CoCreateGuid},
    {"ole32.dll", "StringFromGUID2", StringFromGUID2},
    STUB_UNREVIEWED("ole32.dll", "CoCreateFreeThreadedMarshaler", CoCreateFreeThreadedMarshaler),
    {"ole32.dll", "CoGetApartmentType", CoGetApartmentType},
    STUB_UNREVIEWED("ole32.dll", "CoGetContextToken", stub_e_notimpl),
    STUB_UNREVIEWED("ole32.dll", "CoGetObjectContext", stub_e_notimpl),
    {"ole32.dll", "CoGetMalloc", CoGetMalloc},
    STUB_UNREVIEWED("ole32.dll", "CoAddRefServerProcess", stub_one),
    STUB_UNREVIEWED("ole32.dll", "CoReleaseServerProcess", stub_zero),
    STUB_UNREVIEWED("ole32.dll", "CoLockObjectExternal", stub_s_ok),
    STUB_UNREVIEWED("ole32.dll", "CoMarshalInterThreadInterfaceInStream", stub_e_notimpl),
    STUB_UNREVIEWED("ole32.dll", "CoGetInterfaceAndReleaseStream", stub_e_notimpl),
    STUB_UNREVIEWED("ole32.dll", "DoDragDrop", stub_e_notimpl),
    STUB_UNREVIEWED("ole32.dll", "OleGetClipboard", stub_e_notimpl),
    STUB_UNREVIEWED("ole32.dll", "OleSetClipboard", stub_s_ok),
    STUB_UNREVIEWED("ole32.dll", "OleIsCurrentClipboard", stub_one),
    STUB_UNREVIEWED("ole32.dll", "OleFlushClipboard", stub_s_ok),
    STUB_UNREVIEWED("ole32.dll", "ReleaseStgMedium", stub_zero),
    STUB_UNREVIEWED("ole32.dll", "RegisterDragDrop", stub_s_ok),
    STUB_UNREVIEWED("ole32.dll", "RevokeDragDrop", stub_s_ok),
    STUB_UNREVIEWED("ole32.dll", "PropVariantClear", stub_s_ok),
    {"ole32.dll", "CoTaskMemAlloc", CoTaskMemAlloc},
    {"ole32.dll", "CoTaskMemFree", CoTaskMemFree},
    {"ole32.dll", "CoWaitForMultipleHandles", CoWaitForMultipleHandles},
    STUB_UNREVIEWED("ole32.dll", "CreateBindCtx", stub_e_notimpl),
    STUB_UNREVIEWED("ole32.dll", "CreateErrorInfo", stub_e_notimpl),
    STUB_UNREVIEWED("ole32.dll", "CreateFileMoniker", stub_e_notimpl),
    STUB_UNREVIEWED("ole32.dll", "GetRunningObjectTable", stub_e_notimpl),
    STUB_UNREVIEWED("ole32.dll", "SetErrorInfo", stub_s_ok),
    STUB_UNREVIEWED("ole32.dll", "CoSetProxyBlanket", stub_s_ok),
    STUB_UNREVIEWED("ole32.dll", "CLSIDFromString", stub_e_invalidarg),
    STUB("ole32.dll", "IIDFromString", stub_e_invalidarg, "no COM string-to-IID parser"),
    STUB_UNREVIEWED("ole32.dll", "CreateStreamOnHGlobal", stub_e_notimpl),
    STUB_UNREVIEWED("ole32.dll", "GetHGlobalFromStream", stub_e_notimpl),
    STUB_UNREVIEWED("ole32.dll", "CoInitializeSecurity", stub_s_ok), /* Pale Moon */
    STUB_UNREVIEWED("ole32.dll", "OleDuplicateData", stub_zero),
    STUB_UNREVIEWED("ole32.dll", "OleQueryLinkFromData", stub_e_notimpl),
    {"ole32.dll", "_PetraMmQI", mm_qi},
    STUB_UNREVIEWED("ole32.dll", "_PetraMmAddRef", stub_one),
    STUB_UNREVIEWED("ole32.dll", "_PetraMmRelease", stub_zero),
    {"ole32.dll", "_PetraMmEnum", mm_enum_endpoints},
    {"ole32.dll", "_PetraMmDefault", mm_get_default},
    STUB_UNREVIEWED("ole32.dll", "_PetraMmNotFound", stub_e_notfound),
    STUB_UNREVIEWED("ole32.dll", "_PetraMmOk", stub_s_ok),
    {"ole32.dll", "_PetraMmCount", mm_coll_count},
    {"ole32.dll", "_PetraAudQI", aud_qi},
    {"ole32.dll", "_PetraAudAddRef", aud_addref},
    {"ole32.dll", "_PetraAudRelease", aud_release},
    {"ole32.dll", "_PetraAudEnum", aud_enum_endpoints},
    {"ole32.dll", "_PetraAudDefault", aud_get_default},
    {"ole32.dll", "_PetraAudGetDev", aud_get_device},
    {"ole32.dll", "_PetraAudCollCnt", aud_coll_count},
    {"ole32.dll", "_PetraAudCollItem", aud_coll_item},
    {"ole32.dll", "_PetraAudDevAct", aud_dev_activate},
    {"ole32.dll", "_PetraAudDevProp", aud_dev_open_props},
    {"ole32.dll", "_PetraAudDevId", aud_dev_get_id},
    {"ole32.dll", "_PetraAudDevState", aud_dev_get_state},
    {"ole32.dll", "_PetraAudEndptFlow", aud_endpt_get_flow},
    {"ole32.dll", "_PetraAudPropCount", aud_prop_count},
    {"ole32.dll", "_PetraAudPropGet", aud_prop_get},
    {"ole32.dll", "_PetraAcInit", ac_initialize},
    {"ole32.dll", "_PetraAcInitSh", ac_init_shared},
    {"ole32.dll", "_PetraAcGetBufSz", ac_get_buf_size},
    {"ole32.dll", "_PetraAcGetLat", ac_get_latency},
    {"ole32.dll", "_PetraAcGetPad", ac_get_padding},
    {"ole32.dll", "_PetraAcIsFmtSup", ac_is_fmt_supported},
    {"ole32.dll", "_PetraAcGetMixFmt", ac_get_mix_format},
    {"ole32.dll", "_PetraAcGetPeriod", ac_get_period},
    {"ole32.dll", "_PetraAcStart", ac_start},
    {"ole32.dll", "_PetraAcStop", ac_stop},
    {"ole32.dll", "_PetraAcReset", ac_reset},
    {"ole32.dll", "_PetraAcSetEvent", ac_set_event},
    {"ole32.dll", "_PetraAcOffload", ac_is_offload_capable},
    {"ole32.dll", "_PetraAcBufLim", ac_get_buf_limits},
    {"ole32.dll", "_PetraAcShPeriod", ac_get_shared_period},
    {"ole32.dll", "_PetraAcCurShPer", ac_get_cur_shared_period},
    {"ole32.dll", "_PetraAcGetSvc", ac_get_service},
    {"ole32.dll", "_PetraArcGetBuf", arc_get_buffer},
    {"ole32.dll", "_PetraArcRelBuf", arc_release_buffer},
    {"ole32.dll", "_PetraClkGetFreq", clk_get_freq},
    {"ole32.dll", "_PetraClkGetPos", clk_get_pos},
    {"ole32.dll", "_PetraClkGetChar", clk_get_char},
    {"ole32.dll", "_PetraAudChCnt", aud_ch_count},
    {"ole32.dll", "_PetraAudGetVolF", aud_get_vol_f},
    {"ole32.dll", "_PetraAudGetChVol", aud_get_ch_vol},
    {"ole32.dll", "_PetraAudGetAllV", aud_get_all_vols},
    {"ole32.dll", "_PetraAudSetMute", aud_set_mute},
    {"ole32.dll", "_PetraAudGetMute", aud_get_mute},
    {"ole32.dll", "_PetraAudHwSup", aud_hw_support},
    {"ole32.dll", "_PetraImallocQI", imalloc_qi},
    {"ole32.dll", "_PetraImallocAlloc", imalloc_alloc},
    {"ole32.dll", "_PetraImallocRealloc", imalloc_realloc},
    {"ole32.dll", "_PetraImallocFree", imalloc_free},
    {"ole32.dll", "_PetraImallocSize", imalloc_getsize},
    STUB_UNREVIEWED("ole32.dll", "CoRegisterInitializeSpy", stub_s_ok),
    STUB_UNREVIEWED("ole32.dll", "CoRegisterClassObject", CoRegisterClassObject),
    STUB_UNREVIEWED("ole32.dll", "CoResumeClassObjects", CoResumeClassObjects),
    STUB_UNREVIEWED("ole32.dll", "CoRevokeClassObject", CoRevokeClassObject),
    STUB_UNREVIEWED("ole32.dll", "CoRevokeInitializeSpy", stub_s_ok),
    STUB_UNREVIEWED("ole32.dll", "CoAllowSetForegroundWindow", stub_s_ok),
    {"ole32.dll", "StringFromCLSID", StringFromCLSID},
    STUB_UNREVIEWED("ole32.dll", "PropVariantCopy", stub_s_ok),
    STUB_UNREVIEWED("ole32.dll", "CoGetClassObject", stub_e_notimpl),
    STUB_UNREVIEWED("ole32.dll", "CoGetObject", stub_e_notimpl),
    STUB_UNREVIEWED("ole32.dll", "CoRegisterMessageFilter", stub_s_ok),
    STUB_UNREVIEWED("ole32.dll", "CoUnmarshalInterface", stub_e_notimpl),
    STUB_UNREVIEWED("ole32.dll", "CreateILockBytesOnHGlobal", stub_e_notimpl),
    STUB_UNREVIEWED("ole32.dll", "GetHGlobalFromILockBytes", stub_e_notimpl),
    STUB_UNREVIEWED("ole32.dll", "RoGetAgileReference", stub_e_notimpl),
    STUB_UNREVIEWED("ole32.dll", "StgCreateDocfileOnILockBytes", stub_e_notimpl),
    {"combase.dll", "CoTaskMemAlloc", CoTaskMemAlloc},
    {"combase.dll", "CoTaskMemFree", CoTaskMemFree},
    STUB_UNREVIEWED("combase.dll", "CoIncrementMTAUsage", CoIncrementMTAUsage),
    STUB_UNREVIEWED("combase.dll", "CoCreateFreeThreadedMarshaler", CoCreateFreeThreadedMarshaler),
    {"combase.dll", "RoGetActivationFactory", RoGetActivationFactory},
    {"combase.dll", "_PetraWinrtQI", winrt_uis_qi},
    {"combase.dll", "_PetraWinrtAddRef", winrt_uis_addref},
    {"combase.dll", "_PetraWinrtRelease", winrt_uis_release},
    {"combase.dll", "_PetraWinrtActivate", winrt_uis_activate},
    {"combase.dll", "_PetraWinrtGetColor", winrt_uis_get_color},
    {"combase.dll", "_PetraWinrtBoolT", winrt_uis_get_bool_true},
    {"combase.dll", "_PetraWinrtBoolF", winrt_uis_get_bool_false},
    {"combase.dll", "_PetraWinrtU32_1", winrt_uis_get_u32_1},
    {"combase.dll", "_PetraWinrtMsgDur", winrt_uis_get_msg_dur},
    {"combase.dll", "_PetraWinrtCaretBlk", winrt_uis_get_caret_blink},
    {"combase.dll", "_PetraWinrtDblClk", winrt_uis_get_dblclick},
    {"combase.dll", "_PetraWinrtHover", winrt_uis_get_hover},
    {"combase.dll", "_PetraWinrtSize32", winrt_uis_get_size_32},
    {"combase.dll", "_PetraWinrtSize17", winrt_uis_get_size_17},
    {"combase.dll", "_PetraWinrtElemCol", winrt_uis_get_elem_color},
    {"combase.dll", "_PetraWinrtTxtScale", winrt_uis_get_text_scale},
    {"combase.dll", "_PetraWinrtAddEvt", winrt_uis_add_event},
    STUB_UNREVIEWED("combase.dll", "RoInitialize", stub_s_ok),
    STUB_UNREVIEWED("combase.dll", "RoUninitialize", stub_zero),
    STUB_UNREVIEWED("combase.dll", "RoGetApartmentIdentifier", stub_e_notimpl),
    STUB_UNREVIEWED("combase.dll", "RoRegisterActivationFactories", stub_e_notimpl),
    STUB_UNREVIEWED("combase.dll", "RoRevokeActivationFactories", stub_zero),
    STUB_UNREVIEWED("combase.dll", "RoRegisterForApartmentShutdown", stub_e_notimpl),
    STUB_UNREVIEWED("combase.dll", "RoUnregisterForApartmentShutdown", stub_s_ok),
    STUB_UNREVIEWED("combase.dll", "GetRestrictedErrorInfo", GetRestrictedErrorInfo),
    STUB_UNREVIEWED("combase.dll", "RoGetMatchingRestrictedErrorInfo", GetErrorInfo),
    STUB_UNREVIEWED("combase.dll", "SetRestrictedErrorInfo", stub_s_ok),
    STUB_UNREVIEWED("combase.dll", "RoOriginateError", stub_one),
    STUB_UNREVIEWED("combase.dll", "RoTransformError", stub_one),
    {"combase.dll", "WindowsCreateString", WindowsCreateString},
    {"combase.dll", "WindowsCreateStringReference", WindowsCreateStringReference},
    {"combase.dll", "WindowsDeleteString", WindowsDeleteString},
    STUB_UNREVIEWED("combase.dll", "WindowsDuplicateString", stub_e_notimpl),
    {"combase.dll", "WindowsGetStringLen", WindowsGetStringLen},
    {"combase.dll", "WindowsGetStringRawBuffer", WindowsGetStringRawBuffer},
    {"combase.dll", "WindowsIsStringEmpty", WindowsIsStringEmpty},
    STUB_UNREVIEWED("combase.dll", "WindowsStringHasEmbeddedNull", stub_s_ok),
    STUB_UNREVIEWED("combase.dll", "WindowsCompareStringOrdinal", stub_s_ok),
    STUB_UNREVIEWED("combase.dll", "RoActivateInstance", stub_e_notimpl),
    {"oleaut32.dll", "SysAllocString", SysAllocString},
    {"oleaut32.dll", "#2", SysAllocString},
    {"oleaut32.dll", "SysAllocStringLen", SysAllocStringLen},
    {"oleaut32.dll", "#4", SysAllocStringLen},
    {"oleaut32.dll", "SysStringLen", SysStringLen},
    {"oleaut32.dll", "#7", SysStringLen},
    {"oleaut32.dll", "SysFreeString", SysFreeString},
    {"oleaut32.dll", "#6", SysFreeString},
    {"oleaut32.dll", "VariantClear", VariantClear},
    {"oleaut32.dll", "#9", VariantClear},
    {"oleaut32.dll", "VariantInit", VariantInit},
    {"oleaut32.dll", "#8", VariantInit},
    STUB_UNREVIEWED("oleaut32.dll", "VariantChangeType", stub_e_notimpl),
    STUB_UNREVIEWED("oleaut32.dll", "#12", stub_e_notimpl),
    STUB_UNREVIEWED("oleaut32.dll", "SetErrorInfo", stub_s_ok),
    STUB_UNREVIEWED("oleaut32.dll", "#201", stub_s_ok),
    STUB_UNREVIEWED("oleaut32.dll", "GetErrorInfo", GetErrorInfo),
    STUB_UNREVIEWED("oleaut32.dll", "#200", GetErrorInfo),
    STUB_UNREVIEWED("oleaut32.dll", "SafeArrayCreateVector", stub_unimpl_fail),
    STUB_UNREVIEWED("oleaut32.dll", "#411", stub_unimpl_fail),
    STUB_UNREVIEWED("oleaut32.dll", "SafeArrayPutElement", stub_e_notimpl),
    STUB_UNREVIEWED("oleaut32.dll", "#26", stub_e_notimpl),
    {"oleaut32.dll", "VariantCopy", VariantCopy},
    {"oleaut32.dll", "#10", VariantCopy},
    STUB_UNREVIEWED("oleaut32.dll", "#16", stub_zero),
    STUB_UNREVIEWED("oleaut32.dll", "#17", stub_zero),
    STUB_UNREVIEWED("oleaut32.dll", "#19", stub_e_notimpl),
    STUB_UNREVIEWED("oleaut32.dll", "#20", stub_e_notimpl),
    STUB_UNREVIEWED("oleaut32.dll", "#23", stub_zero),
    STUB_UNREVIEWED("oleaut32.dll", "#24", stub_zero),
    STUB_UNREVIEWED("oleaut32.dll", "#25", stub_e_notimpl),
    STUB_UNREVIEWED("oleaut32.dll", "#77", stub_zero),
    {"oleaut32.dll", "SysStringByteLen", SysStringByteLen},
    {"oleaut32.dll", "#149", SysStringByteLen},
    {"oleaut32.dll", "SysAllocStringByteLen", SysAllocStringByteLen},
    {"oleaut32.dll", "#150", SysAllocStringByteLen},
    STUB_UNREVIEWED("oleaut32.dll", "#162", stub_e_notimpl),
    STUB_UNREVIEWED("oleaut32.dll", "#314", stub_e_notimpl),
    STUB("oleaut32.dll", "#184", stub_e_notimpl, "no OLE VARIANT time conversion"),
    STUB("oleaut32.dll", "#185", stub_e_notimpl, "no OLE VARIANT time conversion"),
    STUB("oleaut32.dll", "#420", stub_e_notimpl, "no OLE font COM server"),
    STUB("oledlg.dll", "OleUIBusyW", stub_zero, "no OLE busy modal dialog"),
    STUB("msi.dll", "#88", stub_unimpl_fail, "no Windows Installer service"),
    STUB("msi.dll", "#92", stub_unimpl_fail, "no Windows Installer service"),
    STUB("msi.dll", "#118", stub_unimpl_fail, "no Windows Installer service"),
    STUB("msi.dll", "#137", stub_unimpl_fail, "no Windows Installer service"),
    STUB("msi.dll", "#141", stub_unimpl_fail, "no Windows Installer service"),
    STUB("msi.dll", "#159", stub_unimpl_fail, "no Windows Installer service"),
    STUB("msi.dll", "#160", stub_unimpl_fail, "no Windows Installer service"),
    STUB_UNREVIEWED("dwmapi.dll", "DwmSetWindowAttribute", stub_s_ok),
    STUB_UNREVIEWED("dwmapi.dll", "DwmEnableBlurBehindWindow", stub_s_ok),
    {"dwmapi.dll", "DwmIsCompositionEnabled", DwmIsCompositionEnabled},
    STUB_UNREVIEWED("dwmapi.dll", "DwmDefWindowProc", stub_zero),
    STUB_UNREVIEWED("dwmapi.dll", "DwmExtendFrameIntoClientArea", stub_s_ok),
    STUB_UNREVIEWED("dwmapi.dll", "DwmGetWindowAttribute", stub_e_notimpl),
    STUB_UNREVIEWED("dwmapi.dll", "DwmFlush", stub_s_ok), /* Pale Moon */
    {"dwmapi.dll", "DwmGetCompositionTimingInfo", DwmGetCompositionTimingInfo},
    STUB_UNREVIEWED("dwmapi.dll", "DwmInvalidateIconicBitmaps", stub_s_ok), /* Pale Moon */
    STUB_UNREVIEWED("dwmapi.dll", "DwmSetIconicThumbnail", stub_e_notimpl),
    STUB_UNREVIEWED("dwmapi.dll", "DwmSetIconicLivePreviewBitmap", stub_e_notimpl),
    STUB("dwmapi.dll", "DwmGetColorizationColor", stub_e_notimpl,
         "no DWM colorization accent service"),
    STUB_UNREVIEWED("uxtheme.dll", "SetWindowTheme", stub_s_ok),
    STUB_UNREVIEWED("uxtheme.dll", "IsThemeActive", stub_zero),
    STUB_UNREVIEWED("uxtheme.dll", "OpenThemeData", stub_unimpl_fail),
    STUB_UNREVIEWED("uxtheme.dll", "DrawThemeBackground", stub_e_notimpl),
    STUB_UNREVIEWED("uxtheme.dll", "DrawThemeTextEx", stub_e_notimpl),
    STUB_UNREVIEWED("uxtheme.dll", "GetThemeColor", stub_e_notimpl),
    STUB_UNREVIEWED("uxtheme.dll", "GetThemeSysFont", stub_e_notimpl),
    STUB_UNREVIEWED("uxtheme.dll", "SetWindowThemeAttribute", stub_s_ok),
    STUB_UNREVIEWED("uxtheme.dll", "GetThemeBackgroundRegion", stub_e_notimpl),
    STUB_UNREVIEWED("uxtheme.dll", "CloseThemeData", stub_s_ok),
    STUB_UNREVIEWED("uxtheme.dll", "IsAppThemed", stub_zero),
    STUB_UNREVIEWED("uxtheme.dll", "IsCompositionActive", stub_zero),
    STUB_UNREVIEWED("uxtheme.dll", "EnableThemeDialogTexture", stub_s_ok),
    STUB_UNREVIEWED("uxtheme.dll", "GetThemePartSize", stub_e_notimpl),
    STUB_UNREVIEWED("uxtheme.dll", "GetThemeBackgroundContentRect", stub_e_notimpl),
    STUB_UNREVIEWED("uxtheme.dll", "GetThemeMargins", stub_e_notimpl),
    STUB_UNREVIEWED("uxtheme.dll", "GetThemeFont", stub_e_notimpl),
    STUB_UNREVIEWED("uxtheme.dll", "GetThemeMetric", stub_e_notimpl),
    STUB_UNREVIEWED("uxtheme.dll", "GetThemeInt", stub_e_notimpl),
    STUB_UNREVIEWED("uxtheme.dll", "GetThemeBool", stub_e_notimpl),
    STUB_UNREVIEWED("uxtheme.dll", "GetThemeSysColor", GetThemeSysColor),
    STUB_UNREVIEWED("uxtheme.dll", "#47", stub_e_notimpl),
    STUB_UNREVIEWED("uxtheme.dll", "DrawThemeEdge", stub_e_notimpl),
    STUB_UNREVIEWED("uxtheme.dll", "GetCurrentThemeName", stub_e_notimpl),
    STUB_UNREVIEWED("uxtheme.dll", "IsThemeBackgroundPartiallyTransparent", stub_zero),
    STUB_UNREVIEWED("uxtheme.dll", "GetThemeTransitionDuration", stub_e_notimpl),
    STUB_UNREVIEWED("uxtheme.dll", "GetThemePropertyOrigin", stub_e_notimpl),
    STUB_UNREVIEWED("uxtheme.dll", "GetThemeEnumValue", stub_e_notimpl),
    STUB("uxtheme.dll", "BeginBufferedAnimation", stub_unimpl_fail,
         "buffered theme animations not supported"),
    STUB("uxtheme.dll", "EndBufferedAnimation", stub_e_notimpl,
         "buffered theme animations not supported"),
    STUB("uxtheme.dll", "BufferedPaintRenderAnimation", stub_unimpl_fail,
         "buffered theme animations not supported"),
    STUB("uxtheme.dll", "BufferedPaintStopAllAnimations", stub_e_notimpl,
         "buffered theme animations not supported"),
    STUB("uxtheme.dll", "DrawThemeParentBackground", stub_e_notimpl,
         "visual style parent background painting not supported"),
    STUB_UNREVIEWED("imm32.dll", "ImmGetContext", stub_zero),
    STUB_UNREVIEWED("imm32.dll", "ImmReleaseContext", stub_one),
    STUB_UNREVIEWED("imm32.dll", "ImmAssociateContext", stub_zero),
    STUB_UNREVIEWED("imm32.dll", "ImmAssociateContextEx", stub_one),
    STUB_UNREVIEWED("imm32.dll", "ImmGetDefaultIMEWnd", stub_zero),
    STUB_UNREVIEWED("imm32.dll", "ImmGetOpenStatus", stub_zero),
    STUB_UNREVIEWED("imm32.dll", "ImmGetVirtualKey", stub_zero),
    STUB_UNREVIEWED("imm32.dll", "ImmNotifyIME", stub_one),
    STUB_UNREVIEWED("imm32.dll", "ImmSetCompositionWindow", stub_one),
    STUB_UNREVIEWED("imm32.dll", "ImmSetCandidateWindow", stub_one),
    STUB_UNREVIEWED("imm32.dll", "ImmGetCompositionStringW", stub_zero),
    STUB_UNREVIEWED("imm32.dll", "ImmGetCompositionStringA", stub_zero),
    STUB_UNREVIEWED("imm32.dll", "ImmGetDescriptionW", stub_zero),
    STUB_UNREVIEWED("imm32.dll", "ImmGetIMEFileNameW", stub_zero),
    STUB_UNREVIEWED("imm32.dll", "ImmGetProperty", stub_zero),
    STUB_UNREVIEWED("imm32.dll", "ImmGetCompositionFontW", stub_zero),
    STUB_UNREVIEWED("imm32.dll", "ImmSetCompositionFontW", stub_one), /* Pale Moon */
    STUB_UNREVIEWED("imm32.dll", "ImmSetOpenStatus", stub_one),       /* Pale Moon */
    STUB_UNREVIEWED("imm32.dll", "ImmSetConversionStatus", stub_one),
    STUB_UNREVIEWED("imm32.dll", "ImmGetConversionStatus", stub_zero),
    STUB_UNREVIEWED("imm32.dll", "ImmGetCandidateListA", stub_zero),
    STUB("imm32.dll", "ImmSetCompositionStringW", stub_unimpl_fail, "no IME support"),
    STUB("imm32.dll", "ImmEscapeW", stub_unimpl_fail, "no IME support"),
    {"psapi.dll", "GetProcessMemoryInfo", GetProcessMemoryInfo},
    {"psapi.dll", "GetModuleBaseNameA", GetModuleBaseNameA},
    {"psapi.dll", "GetModuleBaseNameW", GetModuleBaseNameW},
    {"psapi.dll", "GetModuleFileNameExW", GetModuleFileNameExW},
    STUB_UNREVIEWED("powrprof.dll", "CallNtPowerInformation", CallNtPowerInformation),
    STUB_UNREVIEWED("powrprof.dll", "SetSuspendState", stub_zero),
    STUB_UNREVIEWED("powrprof.dll", "PowerDeterminePlatformRoleEx", PowerDeterminePlatformRoleEx),
    STUB_UNREVIEWED("powrprof.dll", "PowerGetActiveScheme", stub_reg_notfound),
    STUB_UNREVIEWED("powrprof.dll", "PowerReadACValue", stub_reg_notfound),
    STUB_UNREVIEWED("powrprof.dll", "PowerReadDCValue", stub_reg_notfound),
    STUB_UNREVIEWED("powrprof.dll", "PowerRegisterSuspendResumeNotification",
                    PowerRegisterSuspendResumeNotification),
    STUB_UNREVIEWED("powrprof.dll", "PowerUnregisterSuspendResumeNotification",
                    PowerUnregisterSuspendResumeNotification),
    STUB_UNREVIEWED("pdh.dll", "PdhOpenQueryW", stub_pdh_err),
    STUB_UNREVIEWED("pdh.dll", "PdhAddEnglishCounterW", stub_pdh_err),
    STUB_UNREVIEWED("pdh.dll", "PdhCollectQueryData", stub_pdh_err),
    STUB_UNREVIEWED("pdh.dll", "PdhCloseQuery", stub_s_ok),
    STUB_UNREVIEWED("pdh.dll", "PdhEnumObjectsW", stub_pdh_err),
    STUB_UNREVIEWED("pdh.dll", "PdhGetFormattedCounterValue", stub_pdh_err),
    STUB_UNREVIEWED("pdh.dll", "PdhRemoveCounter", stub_s_ok),
    STUB_UNREVIEWED("setupapi.dll", "SetupDiGetClassDevsW", SetupDiGetClassDevsW),
    STUB_UNREVIEWED("setupapi.dll", "SetupDiEnumDeviceInfo", SetupDiEnumDeviceInfo),
    STUB_UNREVIEWED("setupapi.dll", "SetupDiGetDeviceRegistryPropertyW", stub_unimpl_fail),
    STUB_UNREVIEWED("setupapi.dll", "SetupDiDestroyDeviceInfoList", stub_one),
    STUB_UNREVIEWED("setupapi.dll", "CM_Get_Device_IDW", stub_cr_none),
    STUB_UNREVIEWED("setupapi.dll", "SetupDiCreateDeviceInfoList", SetupDiCreateDeviceInfoList),
    STUB_UNREVIEWED("setupapi.dll", "SetupDiEnumDeviceInterfaces", SetupDiEnumDeviceInterfaces),
    STUB_UNREVIEWED("setupapi.dll", "SetupDiGetDeviceInterfaceDetailW", stub_zero),
    STUB_UNREVIEWED("setupapi.dll", "SetupDiGetDevicePropertyW", stub_zero),
    STUB_UNREVIEWED("setupapi.dll", "SetupDiOpenDevRegKey", stub_inv_h),
    STUB_UNREVIEWED("setupapi.dll", "SetupDiOpenDeviceInfoW", stub_zero),
    STUB_UNREVIEWED("setupapi.dll", "SetupDiOpenDeviceInterfaceW", stub_zero),
    STUB("setupapi.dll", "SetupDiGetDeviceInstanceIdW", stub_zero,
         "no Windows PnP device database"),
    STUB("setupapi.dll", "SetupOpenInfFileW", stub_inv_h, "no Windows INF driver store"),
    STUB("setupapi.dll", "SetupCloseInfFile", stub_zero, "no Windows INF driver store"),
    STUB("setupapi.dll", "SetupFindFirstLineW", stub_zero, "no Windows INF driver store"),
    STUB("setupapi.dll", "SetupFindNextLine", stub_zero, "no Windows INF driver store"),
    STUB("setupapi.dll", "SetupGetStringFieldW", stub_zero, "no Windows INF driver store"),
    STUB("setupapi.dll", "SetupCopyOEMInfW", stub_zero, "no Windows INF driver store"),
    STUB("setupapi.dll", "CMP_WaitNoPendingInstallEvents", stub_zero,
         "no Windows PnP install queue"),
    STUB("setupapi.dll", "CM_Reenumerate_DevNode", stub_cr_none, "no Windows PnP devnode tree"),
    STUB_UNREVIEWED("uiautomationcore.dll", "UiaHostProviderFromHwnd", stub_e_notimpl),
    STUB_UNREVIEWED("uiautomationcore.dll", "UiaReturnRawElementProvider", stub_zero),
    STUB_UNREVIEWED("uiautomationcore.dll", "UiaRaiseAutomationEvent", stub_s_ok),
    STUB_UNREVIEWED("uiautomationcore.dll", "UiaRaiseAutomationPropertyChangedEvent", stub_s_ok),
    STUB_UNREVIEWED("uiautomationcore.dll", "UiaLookupId", stub_zero),
    STUB_UNREVIEWED("uiautomationcore.dll", "UiaGetReservedMixedAttributeValue",
                    UiaGetReservedValue),
    STUB_UNREVIEWED("uiautomationcore.dll", "UiaGetReservedNotSupportedValue", UiaGetReservedValue),
    STUB_UNREVIEWED("uiautomationcore.dll", "UiaDisconnectAllProviders", stub_s_ok),
    STUB_UNREVIEWED("uiautomationcore.dll", "UiaDisconnectProvider", stub_s_ok),
    STUB_UNREVIEWED("uiautomationcore.dll", "UiaRaiseStructureChangedEvent", stub_s_ok),
    STUB_UNREVIEWED("cfgmgr32.dll", "CM_Get_Sibling", stub_cr_none),
    STUB_UNREVIEWED("cfgmgr32.dll", "CM_Get_DevNode_Status", stub_cr_none),
    STUB_UNREVIEWED("cfgmgr32.dll", "CM_Get_DevNode_Registry_PropertyW", stub_cr_none),
    STUB_UNREVIEWED("cfgmgr32.dll", "CM_Get_Device_ID_List_SizeW", CM_Get_Device_ID_List_SizeW),
    STUB_UNREVIEWED("cfgmgr32.dll", "CM_Get_Device_ID_ListW", CM_Get_Device_ID_ListW),
    STUB_UNREVIEWED("cfgmgr32.dll", "CM_Get_Device_IDW", stub_cr_none),
    STUB_UNREVIEWED("cfgmgr32.dll", "CM_Open_DevNode_Key", stub_cr_none),
    STUB_UNREVIEWED("cfgmgr32.dll", "CM_Locate_DevNodeW", stub_cr_none),
    STUB_UNREVIEWED("cfgmgr32.dll", "CM_Get_Child", stub_cr_none),
    STUB_UNREVIEWED("cfgmgr32.dll", "CM_Get_DevNode_PropertyW", stub_cr_none),
    STUB_UNREVIEWED("cfgmgr32.dll", "CM_Get_Parent", stub_cr_none),
    STUB_UNREVIEWED("dxgi.dll", "CreateDXGIFactory", stub_e_notimpl),
    STUB_UNREVIEWED("dxgi.dll", "CreateDXGIFactory1", stub_e_notimpl),
    STUB_UNREVIEWED("dxgi.dll", "CreateDXGIFactory2", stub_e_notimpl),
    STUB_UNREVIEWED("d3d11.dll", "D3D11CreateDevice", stub_e_notimpl),
    {"version.dll", "GetFileVersionInfoSizeW", GetFileVersionInfoSizeW},
    {"version.dll", "GetFileVersionInfoW", GetFileVersionInfoW},
    {"version.dll", "VerQueryValueW", VerQueryValueW},
    {"version.dll", "GetFileVersionInfoSizeExW", GetFileVersionInfoSizeExW},
    {"version.dll", "GetFileVersionInfoExW", GetFileVersionInfoExW},
    {"version.dll", "GetFileVersionInfoSizeA", GetFileVersionInfoSizeA},
    {"version.dll", "GetFileVersionInfoA", GetFileVersionInfoA},
    {"version.dll", "VerQueryValueA", VerQueryValueA},
    STUB_UNREVIEWED("winmm.dll", "PlaySoundW", stub_unimpl_fail),
    STUB_UNREVIEWED("winmm.dll", "timeSetEvent", stub_unimpl_fail),
    STUB_UNREVIEWED("winmm.dll", "timeKillEvent", stub_s_ok),
    STUB_UNREVIEWED("winmm.dll", "timeBeginPeriod", stub_s_ok),
    STUB_UNREVIEWED("winmm.dll", "timeEndPeriod", stub_s_ok),
    {"winmm.dll", "timeGetTime", timeGetTime},
    {"winmm.dll", "timeGetDevCaps", timeGetDevCaps},
    {"winmm.dll", "waveOutGetNumDevs", waveOutGetNumDevs},
    STUB_UNREVIEWED("winmm.dll", "waveInGetNumDevs", stub_zero),
    {"winmm.dll", "waveOutGetDevCapsA", waveOutGetDevCapsA},
    {"winmm.dll", "waveOutGetDevCapsW", waveOutGetDevCapsW},
    STUB_UNREVIEWED("winmm.dll", "waveInGetDevCapsA", stub_mmsys_nodriver),
    {"winmm.dll", "waveOutOpen", waveOutOpen},
    {"winmm.dll", "waveOutClose", waveOutClose},
    {"winmm.dll", "waveOutPrepareHeader", waveOutPrepareHeader},
    {"winmm.dll", "waveOutUnprepareHeader", waveOutUnprepareHeader},
    {"winmm.dll", "waveOutWrite", waveOutWrite},
    {"winmm.dll", "waveOutPause", waveOutPause},
    {"winmm.dll", "waveOutRestart", waveOutRestart},
    {"winmm.dll", "waveOutReset", waveOutReset},
    {"winmm.dll", "waveOutGetPosition", waveOutGetPosition},
    {"winmm.dll", "waveOutSetVolume", waveOutSetVolume},
    {"winmm.dll", "waveOutGetVolume", waveOutGetVolume},
    STUB_UNREVIEWED("winmm.dll", "waveOutMessage", waveOutMessage),
    STUB_UNREVIEWED("winmm.dll", "waveInMessage", stub_mmsys_nodriver),
    STUB_UNREVIEWED("winmm.dll", "midiInGetNumDevs", stub_zero),
    STUB_UNREVIEWED("winmm.dll", "midiOutGetNumDevs", stub_zero),
    STUB_UNREVIEWED("winmm.dll", "midiInGetDevCapsW", stub_mmsys_nodriver),
    STUB_UNREVIEWED("winmm.dll", "midiOutGetDevCapsW", stub_mmsys_nodriver),
    STUB_UNREVIEWED("winmm.dll", "midiInOpen", stub_mmsys_nodriver),
    STUB_UNREVIEWED("winmm.dll", "midiInClose", stub_mmsys_nodriver),
    STUB_UNREVIEWED("winmm.dll", "midiInAddBuffer", stub_mmsys_nodriver),
    STUB_UNREVIEWED("winmm.dll", "midiInPrepareHeader", stub_mmsys_nodriver),
    STUB_UNREVIEWED("winmm.dll", "midiInUnprepareHeader", stub_mmsys_nodriver),
    STUB_UNREVIEWED("winmm.dll", "midiInReset", stub_mmsys_nodriver),
    STUB_UNREVIEWED("winmm.dll", "midiInStart", stub_mmsys_nodriver),
    STUB_UNREVIEWED("winmm.dll", "midiOutOpen", stub_mmsys_nodriver),
    STUB_UNREVIEWED("winmm.dll", "midiOutClose", stub_mmsys_nodriver),
    STUB_UNREVIEWED("winmm.dll", "midiOutLongMsg", stub_mmsys_nodriver),
    STUB_UNREVIEWED("winmm.dll", "midiOutShortMsg", stub_mmsys_nodriver),
    STUB_UNREVIEWED("winmm.dll", "midiOutPrepareHeader", stub_mmsys_nodriver),
    STUB_UNREVIEWED("winmm.dll", "midiOutUnprepareHeader", stub_mmsys_nodriver),
    STUB_UNREVIEWED("winmm.dll", "midiOutReset", stub_mmsys_nodriver),
    STUB_UNREVIEWED("winmm.dll", "joyGetNumDevs", stub_zero),
    STUB_UNREVIEWED("winmm.dll", "joyGetDevCapsA", stub_mmsys_nodriver),
    STUB_UNREVIEWED("winmm.dll", "joyGetPosEx", stub_joy_unplugged),
    STUB_UNREVIEWED("winmm.dll", "mixerGetNumDevs", stub_zero),
    STUB_UNREVIEWED("winmm.dll", "mixerOpen", stub_mmsys_nodriver),
    STUB_UNREVIEWED("winmm.dll", "mixerClose", stub_mmsys_nodriver),
    STUB_UNREVIEWED("winmm.dll", "mixerGetLineInfoA", stub_mmsys_nodriver),
    STUB_UNREVIEWED("winmm.dll", "mixerGetLineControlsA", stub_mmsys_nodriver),
    STUB_UNREVIEWED("winmm.dll", "mixerGetControlDetailsA", stub_mmsys_nodriver),
    STUB_UNREVIEWED("winmm.dll", "mixerSetControlDetails", stub_mmsys_nodriver),
    STUB_UNREVIEWED("winmm.dll", "waveInOpen", stub_mmsys_nodriver),
    STUB_UNREVIEWED("winmm.dll", "waveInClose", stub_mmsys_nodriver),
    STUB_UNREVIEWED("winmm.dll", "waveInReset", stub_mmsys_nodriver),
    STUB_UNREVIEWED("winmm.dll", "waveInStart", stub_mmsys_nodriver),
    STUB_UNREVIEWED("winmm.dll", "waveInPrepareHeader", stub_mmsys_nodriver),
    STUB_UNREVIEWED("winmm.dll", "waveInUnprepareHeader", stub_mmsys_nodriver),
    STUB_UNREVIEWED("winmm.dll", "waveInAddBuffer", stub_mmsys_nodriver),
    STUB_UNREVIEWED("winmm.dll", "mciGetErrorStringA", stub_zero),
    STUB_UNREVIEWED("winmm.dll", "mciSendCommandA", stub_mmsys_nodriver),
    STUB_UNREVIEWED("msacm32.dll", "acmStreamOpen", stub_mmsys_nodriver),
    STUB_UNREVIEWED("msacm32.dll", "acmStreamClose", stub_mmsys_nodriver),
    STUB_UNREVIEWED("msacm32.dll", "acmStreamPrepareHeader", stub_mmsys_nodriver),
    STUB_UNREVIEWED("msacm32.dll", "acmStreamUnprepareHeader", stub_mmsys_nodriver),
    STUB_UNREVIEWED("msacm32.dll", "acmStreamConvert", stub_mmsys_nodriver),
    STUB_UNREVIEWED("msacm32.dll", "acmStreamSize", stub_mmsys_nodriver),
    STUB_UNREVIEWED("msacm32.dll", "acmFormatSuggest", stub_mmsys_nodriver),
    STUB_UNREVIEWED("rasapi32.dll", "RasEnumConnectionsW", RasEnumConnectionsW),
    STUB_UNREVIEWED("rasapi32.dll", "RasConnectionNotificationW", stub_ras_err),
    STUB_UNREVIEWED("rasapi32.dll", "RasDeleteEntryW", stub_ras_err),
    STUB_UNREVIEWED("rasapi32.dll", "RasDialW", stub_ras_err),
    STUB_UNREVIEWED("rasapi32.dll", "RasGetConnectStatusW", stub_ras_err),
    STUB_UNREVIEWED("rasapi32.dll", "RasGetCredentialsW", stub_ras_err),
    STUB_UNREVIEWED("rasapi32.dll", "RasGetErrorStringW", stub_ras_err),
    STUB_UNREVIEWED("rasapi32.dll", "RasHangUpW", stub_ras_err),
    STUB_UNREVIEWED("rasapi32.dll", "RasSetCredentialsW", stub_ras_err),
    STUB_UNREVIEWED("rasapi32.dll", "RasSetEntryPropertiesW", stub_ras_err),
    STUB_UNREVIEWED("rasapi32.dll", "RasValidateEntryNameW", stub_ras_err),
    STUB_UNREVIEWED("wtsapi32.dll", "WTSQuerySessionInformationW", stub_unimpl_fail),
    STUB_UNREVIEWED("wtsapi32.dll", "WTSFreeMemory", stub_zero),
    STUB_UNREVIEWED("wtsapi32.dll", "WTSRegisterSessionNotification", stub_one),   /* Pale Moon */
    STUB_UNREVIEWED("wtsapi32.dll", "WTSUnRegisterSessionNotification", stub_one), /* Pale Moon */
    {"userenv.dll", "GetUserProfileDirectoryW", GetUserProfileDirectoryW},
    STUB_UNREVIEWED("userenv.dll", "CreateEnvironmentBlock", stub_unimpl_fail),
    STUB_UNREVIEWED("userenv.dll", "DestroyEnvironmentBlock", stub_one),
    STUB_UNREVIEWED("userenv.dll", "RegisterGPNotification", RegisterGPNotification),
    STUB_UNREVIEWED("userenv.dll", "UnregisterGPNotification", UnregisterGPNotification),
    STUB_UNREVIEWED("userenv.dll", "EnterCriticalPolicySection", EnterCriticalPolicySection),
    STUB_UNREVIEWED("userenv.dll", "LeaveCriticalPolicySection", LeaveCriticalPolicySection),
    {"userenv.dll", "GetProfileType", GetProfileType},
    STUB_UNREVIEWED("userenv.dll", "DeriveAppContainerSidFromAppContainerName", stub_e_notimpl),
    STUB_UNREVIEWED("mpr.dll", "WNetGetUniversalNameW", stub_reg_notfound),
    STUB_UNREVIEWED("mpr.dll", "WNetGetUniversalNameA", stub_reg_notfound),
    STUB_UNREVIEWED("netapi32.dll", "NetShareEnum", stub_reg_notfound),
    {"netapi32.dll", "NetGetJoinInformation", NetGetJoinInformation},
    STUB_UNREVIEWED("netapi32.dll", "NetApiBufferFree", stub_s_ok),
    {"netapi32.dll", "NetGetAadJoinInformation", NetGetAadJoinInformation},
    STUB_UNREVIEWED("netapi32.dll", "NetFreeAadJoinInformation", stub_s_ok),
    STUB_UNREVIEWED("netapi32.dll", "DsRoleGetPrimaryDomainInformation", stub_err_not_supported),
    STUB_UNREVIEWED("netapi32.dll", "DsRoleFreeMemory", stub_s_ok),
    STUB_UNREVIEWED("netapi32.dll", "NetUserGetInfo", stub_err_not_supported),
    STUB_UNREVIEWED("comdlg32.dll", "PageSetupDlgW", stub_unimpl_fail),
    STUB_UNREVIEWED("comdlg32.dll", "PrintDlgExW", stub_e_notimpl),
    STUB("comdlg32.dll", "PrintDlgW", stub_unimpl_fail, "no printing subsystem"),
    {"comdlg32.dll", "GetOpenFileNameW", GetOpenFileNameW},
    {"comdlg32.dll", "GetOpenFileNameA", GetOpenFileNameA},
    {"comdlg32.dll", "GetSaveFileNameW", GetSaveFileNameW},
    {"comdlg32.dll", "GetSaveFileNameA", GetSaveFileNameA},
    STUB_UNREVIEWED("comdlg32.dll", "ChooseColorW", stub_zero),
    STUB_UNREVIEWED("comdlg32.dll", "ChooseFontW", stub_zero),
    STUB_UNREVIEWED("comdlg32.dll", "FindTextW", stub_zero),
    STUB_UNREVIEWED("comdlg32.dll", "ReplaceTextW", stub_zero),
    STUB_UNREVIEWED("comdlg32.dll", "CommDlgExtendedError", stub_zero),
    STUB("comdlg32.dll", "GetFileTitleW", stub_zero, "unused common dialog helper"),
    STUB_UNREVIEWED("winspool.drv", "OpenPrinterW", stub_zero),
    STUB_UNREVIEWED("winspool.drv", "ClosePrinter", stub_one),
    STUB_UNREVIEWED("winspool.drv", "GetPrinterW", stub_zero),
    STUB_UNREVIEWED("winspool.drv", "DocumentPropertiesW", stub_unimpl_fail),
    STUB_UNREVIEWED("winspool.drv", "DeviceCapabilitiesW", stub_neg1),
    STUB_UNREVIEWED("winspool.drv", "EnumPrintersW", stub_zero),
    STUB_UNREVIEWED("winspool.drv", "GetPrinterDriverW", stub_zero),
    STUB("winspool.drv", "GetPrinterDriverDirectoryW", stub_zero, "no Windows print spooler"),
    STUB("winspool.drv", "EnumPrinterDriversW", stub_zero, "no Windows print spooler"),
    STUB_UNREVIEWED("winspool.drv", "#203", stub_zero),
    STUB_UNREVIEWED("crypt32.dll", "CertOpenSystemStoreA", stub_unimpl_fail),
    STUB_UNREVIEWED("crypt32.dll", "CertOpenSystemStoreW", stub_unimpl_fail),
    STUB_UNREVIEWED("crypt32.dll", "CertOpenStore", stub_unimpl_fail),
    STUB_UNREVIEWED("crypt32.dll", "CertCloseStore", stub_one),
    STUB_UNREVIEWED("crypt32.dll", "CertCreateCertificateContext", stub_unimpl_fail),
    STUB_UNREVIEWED("crypt32.dll", "CertFreeCertificateContext", stub_one),
    STUB_UNREVIEWED("crypt32.dll", "CertSetCertificateContextProperty", stub_one),
    STUB_UNREVIEWED("crypt32.dll", "CertVerifyCertificateChainPolicy", stub_zero),
    STUB_UNREVIEWED("crypt32.dll", "CertDuplicateCertificateChain", CertDuplicateHandle),
    STUB_UNREVIEWED("crypt32.dll", "CertDuplicateStore", CertDuplicateHandle),
    STUB_UNREVIEWED("crypt32.dll", "CertAddCertificateContextToStore", stub_unimpl_fail),
    STUB_UNREVIEWED("crypt32.dll", "CertFindCertificateInStore", stub_unimpl_fail),
    STUB_UNREVIEWED("crypt32.dll", "CertGetCertificateChain", stub_unimpl_fail),
    STUB_UNREVIEWED("crypt32.dll", "CertFreeCertificateChain", stub_zero),
    STUB_UNREVIEWED("crypt32.dll", "CertCreateCertificateChainEngine", stub_unimpl_fail),
    STUB_UNREVIEWED("crypt32.dll", "CertFreeCertificateChainEngine", stub_zero),
    STUB_UNREVIEWED("crypt32.dll", "CertEnumCertificatesInStore", stub_unimpl_fail),
    STUB_UNREVIEWED("crypt32.dll", "CertFindExtension", stub_unimpl_fail),
    STUB_UNREVIEWED("crypt32.dll", "CertGetNameStringW", stub_unimpl_fail),
    STUB_UNREVIEWED("crypt32.dll", "CryptDecodeObjectEx", stub_unimpl_fail),
    STUB_UNREVIEWED("crypt32.dll", "CryptQueryObject", stub_unimpl_fail),
    STUB_UNREVIEWED("crypt32.dll", "CryptStringToBinaryA", stub_unimpl_fail),
    STUB_UNREVIEWED("crypt32.dll", "CryptStringToBinaryW", stub_unimpl_fail),
    {"crypt32.dll", "CryptBinaryToStringA", CryptBinaryToStringA},
    {"crypt32.dll", "CryptBinaryToStringW", CryptBinaryToStringW},
    STUB_UNREVIEWED("crypt32.dll", "CertDuplicateCertificateContext",
                    CertDuplicateCertificateContext),
    STUB_UNREVIEWED("crypt32.dll", "CertFreeCRLContext", stub_one),
    STUB_UNREVIEWED("crypt32.dll", "CertFreeCTLContext", stub_one),
    STUB_UNREVIEWED("crypt32.dll", "CertGetEnhancedKeyUsage", stub_unimpl_fail),
    STUB_UNREVIEWED("crypt32.dll", "CertGetNameStringA", stub_unimpl_fail),
    STUB_UNREVIEWED("crypt32.dll", "PFXImportCertStore", stub_unimpl_fail),
    {"crypt32.dll", "CryptProtectData", CryptProtectData},
    {"crypt32.dll", "CryptUnprotectData", CryptUnprotectData},
    {"crypt32.dll", "CryptProtectMemory", CryptProtectMemory},
    {"crypt32.dll", "CryptUnprotectMemory", CryptUnprotectMemory},
    {"crypt32.dll", "CertVerifyTimeValidity", CertVerifyTimeValidity},
    STUB_UNREVIEWED("crypt32.dll", "CertAddEncodedCertificateToStore", stub_unimpl_fail),
    STUB_UNREVIEWED("crypt32.dll", "CertAddStoreToCollection", stub_unimpl_fail),
    STUB_UNREVIEWED("crypt32.dll", "CertCompareCertificateName", stub_zero),
    STUB_UNREVIEWED("crypt32.dll", "CertControlStore", stub_one),
    STUB_UNREVIEWED("crypt32.dll", "CertFindChainInStore", stub_unimpl_fail),
    STUB_UNREVIEWED("crypt32.dll", "CertGetCertificateContextProperty", stub_unimpl_fail),
    STUB_UNREVIEWED("crypt32.dll", "CertGetIntendedKeyUsage", stub_zero),
    STUB_UNREVIEWED("crypt32.dll", "CryptAcquireCertificatePrivateKey", stub_unimpl_fail),
    STUB_UNREVIEWED("crypt32.dll", "CryptMsgClose", stub_one),
    STUB_UNREVIEWED("crypt32.dll", "CryptMsgGetParam", stub_unimpl_fail),
    STUB_UNREVIEWED("crypt32.dll", "CryptVerifyCertificateSignatureEx", stub_zero),
    STUB_UNREVIEWED("crypt32.dll", "CryptEncodeObject", stub_unimpl_fail),
    STUB_UNREVIEWED("crypt32.dll", "CertCompareCertificate", CertCompareCertificate),
    STUB_UNREVIEWED("crypt32.dll", "CryptImportPublicKeyInfoEx2", stub_unimpl_fail),
    STUB_UNREVIEWED("crypt32.dll", "CryptFormatObject", stub_unimpl_fail),
    STUB_UNREVIEWED("crypt32.dll", "CryptFindOIDInfo", stub_unimpl_fail),
    STUB_UNREVIEWED("crypt32.dll", "CryptDecodeObject", stub_unimpl_fail),
    STUB_UNREVIEWED("crypt32.dll", "CertStrToNameW", stub_unimpl_fail),
    STUB_UNREVIEWED("crypt32.dll", "CertNameToStrW", stub_unimpl_fail),
    STUB_UNREVIEWED("crypt32.dll", "CertGetValidUsages", stub_unimpl_fail),
    STUB_UNREVIEWED("crypt32.dll", "CertAddCertificateLinkToStore", stub_unimpl_fail),
    STUB_UNREVIEWED("dnsapi.dll", "DnsQuery_W", stub_reg_notfound),
    STUB_UNREVIEWED("dnsapi.dll", "DnsQuery_A", stub_reg_notfound),
    STUB_UNREVIEWED("dnsapi.dll", "DnsFree", stub_zero),
    {"iphlpapi.dll", "GetAdaptersAddresses", GetAdaptersAddresses},
    {"iphlpapi.dll", "GetNetworkParams", GetNetworkParams},
    {"iphlpapi.dll", "ConvertInterfaceIndexToLuid", ConvertInterfaceIndexToLuid},
    STUB_UNREVIEWED("iphlpapi.dll", "ConvertInterfaceLuidToGuid", stub_reg_notfound),
    {"iphlpapi.dll", "ConvertInterfaceLuidToIndex", ConvertInterfaceLuidToIndex},
    STUB_UNREVIEWED("iphlpapi.dll", "ConvertInterfaceLuidToNameW", stub_reg_notfound),
    STUB_UNREVIEWED("iphlpapi.dll", "ConvertInterfaceNameToLuidW", stub_reg_notfound),
    STUB_UNREVIEWED("iphlpapi.dll", "if_nametoindex", stub_zero),
    STUB_UNREVIEWED("iphlpapi.dll", "if_indextoname", stub_zero),
    STUB_UNREVIEWED("iphlpapi.dll", "GetAdaptersInfo", stub_iphlp_notsup),
    STUB_UNREVIEWED("iphlpapi.dll", "GetIpAddrTable", stub_iphlp_notsup),
    STUB_UNREVIEWED("iphlpapi.dll", "GetIpForwardTable", stub_iphlp_notsup),
    STUB_UNREVIEWED("iphlpapi.dll", "GetIpNetTable", stub_iphlp_notsup),
    STUB_UNREVIEWED("iphlpapi.dll", "NotifyAddrChange", stub_iphlp_notsup),
    STUB_UNREVIEWED("iphlpapi.dll", "CancelIPChangeNotify", stub_zero),
    STUB_UNREVIEWED("iphlpapi.dll", "FreeMibTable", stub_zero),
    STUB_UNREVIEWED("iphlpapi.dll", "GetIfTable2", stub_iphlp_notsup),
    STUB_UNREVIEWED("iphlpapi.dll", "GetInterfaceInfo", stub_iphlp_notsup),
    STUB_UNREVIEWED("iphlpapi.dll", "IpReleaseAddress", stub_iphlp_notsup),
    STUB_UNREVIEWED("iphlpapi.dll", "IpRenewAddress", stub_iphlp_notsup),
    STUB_UNREVIEWED("iphlpapi.dll", "NotifyIpInterfaceChange", NotifyIpInterfaceChange),
    STUB_UNREVIEWED("iphlpapi.dll", "CancelMibChangeNotify2", CancelMibChangeNotify2),
    STUB_UNREVIEWED("iphlpapi.dll", "GetBestRoute2", stub_iphlp_notsup),
    {"ws2_32.dll", "htons", ws2_htons},
    {"ws2_32.dll", "#9", ws2_htons},
    {"ws2_32.dll", "ntohs", ws2_htons},
    {"ws2_32.dll", "#15", ws2_htons},
    {"ws2_32.dll", "htonl", ws2_htonl},
    {"ws2_32.dll", "#8", ws2_htonl},
    {"ws2_32.dll", "ntohl", ws2_htonl},
    {"ws2_32.dll", "#14", ws2_htonl},
    SOCK32_LIST(WSN, WSNS, WSNS_UNREVIEWED)
        SOCK32_ORD(WSO, WSOS, WSOS_UNREVIEWED){"ws2_32.dll", "gethostbyname", gethostbyname},
    {"ws2_32.dll", "#52", gethostbyname},
    STUB_UNREVIEWED("ws2_32.dll", "WSAAsyncSelect", sock_unimpl),
    STUB_UNREVIEWED("ws2_32.dll", "#101", sock_unimpl),
    {"ws2_32.dll", "WSAHtonl", WSAHtonl},
    {"ws2_32.dll", "WSANtohl", WSANtohl},
    {"ws2_32.dll", "WSANtohs", WSANtohs},
    {"ws2_32.dll", "WSASocketW", WSASocketW},
    {"ws2_32.dll", "WSAAccept", WSAAccept},
    {"ws2_32.dll", "WSAConnect", WSAConnect},
    {"ws2_32.dll", "WSASend", WSASend},
    {"ws2_32.dll", "WSASendTo", WSASendTo},
    {"ws2_32.dll", "WSASendMsg", WSASendMsg},
    {"ws2_32.dll", "WSARecv", WSARecv},
    {"ws2_32.dll", "WSARecvFrom", WSARecvFrom},
    {"ws2_32.dll", "WSARecvMsg", WSARecvMsg},
    {"ws2_32.dll", "getnameinfo", getnameinfo},
    STUB_UNREVIEWED("ws2_32.dll", "gethostbyaddr", gethostbyaddr),
    STUB_UNREVIEWED("ws2_32.dll", "#51", gethostbyaddr),
    STUB_UNREVIEWED("ws2_32.dll", "getservbyname", getservbyname),
    STUB_UNREVIEWED("ws2_32.dll", "#55", getservbyname),
    STUB_UNREVIEWED("ws2_32.dll", "getservbyport", getservbyport),
    STUB_UNREVIEWED("ws2_32.dll", "#56", getservbyport),
    STUB_UNREVIEWED("ws2_32.dll", "WSADuplicateSocketW", WSADuplicateSocketW),
    {"ws2_32.dll", "WSAGetOverlappedResult", WSAGetOverlappedResult},
    {"wsock32.dll", "htons", ws2_htons},
    {"wsock32.dll", "#9", ws2_htons},
    {"wsock32.dll", "ntohs", ws2_htons},
    {"wsock32.dll", "#15", ws2_htons},
    {"wsock32.dll", "htonl", ws2_htonl},
    {"wsock32.dll", "#8", ws2_htonl},
    {"wsock32.dll", "ntohl", ws2_htonl},
    {"wsock32.dll", "#14", ws2_htonl},
    SOCK32_LIST(WSOCKN, WSOCKNS, WSOCKNS_UNREVIEWED) WSOCK32_ORD(
        WSOCKO, WSOCKOS, WSOCKOS_UNREVIEWED){"wsock32.dll", "gethostbyname", gethostbyname},
    {"wsock32.dll", "#52", gethostbyname},
    STUB_UNREVIEWED("wsock32.dll", "WSAAsyncSelect", sock_unimpl),
    STUB_UNREVIEWED("wsock32.dll", "#101", sock_unimpl),
    STUB_UNREVIEWED("wsock32.dll", "WSAAsyncGetHostByName", wsock_async_gethostbyname),
    STUB_UNREVIEWED("wsock32.dll", "#103", wsock_async_gethostbyname),
    STUB_UNREVIEWED("wsock32.dll", "WSACancelAsyncRequest", wsock_cancel_async),
    STUB_UNREVIEWED("wsock32.dll", "#108", wsock_cancel_async),
    STUB_UNREVIEWED("wsock32.dll", "gethostbyaddr", gethostbyaddr),
    STUB_UNREVIEWED("wsock32.dll", "#51", gethostbyaddr),
    STUB_UNREVIEWED("wsock32.dll", "getservbyname", getservbyname),
    STUB_UNREVIEWED("wsock32.dll", "#55", getservbyname),
    STUB_UNREVIEWED("wsock32.dll", "getservbyport", getservbyport),
    STUB_UNREVIEWED("wsock32.dll", "#56", getservbyport),
    {"secur32.dll", "InitSecurityInterfaceW", InitSecurityInterfaceW},
    {"secur32.dll", "InitSecurityInterfaceA", InitSecurityInterfaceA},
    {"secur32.dll", "GetUserNameExW", GetUserNameExW},
    {"secur32.dll", "GetUserNameExA", GetUserNameExA},
    STUB_UNREVIEWED("secur32.dll", "AcquireCredentialsHandleW", sec_unsupported),
    STUB_UNREVIEWED("secur32.dll", "AcceptSecurityContext", sec_unsupported),
    STUB_UNREVIEWED("secur32.dll", "AcquireCredentialsHandleA", sec_unsupported),
    STUB_UNREVIEWED("secur32.dll", "FreeCredentialsHandle", stub_s_ok),
    STUB_UNREVIEWED("secur32.dll", "InitializeSecurityContextW", sec_unsupported),
    STUB_UNREVIEWED("secur32.dll", "InitializeSecurityContextA", sec_unsupported),
    STUB_UNREVIEWED("secur32.dll", "DeleteSecurityContext", stub_s_ok),
    STUB_UNREVIEWED("secur32.dll", "QueryContextAttributesW", sec_unsupported),
    STUB_UNREVIEWED("secur32.dll", "QueryContextAttributesA", sec_unsupported),
    STUB_UNREVIEWED("secur32.dll", "ApplyControlToken", sec_unsupported),
    STUB_UNREVIEWED("secur32.dll", "EncryptMessage", sec_unsupported),
    STUB_UNREVIEWED("secur32.dll", "DecryptMessage", sec_unsupported),
    {"secur32.dll", "FreeContextBuffer", FreeContextBuffer},
    STUB_UNREVIEWED("secur32.dll", "EnumerateSecurityPackagesW", EnumerateSecurityPackagesW),
    STUB_UNREVIEWED("secur32.dll", "LsaConnectUntrusted", stub_nt_notsup),
    STUB_UNREVIEWED("secur32.dll", "LsaDeregisterLogonProcess", stub_s_ok),
    STUB_UNREVIEWED("secur32.dll", "LsaFreeReturnBuffer", stub_s_ok),
    STUB_UNREVIEWED("secur32.dll", "LsaLogonUser", stub_nt_notsup),
    STUB_UNREVIEWED("secur32.dll", "QuerySecurityPackageInfoW", sec_unsupported),
    {"shlwapi.dll", "PathFileExistsA", PathFileExistsA},
    {"shlwapi.dll", "PathFileExistsW", PathFileExistsW},
    {"shlwapi.dll", "SHStrDupW", SHStrDupW},
    STUB_UNREVIEWED("shlwapi.dll", "SHAutoComplete", stub_s_ok),
    STUB_UNREVIEWED("shlwapi.dll", "AssocQueryStringW", stub_e_notimpl),
    STUB_UNREVIEWED("shlwapi.dll", "SHDeleteKeyW", stub_reg_notfound),
    {"shlwapi.dll", "StrRetToBufW", StrRetToBufW},
    STUB_UNREVIEWED("shlwapi.dll", "SHCreateMemStream", stub_zero),
    STUB_UNREVIEWED("shlwapi.dll", "#12", stub_zero),
    {"shlwapi.dll", "PathFindFileNameW", PathFindFileNameW},
    {"shlwapi.dll", "PathFindExtensionW", PathFindExtensionW},
    {"shlwapi.dll", "PathRemoveExtensionW", PathRemoveExtensionW},
    {"shlwapi.dll", "PathMatchSpecW", PathMatchSpecW},
    {"shlwapi.dll", "PathStripToRootW", PathStripToRootW},
    {"shlwapi.dll", "PathIsUNCW", PathIsUNCW},
    STUB_UNREVIEWED("shlwapi.dll", "#219", stub_zero),
    STUB_UNREVIEWED("shlwapi.dll", "#437", stub_zero),
    STUB_UNREVIEWED("wldap32.dll", "ldap_initW", stub_zero),
    STUB_UNREVIEWED("wldap32.dll", "#143", stub_zero),
    STUB_UNREVIEWED("wldap32.dll", "#211", stub_zero),
    STUB_UNREVIEWED("wldap32.dll", "ldap_unbind", stub_s_ok),
    STUB_UNREVIEWED("wldap32.dll", "ldap_unbind_s", stub_s_ok),
    STUB_UNREVIEWED("wldap32.dll", "#22", stub_s_ok),
    STUB_UNREVIEWED("wldap32.dll", "ldap_bind_sW", stub_ldap_down),
    STUB_UNREVIEWED("wldap32.dll", "ldap_simple_bind_sW", stub_ldap_down),
    STUB_UNREVIEWED("wldap32.dll", "#79", stub_ldap_down),
    STUB_UNREVIEWED("wldap32.dll", "ldap_search_sW", stub_ldap_down),
    STUB_UNREVIEWED("wldap32.dll", "#200", stub_ldap_down),
    STUB_UNREVIEWED("wldap32.dll", "ldap_first_entry", stub_zero),
    STUB_UNREVIEWED("wldap32.dll", "#26", stub_zero),
    STUB_UNREVIEWED("wldap32.dll", "ldap_next_entry", stub_zero),
    STUB_UNREVIEWED("wldap32.dll", "#27", stub_zero),
    STUB_UNREVIEWED("wldap32.dll", "ldap_first_attributeW", stub_zero),
    STUB_UNREVIEWED("wldap32.dll", "#30", stub_zero),
    STUB_UNREVIEWED("wldap32.dll", "ldap_next_attributeW", stub_zero),
    STUB_UNREVIEWED("wldap32.dll", "#32", stub_zero),
    STUB_UNREVIEWED("wldap32.dll", "ldap_get_values_lenW", stub_zero),
    STUB_UNREVIEWED("wldap32.dll", "#46", stub_zero),
    STUB_UNREVIEWED("wldap32.dll", "ldap_value_free_len", stub_zero),
    STUB_UNREVIEWED("wldap32.dll", "#45", stub_zero),
    STUB_UNREVIEWED("wldap32.dll", "ldap_memfreeW", stub_zero),
    STUB_UNREVIEWED("wldap32.dll", "#35", stub_zero),
    STUB_UNREVIEWED("wldap32.dll", "ldap_msgfree", stub_zero),
    STUB_UNREVIEWED("wldap32.dll", "#41", stub_zero),
    STUB_UNREVIEWED("wldap32.dll", "ldap_err2stringW", ldap_err2stringW),
    STUB_UNREVIEWED("wldap32.dll", "#50", ldap_err2stringW),
    STUB_UNREVIEWED("wldap32.dll", "ldap_set_optionW", stub_ldap_down),
    STUB_UNREVIEWED("wldap32.dll", "#60", stub_ldap_down),
    STUB_UNREVIEWED("wldap32.dll", "ldap_get_dnW", stub_zero),
    STUB_UNREVIEWED("wldap32.dll", "#33", stub_zero),
    STUB_UNREVIEWED("wldap32.dll", "ber_free", stub_zero),
    STUB_UNREVIEWED("wldap32.dll", "#301", stub_zero),
    STUB_UNREVIEWED("wldap32.dll", "LdapGetLastError", stub_ldap_down),
    STUB_UNREVIEWED("wldap32.dll", "LdapMapErrorToWin32", LdapMapErrorToWin32),
    STUB_UNREVIEWED("comctl32.dll", "InitCommonControls", stub_zero),
    STUB_UNREVIEWED("comctl32.dll", "#17", stub_zero),
    STUB_UNREVIEWED("comctl32.dll", "InitCommonControlsEx", stub_one),
    STUB_UNREVIEWED("comctl32.dll", "_TrackMouseEvent", TrackMouseEvent),
    {"comctl32.dll", "TaskDialogIndirect", TaskDialogIndirect},
    {"comctl32.dll", "#345", TaskDialogIndirect},
    STUB("comctl32.dll", "#381", stub_e_notimpl, "LoadIconWithScaleDown not implemented yet"),
    STUB_UNREVIEWED("comctl32.dll", "CreateStatusWindowW", stub_unimpl_fail),
    STUB_UNREVIEWED("comctl32.dll", "CreateToolbarEx", stub_unimpl_fail),
    STUB_UNREVIEWED("comctl32.dll", "ImageList_Create", stub_unimpl_fail),
    STUB_UNREVIEWED("comctl32.dll", "ImageList_Destroy", stub_one),
    STUB_UNREVIEWED("comctl32.dll", "ImageList_Add", stub_neg1),
    STUB_UNREVIEWED("comctl32.dll", "ImageList_AddMasked", stub_neg1),
    STUB_UNREVIEWED("comctl32.dll", "ImageList_ReplaceIcon", stub_neg1),
    STUB("comctl32.dll", "ImageList_Remove", stub_unimpl_fail, "image lists not implemented yet"),
    STUB("comctl32.dll", "ImageList_SetIconSize", stub_unimpl_fail,
         "image lists not implemented yet"),
    STUB("comctl32.dll", "ImageList_GetIcon", stub_unimpl_fail, "image lists not implemented yet"),
    STUB("comctl32.dll", "ImageList_GetImageInfo", stub_unimpl_fail,
         "image lists not implemented yet"),
    STUB_UNREVIEWED("comctl32.dll", "ImageList_GetIconSize", stub_unimpl_fail),
    STUB_UNREVIEWED("comctl32.dll", "ImageList_SetBkColor", stub_clr_none),
    STUB_UNREVIEWED("comctl32.dll", "ImageList_Draw", stub_unimpl_fail),
    STUB_UNREVIEWED("comctl32.dll", "ImageList_GetImageCount", stub_zero),
    STUB_UNREVIEWED("comctl32.dll", "ImageList_Replace", stub_zero),
    STUB_UNREVIEWED("comctl32.dll", "ImageList_BeginDrag", stub_zero),
    STUB_UNREVIEWED("comctl32.dll", "ImageList_EndDrag", stub_zero),
    STUB_UNREVIEWED("comctl32.dll", "ImageList_DragEnter", stub_zero),
    STUB_UNREVIEWED("comctl32.dll", "ImageList_DragLeave", stub_zero),
    STUB_UNREVIEWED("comctl32.dll", "ImageList_DragMove", stub_zero),
    STUB_UNREVIEWED("comctl32.dll", "ImageList_DragShowNolock", stub_zero),
    STUB_UNREVIEWED("comctl32.dll", "PropertySheetW", stub_neg1),
    STUB_UNREVIEWED("comctl32.dll", "TaskDialog", stub_e_notimpl),
    {"msimg32.dll", "AlphaBlend", AlphaBlend},
    STUB_UNREVIEWED("msimg32.dll", "TransparentBlt", stub_unimpl_fail),
    {"msimg32.dll", "GradientFill", GradientFill},
    {"rpcrt4.dll", "UuidCreate", UuidCreate},
    {"rpcrt4.dll", "UuidCreateSequential", UuidCreate},
    {"rpcrt4.dll", "UuidFromStringA", UuidFromStringA},
    {"rpcrt4.dll", "UuidFromStringW", UuidFromStringW},
    STUB_UNREVIEWED("winhttp.dll", "WinHttpOpen", stub_unimpl_fail),
    STUB_UNREVIEWED("winhttp.dll", "WinHttpCloseHandle", stub_unimpl_fail),
    STUB_UNREVIEWED("winhttp.dll", "WinHttpConnect", stub_unimpl_fail),
    STUB_UNREVIEWED("winhttp.dll", "WinHttpOpenRequest", stub_unimpl_fail),
    STUB_UNREVIEWED("winhttp.dll", "WinHttpSendRequest", stub_unimpl_fail),
    STUB_UNREVIEWED("winhttp.dll", "WinHttpReceiveResponse", stub_unimpl_fail),
    STUB_UNREVIEWED("winhttp.dll", "WinHttpQueryHeaders", stub_unimpl_fail),
    STUB_UNREVIEWED("winhttp.dll", "WinHttpQueryOption", stub_unimpl_fail),
    STUB_UNREVIEWED("winhttp.dll", "WinHttpSetOption", stub_unimpl_fail),
    STUB_UNREVIEWED("winhttp.dll", "WinHttpReadData", stub_unimpl_fail),
    STUB_UNREVIEWED("winhttp.dll", "WinHttpWriteData", stub_unimpl_fail),
    STUB_UNREVIEWED("winhttp.dll", "WinHttpAddRequestHeaders", stub_unimpl_fail),
    STUB_UNREVIEWED("winhttp.dll", "WinHttpQueryAuthSchemes", stub_unimpl_fail),
    STUB_UNREVIEWED("winhttp.dll", "WinHttpSetCredentials", stub_unimpl_fail),
    STUB_UNREVIEWED("winhttp.dll", "WinHttpSetStatusCallback", stub_unimpl_fail),
    STUB_UNREVIEWED("winhttp.dll", "WinHttpSetTimeouts", stub_unimpl_fail),
    STUB_UNREVIEWED("winhttp.dll", "WinHttpGetIEProxyConfigForCurrentUser",
                    WinHttpGetIEProxyConfigForCurrentUser),
    STUB_UNREVIEWED("winhttp.dll", "WinHttpGetDefaultProxyConfiguration",
                    WinHttpGetDefaultProxyConfiguration),
    STUB_UNREVIEWED("winhttp.dll", "WinHttpSetDefaultProxyConfiguration", stub_unimpl_fail),
    STUB_UNREVIEWED("winhttp.dll", "WinHttpGetProxyForUrl", stub_unimpl_fail),
    STUB_UNREVIEWED("winhttp.dll", "WinHttpDetectAutoProxyConfigUrl", stub_unimpl_fail),
    STUB_UNREVIEWED("winhttp.dll", "WinHttpCrackUrl", stub_unimpl_fail),
    STUB_UNREVIEWED("winhttp.dll", "WinHttpCreateUrl", stub_unimpl_fail),
    STUB_UNREVIEWED("winhttp.dll", "WinHttpCheckPlatform", WinHttpCheckPlatform),
    STUB_UNREVIEWED("winhttp.dll", "WinHttpQueryDataAvailable", stub_unimpl_fail),
    STUB_UNREVIEWED("winhttp.dll", "WinHttpTimeFromSystemTime", stub_unimpl_fail),
    STUB_UNREVIEWED("winhttp.dll", "WinHttpTimeToSystemTime", stub_unimpl_fail),
    STUB_UNREVIEWED("winhttp.dll", "WinHttpGetProxyForUrlEx", stub_unimpl_fail),
    STUB_UNREVIEWED("winhttp.dll", "WinHttpCreateProxyResolver", stub_unimpl_fail),
    STUB_UNREVIEWED("winhttp.dll", "WinHttpGetProxyResult", stub_unimpl_fail),
    STUB_UNREVIEWED("winhttp.dll", "WinHttpFreeProxyResult", stub_unimpl_fail),
    {"gdiplus.dll", "GdiplusStartup", GdiplusStartup},
    STUB_UNREVIEWED("gdiplus.dll", "GdiplusShutdown", stub_s_ok),
    {"gdiplus.dll", "GdipAlloc", GdipAlloc},
    {"gdiplus.dll", "GdipFree", GdipFree},
    STUB_UNREVIEWED("gdiplus.dll", "GdipCreateBitmapFromFile", stub_gdip_unimpl),
    STUB_UNREVIEWED("gdiplus.dll", "GdipCreateBitmapFromStream", stub_gdip_unimpl),
    STUB_UNREVIEWED("gdiplus.dll", "GdipCreateBitmapFromHBITMAP", stub_gdip_unimpl),
    STUB_UNREVIEWED("gdiplus.dll", "GdipCreateHBITMAPFromBitmap", stub_gdip_unimpl),
    STUB_UNREVIEWED("gdiplus.dll", "GdipCloneImage", stub_gdip_unimpl),
    STUB_UNREVIEWED("gdiplus.dll", "GdipDisposeImage", stub_s_ok),
    STUB_UNREVIEWED("gdiplus.dll", "GdipBitmapGetPixel", stub_gdip_unimpl),
    STUB_UNREVIEWED("gdiplus.dll", "GdipBitmapSetPixel", stub_gdip_unimpl),
    USP10_LIST(USPE) STUB_UNREVIEWED("wintrust.dll", "WinVerifyTrust", stub_trust_nosig),
    STUB_UNREVIEWED("wintrust.dll", "WTHelperProvDataFromStateData", stub_zero),
    STUB_UNREVIEWED("wintrust.dll", "CryptCATAdminAcquireContext", stub_zero),
    STUB_UNREVIEWED("wintrust.dll", "CryptCATAdminCalcHashFromFileHandle", stub_zero),
    STUB_UNREVIEWED("wintrust.dll", "CryptCATAdminEnumCatalogFromHash", stub_zero),
    STUB_UNREVIEWED("wintrust.dll", "CryptCATAdminReleaseCatalogContext", stub_one),
    STUB_UNREVIEWED("wintrust.dll", "CryptCATAdminReleaseContext", stub_one),
    STUB_UNREVIEWED("wintrust.dll", "CryptCATCatalogInfoFromContext", stub_zero),
    STUB_UNREVIEWED("wintrust.dll", "WTHelperGetProvCertFromChain", stub_zero),
    STUB_UNREVIEWED("wintrust.dll", "WTHelperGetProvSignerFromChain", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "wglCreateContext", stub_unimpl_fail),
    STUB_UNREVIEWED("opengl32.dll", "wglMakeCurrent", stub_unimpl_fail),
    STUB_UNREVIEWED("opengl32.dll", "wglDeleteContext", stub_unimpl_fail),
    STUB_UNREVIEWED("opengl32.dll", "wglGetProcAddress", stub_unimpl_fail),
    STUB_UNREVIEWED("opengl32.dll", "wglGetCurrentContext", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "wglGetCurrentDC", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "wglSwapLayerBuffers", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glGetError", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glLineWidth", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glDrawElements", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glDrawArrays", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glTexSubImage2D", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glTexEnvfv", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glTexEnviv", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glHint", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glMaterialfv", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glMaterialf", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glAlphaFunc", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glFogi", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glFogf", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glFogfv", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glDepthFunc", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glPointSize", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glTexGenfv", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glLightModelfv", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glLightModeli", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glColorMaterial", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glPixelStorei", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glClipPlane", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glLoadMatrixf", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glLoadIdentity", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glPolygonMode", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glLightfv", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glLightf", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glViewport", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glDepthRange", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glScissor", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glColor4fv", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glVertexPointer", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glNormalPointer", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glColorPointer", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glTexCoordPointer", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glDepthMask", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glColorMask", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glTexGeni", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glTexEnvi", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glTexEnvf", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glEnableClientState", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glDisableClientState", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glPolygonOffset", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glMatrixMode", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glBlendFunc", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glCullFace", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glFinish", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glClearColor", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glClear", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glGetString", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glTexParameteri", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glEnable", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glBindTexture", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glDeleteTextures", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glDisable", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glTexImage2D", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glGetIntegerv", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glGetFloatv", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glReadPixels", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glGenTextures", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glCopyTexImage2D", stub_zero),
    STUB_UNREVIEWED("opengl32.dll", "glCopyTexSubImage2D", stub_zero),
    STUB_UNREVIEWED("dbghelp.dll", "SymInitialize", stub_unimpl_fail),
    STUB_UNREVIEWED("dbghelp.dll", "SymGetOptions", stub_zero),
    STUB_UNREVIEWED("dbghelp.dll", "SymSetOptions", stub_zero),
    STUB_UNREVIEWED("dbghelp.dll", "SymGetModuleBase64", stub_unimpl_fail),
    STUB_UNREVIEWED("dbghelp.dll", "SymFunctionTableAccess64", stub_unimpl_fail),
    STUB_UNREVIEWED("dbghelp.dll", "StackWalk64", stub_unimpl_fail),
    STUB_UNREVIEWED("dbghelp.dll", "SymFromAddr", stub_unimpl_fail),
    STUB_UNREVIEWED("dbghelp.dll", "MiniDumpWriteDump", stub_zero),
    STUB_UNREVIEWED("dbghelp.dll", "SymCleanup", stub_one),
    STUB_UNREVIEWED("dbghelp.dll", "SymGetLineFromAddr64", stub_zero),
    STUB_UNREVIEWED("dbghelp.dll", "SymGetModuleInfo64", stub_zero),
    STUB_UNREVIEWED("dbghelp.dll", "SymGetSearchPathW", stub_zero),
    STUB_UNREVIEWED("dbghelp.dll", "SymSetSearchPathW", stub_zero),
    STUB_UNREVIEWED("dbghelp.dll", "SymSrvGetFileIndexInfo", stub_zero),
    {"dbghelp.dll", "UnDecorateSymbolName", UnDecorateSymbolName},
    STUB_UNREVIEWED("cryptui.dll", "CryptUIDlgCertMgr", stub_zero),
    STUB_UNREVIEWED("cryptui.dll", "CryptUIDlgViewCertificateW", stub_zero),
    STUB_UNREVIEWED("esent.dll", "JetAttachDatabase2W", stub_esent_err),
    STUB_UNREVIEWED("esent.dll", "JetBeginSessionW", stub_esent_err),
    STUB_UNREVIEWED("esent.dll", "JetCloseTable", stub_esent_err),
    STUB_UNREVIEWED("esent.dll", "JetCreateInstanceW", stub_esent_err),
    STUB_UNREVIEWED("esent.dll", "JetGetTableColumnInfoW", stub_esent_err),
    STUB_UNREVIEWED("esent.dll", "JetInit", stub_esent_err),
    STUB_UNREVIEWED("esent.dll", "JetMove", stub_esent_err),
    STUB_UNREVIEWED("esent.dll", "JetOpenDatabaseW", stub_esent_err),
    STUB_UNREVIEWED("esent.dll", "JetOpenTableW", stub_esent_err),
    STUB_UNREVIEWED("esent.dll", "JetRetrieveColumn", stub_esent_err),
    STUB_UNREVIEWED("esent.dll", "JetSetSystemParameterW", stub_esent_err),
    STUB_UNREVIEWED("esent.dll", "JetTerm", stub_s_ok),
    STUB_UNREVIEWED("tdh.dll", "TdhGetEventInformation", stub_ret_not_supported),
    STUB_UNREVIEWED("tdh.dll", "TdhGetProperty", stub_ret_not_supported),
    STUB_UNREVIEWED("tdh.dll", "TdhGetPropertySize", stub_ret_not_supported),
    STUB_UNREVIEWED("tdh.dll", "TdhFormatProperty", stub_ret_not_supported),
    STUB_UNREVIEWED("tdh.dll", "TdhEnumerateProviders", stub_ret_not_supported),
    STUB_UNREVIEWED("hid.dll", "HidD_FreePreparsedData", stub_one),
    STUB_UNREVIEWED("hid.dll", "HidD_GetAttributes", stub_zero),
    STUB_UNREVIEWED("hid.dll", "HidD_GetPreparsedData", stub_zero),
    STUB_UNREVIEWED("hid.dll", "HidD_GetProductString", stub_zero),
    STUB_UNREVIEWED("hid.dll", "HidD_GetSerialNumberString", stub_zero),
    STUB_UNREVIEWED("hid.dll", "HidP_GetButtonCaps", stub_nt_notsup),
    STUB_UNREVIEWED("hid.dll", "HidP_GetCaps", stub_nt_notsup),
    STUB_UNREVIEWED("hid.dll", "HidP_GetLinkCollectionNodes", stub_nt_notsup),
    STUB_UNREVIEWED("hid.dll", "HidP_GetScaledUsageValue", stub_nt_notsup),
    STUB_UNREVIEWED("hid.dll", "HidP_GetUsageValue", stub_nt_notsup),
    STUB_UNREVIEWED("hid.dll", "HidP_GetUsagesEx", stub_nt_notsup),
    STUB_UNREVIEWED("hid.dll", "HidP_GetValueCaps", stub_nt_notsup),
    STUB_UNREVIEWED("mf.dll", "MFCreateDeviceSource", stub_e_notimpl),
    STUB_UNREVIEWED("mf.dll", "MFEnumDeviceSources", stub_e_notimpl),
    STUB_UNREVIEWED("mfplat.dll", "MFCreateAlignedMemoryBuffer", stub_e_notimpl),
    STUB_UNREVIEWED("mfplat.dll", "MFCreateAsyncResult", stub_e_notimpl),
    STUB_UNREVIEWED("mfplat.dll", "MFCreateAttributes", stub_e_notimpl),
    STUB_UNREVIEWED("mfplat.dll", "MFCreateDXGIDeviceManager", stub_e_notimpl),
    STUB_UNREVIEWED("mfplat.dll", "MFCreateDXGISurfaceBuffer", stub_e_notimpl),
    STUB_UNREVIEWED("mfplat.dll", "MFCreateEventQueue", stub_e_notimpl),
    STUB_UNREVIEWED("mfplat.dll", "MFCreateMediaBufferWrapper", stub_e_notimpl),
    STUB_UNREVIEWED("mfplat.dll", "MFCreateMediaEvent", stub_e_notimpl),
    STUB_UNREVIEWED("mfplat.dll", "MFCreateMediaType", stub_e_notimpl),
    STUB_UNREVIEWED("mfplat.dll", "MFCreateMemoryBuffer", stub_e_notimpl),
    STUB_UNREVIEWED("mfplat.dll", "MFCreatePresentationDescriptor", stub_e_notimpl),
    STUB_UNREVIEWED("mfplat.dll", "MFCreateSample", stub_e_notimpl),
    STUB_UNREVIEWED("mfplat.dll", "MFCreateStreamDescriptor", stub_e_notimpl),
    STUB_UNREVIEWED("mfplat.dll", "MFCreateWaveFormatExFromMFMediaType", stub_e_notimpl),
    STUB_UNREVIEWED("mfplat.dll", "MFFrameRateToAverageTimePerFrame", stub_e_notimpl),
    STUB_UNREVIEWED("mfplat.dll", "MFGetSystemTime", stub_zero),
    STUB_UNREVIEWED("mfplat.dll", "MFInitMediaTypeFromWaveFormatEx", stub_e_notimpl),
    STUB_UNREVIEWED("mfplat.dll", "MFLockDXGIDeviceManager", stub_e_notimpl),
    STUB_UNREVIEWED("mfplat.dll", "MFSerializeAttributesToStream", stub_e_notimpl),
    STUB_UNREVIEWED("mfplat.dll", "MFShutdown", stub_s_ok),
    STUB_UNREVIEWED("mfplat.dll", "MFStartup", stub_e_notimpl),
    STUB_UNREVIEWED("mfplat.dll", "MFTEnumEx", stub_e_notimpl),
    STUB_UNREVIEWED("mfplat.dll", "MFUnlockDXGIDeviceManager", stub_e_notimpl),
    STUB_UNREVIEWED("mfreadwrite.dll", "MFCreateSourceReaderFromMediaSource", stub_e_notimpl),
    STUB_UNREVIEWED("mmdevapi.dll", "#17", stub_e_notimpl),
    STUB_UNREVIEWED("oleacc.dll", "AccessibleChildren", stub_e_notimpl),
    STUB_UNREVIEWED("oleacc.dll", "AccessibleObjectFromWindow", stub_e_notimpl),
    STUB_UNREVIEWED("oleacc.dll", "CreateStdAccessibleObject", stub_e_notimpl),
    STUB_UNREVIEWED("oleacc.dll", "LresultFromObject", stub_e_notimpl),
    STUB_UNREVIEWED("oleacc.dll", "WindowFromAccessibleObject", stub_e_notimpl),
    STUB_UNREVIEWED("propsys.dll", "InitPropVariantFromCLSID", stub_e_notimpl),
    STUB_UNREVIEWED("propsys.dll", "InitPropVariantFromStringVector", stub_e_notimpl),
    STUB_UNREVIEWED("propsys.dll", "PSCreateMemoryPropertyStore", stub_e_notimpl),
    STUB_UNREVIEWED("propsys.dll", "PSGetPropertyKeyFromName", stub_e_notimpl),
    STUB_UNREVIEWED("propsys.dll", "VariantCompare", stub_zero),
    STUB_UNREVIEWED("wininet.dll", "GetUrlCacheEntryInfoExW", stub_zero),
    STUB_UNREVIEWED("wininet.dll", "InternetOpenA", stub_zero),
    STUB_UNREVIEWED("wininet.dll", "InternetConnectA", stub_zero),
    STUB_UNREVIEWED("wininet.dll", "HttpOpenRequestA", stub_zero),
    STUB_UNREVIEWED("wininet.dll", "HttpSendRequestA", stub_zero),
    STUB_UNREVIEWED("wininet.dll", "HttpQueryInfoA", stub_zero),
    STUB_UNREVIEWED("wininet.dll", "InternetReadFileExA", stub_zero),
    STUB_UNREVIEWED("wininet.dll", "InternetSetOptionA", stub_zero),
    STUB_UNREVIEWED("wininet.dll", "InternetSetStatusCallback", stub_zero),
    STUB_UNREVIEWED("wininet.dll", "InternetCloseHandle", stub_one),
    STUB_UNREVIEWED("winusb.dll", "WinUsb_ControlTransfer", stub_zero),
    STUB_UNREVIEWED("winusb.dll", "WinUsb_Free", stub_one),
    STUB_UNREVIEWED("winusb.dll", "WinUsb_GetAssociatedInterface", stub_zero),
    STUB_UNREVIEWED("winusb.dll", "WinUsb_GetOverlappedResult", stub_zero),
    STUB_UNREVIEWED("winusb.dll", "WinUsb_Initialize", stub_zero),
    STUB_UNREVIEWED("winusb.dll", "WinUsb_ReadPipe", stub_zero),
    STUB_UNREVIEWED("winusb.dll", "WinUsb_ResetPipe", stub_zero),
    STUB_UNREVIEWED("winusb.dll", "WinUsb_SetCurrentAlternateSetting", stub_zero),
    STUB_UNREVIEWED("winusb.dll", "WinUsb_WritePipe", stub_zero),
    STUB_UNREVIEWED("bthprops.cpl", "BluetoothEnableDiscovery", stub_zero),
    STUB_UNREVIEWED("bthprops.cpl", "BluetoothEnableIncomingConnections", stub_zero),
    STUB_UNREVIEWED("bthprops.cpl", "BluetoothFindDeviceClose", stub_one),
    STUB_UNREVIEWED("bthprops.cpl", "BluetoothFindFirstDevice", stub_zero),
    STUB_UNREVIEWED("bthprops.cpl", "BluetoothFindFirstRadio", stub_zero),
    STUB_UNREVIEWED("bthprops.cpl", "BluetoothFindNextDevice", stub_zero),
    STUB_UNREVIEWED("bthprops.cpl", "BluetoothFindRadioClose", stub_one),
    STUB_UNREVIEWED("bthprops.cpl", "BluetoothGetRadioInfo", stub_err_not_supported),
    STUB_UNREVIEWED("bthprops.cpl", "BluetoothIsConnectable", stub_zero),
    STUB_UNREVIEWED("bthprops.cpl", "BluetoothSdpGetAttributeValue", stub_err_not_supported),
    STUB_UNREVIEWED("bthprops.cpl", "BluetoothSdpGetContainerElementData", stub_err_not_supported),
    STUB_UNREVIEWED("credui.dll", "CredUIPromptForWindowsCredentialsW", stub_err_not_supported),
    STUB_UNREVIEWED("d3d12.dll", "#101", stub_e_notimpl),
    STUB_UNREVIEWED("d3d12.dll", "#102", stub_e_notimpl),
    STUB_UNREVIEWED("d3d12.dll", "D3D12GetDebugInterface", stub_e_notimpl),
    STUB_UNREVIEWED("d3d12.dll", "D3D12SerializeVersionedRootSignature", stub_e_notimpl),
    STUB_UNREVIEWED("d3d9.dll", "Direct3DCreate9", stub_zero),
    STUB_UNREVIEWED("authz.dll", "AuthzInitializeResourceManager", AuthzInitializeResourceManager),
    STUB_UNREVIEWED("authz.dll", "AuthzFreeResourceManager", stub_one),
    STUB_UNREVIEWED("authz.dll", "AuthzInitializeContextFromSid", AuthzInitializeContextFrom),
    STUB_UNREVIEWED("authz.dll", "AuthzInitializeContextFromToken", AuthzInitializeContextFrom),
    STUB_UNREVIEWED("authz.dll", "AuthzFreeContext", stub_one),
    STUB("authz.dll", "AuthzAccessCheck", AuthzAccessCheck,
         "BOOL API; Authz DACL evaluation is not implemented so return FALSE with "
         "ERROR_CALL_NOT_IMPLEMENTED"),
    STUB_UNREVIEWED("dcomp.dll", "DCompositionCreateDevice", stub_e_notimpl),
    STUB_UNREVIEWED("dcomp.dll", "DCompositionCreateSurfaceHandle", stub_e_notimpl),
    STUB_UNREVIEWED("dhcpcsvc.dll", "DhcpCApiInitialize", stub_s_ok),
    STUB_UNREVIEWED("dhcpcsvc.dll", "DhcpRequestParams", stub_err_not_supported),
    STUB_UNREVIEWED("ncrypt.dll", "NCryptCreateClaim", stub_nte_notsup),
    STUB_UNREVIEWED("ncrypt.dll", "NCryptCreatePersistedKey", stub_nte_notsup),
    STUB_UNREVIEWED("ncrypt.dll", "NCryptExportKey", stub_nte_notsup),
    STUB_UNREVIEWED("ncrypt.dll", "NCryptFinalizeKey", stub_nte_notsup),
    STUB_UNREVIEWED("ncrypt.dll", "NCryptFreeObject", stub_s_ok),
    STUB_UNREVIEWED("ncrypt.dll", "NCryptGetProperty", stub_nte_notsup),
    STUB_UNREVIEWED("ncrypt.dll", "NCryptImportKey", stub_nte_notsup),
    STUB_UNREVIEWED("ncrypt.dll", "NCryptIsAlgSupported", stub_nte_notsup),
    STUB_UNREVIEWED("ncrypt.dll", "NCryptOpenKey", stub_nte_notsup),
    STUB_UNREVIEWED("ncrypt.dll", "NCryptOpenStorageProvider", stub_nte_notsup),
    STUB_UNREVIEWED("ncrypt.dll", "NCryptSetProperty", stub_nte_notsup),
    STUB_UNREVIEWED("ncrypt.dll", "NCryptSignHash", stub_nte_notsup),
    STUB_UNREVIEWED("ncrypt.dll", "NCryptDeleteKey", stub_nte_notsup),
    STUB_UNREVIEWED("ncrypt.dll", "NCryptVerifySignature", stub_nte_notsup),
    STUB_UNREVIEWED("tbs.dll", "Tbsi_GetDeviceInfo", stub_err_not_supported),
    STUB_UNREVIEWED("tbs.dll", "Tbsip_Submit_Command", stub_err_not_supported),
    STUB_UNREVIEWED("urlmon.dll", "CoInternetCreateSecurityManager", stub_e_notimpl),
    STUB_UNREVIEWED("wevtapi.dll", "EvtClose", stub_one),
    STUB_UNREVIEWED("wevtapi.dll", "EvtCreateRenderContext", stub_zero),
    STUB_UNREVIEWED("wevtapi.dll", "EvtNext", stub_zero),
    STUB_UNREVIEWED("wevtapi.dll", "EvtQuery", stub_zero),
    STUB_UNREVIEWED("wevtapi.dll", "EvtRender", stub_zero),
    {"avrt.dll", "AvSetMmThreadCharacteristicsW", AvSetMmThreadCharacteristicsW},
    {"avrt.dll", "AvSetMmThreadCharacteristicsA", AvSetMmThreadCharacteristicsA},
    {"avrt.dll", "AvSetMmMaxThreadCharacteristicsW", AvSetMmMaxThreadCharacteristicsW},
    {"avrt.dll", "AvSetMmMaxThreadCharacteristicsA", AvSetMmMaxThreadCharacteristicsA},
    {"avrt.dll", "AvSetMmThreadPriority", AvSetMmThreadPriority},
    {"avrt.dll", "AvRevertMmThreadCharacteristics", AvRevertMmThreadCharacteristics},
    {"conpty.dll", "ConptyCreatePseudoConsole", CreatePseudoConsole},
    {"conpty.dll", "ConptyResizePseudoConsole", ResizePseudoConsole},
    {"conpty.dll", "ConptyClosePseudoConsole", ClosePseudoConsole},
    {"conpty.dll", "ConptyReleasePseudoConsole", ReleasePseudoConsole},
    STUB_UNREVIEWED("conpty.dll", "ConptyClearPseudoConsole", stub_s_ok),
    STUB_UNREVIEWED("conpty.dll", "ConptyReparentPseudoConsole", stub_s_ok),
    {"dinput8.dll", "DirectInput8Create", DirectInput8Create},
    {"dinput8.dll", "_PetraDiQI", di_qi},
    {"dinput8.dll", "_PetraDiAddRef", di_addref},
    {"dinput8.dll", "_PetraDiRelease", di_release},
    {"dinput8.dll", "_PetraDiCreateDev", di_create_device},
    {"dinput8.dll", "_PetraDiGetCaps", di_get_caps},
    {"dinput8.dll", "_PetraDiGetState", di_get_device_state},
    {"dinput8.dll", "_PetraDiGetData", di_get_device_data},
    STUB_UNREVIEWED("dinput8.dll", "_PetraDiOk1", di_ok),
    STUB_UNREVIEWED("dinput8.dll", "_PetraDiOk2", di_ok),
    STUB_UNREVIEWED("dinput8.dll", "_PetraDiOk3", di_ok),
    STUB_UNREVIEWED("dinput8.dll", "_PetraDiOk4", di_ok),
    STUB_UNREVIEWED("dinput8.dll", "_PetraDiOk5", di_ok),
    STUB_UNREVIEWED("dinput8.dll", "_PetraDiOk6", di_ok),
    STUB_UNREVIEWED("dinput8.dll", "_PetraDiNoEffect", di_create_effect),
    {"ole32.dll", "_PetraXaQI", xa_qi},
    {"ole32.dll", "_PetraXaAddRef", xa_addref},
    {"ole32.dll", "_PetraXaRelease", xa_release},
    {"ole32.dll", "_PetraXaGetDevCnt", xa_get_dev_count},
    {"ole32.dll", "_PetraXaGetDevDet", xa_get_dev_details},
    STUB_UNREVIEWED("ole32.dll", "_PetraXaInit", xa_initialize),
    {"ole32.dll", "_PetraXaCreateSrc", xa_create_source},
    {"ole32.dll", "_PetraXaCreateSub", xa_create_submix},
    {"ole32.dll", "_PetraXaCreateMst", xa_create_mastering},
    {"ole32.dll", "_PetraXaGetPerf", xa_get_perf},
    {"ole32.dll", "_PetraXaGetVDet", xa_get_voice_details},
    {"ole32.dll", "_PetraXaSetVol", xa_set_volume},
    {"ole32.dll", "_PetraXaGetVol", xa_get_volume},
    {"ole32.dll", "_PetraXaDestroyV", xa_destroy_voice},
    {"ole32.dll", "_PetraXaStart", xa_start},
    {"ole32.dll", "_PetraXaStop", xa_stop},
    {"ole32.dll", "_PetraXaSubmit", xa_submit_buffer},
    {"ole32.dll", "_PetraXaFlush", xa_flush_buffers},
    {"ole32.dll", "_PetraXaGetState", xa_get_state},
    {"ole32.dll", "_PetraXaSetFreq", xa_set_freq},
    {"ole32.dll", "_PetraXaGetFreq", xa_get_freq},
    STUB_UNREVIEWED("ole32.dll", "_PetraXaOk1", xa_ok),
    STUB_UNREVIEWED("ole32.dll", "_PetraXaOk2", xa_ok),
    STUB_UNREVIEWED("ole32.dll", "_PetraXaOk3", xa_ok),
    STUB_UNREVIEWED("ole32.dll", "_PetraXaOk4", xa_ok),
    STUB_UNREVIEWED("ole32.dll", "_PetraXaOk5", xa_ok),
    STUB_UNREVIEWED("ole32.dll", "_PetraXaOk6", xa_ok),
    STUB_UNREVIEWED("cfgmgr32.dll", "DevGetObjectProperties", stub_e_notimpl),
    STUB_UNREVIEWED("cfgmgr32.dll", "DevFreeObjectProperties", stub_zero),
    STUB_UNREVIEWED("mscoree.dll", "CLRCreateInstance", CLRCreateInstance),
};
const u32 g_nsyscalls = (u32)ARRAY_LEN(g_syscalls);

#define MAX_BUILTIN_DLLS   128
#define BDLL_HT_SIZE       256
#define FN_HT_SIZE         4096
#define STUB_LOG_MAX_PROGS 64u
#define STUB_LOG_WORDS     (FN_HT_SIZE / 64u)
typedef char stub_log_fits_syscalls[ARRAY_LEN(g_syscalls) <= FN_HT_SIZE ? 1 : -1];

static int s_bi_ready;
static u32 s_nbdlls;
static const char *s_bdll_name[MAX_BUILTIN_DLLS];
static i16 s_bdll_ht[BDLL_HT_SIZE];
static u8 s_fn_dll[FN_HT_SIZE];
static i16 s_fn_ht[FN_HT_SIZE];

typedef struct StubProgLog {
    char name[MAX_NAME];
    u64 seen[STUB_LOG_WORDS];
} StubProgLog;

static StubProgLog s_stub_progs[STUB_LOG_MAX_PROGS];
static u32 s_stub_nprogs;
static int s_stub_full_logged;

static u32 fnv1a_exact(const char *s)
{
    u32 h = 2166136261u;
    for (; *s; s++) {
        h ^= (u8)*s;
        h *= 16777619u;
    }
    return h;
}

static u32 fnv1a_lower(const char *s)
{
    u32 h = 2166136261u;
    for (; *s; s++) {
        u8 c = (u8)*s;
        if (c >= 'A' && c <= 'Z') {
            c += 32;
        }

        h ^= c;
        h *= 16777619u;
    }
    return h;
}

static void builtin_index_init(void)
{
    if (s_bi_ready) {
        return;
    }

    for (u32 i = 0; i < BDLL_HT_SIZE; i++) {
        s_bdll_ht[i] = -1;
    }
    for (u32 i = 0; i < FN_HT_SIZE; i++) {
        s_fn_ht[i] = -1;
    }
    u32 g = 0;
    s_nbdlls = 0;
    for (u32 n = 0; n < g_nsyscalls && n < FN_HT_SIZE; n++) {
        if (n == 0 || kstrcmp(g_syscalls[n].dll, g_syscalls[n - 1].dll)) {
            if (n > 0) {
                g++;
            }

            if (g < MAX_BUILTIN_DLLS) {
                s_bdll_name[g] = g_syscalls[n].dll;
                s_nbdlls = g + 1;
                u32 slot = fnv1a_lower(g_syscalls[n].dll) & (BDLL_HT_SIZE - 1);
                while (s_bdll_ht[slot] >= 0) {
                    slot = (slot + 1) & (BDLL_HT_SIZE - 1);
                }
                s_bdll_ht[slot] = (i16)g;
            }
        }

        s_fn_dll[n] = (u8)g;
        u32 fslot = fnv1a_exact(g_syscalls[n].name) & (FN_HT_SIZE - 1);
        while (s_fn_ht[fslot] >= 0) {
            fslot = (fslot + 1) & (FN_HT_SIZE - 1);
        }
        s_fn_ht[fslot] = (i16)n;
    }
    s_bi_ready = 1;
}

void win32_log_stub(u32 nr)
{
    if (nr >= g_nsyscalls || nr >= FN_HT_SIZE || !g_syscalls[nr].is_stub) {
        return;
    }

    Process *p = g_proc;
    if (!p) {
        return;
    }

    if (p->stub_prog_slot == STUB_SLOT_NONE) {
        const char *pname = p->name[0] ? p->name : "?";
        u32 found = STUB_SLOT_NONE;
        for (u32 i = 0; i < s_stub_nprogs; i++) {
            if (!kstricmp(s_stub_progs[i].name, pname)) {
                found = i + 1u;
                break;
            }
        }

        if (found == STUB_SLOT_NONE) {
            if (s_stub_nprogs < STUB_LOG_MAX_PROGS) {
                u32 ni = s_stub_nprogs++;
                kstrlcpy(s_stub_progs[ni].name, pname, sizeof s_stub_progs[ni].name);
                memset(s_stub_progs[ni].seen, 0, sizeof s_stub_progs[ni].seen);
                found = ni + 1u;
            } else {
                p->stub_prog_slot = STUB_SLOT_FULL;

                if (!s_stub_full_logged) {
                    s_stub_full_logged = 1;
                    char fbuf[96];

                    int fn = ksnprintf(
                        fbuf, sizeof fbuf,
                        "stub: program table full (%u); further new programs not logged\n",
                        STUB_LOG_MAX_PROGS);
                    if (fn > 0) {
                        dmesg_log_line(fbuf, (usize)fn);
                    }
                }

                return;
            }
        }

        p->stub_prog_slot = (u16)found;
    }

    if (p->stub_prog_slot == STUB_SLOT_FULL) {
        return;
    }

    u32 idx = (u32)p->stub_prog_slot - 1u;

    u64 mask = 1ull << (nr & 63u);
    if (s_stub_progs[idx].seen[nr >> 6] & mask) {
        return;
    }

    s_stub_progs[idx].seen[nr >> 6] |= mask;
    char buf[192];

    int n = ksnprintf(buf, sizeof buf, "stub: %s: %s!%s\n", s_stub_progs[idx].name,
                      g_syscalls[nr].dll, g_syscalls[nr].name);
    if (n > 0) {
        dmesg_log_line(buf, (usize)n);
    }
}

void win32_dump_stubs(void)
{
    u32 total = 0;
    char buf[192];
    for (u32 i = 0; i < s_stub_nprogs; i++) {
        for (u32 w = 0; w < STUB_LOG_WORDS; w++) {
            u64 bits = s_stub_progs[i].seen[w];
            while (bits) {
                u32 bit = 0;
                while (!(bits & (1ull << bit))) {
                    bit++;
                }
                bits &= ~(1ull << bit);

                u32 nr = (w << 6) + bit;
                if (nr < g_nsyscalls) {
                    int n = ksnprintf(buf, sizeof buf, "stub: %s: %s!%s\n", s_stub_progs[i].name,
                                      g_syscalls[nr].dll, g_syscalls[nr].name);
                    if (n > 0) {
                        con_write(buf, (usize)n);
                    }

                    total++;

                    if ((total & 7u) == 0) {
                        sched_yield();
                    }
                }
            }
        }
    }

    if (s_stub_full_logged) {
        int n = ksnprintf(buf, sizeof buf,
                          "stub: program table full (%u); further new programs not logged\n",
                          STUB_LOG_MAX_PROGS);
        if (n > 0) {
            con_write(buf, (usize)n);
        }
    } else if (!total) {
        static const char none[] = "  no stub calls recorded\n";
        con_write(none, sizeof none - 1);
    }
}

int builtin_handle(u64 h, const char **name)
{
    if (h < MODH_BASE || ((h - MODH_BASE) & 0xFFFF)) {
        return -1;
    }

    builtin_index_init();

    u64 want = (h - MODH_BASE) >> 16;
    if (want < s_nbdlls) {
        if (name) {
            *name = s_bdll_name[want];
        }

        return (int)want;
    }

    return -1;
}

int builtin_dll(const char *name)
{
    builtin_index_init();
    name = pe_dll_alias(name);
    u32 slot = fnv1a_lower(name) & (BDLL_HT_SIZE - 1);
    for (u32 probe = 0; probe < BDLL_HT_SIZE; probe++) {
        i16 g = s_bdll_ht[slot];
        if (g < 0) {
            return -1;
        }

        if (!kstricmp(s_bdll_name[g], name)) {
            return (int)g;
        }

        slot = (slot + 1) & (BDLL_HT_SIZE - 1);
    }
    return -1;
}

u64 builtin_fn(int dll, const char *fn)
{
    builtin_index_init();
    u32 slot = fnv1a_exact(fn) & (FN_HT_SIZE - 1);
    for (u32 probe = 0; probe < FN_HT_SIZE; probe++) {
        i16 idx = s_fn_ht[slot];
        if (idx < 0) {
            return 0;
        }

        if ((dll < 0 || (int)s_fn_dll[idx] == dll) && !kstrcmp(g_syscalls[idx].name, fn)) {
            return SYS_THUNK((u32)idx);
        }

        slot = (slot + 1) & (FN_HT_SIZE - 1);
    }
    return 0;
}

/* ----------------------------------------------------------- dispatch */

/* args[0..11] are the arguments; the stub's frame continues with the user
   RFLAGS, RIP and RSP at args[13..15]. */
u64 syscall_dispatch(u64 nr, u64 *args)
{
    Thread *t = g_thread;
    u32 x, y;
    t->user_rsp = args[15];
    t->user_rip = args[14];

    if (nr < g_nsyscalls) {
        if (g_syscalls[nr].is_stub) {
            win32_log_stub((u32)nr);
        }

        PerfCall pc;
        pc.t0 = 0;

        if (g_perf_on) {
            perf_sys_enter(&pc, t, nr);
        }

        t->fill_len = 0;
        u64 r = g_syscalls[nr].fn(args);
        /* It met a file-view page not read yet (vm_user_ok does not block):
           read it, then run the call again from the start. */
        for (int i = 0; i < 8 && t->fill_len && vm_fill_pending(); i++) {
            r = g_syscalls[nr].fn(args);
        }

        if (g_proc) {
            u32 slot = g_proc->sys_trace_pos++ & (SYS_TRACE_CAP - 1);
            SysTraceEnt *se = &g_proc->sys_trace[slot];
            se->id = (u16)nr;
            se->err = (t->teb && w32_uok(t->teb + TEB_LAST_ERROR, 4, 0))
                          ? *(const u32 *)(t->teb + TEB_LAST_ERROR)
                          : 0;
            se->a0 = args[0];
            se->a1 = args[1];
            se->ret = r;
        }

        if (pc.t0) {
            perf_sys_leave(&pc, t, nr);
        }

        sched_preempt(); /* e.g. the window manager, woken by what we drew */
        proc_check_kill();
        return r;
    }

    if (nr == SYS_CBRET && t->cb_ctx) {
        cb_resume(t->cb_ctx, args[0]);
    }

    if (nr == SYS_THREAD_ATTACH) {
        proc_tls_attach();
        return 0;
    }

    con_set_attr(FOREGROUND_RED | FOREGROUND_INTENSITY);
    con_get_cursor(&x, &y);

    if (x) {
        con_putc('\n');
    }

    if (nr >= SYS_UNIMPL_BASE && nr - SYS_UNIMPL_BASE < g_nunimpl) {
        const Unimpl *u = &g_unimpl[nr - SYS_UNIMPL_BASE];
        proc_diag_record_unimpl(u->dll, u->fn, args);
        kprintf("*** %s: called unimplemented API %s!%s\n", g_proc_name, u->dll, u->fn);
        proc_exit(STATUS_ENTRYPOINT_NOT_FOUND);
    }

    kprintf("*** %s: invalid system call 0x%llX\n", g_proc_name, nr);
    proc_exit(STATUS_INVALID_SYSTEM_SERVICE);
}

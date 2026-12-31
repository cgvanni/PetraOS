/* win32_int.h -- shared by the files win32_*.c.
 */
/* the Win32 API surface (built-in kernel32.dll and user32.dll).
   Every API is `static u64 Name(u64 *a)` where a[i] is the raw 64-bit slot of
   argument i: 32-bit arguments are truncated explicitly ((u32)a[i]) and BOOL /
   DWORD results live in the low 32 bits. Every user pointer is checked with
   vm_user_ok() before the kernel reads or writes through it; on a bad pointer
   the call fails with ERROR_NOACCESS. Only one CPU runs kernel code at a
   time (BKL) and the kernel is not preemptible, so a validated range stays
   valid until the call blocks or calls back into user code (another thread
   of the process may unmap it meanwhile). */
#pragma once
#include "sync.h"
#include "gui.h"
#include "file32.h"
#include "handles.h"
#include "amdgpu.h"
#include "gpudev.h"
#include "net.h"

/* Local handle ranges in the free gap 0x900..0xFFF (handles.h: H_FIND0..SYNC_HANDLE0). */
#define H_REG0  0x900ull
#define H_PCON0 0xB00ull /* ConPTY HPCON handles (16 slots: 0xB00..0xB3C) */

#define MAX_STR 0x7FFFFFFEull /* cap for unbounded user strings    */

#define WRITE_ACCESS \
    (GENERIC_WRITE | GENERIC_ALL | 0x10000u /*DELETE*/ | 0x6u /*WRITE/APPEND_DATA*/)

/* Lives in the Process (pe.h: W32State); the array sizes there match
   MAX_OPEN, MAX_FIND and MAX_PATH. g_regions are the regions handed out by
   VirtualAlloc, so VirtualFree can release them (and nothing else: images,
   heap, stack and thunks are never in that table). The table is one block
   of kernel pages that doubles when it is full, from REGIONS_FIRST up to
   MAX_REGIONS entries of 18 bytes (4.5 MB at the most). */
#define REGIONS_FIRST 1024u
#define MAX_REGIONS   262144u
#define g_heap_top    (g_proc->w.heap_top)
#define g_heap_end    (g_proc->w.heap_end)
#define g_heap_free   (g_proc->w.heap_free)
#define g_valloc_next (g_proc->w.valloc_next)
#define g_mode_in     (g_proc->w.mode_in)
#define g_mode_out    (g_proc->w.mode_out)
#define g_cp_in       (g_proc->w.cp_in)
#define g_cp_out      (g_proc->w.cp_out)
#define g_nregions    (g_proc->w.nregions)
#define g_region_cap  (g_proc->w.region_cap)
#define g_region_prot (g_proc->w.region_prot)

#define MAX_SNAPS 4

typedef struct ProcSnap {
    int used, idx, count;
    u32 mod_idx;
    struct Process *owner;
    struct {
        u32 pid, parent, threads;
        char name[MAX_NAME];
    } e[MAX_PROCS];
} ProcSnap;

/* Auxiliary per-process VAD metadata (PAGE_NOACCESS / PAGE_GUARD overrides,
   error mode) kept here so pe.h stays unchanged. */
#define MAX_PROT_OV 64

typedef struct VadAux {
    struct Process *owner;
    int va_freed;
    u32 err_mode;
    struct {
        u64 lo, hi;
        u32 prot;
    } ov[MAX_PROT_OV];
    u32 nov;
} VadAux;

typedef struct SspiCache {
    struct Process *owner;
    u64 tbl_w;
    u64 tbl_a;
} SspiCache;

#define DECL(f) u64 f(u64 *a);

/* A function in the form the system call table needs; a[i] is argument i. */
#define W32API(n) u64 n(u64 *a);

/* win32_process.c */
extern ProcSnap s_snaps[MAX_SNAPS];
void uwrite_chars(u64 dst, const char *src, u64 n, int wide);
i64 copy_out_trunc(u64 dst, u32 cap, const char *src, int wide);
u64 copy_out_str(u64 dst, u32 cap, const char *src, int wide, int incl_nul);
i64 ulen(u64 p, int wide, u64 max);
i64 ucopy(u64 p, int wide, char *buf, u64 cap);
int uname(u64 p, int wide, char *buf);
char *env_find(const char *name, const char **val);
void win32_ensure_dir(const char *path);
const char *win32_csidl_path(u32 csidl);
const char *win32_known_folder_path(const u8 guid[16]);
void win32_temp_path(char *out, usize cap);
W32API(ExitProcess)
W32API(OpenProcess)
W32API(TerminateProcess)
W32API(CreateToolhelp32Snapshot) W32API(Process32First) W32API(Process32Next)
    W32API(Process32FirstW) W32API(Process32NextW) W32API(Module32First) W32API(Module32Next)
        W32API(Module32FirstW) W32API(Module32NextW) W32API(GetExitCodeProcess) W32API(DebugBreak)
            W32API(GetCommandLineA) W32API(GetCommandLineW) W32API(GetStartupInfoW)
                W32API(GetStartupInfoA) W32API(CreateProcessA) W32API(CreateProcessW)
                    W32API(EncodePointer) W32API(DecodePointer) W32API(GetEnvironmentVariableA)
                        W32API(GetEnvironmentVariableW) W32API(SetEnvironmentVariableA)
                            W32API(SetEnvironmentVariableW) W32API(GetEnvironmentStringsA)
                                W32API(GetEnvironmentStringsW) W32API(FreeEnvironmentStringsA)
                                    W32API(FreeEnvironmentStringsW) W32API(OutputDebugStringA)
                                        W32API(OutputDebugStringW) W32API(GetProcessAffinityMask)
                                            W32API(IsDebuggerPresent)
                                                W32API(IsProcessorFeaturePresent)
                                                    W32API(GetEnabledXStateFeatures)
                                                        W32API(GetCurrentProcessorNumber)
                                                            W32API(GetSystemInfo)
                                                                W32API(SetUnhandledExceptionFilter)
                                                                    W32API(UnhandledExceptionFilter)

    /* win32_console.c */
    W32API(GetStdHandle) W32API(SetStdHandle) W32API(ReadFile) W32API(ReadConsoleA)
        W32API(ReadConsoleW) W32API(WriteConsoleA) W32API(WriteConsoleW) W32API(WriteFile)
            W32API(GetConsoleMode) W32API(SetConsoleMode) W32API(GetConsoleCP)
                W32API(GetConsoleOutputCP) W32API(SetConsoleCP) W32API(SetConsoleOutputCP)
                    W32API(SetConsoleTitleA) W32API(SetConsoleTitleW) W32API(SetConsoleCtrlHandler)
                        W32API(SetConsoleTextAttribute) W32API(GetConsoleScreenBufferInfo)
                            W32API(SetConsoleCursorPosition) W32API(GetFileType)
                                W32API(FlushFileBuffers) W32API(CloseHandle) W32API(DuplicateHandle)

    /* win32_module.c */
    u64 get_mod_filename(u64 *a, int wide);
W32API(GetModuleHandleA)
W32API(GetModuleHandleW)
W32API(LoadLibraryA)
W32API(LoadLibraryW) W32API(LoadLibraryExA) W32API(LoadLibraryExW) W32API(FreeLibrary)
    W32API(DelayLoadFailureHook) W32API(ResolveDelayLoadedAPI) W32API(FindResourceA)
        W32API(FindResourceW) W32API(FindResourceExA) W32API(FindResourceExW) W32API(LoadResource)
            W32API(LockResource) W32API(SizeofResource) W32API(FreeResource)
                W32API(EnumResourceLanguagesA) W32API(EnumResourceLanguagesW)
                    W32API(GetModuleHandleExA) W32API(GetModuleHandleExW) W32API(GetModuleFileNameA)
                        W32API(GetModuleFileNameW) W32API(GetProcAddress)

    /* win32_memory.c */
    extern VadAux s_vad[MAX_PROCS];
u64 heap_alloc(u64 size, u32 flags);
int heap_block(u64 p, u64 *total_out, u64 *req_out, u64 *pf_out);
VadAux *vad_get(void);
W32API(HeapCreate)
W32API(HeapDestroy)
W32API(HeapValidate)
W32API(HeapCompact) W32API(LocalFree) W32API(HeapAlloc) W32API(HeapFree) W32API(HeapReAlloc)
    W32API(VirtualAlloc) W32API(VirtualFree) W32API(GlobalMemoryStatusEx) W32API(GlobalMemoryStatus)
        W32API(VirtualAllocEx) W32API(VirtualFreeEx) W32API(VirtualProtect) W32API(VirtualProtectEx)
            W32API(VirtualQuery)

    /* win32_time.c */
    u64 win32_filetime_now(void);
u64 _PetraQueryTime(u64 *a);
u64 _PetraTick64(u64 *a);
u64 GetTickCount64(u64 *a);
u64 Sleep(u64 *a);
u64 GetLocalTime(u64 *a);
u64 GetSystemTimes(u64 *a);
u64 GetSystemTimeAdjustment(u64 *a);
u64 GetProcessHeaps(u64 *a);
u64 SetProcessShutdownParameters(u64 *a);
u64 SetProcessDEPPolicy(u64 *a);
u64 GetProcessDEPPolicy(u64 *a);

/* win32_string.c */
W32API(lstrlenA)
W32API(lstrcpyA)
W32API(lstrcpynA)
W32API(lstrcmpA) W32API(lstrcmpiA) W32API(lstrlenW) W32API(lstrcpynW) W32API(lstrcpyW)
    W32API(lstrcatA) W32API(lstrcatW) W32API(lstrcmpW) W32API(lstrcmpiW) W32API(FormatMessageA)
        W32API(FormatMessageW) W32API(SetThreadErrorMode) W32API(SetThreadStackGuarantee)
            W32API(GetProcessTimes) W32API(GetProcessIoCounters) W32API(K32GetPerformanceInfo)
                W32API(ReadProcessMemory) W32API(VirtualQueryEx)
                    W32API(GetLogicalProcessorInformation) W32API(GetLogicalProcessorInformationEx)
                        W32API(wsprintfA) W32API(wvsprintfA)

    /* win32_registry.c */
    int reg_walk(int base, const char *sub, int create, int *created_out);
int reg_resolve_hkey(u64 h);
u64 reg_create_key(u64 *a, int wide);
u64 reg_set_val(u64 *a, int wide);
u64 reg_del_key(u64 *a, int wide);
W32API(RegOpenKeyExA)
W32API(RegOpenKeyExW)
W32API(RegCreateKeyExA)
W32API(RegQueryValueExA) W32API(RegQueryValueExW) W32API(RegSetValueExA) W32API(RegGetValueA)
    W32API(RegGetValueW) W32API(RegDeleteValueA) W32API(RegDeleteValueW) W32API(RegDeleteKeyA)
        W32API(RegEnumKeyExA) W32API(RegEnumKeyA) W32API(RegEnumKeyExW) W32API(RegEnumValueA)
            W32API(RegEnumValueW) W32API(RegQueryInfoKeyA) W32API(RegQueryInfoKeyW)
                W32API(RegCloseKey)

    /* win32_table.c */
    void win32_log_stub(u32 nr);

/* win32_iocp.c */
void iocp_proc_exit(struct Process *p);
int iocp_close(u64 h);
int iocp_post_proc(struct Process *p, u64 port, u32 bytes, u64 key, u64 ov);
int iocp_post(u64 port, u32 bytes, u64 key, u64 ov);
int prng_fill(u64 dst, u64 len);
W32API(CreateIoCompletionPort)
W32API(PostQueuedCompletionStatus)
W32API(GetQueuedCompletionStatus)
W32API(GetQueuedCompletionStatusEx) W32API(CryptGenRandom) W32API(GetSystemDirectoryA) W32API(
    GetSystemDirectoryW) W32API(GetWindowsDirectoryA) W32API(GetWindowsDirectoryW) W32API(GetSystemWow64DirectoryA)
    W32API(GetSystemWow64DirectoryW) W32API(IsWow64Process) W32API(GetConsoleWindow) W32API(
        FlushInstructionCache) W32API(GetLargePageMinimum) W32API(SetProcessAffinityMask) W32API(CreateJobObjectW)
        W32API(AssignProcessToJobObject) W32API(SetInformationJobObject) W32API(HeapQueryInformation) W32API(
            HeapWalk) W32API(K32EnumProcessModulesEx) W32API(ExpandEnvironmentStringsA) W32API(ExpandEnvironmentStringsW)
            W32API(ProcessPrng) W32API(BCryptGenRandom) W32API(CommandLineToArgvW) W32API(DragQueryFileW) W32API(
                DragFinish) W32API(SHGetKnownFolderPath) W32API(stub_cr_none) W32API(CM_Get_Device_ID_List_SizeW)
                W32API(CM_Get_Device_ID_ListW) W32API(QueryInformationJobObject) W32API(
                    TerminateJobObject) W32API(K32GetModuleInformation) W32API(K32GetMappedFileNameW)
                    W32API(K32QueryWorkingSetEx) W32API(DiscardVirtualMemory) W32API(PrefetchVirtualMemory) W32API(
                        GetProcessHandleCount) W32API(SetProcessMitigationPolicy) W32API(GetThreadPriorityBoost)
                        W32API(SetThreadPriorityBoost) W32API(SetThreadInformation) W32API(
                            QueryThreadCycleTime) W32API(Wow64GetThreadContext) W32API(GetProductInfo)
                            W32API(SetDefaultDllDirectories) W32API(GetConsoleDisplayMode) W32API(
                                GetFirmwareType) W32API(GetSystemPowerStatus) W32API(ProcessIdToSessionId)
                                W32API(QueryProcessCycleTime) W32API(GetProcessInformation) W32API(
                                    SetProcessInformation) W32API(GetNamedPipeClientProcessId) W32API(GetNamedPipeServerProcessId)
                                    W32API(GetPackagePathByFullName) W32API(GetPackagesByPackageFamily) W32API(
                                        GetPrivateProfileStringW) W32API(WritePrivateProfileStringW) W32API(K32GetModuleFileNameExA)
                                        W32API(QueryFullProcessImageNameA) W32API(QueryDosDeviceW) W32API(
                                            PowerCreateRequest) W32API(PowerSetRequest) W32API(PowerClearRequest)
                                            W32API(SetFileCompletionNotificationModes) W32API(ReadDirectoryChangesW) W32API(
                                                ResolveLocaleName) W32API(GetDateFormatEx) W32API(GetTimeFormatEx)
                                                W32API(GetNumberFormatEx) W32API(GetCurrencyFormatEx) W32API(CryptProtectData) W32API(
                                                    CryptUnprotectData) W32API(CryptProtectMemory) W32API(CryptUnprotectMemory)
                                                    W32API(CertVerifyTimeValidity) W32API(RasEnumConnectionsW) W32API(
                                                        stub_ras_err) W32API(DWriteCreateFactory) W32API(CompareObjectHandles)
                                                        W32API(QueryInterruptTimePrecise) W32API(
                                                            RegisterGPNotification) W32API(UnregisterGPNotification)
                                                            W32API(EnterCriticalPolicySection) W32API(
                                                                LeaveCriticalPolicySection) W32API(GetProfileType)
                                                                W32API(NetGetJoinInformation) W32API(
                                                                    NetGetAadJoinInformation) W32API(PowerDeterminePlatformRoleEx)
                                                                    W32API(GetScaleFactorForMonitor) W32API(
                                                                        PathFindFileNameW) W32API(PathFindExtensionW)
                                                                        W32API(PathRemoveExtensionW) W32API(
                                                                            PathMatchSpecW) W32API(BCryptOpenAlgorithmProvider)
                                                                            W32API(BCryptCloseAlgorithmProvider) W32API(
                                                                                StringFromCLSID) W32API(SendMessageTimeoutW)
                                                                                W32API(EnumDisplaySettingsW) W32API(
                                                                                    GetWindowDC) W32API(GetThreadDesktop)
                                                                                    W32API(OpenInputDesktop) W32API(
                                                                                        GetGuiResources)
                                                                                        W32API(
                                                                                            GetClipboardSequenceNumber)
                                                                                            W32API(
                                                                                                GetObjectType)
                                                                                                W32API(
                                                                                                    stub_nt_notsup)
                                                                                                    W32API(
                                                                                                        stub_nte_notsup)
                                                                                                        W32API(
                                                                                                            stub_esent_err)

    /* win32_system.c */
    W32API(DisableThreadLibraryCalls) W32API(CheckRemoteDebuggerPresent) W32API(
        SetErrorMode) W32API(GetErrorMode) W32API(SetHandleInformation) W32API(GetProcessId)
        W32API(FlushProcessWriteBuffers) W32API(GetNumaHighestNodeNumber) W32API(
            WTSGetActiveConsoleSessionId) W32API(VirtualLock) W32API(VirtualUnlock)
            W32API(GetProcessWorkingSetSize) W32API(SetProcessWorkingSetSize) W32API(
                GetThreadTimes) W32API(TerminateThread) W32API(RtlCaptureStackBackTrace)
                W32API(GetProcessMitigationPolicy) W32API(RegisterApplicationRestart) W32API(
                    OpenSemaphoreW) W32API(FindNLSString) W32API(FoldStringW)
                    W32API(RegCreateKeyW) W32API(RegDeleteKeyExW) W32API(RegSetKeyValueW) W32API(
                        GetDpiForMonitor) W32API(CoWaitForMultipleHandles) W32API(VariantInit)
W32API(VariantClear) W32API(VariantCopy) W32API(ConvertDefaultLocale) W32API(GlobalFlags)
W32API(GlobalHandle) W32API(PathStripToRootW) W32API(PathIsUNCW)
                        W32API(GetVersion) W32API(GetVersionExA) W32API(GetVersionExW) W32API(
                            GetUserDefaultLangID) W32API(GetUserGeoID) W32API(GetGeoInfoW)
                            W32API(GetUserPreferredUILanguages)
                                W32API(GetCurrencyFormatW) W32API(TzSpecificLocalTimeToSystemTime)
                                    W32API(GetLongPathNameW) W32API(GetVolumeInformationA)
                                        W32API(GetVolumeInformationW)
                                            W32API(GetVolumeInformationByHandleW)
                                                W32API(RaiseFailFastException)
                                                    W32API(GetVolumeNameForVolumeMountPointW)
                                                        W32API(GetVolumePathNamesForVolumeNameW)
                                                            W32API(OpenFileMappingW)
                                                                W32API(CreateHardLinkW)
                                                                    W32API(CreateSymbolicLinkW) u64
    win32_get_overlapped_result_w64(u64 h, u64 ov32_va, u64 pn_va, int wait);
W32API(DeviceIoControl)
W32API(CancelIo)
W32API(CancelIoEx)
W32API(GetOverlappedResult) W32API(ReadFileEx) W32API(WriteFileEx) W32API(FindFirstChangeNotificationW) W32API(
    FindNextChangeNotification) W32API(FindCloseChangeNotification) W32API(stub_k32_null) W32API(stub_k32_true)
    W32API(stub_k32_handle) W32API(SignalObjectAndWait) W32API(SystemFunction036) W32API(
        stub_reg_notfound) W32API(SysAllocString) W32API(StringFromGUID2) W32API(CoGetApartmentType)
        W32API(DwmIsCompositionEnabled) W32API(GetUserProfileDirectoryW) W32API(WindowsCreateString) W32API(
            WindowsCreateStringReference) W32API(WindowsDeleteString) W32API(WindowsGetStringLen)
            W32API(WindowsGetStringRawBuffer) W32API(WindowsIsStringEmpty) W32API(ws2_htons) W32API(
                ws2_htonl) W32API(HeapSetInformation) W32API(SetThreadUILanguage) W32API(GetThreadUILanguage)
                W32API(GetUserDefaultUILanguage) W32API(GetSystemDefaultUILanguage) W32API(
                    SetThreadPreferredUILanguages) W32API(GetThreadPreferredUILanguages) W32API(GetThreadLocale)
                    W32API(SetThreadLocale) W32API(ApiSetQueryApiSetPresence) W32API(IsDBCSLeadByte) W32API(
                        IsDBCSLeadByteEx) W32API(SetFileApisToOEM) W32API(SetFileApisToANSI)
                        W32API(GetTempPath2A) W32API(GetTempPath2W) W32API(GetShortPathNameA) W32API(
                            GetShortPathNameW) W32API(GetLogicalDriveStringsA) W32API(GetComputerNameA)
                            W32API(GetComputerNameW) W32API(GetComputerNameExA) W32API(
                                GetComputerNameExW) W32API(IdnToAscii) W32API(IdnToUnicode) W32API(MulDiv)
                                W32API(FreeConsole) W32API(AllocConsole) W32API(AttachConsole) W32API(
                                    InitializeProcThreadAttributeList) W32API(UpdateProcThreadAttribute)
                                    W32API(DeleteProcThreadAttributeList) W32API(
                                        stub_invalid_func) W32API(stub_not_supported) W32API(timeGetTime)
                                        W32API(timeGetDevCaps) W32API(GetProcessGroupAffinity) W32API(
                                            GetThreadGroupAffinity) W32API(SetThreadGroupAffinity)
                                            W32API(GetActiveProcessorCount) W32API(
                                                GetActiveProcessorGroupCount) W32API(GetMaximumProcessorCount)
                                                W32API(GetMaximumProcessorGroupCount) W32API(
                                                    GetCurrentProcessorNumberEx)
                                                    W32API(GetNumaNodeProcessorMask) W32API(
                                                        GetThemeSysColor) W32API(GlobalAddAtomA)
                                                        W32API(GlobalAddAtomW) W32API(
                                                            GlobalFindAtomA) W32API(GlobalFindAtomW)
                                                            W32API(GlobalDeleteAtom) W32API(
                                                                GlobalGetAtomNameA)
                                                                W32API(GlobalGetAtomNameW) W32API(
                                                                    AddAtomA) W32API(AddAtomW)
                                                                    W32API(FindAtomA) W32API(
                                                                        FindAtomW) W32API(DeleteAtom)
                                                                        W32API(GetAtomNameA) W32API(
                                                                            GetAtomNameW)
                                                                            W32API(DirectInput8Create) W32API(
                                                                                QueryFullProcessImageNameW)
                                                                                W32API(
                                                                                    BuildExplicitAccessWithNameW)
                                                                                    W32API(
                                                                                        RegDeleteTreeW)

    /* win32_support.c */
    extern SspiCache s_sspi[MAX_PROCS];
W32API(OpenProcessToken)
W32API(GetTokenInformation)
W32API(IsValidSid)
W32API(GetLengthSid) W32API(CopySid) W32API(GetSidSubAuthorityCount) W32API(GetSidSubAuthority)
    W32API(LookupPrivilegeValueW) W32API(AdjustTokenPrivileges) W32API(CryptAcquireContextW)
        W32API(CryptReleaseContext) W32API(CredDeleteW) W32API(stub_s_ok) W32API(stub_e_notimpl)
            W32API(stub_e_notfound) W32API(stub_zero) W32API(stub_unimpl_fail) W32API(stub_one)
                W32API(stub_inv_h) W32API(mm_qi) W32API(mm_enum_endpoints) W32API(mm_get_default)
                    W32API(mm_coll_count)
                        W32API(CoCreateInstance) int win32_co_create_audio(const u8 clsid[16],
                                                                           u64 ppv, u64 *out_hr);
int win32_co_create_xaudio2(const u8 clsid[16], u64 ppv, u64 *out_hr);
void win32_audio_proc_exit(Process *p);
void win32_dinput_proc_exit(Process *p);
W32API(di_qi)
W32API(di_addref)
W32API(di_release)
W32API(di_ok) W32API(di_create_effect) W32API(di_create_device) W32API(di_get_caps) W32API(
    di_get_device_state) W32API(di_get_device_data) W32API(xa_ok) W32API(xa_qi) W32API(xa_addref)
    W32API(xa_release) W32API(xa_get_dev_count) W32API(xa_get_dev_details) W32API(xa_initialize) W32API(
        xa_create_mastering) W32API(xa_create_submix) W32API(xa_create_source) W32API(xa_get_perf)
        W32API(xa_get_voice_details) W32API(xa_set_volume) W32API(xa_get_volume) W32API(xa_destroy_voice) W32API(
            xa_start) W32API(xa_stop) W32API(xa_submit_buffer) W32API(xa_flush_buffers) W32API(xa_get_state)
            W32API(xa_set_freq) W32API(xa_get_freq) W32API(aud_qi) W32API(aud_addref) W32API(aud_release) W32API(
                aud_enum_endpoints) W32API(aud_get_default) W32API(aud_get_device) W32API(aud_coll_count)
                W32API(aud_coll_item) W32API(aud_dev_activate) W32API(aud_dev_open_props) W32API(
                    aud_dev_get_id) W32API(aud_dev_get_state) W32API(aud_endpt_get_flow) W32API(aud_prop_count)
                    W32API(aud_prop_get) W32API(ac_initialize) W32API(ac_init_shared) W32API(ac_get_buf_size) W32API(
                        ac_get_latency) W32API(ac_get_padding) W32API(ac_is_fmt_supported) W32API(ac_get_mix_format)
                        W32API(ac_get_period) W32API(ac_start) W32API(ac_stop) W32API(
                            ac_reset) W32API(ac_set_event) W32API(ac_is_offload_capable) W32API(ac_get_buf_limits)
                            W32API(ac_get_shared_period) W32API(ac_get_cur_shared_period) W32API(
                                ac_get_service) W32API(arc_get_buffer) W32API(arc_release_buffer)
                                W32API(clk_get_freq) W32API(clk_get_pos) W32API(clk_get_char) W32API(
                                    aud_ch_count) W32API(aud_get_vol_f) W32API(aud_get_ch_vol)
                                    W32API(aud_get_all_vols) W32API(aud_set_mute) W32API(aud_get_mute) W32API(
                                        aud_hw_support) W32API(waveOutGetNumDevs) W32API(waveOutGetDevCapsA)
                                        W32API(waveOutGetDevCapsW) W32API(waveOutOpen) W32API(waveOutClose) W32API(waveOutPrepareHeader) W32API(waveOutUnprepareHeader) W32API(waveOutWrite) W32API(waveOutPause) W32API(waveOutRestart) W32API(waveOutReset) W32API(waveOutGetPosition) W32API(waveOutSetVolume) W32API(waveOutGetVolume) W32API(waveOutMessage) W32API(PetraAudioQuery) W32API(PetraAudioControl) W32API(PetraEnumDevices) W32API(PetraDisplayQuery) W32API(PetraDisplaySetMode) W32API(PetraConfigReload) W32API(PetraWifiQuery) W32API(PetraWifiControl) W32API(CoTaskMemAlloc) W32API(CoTaskMemFree) W32API(CoIncrementMTAUsage) W32API(CoCreateFreeThreadedMarshaler) W32API(CLRCreateInstance) W32API(RoGetActivationFactory) W32API(SysAllocStringLen) W32API(SysStringLen) W32API(SysFreeString) W32API(GetErrorInfo) W32API(GetProcessMemoryInfo) W32API(GetModuleFileNameExW) W32API(CallNtPowerInformation) W32API(
                                            stub_pdh_err) W32API(UiaGetReservedValue) W32API(MultiByteToWideChar) W32API(WideCharToMultiByte)
                                            W32API(InitSecurityInterfaceW) W32API(InitSecurityInterfaceA) W32API(
                                                GetUserNameExW) W32API(GetUserNameExA) W32API(sec_unsupported) W32API(EnumerateSecurityPackagesW)
                                                W32API(FreeContextBuffer) W32API(stub_ldap_down) W32API(ldap_err2stringW) W32API(LdapMapErrorToWin32) W32API(
                                                    stub_neg1) W32API(stub_clr_none) W32API(IsTextUnicode)
                                                    W32API(GetUserNameA) W32API(GetUserNameW) W32API(EqualSid) W32API(
                                                        GetSidIdentifierAuthority) W32API(CheckTokenMembership) W32API(ConvertSidToStringSidA)
                                                        W32API(ConvertSidToStringSidW) W32API(ConvertStringSidToSidW) W32API(
                                                            AllocateAndInitializeSid) W32API(FreeSid) W32API(OpenThreadToken)
                                                            W32API(EventRegister) W32API(stub_access_denied) W32API(
                                                                stub_inv_handle) W32API(stub_err_unimpl)
                                                                W32API(stub_nte_bad_algid) W32API(
                                                                    SHGetFolderPathA) W32API(SHGetFolderPathW) W32API(SHGetSpecialFolderPathW)
                                                                    W32API(SHQueryUserNotificationState) W32API(
                                                                        stub_mmsys_nodriver) W32API(stub_trust_nosig)
                                                                        W32API(stub_iphlp_notsup) W32API(
                                                                            RegisterTraceGuidsW) W32API(GetHandleInformation)
                                                                            W32API(GetPriorityClass) W32API(SetThreadExecutionState) W32API(
                                                                                CancelSynchronousIo) W32API(WriteProcessMemory)
                                                                                W32API(stub_err_not_supported) W32API(
                                                                                    stub_e_invalidarg) W32API(stub_reg_access_denied)
                                                                                    W32API(imalloc_qi) W32API(
                                                                                        imalloc_alloc) W32API(imalloc_realloc)
                                                                                        W32API(imalloc_free) W32API(imalloc_getsize) W32API(
                                                                                            SHGetMalloc) W32API(CoGetMalloc)
                                                                                            W32API(SHGetSpecialFolderLocation) W32API(
                                                                                                SHGetFolderLocation)
                                                                                                W32API(SHGetDesktopFolder) W32API(
                                                                                                    sh_parse_display_name)
                                                                                                    W32API(
                                                                                                        sh_enum_objects)
                                                                                                        W32API(
                                                                                                            sh_enum_next)
                                                                                                            W32API(
                                                                                                                sh_enum_skip)
                                                                                                                W32API(
                                                                                                                    sh_enum_reset)

    /* win32_filedlg.c */
    int win32_co_create_filedlg(const u8 clsid[16], u64 riid_va, u64 ppv, u64 *out_hr);
W32API(SHCreateItemFromParsingName)
W32API(si_qi)
W32API(si_parent)
W32API(si_get_display_name) W32API(si_get_attrs) W32API(si_compare) W32API(sia_get_count) W32API(sia_get_item_at) W32API(
    fd_qi) W32API(fd_show) W32API(fd_set_type_idx) W32API(fd_get_type_idx) W32API(fd_advise) W32API(fd_set_opts)
    W32API(fd_get_opts) W32API(fd_set_folder) W32API(fd_get_folder) W32API(fd_set_name) W32API(fd_get_name) W32API(
        fd_set_title) W32API(fd_get_result) W32API(fd_set_def_ext) W32API(fd_get_results) W32API(fd_set_save_as)
        W32API(GetOpenFileNameA) W32API(GetOpenFileNameW) W32API(GetSaveFileNameA) W32API(GetSaveFileNameW) W32API(
            sh_bind_to_object) W32API(sh_compare_ids) W32API(sh_get_attrs) W32API(sh_get_display_name)
            W32API(SHGetPathFromIDListW) W32API(SHGetPathFromIDListA) W32API(SHBrowseForFolderW) W32API(
                SHBrowseForFolderA) W32API(ShellExecuteExW) W32API(FindExecutableW) W32API(LsaNtStatusToWinError) W32API(CreateWellKnownSid)
                W32API(LookupAccountNameW) W32API(AllocateLocallyUniqueId) W32API(CredReadW) W32API(CryptBinaryToStringA) W32API(
                    CryptBinaryToStringW) W32API(CertDuplicateCertificateContext) W32API(UuidCreate)
                    W32API(GdiplusStartup) W32API(GdipAlloc) W32API(GdipFree) W32API(stub_gdip_unimpl) W32API(
                        WinHttpGetIEProxyConfigForCurrentUser) W32API(WinHttpGetDefaultProxyConfiguration)
                        W32API(WinHttpCheckPlatform) W32API(RegNotifyChangeKeyValue) W32API(GetNetworkParams) W32API(
                            GetAdaptersAddresses) W32API(ConvertInterfaceIndexToLuid) W32API(ConvertInterfaceLuidToIndex)
                            W32API(SetupDiGetClassDevsW) W32API(SetupDiCreateDeviceInfoList) W32API(
                                SetupDiEnumDeviceInfo) W32API(SetupDiEnumDeviceInterfaces) W32API(AvSetMmThreadCharacteristicsW)
                                W32API(AvSetMmThreadCharacteristicsA) W32API(AvSetMmMaxThreadCharacteristicsW) W32API(
                                    AvSetMmMaxThreadCharacteristicsA) W32API(AvSetMmThreadPriority) W32API(AvRevertMmThreadCharacteristics)
                                    W32API(GetCurrentPackageFullName) W32API(
                                        GetPackageFamilyName) W32API(SetProcessPriorityBoost) W32API(WerGetFlags) W32API(WerSetFlags)
                                        W32API(GetModuleBaseNameA) W32API(GetModuleBaseNameW) W32API(
                                            UnDecorateSymbolName) W32API(NotifyIpInterfaceChange) W32API(CancelMibChangeNotify2) W32API(CoRegisterClassObject)
                                            W32API(CoResumeClassObjects) W32API(CoRevokeClassObject) W32API(UuidFromStringA) W32API(UuidFromStringW) W32API(
                                                SetCurrentProcessExplicitAppUserModelID) W32API(GetCurrentProcessExplicitAppUserModelID)
                                                W32API(PowerRegisterSuspendResumeNotification) W32API(PowerUnregisterSuspendResumeNotification) W32API(
                                                    SetThreadDescription) W32API(GetThreadDescription)
                                                    W32API(IsProcessInJob) W32API(RegCreateKeyTransactedW) W32API(
                                                        RegOpenKeyTransactedW) W32API(CertDuplicateHandle)
                                                        W32API(CertCompareCertificate) W32API(GetDpiAwarenessContextStub) W32API(
                                                            AreDpiAwarenessContextsEqual) W32API(IsValidDpiAwarenessContext)
                                                            W32API(SetProcessDpiAwarenessContext) W32API(
                                                                CharPrevExA) W32API(PrivilegeCheck)
                                                                W32API(AuthzInitializeResourceManager) W32API(
                                                                    AuthzInitializeContextFrom) W32API(AuthzAccessCheck)
                                                                    W32API(TaskDialogIndirect) W32API(
                                                                        winrt_uis_qi) W32API(winrt_uis_addref)
                                                                        W32API(winrt_uis_release) W32API(
                                                                            winrt_uis_activate) W32API(winrt_uis_get_color)
                                                                            W32API(SetThreadIdealProcessorEx) W32API(
                                                                                winrt_uis_get_bool_true)
                                                                                W32API(winrt_uis_get_bool_false) W32API(
                                                                                    winrt_uis_get_u32_1) W32API(winrt_uis_get_msg_dur)
                                                                                    W32API(winrt_uis_get_caret_blink) W32API(
                                                                                        winrt_uis_get_dblclick) W32API(winrt_uis_get_hover)
                                                                                        W32API(winrt_uis_get_size_32) W32API(
                                                                                            winrt_uis_get_size_17)
                                                                                            W32API(winrt_uis_get_elem_color) W32API(
                                                                                                winrt_uis_get_text_scale)
                                                                                                W32API(
                                                                                                    winrt_uis_add_event)
                                                                                                    W32API(
                                                                                                        SHCreateDirectoryExW)
                                                                                                        W32API(
                                                                                                            SHCreateDirectoryExA)
                                                                                                            W32API(
                                                                                                                SHCreateDirectory)

    /* win32_path.c */
    W32API(PathFileExistsA) W32API(PathFileExistsW) W32API(GetFileVersionInfoSizeA)
        W32API(GetFileVersionInfoSizeW) W32API(GetFileVersionInfoSizeExW)
            W32API(GetFileVersionInfoA) W32API(GetFileVersionInfoW) W32API(GetFileVersionInfoExW)
                W32API(VerQueryValueA) W32API(VerQueryValueW) W32API(SHStrDupW) W32API(StrRetToBufW)

    /* win32_console.c (ConPTY & console control handlers) */
    int w32_proc_is_ancestor(const Process *anc, const Process *desc);
int w32_deliver_ctrl_event(Process *p, u32 ev);
W32API(CreatePseudoConsole)
W32API(ResizePseudoConsole)
W32API(ReleasePseudoConsole) W32API(ClosePseudoConsole) void pcon_proc_exit(struct Process *p);
int pcon_lookup_pipes(struct Process *owner, u64 hpcon, u64 *h_in, u64 *h_out, u64 *pcon_id,
                      u32 *pcon_gen);
int pcon_on_ctrl_c_write(int slot, u32 gen);

/* win32_table.c */
int builtin_handle(u64 h, const char **name);

static inline int uok(u64 p, u64 n, int w)
{
    if (p + n < p) {
        return 0;
    }

    if (IS_WOW64 && n && (p < WOW64_BASE || p >= WOW64_USER_MAX || n > WOW64_USER_MAX - p)) {
        return 0;
    }

    return vm_user_ok(p, n, w);
}

static inline int opt_ok(u64 p, u64 n) { return !p || uok(p, n, 1); } /* optional out param */

static inline int uput(u64 dst, const void *src, u64 n)
{
    if (!uok(dst, n, 1)) {
        return 0;
    }

    memcpy((void *)dst, src, n);
    return 1;
}

static inline void set_err(u32 e) /* the calling thread's TEB */
{
    if (uok(proc_teb() + TEB_LAST_ERROR, 4, 1)) {
        *(u32 *)(proc_teb() + TEB_LAST_ERROR) = e;
    }
}

static inline u64 fail(u32 e)
{
    set_err(e);
    return 0;
}

static inline u64 fail_h(u32 e)
{
    set_err(e);
    return INVALID_HANDLE_VAL;
}

static inline int is_con_out(u64 h) { return h == H_STDOUT || h == H_STDERR; }

static inline int is_con(u64 h) { return h == H_STDIN || is_con_out(h); }

static inline u64 HeapSize(u64 *a)
{
    u64 req;
    return heap_block(a[2], NULL, &req, NULL) ? req : ~0ull;
}

void regions_proc_exit(struct Process *p); /* win32_memory.c: frees the table of regions */

static inline void vad_proc_exit(struct Process *p)
{
    for (int i = 0; i < MAX_PROCS; i++) {
        if (s_vad[i].owner == p) {
            s_vad[i].owner = NULL;
            s_vad[i].nov = 0;
            s_vad[i].va_freed = 0;
            s_vad[i].err_mode = 0;
        }
    }
}

static inline u64 RegCreateKeyExW(u64 *a) { return reg_create_key(a, 1); }

static inline u64 RegSetValueExW(u64 *a) { return reg_set_val(a, 1); }

static inline u64 RegDeleteKeyW(u64 *a) { return reg_del_key(a, 1); }

static inline void heap_free(u64 p)
{
    u64 b[1] = {p};
    LocalFree(b);
}

static inline u64 CoCreateGuid(u64 *a)
{
    if (!prng_fill(a[0], 16)) {
        return E_POINTER;
    }

    return S_OK;
}

static inline void sspi_proc_exit(struct Process *p)
{
    for (int i = 0; i < MAX_PROCS; i++) {
        if (s_sspi[i].owner == p) {
            s_sspi[i].owner = NULL;
            s_sspi[i].tbl_w = s_sspi[i].tbl_a = 0;
        }
    }
}

/* Installer drive service (win32_system.c) */
u64 PetraInstallList(u64 *a);
u64 PetraInstallClaim(u64 *a);
u64 PetraInstallRead(u64 *a);
u64 PetraInstallWrite(u64 *a);
u64 PetraInstallFlush(u64 *a);
u64 PetraInstallRelease(u64 *a);
u64 PetraInstallProbeFw(u64 *a);
u64 PetraInstallPower(u64 *a);
u64 PetraInstallDmesg(u64 *a);

/* A/B Updater drive service (win32_system.c) */
u64 PetraUpdateInfo(u64 *a);
u64 PetraUpdateReadSpare(u64 *a);
u64 PetraUpdateWriteSpare(u64 *a);
u64 PetraUpdateFlushSpare(u64 *a);
u64 PetraUpdateCommit(u64 *a);
u64 PetraUpdateSetState(u64 *a);
u64 PetraUpdateDmesg(u64 *a);

/* COM IFileOperation methods (win32_filedlg.c) */
u64 fo_qi(u64 *a);
u64 fo_addref(u64 *a);
u64 fo_release(u64 *a);
u64 fo_set_flags(u64 *a);
u64 fo_notimpl(u64 *a);
u64 fo_rename_item(u64 *a);
u64 fo_move_item(u64 *a);
u64 fo_copy_item(u64 *a);
u64 fo_delete_item(u64 *a);
u64 fo_perform(u64 *a);
u64 fo_get_aborted(u64 *a);

#define WIN32_SHELL_COM_LIST(X, XS)                                                                \
    X("_PetraSiQI", si_qi)                                                                         \
    X("_PetraSiParent", si_parent)                                                                 \
    X("_PetraSiName", si_get_display_name)                                                         \
    X("_PetraSiAttrs", si_get_attrs)                                                               \
    X("_PetraSiCompare", si_compare)                                                               \
    X("_PetraSiaCount", sia_get_count)                                                             \
    X("_PetraSiaItemAt", sia_get_item_at)                                                          \
    X("_PetraFdQI", fd_qi)                                                                         \
    X("_PetraFdShow", fd_show)                                                                     \
    X("_PetraFdSetTypeIdx", fd_set_type_idx)                                                       \
    X("_PetraFdGetTypeIdx", fd_get_type_idx)                                                       \
    X("_PetraFdAdvise", fd_advise)                                                                 \
    X("_PetraFdSetOpts", fd_set_opts)                                                              \
    X("_PetraFdGetOpts", fd_get_opts)                                                              \
    X("_PetraFdSetFolder", fd_set_folder)                                                          \
    X("_PetraFdGetFolder", fd_get_folder)                                                          \
    X("_PetraFdSetName", fd_set_name)                                                              \
    X("_PetraFdGetName", fd_get_name)                                                              \
    X("_PetraFdSetTitle", fd_set_title)                                                            \
    X("_PetraFdGetResult", fd_get_result)                                                          \
    X("_PetraFdSetDefExt", fd_set_def_ext)                                                         \
    X("_PetraFdGetResults", fd_get_results)                                                        \
    X("_PetraFdSetSaveAs", fd_set_save_as)                                                         \
    X("_PetraFoQI", fo_qi)                                                                         \
    X("_PetraFoAddRef", fo_addref)                                                                 \
    X("_PetraFoRelease", fo_release)                                                               \
    XS("_PetraFoAdvise", fo_notimpl, "IFileOperation::Advise not implemented")                     \
    XS("_PetraFoUnadvise", fo_notimpl, "IFileOperation::Unadvise not implemented")                 \
    X("_PetraFoSetFlags", fo_set_flags)                                                            \
    XS("_PetraFoSetProgressMsg", fo_notimpl, "IFileOperation::SetProgressMessage not implemented") \
    XS("_PetraFoSetProgressDlg", fo_notimpl, "IFileOperation::SetProgressDialog not implemented")  \
    XS("_PetraFoSetProperties", fo_notimpl, "IFileOperation::SetProperties not implemented")       \
    XS("_PetraFoSetOwnerWnd", fo_notimpl, "IFileOperation::SetOwnerWindow not implemented")        \
    XS("_PetraFoApplyPropsItem", fo_notimpl,                                                       \
       "IFileOperation::ApplyPropertiesToItem not implemented")                                    \
    XS("_PetraFoApplyPropsItems", fo_notimpl,                                                      \
       "IFileOperation::ApplyPropertiesToItems not implemented")                                   \
    X("_PetraFoRenameItem", fo_rename_item)                                                        \
    XS("_PetraFoRenameItems", fo_notimpl, "IFileOperation::RenameItems not implemented")           \
    X("_PetraFoMoveItem", fo_move_item)                                                            \
    XS("_PetraFoMoveItems", fo_notimpl, "IFileOperation::MoveItems not implemented")               \
    X("_PetraFoCopyItem", fo_copy_item)                                                            \
    XS("_PetraFoCopyItems", fo_notimpl, "IFileOperation::CopyItems not implemented")               \
    X("_PetraFoDeleteItem", fo_delete_item)                                                        \
    XS("_PetraFoDeleteItems", fo_notimpl, "IFileOperation::DeleteItems not implemented")           \
    XS("_PetraFoNewItem", fo_notimpl, "IFileOperation::NewItem not implemented")                   \
    X("_PetraFoPerform", fo_perform)                                                               \
    X("_PetraFoGetAborted", fo_get_aborted)

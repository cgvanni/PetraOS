/* wow64test.c -- End-to-end 32-bit (WoW64) verification test for PetraOS.
 * Built with MSVC x86 against PetraOS SysWOW64/ucrtbase.dll + vcruntime140.dll + ntdll.dll.
 */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commdlg.h>
#include <shlobj.h>
#include <oleauto.h>
#include <wincrypt.h>
#include <wininet.h>
#include <sensapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>

static int g_failures = 0;

#define CHECK(cond, fmt, ...)                         \
    do {                                              \
        if (!(cond)) {                                \
            printf("FAIL: " fmt "\n", ##__VA_ARGS__); \
            g_failures++;                             \
        }                                             \
    } while (0)

#include "devcompat.h"

static void dc_check(int cond, const char *name)
{
    CHECK(cond, "%s (err=%lu)", name, (unsigned long)GetLastError());
}

/* --------------------------------------------------- Threading test state */

typedef DWORD(__stdcall *pfn_tls_get_t)(void);
typedef void(__stdcall *pfn_tls_set_t)(DWORD);

static CRITICAL_SECTION g_cs;
static SRWLOCK g_srw = SRWLOCK_INIT;
static LONG g_cs_counter = 0;
static LONG g_srw_counter = 0;
static DWORD g_tls_idx = TLS_OUT_OF_INDEXES;
static pfn_tls_get_t g_dll_tls_get = NULL;
static pfn_tls_set_t g_dll_tls_set = NULL;
static volatile LONG g_tls_errors = 0;

static DWORD WINAPI worker_proc(LPVOID param)
{
    DWORD id = (DWORD)(ULONG_PTR)param;
    DWORD tag = 0xA5000000u | id;

    if (!TlsSetValue(g_tls_idx, (LPVOID)(ULONG_PTR)tag)) {
        InterlockedIncrement(&g_tls_errors);
    }

    if (g_dll_tls_get && g_dll_tls_set) {
        DWORD init_v = g_dll_tls_get();
        if (init_v != 0x12345678u) {
            InterlockedIncrement(&g_tls_errors);
        }

        g_dll_tls_set(0xBEEF0000u | id);
    }

    for (int i = 0; i < 200; i++) {
        EnterCriticalSection(&g_cs);
        g_cs_counter++;
        LeaveCriticalSection(&g_cs);

        AcquireSRWLockExclusive(&g_srw);
        g_srw_counter++;
        ReleaseSRWLockExclusive(&g_srw);
    }

    if ((DWORD)(ULONG_PTR)TlsGetValue(g_tls_idx) != tag) {
        InterlockedIncrement(&g_tls_errors);
    }

    if (g_dll_tls_get && g_dll_tls_get() != (0xBEEF0000u | id)) {
        InterlockedIncrement(&g_tls_errors);
    }

    return 100u + id;
}

/* --------------------------------------------------- Helper: run child process */

static int run_child(const char *cmd, DWORD *exit_code_out)
{
    char buf[256];
    strncpy(buf, cmd, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = 0;

    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);

    if (!CreateProcessA(NULL, buf, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        return 0;
    }

    DWORD wr = WaitForSingleObject(pi.hProcess, 15000);
    DWORD ec = 0xFFFFFFFFu;

    if (wr == WAIT_OBJECT_0) {
        GetExitCodeProcess(pi.hProcess, &ec);
    }

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    if (exit_code_out) {
        *exit_code_out = ec;
    }

    return wr == WAIT_OBJECT_0;
}

static volatile ULONG_PTR g_w64_apc_val = 0;
static VOID CALLBACK w64_apc_cb(ULONG_PTR arg) { g_w64_apc_val = arg; }

static volatile LONG g_w64_susp_cnt = 0;
static volatile LONG g_w64_susp_stop = 0;
static HANDLE g_w64_susp_ev = NULL;
static DWORD WINAPI w64_susp_worker(LPVOID p)
{
    (void)p;
    SetEvent(g_w64_susp_ev);
    while (!g_w64_susp_stop) {
        InterlockedIncrement(&g_w64_susp_cnt);
        Sleep(1);
    }
    return 0;
}

/* --------------------------------------------------- WoW64 compatibility helpers */

enum {
    ORD_OLEAUT_SYS_FREE_STRING = 6,
    ORD_OLEAUT_VARIANT_CLEAR = 9,
    ORD_OLEAUT_VARIANT_COPY = 10,
    ORD_OLEAUT_SAFE_ARRAY_GET_LBOUND = 20,
    ORD_OLEAUT_SYS_STRING_BYTE_LEN = 149,
    ORD_OLEAUT_SYS_ALLOC_STRING_BYTE_LEN = 150,
    ORD_OLEAUT_GET_ERROR_INFO = 200,
    ORD_SHELL32_SH_CLONE_SPECIAL_ID_LIST = 89,
    ORD_COMCTL32_INIT_COMMON_CONTROLS = 17,
    ORD_WSOCK32_WSA_ASYNC_SELECT = 101,
    ORD_WSOCK32_WSA_ASYNC_GET_HOST_BY_NAME = 103,
    ORD_WSOCK32_WSA_CANCEL_ASYNC_REQUEST = 108,
    ORD_SHLWAPI_IS_OS = 437,
    ORD_WLDAP32_LDAP_UNBIND = 22,
};

enum {
    VARIANT32_EXPECTED_SIZE = 16,
    OPENFILENAME32_EXPECTED_SIZE = 88,
    BROWSEINFO32_EXPECTED_SIZE = 32,
    OPENFILENAME32_TOO_SMALL_SIZE = 12,
    TEMP_DIR_OVERLONG_LEN = 252,
    WSPRINTF_OVERLONG_FMT_LEN = 268,
    CDECL_ONE_ARG_BYTES = 4,
    INI_EXPECTED_DEC = 1234,
    INI_EXPECTED_HEX = 42,
    INI_EXPECTED_NEG = -7,
    INI_MISSING_DEFAULT = 77,
    INI_FALLBACK_UNUSED = 99,
    SID_VALID_REVISION = 1,
    SID_BAD_REVISION = 2,
    SID_TOO_MANY_SUB_AUTHS = 16,
    SID_NT_AUTHORITY_BYTE = 5,
    SID_BUFFER_SIZE = 64,
    SID_BAD_COUNT_BUFFER_SIZE = 72,
    BSTR_ODD_RAW_LEN = 5,
};

static const DWORD TEST_CANARY_FORMAT_MESSAGE = 0xCAFEBABEu;
static const DWORD TEST_CANARY_KNOWN_FOLDER = 0x12345678u;
static const DWORD TEST_CANARY_SPECIAL_FOLDER = 0xA5A55A5Au;
static const DWORD TEST_CANARY_DESKTOP_FOLDER = 0x55667788u;
static const DWORD TEST_CANARY_THREAD_TOKEN = 0x33445566u;
static const DWORD TEST_CANARY_ERROR_INFO = 0x99AABBCCu;
static const DWORD UNMAPPED_LOW_TEST_ADDR = 0x00010000u;
static const DWORD DUMMY_CALLBACK_ADDR = 0x00401000u;
static const DWORD SENTINEL_NONNULL_PTR = 0x1u;
static const DWORD SENTINEL_TOKEN_HANDLE = 0x1234u;
static const unsigned long long TEST_WSPRINTF_INT64_VALUE = 0x100000002ULL;

typedef char check_variant32_size[sizeof(VARIANT) == VARIANT32_EXPECTED_SIZE ? 1 : -1];
typedef char
    check_openfilename32_size[sizeof(OPENFILENAMEW) == OPENFILENAME32_EXPECTED_SIZE ? 1 : -1];
typedef char check_browseinfo32_size[sizeof(BROWSEINFOW) == BROWSEINFO32_EXPECTED_SIZE ? 1 : -1];

static DWORD __declspec(noinline) call_stdcall_check_esp(FARPROC target_fn, int arg_count,
                                                         DWORD arg0, DWORD arg1, DWORD arg2,
                                                         DWORD arg3, DWORD arg4, DWORD *ret_out)
{
    DWORD esp_before = 0;
    DWORD esp_after = 0;
    DWORD return_value = 0;
    DWORD ignored_return = 0;

    if (!ret_out) {
        ret_out = &ignored_return;
    }

    /* clang-format off */
    __asm {
        mov esp_before, esp
        mov eax, arg_count
        cmp eax, 5
        jl skip5
        push arg4
    skip5:
        cmp eax, 4
        jl skip4
        push arg3
    skip4:
        cmp eax, 3
        jl skip3
        push arg2
    skip3:
        cmp eax, 2
        jl skip2
        push arg1
    skip2:
        cmp eax, 1
        jl skip1
        push arg0
    skip1:
        call target_fn
        mov return_value, eax
        mov esp_after, esp
        mov esp, esp_before
    }
    /* clang-format on */

    *ret_out = return_value;
    return esp_before - esp_after;
}

static void test_wow64_ini_and_interlocked(void)
{
    const WCHAR *ini_path = L"C:\\wow64_cfg.ini";
    DeleteFileW(ini_path);

    WCHAR ini_value[64] = {0};
    CHECK(WritePrivateProfileStringW(L"App", L"Key", L"Val32", ini_path),
          "32-bit WritePrivateProfileStringW failed");

    DWORD copied_chars = GetPrivateProfileStringW(L"app", L"KEY", L"bad", ini_value, 64, ini_path);
    CHECK(copied_chars == 5 && wcscmp(ini_value, L"Val32") == 0,
          "32-bit GetPrivateProfileStringW mismatch");

    CHECK(WritePrivateProfileStringW(L"App", L"Dec", L"1234", ini_path) &&
              WritePrivateProfileStringW(L"App", L"Hex", L"0x2A", ini_path) &&
              WritePrivateProfileStringW(L"App", L"Neg", L"-7", ini_path),
          "32-bit INI int writes failed");
    CHECK(GetPrivateProfileIntW(L"app", L"dec", INI_FALLBACK_UNUSED, ini_path) ==
                  (UINT)INI_EXPECTED_DEC &&
              GetPrivateProfileIntW(L"app", L"hex", INI_FALLBACK_UNUSED, ini_path) ==
                  (UINT)INI_EXPECTED_HEX &&
              (int)GetPrivateProfileIntW(L"app", L"neg", INI_FALLBACK_UNUSED, ini_path) ==
                  INI_EXPECTED_NEG &&
              GetPrivateProfileIntW(L"app", L"missing", INI_MISSING_DEFAULT, ini_path) ==
                  (UINT)INI_MISSING_DEFAULT,
          "32-bit GetPrivateProfileIntW mismatch");
    DeleteFileW(ini_path);

    /* 32-bit InterlockedExchangeAdd (exported by SysWOW64/ntdll) */
    typedef LONG(WINAPI * interlocked_exchange_add_fn)(volatile LONG *, LONG);
    HMODULE kernel32_mod = GetModuleHandleA("kernel32.dll");
    interlocked_exchange_add_fn interlocked_exchange_add =
        kernel32_mod
            ? (interlocked_exchange_add_fn)GetProcAddress(kernel32_mod, "InterlockedExchangeAdd")
            : NULL;
    CHECK(interlocked_exchange_add != NULL, "32-bit InterlockedExchangeAdd export missing");

    if (interlocked_exchange_add) {
        volatile LONG accumulator = 10;
        LONG previous_value = interlocked_exchange_add(&accumulator, 5);
        CHECK(previous_value == 10 && accumulator == 15,
              "32-bit InterlockedExchangeAdd wrong result");
    }
}

static void test_wow64_format_and_temp_files(void)
{
    /* 32-bit FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER) must write only 4 bytes */
    struct {
        LPWSTR buffer_ptr;
        DWORD canary;
    } format_guard = {NULL, TEST_CANARY_FORMAT_MESSAGE};

    DWORD formatted_len = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        NULL, ERROR_FILE_NOT_FOUND, 0, (LPWSTR)&format_guard.buffer_ptr, 0, NULL);
    CHECK(formatted_len > 0 && format_guard.buffer_ptr != NULL &&
              format_guard.canary == TEST_CANARY_FORMAT_MESSAGE,
          "32-bit FormatMessageW(ALLOCATE_BUFFER) failed or smashed stack canary=0x%lX",
          (unsigned long)format_guard.canary);

    if (format_guard.buffer_ptr) {
        LocalFree(format_guard.buffer_ptr);
    }

    /* 32-bit GetTempFileNameW(uUnique=0) creates a unique file; MoveFileWithProgressW moves it */
    CreateDirectoryW(L"C:\\Temp", NULL);
    WCHAR first_temp[MAX_PATH] = {0};
    WCHAR second_temp[MAX_PATH] = {0};
    WCHAR moved_temp[MAX_PATH] = {0};
    UINT first_unique = GetTempFileNameW(L"C:\\Temp", L"w64", 0, first_temp);
    UINT second_unique = GetTempFileNameW(L"C:\\Temp", L"w64", 0, second_temp);
    CHECK(first_unique != 0 && second_unique != 0 && wcscmp(first_temp, second_temp) != 0 &&
              GetFileAttributesW(first_temp) != INVALID_FILE_ATTRIBUTES &&
              GetFileAttributesW(second_temp) != INVALID_FILE_ATTRIBUTES,
          "32-bit GetTempFileNameW did not create distinct files");

    if (first_unique && second_unique) {
        wsprintfW(moved_temp, L"%s.mv", first_temp);
        CHECK(
            MoveFileWithProgressW(first_temp, moved_temp, NULL, NULL, MOVEFILE_REPLACE_EXISTING) &&
                GetFileAttributesW(first_temp) == INVALID_FILE_ATTRIBUTES &&
                GetFileAttributesW(moved_temp) != INVALID_FILE_ATTRIBUTES,
            "32-bit MoveFileWithProgressW or wsprintfW failed");
        CHECK(DeleteFileW(moved_temp) && DeleteFileW(second_temp),
              "32-bit temp file DeleteFileW failed");
    }

    /* 32-bit GetTempFileNameW rejects directory longer than MAX_PATH - 14 */
    WCHAR overlong_dir[MAX_PATH];
    overlong_dir[0] = L'C';
    overlong_dir[1] = L':';
    overlong_dir[2] = L'\\';
    for (int index = 3; index < TEMP_DIR_OVERLONG_LEN; index++) {
        overlong_dir[index] = L'a';
    }
    overlong_dir[TEMP_DIR_OVERLONG_LEN] = 0;

    WCHAR overlong_out[MAX_PATH] = {0};
    SetLastError(0);
    UINT overlong_unique = GetTempFileNameW(overlong_dir, L"w64", 0, overlong_out);
    CHECK(overlong_unique == 0 && GetLastError() == ERROR_BUFFER_OVERFLOW,
          "32-bit GetTempFileNameW long dir did not fail with ERROR_BUFFER_OVERFLOW");

    /* 32-bit wsprintfA/W %I64u, trailing '%', literal '% ', and oversized format rejection */
    WCHAR wide_buf[128] = {0};
    int wide_written = wsprintfW(wide_buf, L"%s=%I64u,%d", L"sz", TEST_WSPRINTF_INT64_VALUE, 7);
    CHECK(wide_written > 0 && wcscmp(wide_buf, L"sz=4294967298,7") == 0,
          "32-bit wsprintfW %%I64u mismatch");

    CHECK(wsprintfW(wide_buf, L"50%") == 2 && wcscmp(wide_buf, L"50") == 0,
          "32-bit wsprintfW trailing %% failed");
    CHECK(wsprintfW(wide_buf, L"50% %s", L"ok") == 5 && wcscmp(wide_buf, L"50 ok") == 0,
          "32-bit wsprintfW '50%% %%s' failed");

    char ansi_buf[128] = {0};
    CHECK(wsprintfA(ansi_buf, "50%") == 2 && strcmp(ansi_buf, "50") == 0,
          "32-bit wsprintfA trailing %% failed");
    CHECK(wsprintfA(ansi_buf, "50% %s", "ok") == 5 && strcmp(ansi_buf, "50 ok") == 0,
          "32-bit wsprintfA '50%% %%s' failed");

    WCHAR overlong_fmt[WSPRINTF_OVERLONG_FMT_LEN + 2];
    for (int index = 0; index < WSPRINTF_OVERLONG_FMT_LEN; index++) {
        overlong_fmt[index] = L'x';
    }
    overlong_fmt[WSPRINTF_OVERLONG_FMT_LEN] = 0;
    CHECK(wsprintfW(wide_buf, overlong_fmt) == 0,
          "32-bit wsprintfW did not reject oversized format string");
}

static void test_wow64_oleaut_bstr_ordinals(void)
{
    /* 32-bit OLEAUT32 ordinal BSTR byte-length and VARIANT APIs */
    HMODULE oleaut_mod = LoadLibraryA("oleaut32.dll");
    typedef BSTR(WINAPI * sys_alloc_string_byte_len_fn)(const char *, UINT);
    typedef UINT(WINAPI * sys_string_byte_len_fn)(BSTR);
    typedef void(WINAPI * sys_free_string_fn)(BSTR);
    typedef HRESULT(WINAPI * variant_copy_fn)(VARIANT *, const VARIANT *);
    typedef HRESULT(WINAPI * variant_clear_fn)(VARIANT *);

    sys_alloc_string_byte_len_fn alloc_bstr_bytes =
        oleaut_mod ? (sys_alloc_string_byte_len_fn)GetProcAddress(
                         oleaut_mod, MAKEINTRESOURCEA(ORD_OLEAUT_SYS_ALLOC_STRING_BYTE_LEN))
                   : NULL;
    sys_string_byte_len_fn bstr_byte_len =
        oleaut_mod ? (sys_string_byte_len_fn)GetProcAddress(
                         oleaut_mod, MAKEINTRESOURCEA(ORD_OLEAUT_SYS_STRING_BYTE_LEN))
                   : NULL;
    sys_free_string_fn free_bstr =
        oleaut_mod ? (sys_free_string_fn)GetProcAddress(
                         oleaut_mod, MAKEINTRESOURCEA(ORD_OLEAUT_SYS_FREE_STRING))
                   : NULL;
    variant_copy_fn variant_copy =
        oleaut_mod
            ? (variant_copy_fn)GetProcAddress(oleaut_mod, MAKEINTRESOURCEA(ORD_OLEAUT_VARIANT_COPY))
            : NULL;
    variant_clear_fn variant_clear =
        oleaut_mod ? (variant_clear_fn)GetProcAddress(oleaut_mod,
                                                      MAKEINTRESOURCEA(ORD_OLEAUT_VARIANT_CLEAR))
                   : NULL;
    CHECK(alloc_bstr_bytes && bstr_byte_len && free_bstr && variant_copy && variant_clear,
          "32-bit oleaut32 ordinal exports missing");

    if (alloc_bstr_bytes && bstr_byte_len && free_bstr && variant_copy && variant_clear) {
        const char odd_payload[BSTR_ODD_RAW_LEN] = {'7', 'z', 0x01, 0x02, 'X'};
        BSTR bstr = alloc_bstr_bytes(odd_payload, BSTR_ODD_RAW_LEN);
        CHECK(bstr != NULL && bstr_byte_len(bstr) == BSTR_ODD_RAW_LEN &&
                  memcmp(bstr, odd_payload, BSTR_ODD_RAW_LEN) == 0,
              "32-bit SysAllocStringByteLen/SysStringByteLen odd-byte check failed");

        if (bstr) {
            VARIANT source_var;
            VARIANT dest_var;
            memset(&source_var, 0, sizeof source_var);
            memset(&dest_var, 0, sizeof dest_var);
            source_var.vt = VT_BSTR;
            source_var.bstrVal = bstr;

            CHECK(variant_copy(&dest_var, &source_var) == S_OK, "32-bit VariantCopy(#10) failed");

            BSTR copied_bstr = dest_var.bstrVal;
            CHECK(copied_bstr != NULL && copied_bstr != bstr &&
                      bstr_byte_len(copied_bstr) == BSTR_ODD_RAW_LEN &&
                      memcmp(copied_bstr, odd_payload, BSTR_ODD_RAW_LEN) == 0,
                  "32-bit VariantCopy odd-byte BSTR mismatch");
            CHECK(variant_clear(&dest_var) == S_OK && dest_var.vt == VT_EMPTY,
                  "32-bit VariantClear(#9) failed");
            free_bstr(bstr);
        }
    }

    if (oleaut_mod) {
        FreeLibrary(oleaut_mod);
    }
}

static void test_wow64_shell_folders(void)
{
    /* 32-bit shell32!#89 (SHCloneSpecialIDList), SHGetKnownFolderPath,
       SHGetSpecialFolderLocation, and SHGetDesktopFolder */
    HMODULE shell32_mod = LoadLibraryA("shell32.dll");
    typedef void *(WINAPI * clone_special_id_list_fn)(HWND, int, BOOL);
    typedef BOOL(WINAPI * pidl_to_path_fn)(const void *, LPWSTR);
    typedef HRESULT(WINAPI * get_known_folder_path_fn)(const GUID *, DWORD, HANDLE, LPWSTR *);
    typedef HRESULT(WINAPI * get_special_folder_location_fn)(HWND, int, void **);
    typedef HRESULT(WINAPI * get_desktop_folder_fn)(void **);

    clone_special_id_list_fn clone_special_id_list =
        shell32_mod ? (clone_special_id_list_fn)GetProcAddress(
                          shell32_mod, MAKEINTRESOURCEA(ORD_SHELL32_SH_CLONE_SPECIAL_ID_LIST))
                    : NULL;
    pidl_to_path_fn pidl_to_path =
        shell32_mod ? (pidl_to_path_fn)GetProcAddress(shell32_mod, "SHGetPathFromIDListW") : NULL;
    get_known_folder_path_fn get_known_folder_path =
        shell32_mod ? (get_known_folder_path_fn)GetProcAddress(shell32_mod, "SHGetKnownFolderPath")
                    : NULL;
    get_special_folder_location_fn get_special_folder_location =
        shell32_mod ? (get_special_folder_location_fn)GetProcAddress(shell32_mod,
                                                                     "SHGetSpecialFolderLocation")
                    : NULL;
    get_desktop_folder_fn get_desktop_folder =
        shell32_mod ? (get_desktop_folder_fn)GetProcAddress(shell32_mod, "SHGetDesktopFolder")
                    : NULL;

    CHECK(clone_special_id_list && pidl_to_path && get_known_folder_path,
          "32-bit shell32 special folder exports missing");
    CHECK(get_special_folder_location && get_desktop_folder,
          "32-bit SHGetSpecialFolderLocation/SHGetDesktopFolder missing");

    if (clone_special_id_list && pidl_to_path) {
        void *pidl = clone_special_id_list(NULL, CSIDL_APPDATA, FALSE);
        WCHAR folder_path[MAX_PATH] = {0};
        CHECK(pidl != NULL && pidl_to_path(pidl, folder_path) && folder_path[0] != 0,
              "32-bit SHCloneSpecialIDList(#89) failed");

        if (pidl) {
            LocalFree(pidl);
        }
    }

    if (get_known_folder_path) {
        /* FOLDERID_RoamingAppData = {3EB685DB-65F9-4CF6-A03A-E3EF65729F3D} */
        static const GUID folder_id_roaming_appdata = {
            0x3EB685DBu, 0x65F9u, 0x4CF6u, {0xA0, 0x3A, 0xE3, 0xEF, 0x65, 0x72, 0x9F, 0x3D}};
        struct {
            LPWSTR path;
            DWORD canary;
        } known_folder_guard = {NULL, TEST_CANARY_KNOWN_FOLDER};

        HRESULT hr =
            get_known_folder_path(&folder_id_roaming_appdata, 0, NULL, &known_folder_guard.path);
        CHECK(hr == S_OK && known_folder_guard.path != NULL && known_folder_guard.path[0] != 0 &&
                  known_folder_guard.canary == TEST_CANARY_KNOWN_FOLDER,
              "32-bit SHGetKnownFolderPath failed or smashed stack");

        if (known_folder_guard.path) {
            LocalFree(known_folder_guard.path);
        }
    }

    if (get_special_folder_location && pidl_to_path) {
        struct {
            void *pidl;
            DWORD canary;
        } special_folder_guard = {NULL, TEST_CANARY_SPECIAL_FOLDER};

        HRESULT hr = get_special_folder_location(NULL, CSIDL_APPDATA, &special_folder_guard.pidl);
        WCHAR folder_path[MAX_PATH] = {0};
        CHECK(hr == S_OK && special_folder_guard.pidl != NULL &&
                  special_folder_guard.canary == TEST_CANARY_SPECIAL_FOLDER &&
                  pidl_to_path(special_folder_guard.pidl, folder_path) && folder_path[0] != 0,
              "32-bit SHGetSpecialFolderLocation failed or smashed stack");

        if (special_folder_guard.pidl) {
            LocalFree(special_folder_guard.pidl);
        }
    }

    if (get_desktop_folder) {
        struct {
            void *iface;
            DWORD canary;
        } desktop_folder_guard = {(void *)(ULONG_PTR)SENTINEL_NONNULL_PTR,
                                  TEST_CANARY_DESKTOP_FOLDER};

        HRESULT hr = get_desktop_folder(&desktop_folder_guard.iface);
        CHECK(hr == E_NOTIMPL && desktop_folder_guard.iface == NULL &&
                  desktop_folder_guard.canary == TEST_CANARY_DESKTOP_FOLDER,
              "32-bit SHGetDesktopFolder failed or smashed stack");
    }

    if (shell32_mod) {
        FreeLibrary(shell32_mod);
    }

    /* 32-bit shfolder.dll!SHGetFolderPathW */
    HMODULE shfolder_mod = LoadLibraryA("shfolder.dll");
    typedef HRESULT(WINAPI * get_folder_path_fn)(HWND, int, HANDLE, DWORD, LPWSTR);
    get_folder_path_fn get_folder_path =
        shfolder_mod ? (get_folder_path_fn)GetProcAddress(shfolder_mod, "SHGetFolderPathW") : NULL;
    CHECK(get_folder_path != NULL, "32-bit shfolder.dll!SHGetFolderPathW missing");

    if (get_folder_path) {
        WCHAR folder_path[MAX_PATH] = {0};
        CHECK(get_folder_path(NULL, CSIDL_APPDATA, NULL, 0, folder_path) == S_OK &&
                  folder_path[0] != 0,
              "32-bit shfolder.dll!SHGetFolderPathW failed");
    }

    if (shfolder_mod) {
        FreeLibrary(shfolder_mod);
    }
}

static void test_wow64_token_checks(void)
{
    /* 32-bit OpenThreadToken (out-ptr width + ERROR_NO_TOKEN) and CheckTokenMembership */
    struct {
        HANDLE token;
        DWORD canary;
    } thread_token_guard = {(HANDLE)(ULONG_PTR)SENTINEL_TOKEN_HANDLE, TEST_CANARY_THREAD_TOKEN};

    SetLastError(0);
    BOOL opened = OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &thread_token_guard.token);
    CHECK(!opened && GetLastError() == ERROR_NO_TOKEN &&
              thread_token_guard.canary == TEST_CANARY_THREAD_TOKEN,
          "32-bit OpenThreadToken unexpected result/canary");

    BYTE world_sid[SID_BUFFER_SIZE];
    DWORD world_sid_size = sizeof world_sid;
    BOOL is_world_member = FALSE;
    CHECK(CreateWellKnownSid(WinWorldSid, NULL, world_sid, &world_sid_size) &&
              CheckTokenMembership(NULL, world_sid, &is_world_member) && is_world_member,
          "32-bit CheckTokenMembership(WinWorldSid) should be TRUE");

    BYTE admin_sid[SID_BUFFER_SIZE];
    DWORD admin_sid_size = sizeof admin_sid;
    BOOL is_admin_member = TRUE;
    CHECK(CreateWellKnownSid(WinBuiltinAdministratorsSid, NULL, admin_sid, &admin_sid_size) &&
              CheckTokenMembership(NULL, admin_sid, &is_admin_member) && !is_admin_member,
          "32-bit CheckTokenMembership(WinBuiltinAdministratorsSid) should be FALSE");

    /* Invalid SID revision (2) and sub-authority count (16 > 15) must fail */
    BYTE bad_revision_sid[12] = {SID_BAD_REVISION, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0};
    BOOL dummy_member = FALSE;
    SetLastError(0);
    CHECK(!CheckTokenMembership(NULL, bad_revision_sid, &dummy_member) &&
              GetLastError() == ERROR_INVALID_PARAMETER,
          "32-bit CheckTokenMembership accepted bad SID revision");

    BYTE bad_count_sid[SID_BAD_COUNT_BUFFER_SIZE];
    memset(bad_count_sid, 0, sizeof bad_count_sid);
    bad_count_sid[0] = SID_VALID_REVISION;
    bad_count_sid[1] = SID_TOO_MANY_SUB_AUTHS;
    bad_count_sid[7] = SID_NT_AUTHORITY_BYTE;
    SetLastError(0);
    CHECK(!CheckTokenMembership(NULL, bad_count_sid, &dummy_member) &&
              GetLastError() == ERROR_INVALID_PARAMETER,
          "32-bit CheckTokenMembership accepted 16 sub-authorities");
}

static void test_wow64_stub_ordinal_stack_balance(void)
{
    /* 32-bit stub-ordinal exact ESP balance & return-value verification */
    HMODULE comctl32_mod = LoadLibraryA("comctl32.dll");
    HMODULE wsock32_mod = LoadLibraryA("wsock32.dll");
    HMODULE shlwapi_mod = LoadLibraryA("shlwapi.dll");
    HMODULE oleaut32_mod = LoadLibraryA("oleaut32.dll");
    HMODULE wldap32_mod = LoadLibraryA("wldap32.dll");

    FARPROC init_common_controls =
        comctl32_mod
            ? GetProcAddress(comctl32_mod, MAKEINTRESOURCEA(ORD_COMCTL32_INIT_COMMON_CONTROLS))
            : NULL;
    FARPROC wsa_async_select =
        wsock32_mod ? GetProcAddress(wsock32_mod, MAKEINTRESOURCEA(ORD_WSOCK32_WSA_ASYNC_SELECT))
                    : NULL;
    FARPROC wsa_async_get_host =
        wsock32_mod
            ? GetProcAddress(wsock32_mod, MAKEINTRESOURCEA(ORD_WSOCK32_WSA_ASYNC_GET_HOST_BY_NAME))
            : NULL;
    FARPROC wsa_cancel_async =
        wsock32_mod
            ? GetProcAddress(wsock32_mod, MAKEINTRESOURCEA(ORD_WSOCK32_WSA_CANCEL_ASYNC_REQUEST))
            : NULL;
    FARPROC shlwapi_is_os =
        shlwapi_mod ? GetProcAddress(shlwapi_mod, MAKEINTRESOURCEA(ORD_SHLWAPI_IS_OS)) : NULL;
    FARPROC get_error_info =
        oleaut32_mod ? GetProcAddress(oleaut32_mod, MAKEINTRESOURCEA(ORD_OLEAUT_GET_ERROR_INFO))
                     : NULL;
    FARPROC safe_array_get_lbound =
        oleaut32_mod
            ? GetProcAddress(oleaut32_mod, MAKEINTRESOURCEA(ORD_OLEAUT_SAFE_ARRAY_GET_LBOUND))
            : NULL;
    FARPROC ldap_unbind =
        wldap32_mod ? GetProcAddress(wldap32_mod, MAKEINTRESOURCEA(ORD_WLDAP32_LDAP_UNBIND)) : NULL;

    CHECK(init_common_controls && wsa_async_select && wsa_async_get_host && wsa_cancel_async &&
              shlwapi_is_os && get_error_info && safe_array_get_lbound && ldap_unbind,
          "32-bit stub ordinal exports missing");

    DWORD return_value = 0;

    if (init_common_controls) {
        CHECK(call_stdcall_check_esp(init_common_controls, 0, 0, 0, 0, 0, 0, &return_value) == 0u,
              "comctl32!#17 ESP mismatch");
    }

    if (wsa_async_select) {
        CHECK(call_stdcall_check_esp(wsa_async_select, 4, 0, 0, 0, 0, 0, &return_value) == 0u,
              "wsock32!#101 ESP mismatch");
    }

    if (wsa_async_get_host) {
        char host_scratch[8];
        CHECK(call_stdcall_check_esp(wsa_async_get_host, 5, 0, 0, (DWORD)(ULONG_PTR) "localhost",
                                     (DWORD)(ULONG_PTR)host_scratch, sizeof host_scratch,
                                     &return_value) == 0u,
              "wsock32!#103 ESP mismatch");
    }

    if (wsa_cancel_async) {
        CHECK(call_stdcall_check_esp(wsa_cancel_async, 1, 0, 0, 0, 0, 0, &return_value) == 0u,
              "wsock32!#108 ESP mismatch");
    }

    if (shlwapi_is_os) {
        CHECK(call_stdcall_check_esp(shlwapi_is_os, 1, 0, 0, 0, 0, 0, &return_value) == 0u,
              "shlwapi!#437 ESP mismatch");
    }

    if (safe_array_get_lbound) {
        LONG lower_bound = 0;
        DWORD esp_delta = call_stdcall_check_esp(
            safe_array_get_lbound, 3, 0, 1, (DWORD)(ULONG_PTR)&lower_bound, 0, 0, &return_value);
        CHECK(esp_delta == 0u && return_value == (DWORD)E_NOTIMPL,
              "oleaut32!#20 (SafeArrayGetLBound) ESP diff=%lu rv=0x%lX", (unsigned long)esp_delta,
              (unsigned long)return_value);
    }

    if (get_error_info) {
        struct {
            void *error_info;
            DWORD canary;
        } error_info_guard = {(void *)(ULONG_PTR)SENTINEL_NONNULL_PTR, TEST_CANARY_ERROR_INFO};

        DWORD esp_delta = call_stdcall_check_esp(get_error_info, 2, 0,
                                                 (DWORD)(ULONG_PTR)&error_info_guard.error_info, 0,
                                                 0, 0, &return_value);
        CHECK(esp_delta == 0u && error_info_guard.error_info == NULL &&
                  error_info_guard.canary == TEST_CANARY_ERROR_INFO,
              "32-bit oleaut32!#200 (GetErrorInfo) ESP/canary mismatch");
    }

    if (ldap_unbind) {
        /* wldap32 exports are __cdecl: callee pops 0 bytes (ESP diff == 4 for 1 arg). */
        DWORD esp_delta = call_stdcall_check_esp(ldap_unbind, 1, 0, 0, 0, 0, 0, &return_value);
        CHECK(esp_delta == (DWORD)CDECL_ONE_ARG_BYTES, "wldap32!#22 (__cdecl) ESP diff=%lu",
              (unsigned long)esp_delta);
    }

    if (wldap32_mod) {
        FreeLibrary(wldap32_mod);
    }

    if (oleaut32_mod) {
        FreeLibrary(oleaut32_mod);
    }

    if (shlwapi_mod) {
        FreeLibrary(shlwapi_mod);
    }

    if (wsock32_mod) {
        FreeLibrary(wsock32_mod);
    }

    if (comctl32_mod) {
        FreeLibrary(comctl32_mod);
    }
}

static void test_wow64_common_dialog_rejections(void)
{
    /* 32-bit invalid-param & unsupported callback/hook rejection for common dialogs */
    MSGBOXPARAMSW msgbox_params;
    memset(&msgbox_params, 0, sizeof msgbox_params);
    msgbox_params.cbSize = sizeof(DWORD);
    CHECK(MessageBoxIndirectW(&msgbox_params) == 0, "32-bit MessageBoxIndirectW bad cbSize passed");

    HMODULE comdlg32_mod = LoadLibraryA("comdlg32.dll");
    typedef BOOL(WINAPI * get_open_file_name_fn)(OPENFILENAMEW *);
    get_open_file_name_fn get_open_file_name =
        comdlg32_mod ? (get_open_file_name_fn)GetProcAddress(comdlg32_mod, "GetOpenFileNameW")
                     : NULL;
    CHECK(get_open_file_name != NULL, "32-bit GetOpenFileNameW export missing");

    if (get_open_file_name) {
        OPENFILENAMEW small_ofn;
        memset(&small_ofn, 0, sizeof small_ofn);
        small_ofn.lStructSize = OPENFILENAME32_TOO_SMALL_SIZE;
        CHECK(!get_open_file_name(&small_ofn), "32-bit GetOpenFileNameW bad struct size passed");

        WCHAR file_buf[64] = L"C:\\readme.txt";
        OPENFILENAMEW hook_ofn;
        memset(&hook_ofn, 0, sizeof hook_ofn);
        hook_ofn.lStructSize = sizeof hook_ofn;
        hook_ofn.lpstrFile = file_buf;
        hook_ofn.nMaxFile = ARRAYSIZE(file_buf);
        hook_ofn.Flags = OFN_ENABLEHOOK;
        SetLastError(0);
        CHECK(!get_open_file_name(&hook_ofn) && GetLastError() == ERROR_CALL_NOT_IMPLEMENTED,
              "32-bit GetOpenFileNameW(OFN_ENABLEHOOK) did not reject hook");

        OPENFILENAMEW bad_title_ofn;
        memset(&bad_title_ofn, 0, sizeof bad_title_ofn);
        bad_title_ofn.lStructSize = sizeof bad_title_ofn;
        bad_title_ofn.lpstrFile = file_buf;
        bad_title_ofn.nMaxFile = ARRAYSIZE(file_buf);
        bad_title_ofn.lpstrFileTitle = (LPWSTR)(ULONG_PTR)UNMAPPED_LOW_TEST_ADDR;
        bad_title_ofn.nMaxFileTitle = ARRAYSIZE(file_buf);
        SetLastError(0);
        CHECK(!get_open_file_name(&bad_title_ofn) && GetLastError() == ERROR_NOACCESS,
              "32-bit GetOpenFileNameW accepted unwritable lpstrFileTitle");
    }

    if (comdlg32_mod) {
        FreeLibrary(comdlg32_mod);
    }

    HMODULE shell32_mod = LoadLibraryA("shell32.dll");
    typedef LPITEMIDLIST(WINAPI * browse_for_folder_fn)(BROWSEINFOW *);
    browse_for_folder_fn browse_for_folder =
        shell32_mod ? (browse_for_folder_fn)GetProcAddress(shell32_mod, "SHBrowseForFolderW")
                    : NULL;
    CHECK(browse_for_folder != NULL, "32-bit SHBrowseForFolderW export missing");

    if (browse_for_folder) {
        BROWSEINFOW browse_info;
        memset(&browse_info, 0, sizeof browse_info);
        browse_info.lpfn = (BFFCALLBACK)(ULONG_PTR)DUMMY_CALLBACK_ADDR;
        SetLastError(0);
        CHECK(browse_for_folder(&browse_info) == NULL &&
                  GetLastError() == ERROR_CALL_NOT_IMPLEMENTED,
              "32-bit SHBrowseForFolderW(lpfn!=NULL) did not reject callback");
    }

    if (shell32_mod) {
        FreeLibrary(shell32_mod);
    }
}

enum {
    W64_TEXT_BUF_CHARS = 64,
    W64_HLS_HALF = 120,
    W64_HLS_MAX = 240,
    W64_RGB_RED_CHANNEL = 255,
    W64_COMPACT_BUDGET = 15,
};

static void test_wow64_wininet(void)
{
    HMODULE wininet_module = LoadLibraryA("wininet.dll");
    typedef BOOL(WINAPI * crack_url_a_function)(LPCSTR, DWORD, DWORD, LPURL_COMPONENTSA);
    typedef BOOL(WINAPI * crack_url_w_function)(LPCWSTR, DWORD, DWORD, LPURL_COMPONENTSW);
    crack_url_a_function crack_url_a =
        wininet_module ? (crack_url_a_function)GetProcAddress(wininet_module, "InternetCrackUrlA")
                       : NULL;
    crack_url_w_function crack_url_w =
        wininet_module ? (crack_url_w_function)GetProcAddress(wininet_module, "InternetCrackUrlW")
                       : NULL;
    CHECK(crack_url_a && crack_url_w, "32-bit InternetCrackUrlA/W exports missing");

    if (crack_url_a && crack_url_w) {
        char host_a[W64_TEXT_BUF_CHARS] = {0};
        char path_a[W64_TEXT_BUF_CHARS] = {0};
        URL_COMPONENTSA parts_a;
        memset(&parts_a, 0, sizeof parts_a);
        parts_a.dwStructSize = sizeof parts_a;
        parts_a.lpszHostName = host_a;
        parts_a.dwHostNameLength = W64_TEXT_BUF_CHARS;
        parts_a.lpszUrlPath = path_a;
        parts_a.dwUrlPathLength = W64_TEXT_BUF_CHARS;
        CHECK(crack_url_a("https://petra32.test/a%20b", 0, ICU_DECODE, &parts_a) &&
                  parts_a.nScheme == INTERNET_SCHEME_HTTPS &&
                  parts_a.nPort == INTERNET_DEFAULT_HTTPS_PORT &&
                  strcmp(host_a, "petra32.test") == 0 && strcmp(path_a, "/a b") == 0,
              "32-bit InternetCrackUrlA failed");

        WCHAR host_w[W64_TEXT_BUF_CHARS] = {0};
        URL_COMPONENTSW parts_w;
        memset(&parts_w, 0, sizeof parts_w);
        parts_w.dwStructSize = sizeof parts_w;
        parts_w.lpszHostName = host_w;
        parts_w.dwHostNameLength = W64_TEXT_BUF_CHARS;
        CHECK(crack_url_w(L"https://petra32.test/ok", 0, 0, &parts_w) &&
                  wcscmp(host_w, L"petra32.test") == 0,
              "32-bit InternetCrackUrlW failed");
    }

    if (wininet_module) {
        FreeLibrary(wininet_module);
    }
}

static void test_wow64_dbghelp(void)
{
    HMODULE dbghelp_module = LoadLibraryA("dbghelp.dll");
    typedef PIMAGE_NT_HEADERS(WINAPI * image_nt_header_function)(PVOID);
    image_nt_header_function image_nt_header =
        dbghelp_module ? (image_nt_header_function)GetProcAddress(dbghelp_module, "ImageNtHeader")
                       : NULL;
    CHECK(image_nt_header != NULL, "32-bit ImageNtHeader export missing");

    if (image_nt_header) {
        PIMAGE_NT_HEADERS nt_headers = image_nt_header(GetModuleHandleW(NULL));
        CHECK(nt_headers != NULL && nt_headers->Signature == IMAGE_NT_SIGNATURE &&
                  nt_headers->FileHeader.Machine == IMAGE_FILE_MACHINE_I386,
              "32-bit ImageNtHeader did not parse PE32");
    }

    if (dbghelp_module) {
        FreeLibrary(dbghelp_module);
    }
}

static void test_wow64_shlwapi(void)
{
    HMODULE shlwapi_module = LoadLibraryA("shlwapi.dll");
    typedef BOOL(WINAPI * path_is_network_a_function)(LPCSTR);
    typedef VOID(WINAPI * path_strip_w_function)(LPWSTR);
    typedef BOOL(WINAPI * path_compact_w_function)(LPWSTR, LPCWSTR, UINT, DWORD);
    typedef HRESULT(WINAPI * path_from_url_w_function)(LPCWSTR, LPWSTR, DWORD *, DWORD);
    typedef VOID(WINAPI * rgb_to_hls_function)(COLORREF, WORD *, WORD *, WORD *);
    typedef COLORREF(WINAPI * hls_to_rgb_function)(WORD, WORD, WORD);

    path_is_network_a_function path_is_network_a =
        shlwapi_module
            ? (path_is_network_a_function)GetProcAddress(shlwapi_module, "PathIsNetworkPathA")
            : NULL;
    path_strip_w_function path_strip_w =
        shlwapi_module ? (path_strip_w_function)GetProcAddress(shlwapi_module, "PathStripPathW")
                       : NULL;
    path_compact_w_function path_compact_w =
        shlwapi_module
            ? (path_compact_w_function)GetProcAddress(shlwapi_module, "PathCompactPathExW")
            : NULL;
    path_from_url_w_function path_from_url_w =
        shlwapi_module
            ? (path_from_url_w_function)GetProcAddress(shlwapi_module, "PathCreateFromUrlW")
            : NULL;
    rgb_to_hls_function rgb_to_hls =
        shlwapi_module ? (rgb_to_hls_function)GetProcAddress(shlwapi_module, "ColorRGBToHLS")
                       : NULL;
    hls_to_rgb_function hls_to_rgb =
        shlwapi_module ? (hls_to_rgb_function)GetProcAddress(shlwapi_module, "ColorHLSToRGB")
                       : NULL;
    CHECK(path_is_network_a && path_strip_w && path_compact_w && path_from_url_w && rgb_to_hls &&
              hls_to_rgb,
          "32-bit shlwapi ring-3 exports missing");

    if (path_is_network_a && path_strip_w && path_compact_w && path_from_url_w && rgb_to_hls &&
        hls_to_rgb) {
        CHECK(path_is_network_a("\\\\srv\\share") == TRUE &&
                  path_is_network_a("C:\\a.txt") == FALSE,
              "32-bit PathIsNetworkPathA failed");

        WCHAR strip_buf[W64_TEXT_BUF_CHARS] = L"C:\\Dir\\file.txt";
        path_strip_w(strip_buf);
        CHECK(wcscmp(strip_buf, L"file.txt") == 0, "32-bit PathStripPathW failed");

        WCHAR compact_buf[W64_TEXT_BUF_CHARS] = {0};
        CHECK(path_compact_w(compact_buf, L"C:\\Dir\\VeryLongFilenameExceedingBudget.txt",
                             W64_COMPACT_BUDGET, 0) &&
                  wcscmp(compact_buf, L"...\\VeryLon...") == 0,
              "32-bit PathCompactPathExW failed");

        WCHAR url_path[MAX_PATH] = {0};
        DWORD url_chars = MAX_PATH;
        CHECK(path_from_url_w(L"file://C:/dir/a.txt", url_path, &url_chars, 0) == S_OK &&
                  wcscmp(url_path, L"C:\\dir\\a.txt") == 0,
              "32-bit PathCreateFromUrlW failed");

        WORD hue = 0;
        WORD luminance = 0;
        WORD saturation = 0;
        COLORREF red = RGB(W64_RGB_RED_CHANNEL, 0, 0);
        rgb_to_hls(red, &hue, &luminance, &saturation);
        CHECK(hue == 0 && luminance == W64_HLS_HALF && saturation == W64_HLS_MAX &&
                  hls_to_rgb(hue, luminance, saturation) == red,
              "32-bit ColorRGBToHLS/ColorHLSToRGB failed");
    }

    if (shlwapi_module) {
        FreeLibrary(shlwapi_module);
    }
}

static void test_wow64_char_lower(void)
{
    CHECK(IsCharLowerA('a') == TRUE && IsCharLowerA('A') == FALSE && IsCharLowerW(L'z') == TRUE &&
              IsCharLowerW(L'Z') == FALSE,
          "32-bit IsCharLowerA/W failed");
}

static void test_wow64_sensapi(void)
{
    HMODULE sensapi_module = LoadLibraryA("sensapi.dll");
    typedef BOOL(WINAPI * is_network_alive_function)(LPDWORD);
    typedef BOOL(WINAPI * is_destination_reachable_a_function)(LPCSTR, LPQOCINFO);
    is_network_alive_function is_network_alive =
        sensapi_module ? (is_network_alive_function)GetProcAddress(sensapi_module, "IsNetworkAlive")
                       : NULL;
    is_destination_reachable_a_function is_destination_reachable_a =
        sensapi_module ? (is_destination_reachable_a_function)GetProcAddress(
                             sensapi_module, "IsDestinationReachableA")
                       : NULL;
    CHECK(is_network_alive && is_destination_reachable_a, "32-bit sensapi.dll exports missing");

    if (is_network_alive && is_destination_reachable_a) {
        DWORD flags = 0;
        QOCINFO qoc;
        memset(&qoc, 0, sizeof qoc);
        qoc.dwSize = sizeof qoc;
        CHECK(is_network_alive(&flags) && (flags & NETWORK_ALIVE_LAN) != 0 &&
                  is_destination_reachable_a("localhost", &qoc) &&
                  (qoc.dwFlags & NETWORK_ALIVE_LAN) != 0,
              "32-bit sensapi.dll IsNetworkAlive/IsDestinationReachableA failed");
    }

    if (sensapi_module) {
        FreeLibrary(sensapi_module);
    }
}

/* --------------------------------------------------- Main */

int main(int argc, char **argv)
{
    /* Child mode for CreateProcessA test */
    if (argc >= 3 && strcmp(argv[1], "--child") == 0) {
        int code = atoi(argv[2]);
        printf("wow64child ok code=%d ptr=%u\n", code, (unsigned)sizeof(void *));
        return code;
    }

    /* Fault isolation test mode (writes through NULL in 32-bit mode) */
    if (argc >= 2 && strcmp(argv[1], "--crash") == 0) {
        printf("wow64test: intentional NULL write\n");
        fflush(stdout);
        volatile DWORD *p = (volatile DWORD *)0;
        *p = 0xDEADBEEFu;
        return 0;
    }

    printf("=== wow64test (32-bit x86 PE32) ===\n");

    /* 1. Architecture & WoW64 identification */
    CHECK(sizeof(void *) == 4, "sizeof(void*) = %u (expected 4)", (unsigned)sizeof(void *));
    CHECK(sizeof(SIZE_T) == 4, "sizeof(SIZE_T) = %u (expected 4)", (unsigned)sizeof(SIZE_T));

    BOOL is_wow64 = FALSE;
    CHECK(IsWow64Process(GetCurrentProcess(), &is_wow64) && is_wow64 == TRUE,
          "IsWow64Process failed or returned FALSE (%d)", (int)is_wow64);

    char wow_dir[260] = {0};
    UINT wlen = GetSystemWow64DirectoryA(wow_dir, sizeof(wow_dir));
    CHECK(wlen > 0 && strstr(wow_dir, "SysWOW64") != NULL,
          "GetSystemWow64DirectoryA returned '%s' (len=%u)", wow_dir, wlen);

    SYSTEM_INFO si, nsi;
    memset(&si, 0, sizeof(si));
    memset(&nsi, 0, sizeof(nsi));
    GetSystemInfo(&si);
    GetNativeSystemInfo(&nsi);
    CHECK(si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_INTEL,
          "GetSystemInfo arch=%u (expected INTEL=0)", (unsigned)si.wProcessorArchitecture);
    CHECK(nsi.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64,
          "GetNativeSystemInfo arch=%u (expected AMD64=9)", (unsigned)nsi.wProcessorArchitecture);
    CHECK(si.dwPageSize == 4096, "page size=%lu", (unsigned long)si.dwPageSize);

    char env_arch[64] = {0}, env_w6432[64] = {0};
    GetEnvironmentVariableA("PROCESSOR_ARCHITECTURE", env_arch, sizeof(env_arch));
    GetEnvironmentVariableA("PROCESSOR_ARCHITEW6432", env_w6432, sizeof(env_w6432));
    CHECK(strcmp(env_arch, "x86") == 0, "PROCESSOR_ARCHITECTURE='%s'", env_arch);
    CHECK(strcmp(env_w6432, "AMD64") == 0, "PROCESSOR_ARCHITEW6432='%s'", env_w6432);

    /* 2. Memory, VirtualAlloc / VirtualQuery / Heap / UCRT malloc */
    void *vm = VirtualAlloc(NULL, 65536, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    CHECK(vm != NULL, "VirtualAlloc failed");

    if (vm) {
        DWORD va = (DWORD)(ULONG_PTR)vm;
        CHECK(va >= 0x00010000u && va < 0x7FFF0000u, "VirtualAlloc VA=0x%08lX out of 2GB range",
              (unsigned long)va);
        memset(vm, 0x5A, 65536);
        MEMORY_BASIC_INFORMATION mbi;
        memset(&mbi, 0, sizeof(mbi));
        SIZE_T q = VirtualQuery(vm, &mbi, sizeof(mbi));
        CHECK(q == sizeof(mbi), "VirtualQuery returned %u (expected %u)", (unsigned)q,
              (unsigned)sizeof(mbi));
        CHECK(mbi.BaseAddress == vm && mbi.RegionSize >= 65536 && mbi.State == MEM_COMMIT,
              "VirtualQuery MBI mismatch base=%p sz=%u state=0x%lX", mbi.BaseAddress,
              (unsigned)mbi.RegionSize, (unsigned long)mbi.State);
        DWORD oldp = 0;
        CHECK(VirtualProtect(vm, 4096, PAGE_READONLY, &oldp), "VirtualProtect failed");
        CHECK(VirtualFree(vm, 0, MEM_RELEASE), "VirtualFree failed");
    }

    HANDLE heap = GetProcessHeap();
    CHECK(heap != NULL, "GetProcessHeap returned NULL");
    char *hb = (char *)HeapAlloc(heap, HEAP_ZERO_MEMORY, 128);
    CHECK(hb != NULL && hb[0] == 0 && hb[127] == 0, "HeapAlloc failed");

    if (hb) {
        strcpy(hb, "petra-wow64-heap");
        hb = (char *)HeapReAlloc(heap, 0, hb, 512);
        CHECK(hb != NULL && strcmp(hb, "petra-wow64-heap") == 0, "HeapReAlloc failed");
        CHECK(HeapSize(heap, 0, hb) >= 512, "HeapSize too small");
        CHECK(HeapFree(heap, 0, hb), "HeapFree failed");
    }

    char *mb = (char *)malloc(256);
    CHECK(mb != NULL, "malloc failed");

    if (mb) {
        sprintf(mb, "ucrt-32 %d %.2f", 12345, 3.25);
        CHECK(strcmp(mb, "ucrt-32 12345 3.25") == 0, "sprintf mismatch: '%s'", mb);
        free(mb);
    }

    /* 3. 64-bit integer & FP compiler helpers (crt32_helpers) */
    volatile int64_t a64 = -1000000000000LL;
    volatile int64_t b64 = 37LL;
    CHECK(a64 / b64 == -27027027027LL, "sdiv64 failed");
    CHECK(a64 % b64 == -1LL, "srem64 failed");
    volatile uint64_t ua = 0xF000000012345678ULL;
    volatile uint64_t ub = 1000000ULL;
    CHECK(ua / ub == 17293822569408ULL, "udiv64 failed");
    CHECK((ua >> 36) == 0xF000000ULL, "ushr64 failed");
    volatile double d = (double)a64;
    CHECK((int64_t)d == -1000000000000LL, "ltod3/dtol3 roundtrip failed");
    CHECK(fabs(sqrt(144.0) - 12.0) < 1e-9, "sqrt(144) failed");

    /* 4. Win32 & UCRT File I/O (including 64-bit SetFilePointerEx) */
    const char *tmp_path = "C:\\wow64_io.tmp";
    HANDLE hf = CreateFileA(tmp_path, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, NULL);
    CHECK(hf != INVALID_HANDLE_VALUE, "CreateFileA failed err=%lu", (unsigned long)GetLastError());

    if (hf != INVALID_HANDLE_VALUE) {
        const char msg[] = "Hello32BitPetraOS!";
        DWORD nw = 0, nr = 0;
        CHECK(WriteFile(hf, msg, (DWORD)strlen(msg), &nw, NULL) && nw == strlen(msg),
              "WriteFile failed nw=%lu", (unsigned long)nw);
        LARGE_INTEGER dist, newpos, fsz;
        dist.QuadPart = 5;
        newpos.QuadPart = -1;
        CHECK(SetFilePointerEx(hf, dist, &newpos, FILE_BEGIN) && newpos.QuadPart == 5,
              "SetFilePointerEx failed pos=%lld", (long long)newpos.QuadPart);
        char rbuf[32] = {0};
        CHECK(ReadFile(hf, rbuf, 5, &nr, NULL) && nr == 5 && strcmp(rbuf, "32Bit") == 0,
              "ReadFile failed nr=%lu buf='%s'", (unsigned long)nr, rbuf);
        fsz.QuadPart = 0;
        CHECK(GetFileSizeEx(hf, &fsz) && fsz.QuadPart == (LONGLONG)strlen(msg),
              "GetFileSizeEx failed sz=%lld", (long long)fsz.QuadPart);
        CloseHandle(hf);
        CHECK(DeleteFileA(tmp_path), "DeleteFileA failed");
    }

    FILE *fp = fopen("C:\\wow64_crt.tmp", "wb");
    CHECK(fp != NULL, "fopen write failed");

    if (fp) {
        fprintf(fp, "line=%d\n", 99);
        fclose(fp);
        fp = fopen("C:\\wow64_crt.tmp", "rb");
        CHECK(fp != NULL, "fopen read failed");

        if (fp) {
            char line[64] = {0};
            CHECK(fgets(line, sizeof(line), fp) != NULL && strcmp(line, "line=99\n") == 0,
                  "fgets mismatch: '%s'", line);
            fclose(fp);
        }

        remove("C:\\wow64_crt.tmp");
    }

    /* 5. Dynamic 32-bit DLL loading, relocations, __stdcall/__cdecl, PE32 TLS */
    HMODULE hdll = LoadLibraryA("wow64dll.dll");
    CHECK(hdll != NULL, "LoadLibraryA(wow64dll.dll) failed err=%lu", (unsigned long)GetLastError());

    if (hdll) {
        typedef int(__stdcall * pfn_add_t)(int, int);
        typedef int(__cdecl * pfn_mul_t)(int, int);
        typedef LONG(__stdcall * pfn_cnt_t)(void);
        typedef const char *(__stdcall * pfn_str_t)(void);
        pfn_add_t p_add = (pfn_add_t)GetProcAddress(hdll, "wow64_dll_add");
        pfn_mul_t p_mul = (pfn_mul_t)GetProcAddress(hdll, "wow64_dll_mul");
        pfn_cnt_t p_pa = (pfn_cnt_t)GetProcAddress(hdll, "wow64_dll_proc_attaches");
        pfn_str_t p_str = (pfn_str_t)GetProcAddress(hdll, "wow64_dll_reloc_str");
        g_dll_tls_get = (pfn_tls_get_t)GetProcAddress(hdll, "wow64_dll_tls_get");
        g_dll_tls_set = (pfn_tls_set_t)GetProcAddress(hdll, "wow64_dll_tls_set");

        CHECK(p_add && p_add(17, 25) == 42, "wow64_dll_add failed");
        CHECK(p_mul && p_mul(6, 7) == 42, "wow64_dll_mul failed");
        CHECK(p_pa && p_pa() == 1, "wow64dll DllMain proc attach count != 1");
        CHECK(p_str && strcmp(p_str(), "wow64-reloc-ok") == 0,
              "wow64dll reloc string mismatch: '%s'", p_str ? p_str() : "(null)");
        CHECK(g_dll_tls_get && g_dll_tls_get() == 0x12345678u,
              "wow64dll static TLS initial value mismatch");

        if (g_dll_tls_set) {
            g_dll_tls_set(0xCAFEBABEu);
        }

        CHECK(g_dll_tls_get && g_dll_tls_get() == 0xCAFEBABEu,
              "wow64dll static TLS write mismatch");
    }

    /* 6. Multithreading, CRITICAL_SECTION, SRWLOCK, TLS, WaitForMultipleObjects */
    InitializeCriticalSection(&g_cs);
    g_tls_idx = TlsAlloc();
    CHECK(g_tls_idx != TLS_OUT_OF_INDEXES, "TlsAlloc failed");
    TlsSetValue(g_tls_idx, (LPVOID)0x77777777u);

    HANDLE th[4];
    for (int i = 0; i < 4; i++) {
        DWORD tid = 0;
        th[i] = CreateThread(NULL, 0, worker_proc, (LPVOID)(ULONG_PTR)(i + 1), 0, &tid);
        CHECK(th[i] != NULL && tid != 0, "CreateThread %d failed", i);
    }
    DWORD wr = WaitForMultipleObjects(4, th, TRUE, 15000);
    CHECK(wr == WAIT_OBJECT_0, "WaitForMultipleObjects returned 0x%lX", (unsigned long)wr);
    for (int i = 0; i < 4; i++) {
        DWORD ec = 0;
        CHECK(GetExitCodeThread(th[i], &ec) && ec == (DWORD)(101 + i), "thread %d exit code=%lu", i,
              (unsigned long)ec);
        CloseHandle(th[i]);
    }
    CHECK(g_cs_counter == 800, "CRITICAL_SECTION counter=%ld (expected 800)", (long)g_cs_counter);
    CHECK(g_srw_counter == 800, "SRWLOCK counter=%ld (expected 800)", (long)g_srw_counter);
    CHECK(g_tls_errors == 0, "TLS errors=%ld", (long)g_tls_errors);
    CHECK((DWORD)(ULONG_PTR)TlsGetValue(g_tls_idx) == 0x77777777u, "main thread TLS corrupted");

    if (g_dll_tls_get) {
        CHECK(g_dll_tls_get() == 0xCAFEBABEu, "main thread static PE32 TLS corrupted");
    }

    TlsFree(g_tls_idx);
    DeleteCriticalSection(&g_cs);

    if (hdll) {
        FreeLibrary(hdll);
    }

    /* 7. Time & 64-bit EDX:EAX returns */
    ULONGLONG t1 = GetTickCount64();
    LARGE_INTEGER freq, q1, q2;
    CHECK(QueryPerformanceFrequency(&freq) && freq.QuadPart > 0, "QPF failed");
    CHECK(QueryPerformanceCounter(&q1), "QPC 1 failed");
    Sleep(15);
    ULONGLONG t2 = GetTickCount64();
    CHECK(QueryPerformanceCounter(&q2) && q2.QuadPart >= q1.QuadPart, "QPC monotonic failed");
    CHECK(t2 >= t1, "GetTickCount64 went backwards");
    FILETIME ft;
    memset(&ft, 0, sizeof(ft));
    GetSystemTimeAsFileTime(&ft);
    CHECK(ft.dwLowDateTime != 0 || ft.dwHighDateTime != 0, "GetSystemTimeAsFileTime zero");

    /* 8. Cross-architecture & same-architecture CreateProcessA + DLL rejection + msvcrt32 +
     * GetFullPathNameA */
    {
        char full[260] = {0};
        struct {
            char *fp;
            DWORD guard;
        } out = {NULL, 0x11223344u};
        DWORD n =
            GetFullPathNameA("C:\\PetraOS\\system\\wow64test.exe", sizeof(full), full, &out.fp);
        CHECK(n > 0 && out.fp != NULL && strcmp(out.fp, "wow64test.exe") == 0 &&
                  out.guard == 0x11223344u,
              "GetFullPathNameA failed n=%lu fp='%s' guard=0x%08lX", (unsigned long)n,
              out.fp ? out.fp : "(null)", (unsigned long)out.guard);
    }
    {
        HMODULE bad64 = LoadLibraryA("mylib.dll");
        CHECK(bad64 == NULL, "64-bit DLL mylib.dll unexpectedly loaded in 32-bit process");

        if (bad64) {
            FreeLibrary(bad64);
        }
    }
    {
        HMODULE hmsv = LoadLibraryA("msvcrt.dll");
        CHECK(hmsv != NULL, "LoadLibraryA(msvcrt.dll) 32-bit failed");

        if (hmsv) {
            typedef int(__cdecl * pfn_sn_t)(char *, size_t, const char *, ...);
            pfn_sn_t p_sn = (pfn_sn_t)GetProcAddress(hmsv, "_snprintf");
            char sbuf[64] = {0};
            CHECK(p_sn && p_sn(sbuf, sizeof(sbuf), "msv32=%d", 2026) > 0 &&
                      strcmp(sbuf, "msv32=2026") == 0,
                  "msvcrt32 _snprintf failed: '%s'", sbuf);
            FreeLibrary(hmsv);
        }
    }
    dc_run_all(dc_check);

    /* 8b. 32-bit CertVerifyTimeValidity (x86 CERT_INFO layout differs from x64). */
    {
        HMODULE hcr = LoadLibraryA("crypt32.dll");
        CHECK(hcr != NULL, "LoadLibraryA(crypt32.dll) 32-bit failed");

        if (hcr) {
            typedef LONG(WINAPI * pfn_cert_time_t)(LPFILETIME, PCERT_INFO);
            pfn_cert_time_t p_cv = (pfn_cert_time_t)GetProcAddress(hcr, "CertVerifyTimeValidity");
            CHECK(p_cv != NULL, "crypt32!CertVerifyTimeValidity 32-bit missing");

            if (p_cv) {
                CERT_INFO ci;
                memset(&ci, 0, sizeof ci);
                const uint64_t t_before = 132223104000000000ULL;
                const uint64_t t_after = 135379296000000000ULL;
                ci.NotBefore.dwLowDateTime = (DWORD)(t_before & 0xFFFFFFFFULL);
                ci.NotBefore.dwHighDateTime = (DWORD)(t_before >> 32);
                ci.NotAfter.dwLowDateTime = (DWORD)(t_after & 0xFFFFFFFFULL);
                ci.NotAfter.dwHighDateTime = (DWORD)(t_after >> 32);

                FILETIME t;
                uint64_t v = t_before - 1;
                t.dwLowDateTime = (DWORD)(v & 0xFFFFFFFFULL);
                t.dwHighDateTime = (DWORD)(v >> 32);
                CHECK(p_cv(&t, &ci) == -1, "32-bit CertVerifyTimeValidity before NotBefore != -1");
                t = ci.NotBefore;
                CHECK(p_cv(&t, &ci) == 0, "32-bit CertVerifyTimeValidity at NotBefore != 0");
                v = t_after + 1;
                t.dwLowDateTime = (DWORD)(v & 0xFFFFFFFFULL);
                t.dwHighDateTime = (DWORD)(v >> 32);
                CHECK(p_cv(&t, &ci) == 1, "32-bit CertVerifyTimeValidity after NotAfter != +1");

                /* NULL pTimeToVerify checks against current UTC time. */
                const uint64_t t_old_lo = 122756256000000000ULL;
                const uint64_t t_old_hi = 124333056000000000ULL;
                ci.NotBefore.dwLowDateTime = (DWORD)(t_old_lo & 0xFFFFFFFFULL);
                ci.NotBefore.dwHighDateTime = (DWORD)(t_old_lo >> 32);
                ci.NotAfter.dwLowDateTime = (DWORD)(t_old_hi & 0xFFFFFFFFULL);
                ci.NotAfter.dwHighDateTime = (DWORD)(t_old_hi >> 32);
                CHECK(p_cv(NULL, &ci) == 1, "32-bit CertVerifyTimeValidity(NULL) expired != +1");

                const uint64_t t_wide_lo = 125911584000000000ULL;
                const uint64_t t_wide_hi = 157469184000000000ULL;
                ci.NotBefore.dwLowDateTime = (DWORD)(t_wide_lo & 0xFFFFFFFFULL);
                ci.NotBefore.dwHighDateTime = (DWORD)(t_wide_lo >> 32);
                ci.NotAfter.dwLowDateTime = (DWORD)(t_wide_hi & 0xFFFFFFFFULL);
                ci.NotAfter.dwHighDateTime = (DWORD)(t_wide_hi >> 32);
                CHECK(p_cv(NULL, &ci) == 0, "32-bit CertVerifyTimeValidity(NULL) valid != 0");
            }

            FreeLibrary(hcr);
        }
    }

    /* 8c. 32-bit LockFileEx/UnlockFileEx (x86 OVERLAPPED layout) and PrivateProfileStringW. */
    {
        const char *lpath = "C:\\wow64_lock.tmp";
        HANDLE h1 = CreateFileA(lpath, GENERIC_READ | GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, CREATE_ALWAYS, 0, NULL);
        CHECK(h1 != INVALID_HANDLE_VALUE, "32-bit lock create h1 failed");

        if (h1 != INVALID_HANDLE_VALUE) {
            DWORD nw = 0, nr = 0;
            WriteFile(h1, "0123456789abcdefghij", 20, &nw, NULL);
            HANDLE h2 =
                CreateFileA(lpath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            NULL, OPEN_EXISTING, 0, NULL);
            CHECK(h2 != INVALID_HANDLE_VALUE, "32-bit lock open h2 failed");

            if (h2 != INVALID_HANDLE_VALUE) {
                OVERLAPPED ov;
                memset(&ov, 0, sizeof ov);
                ov.Offset = 8;
                CHECK(LockFileEx(h1, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 8, 0,
                                 &ov),
                      "32-bit LockFileEx [8..16) failed");
                char b[8] = {0};
                SetFilePointer(h2, 8, NULL, FILE_BEGIN);
                SetLastError(0);
                CHECK(!ReadFile(h2, b, 4, &nr, NULL) && GetLastError() == ERROR_LOCK_VIOLATION,
                      "32-bit locked ReadFile did not fail with ERROR_LOCK_VIOLATION");
                SetFilePointer(h2, 0, NULL, FILE_BEGIN);
                CHECK(ReadFile(h2, b, 4, &nr, NULL) && nr == 4 && memcmp(b, "0123", 4) == 0,
                      "32-bit unlocked ReadFile [0..4) failed");
                CHECK(UnlockFileEx(h1, 0, 8, 0, &ov), "32-bit UnlockFileEx [8..16) failed");
                SetFilePointer(h2, 8, NULL, FILE_BEGIN);
                CHECK(ReadFile(h2, b, 4, &nr, NULL) && nr == 4 && memcmp(b, "89ab", 4) == 0,
                      "32-bit ReadFile after unlock failed");

                /* 32-bit pending overlapped LockFileEx + GetOverlappedResult + CancelIoEx. */
                HANDLE hov = CreateFileA(lpath, GENERIC_READ | GENERIC_WRITE,
                                         FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                                         FILE_FLAG_OVERLAPPED, NULL);
                CHECK(hov != INVALID_HANDLE_VALUE, "32-bit open overlapped handle failed");

                if (hov != INVALID_HANDLE_VALUE) {
                    HANDLE ev = CreateEventA(NULL, TRUE, FALSE, NULL);
                    CHECK(LockFile(h1, 0, 0, 8, 0),
                          "32-bit LockFile before overlapped test failed");
                    OVERLAPPED aov;
                    memset(&aov, 0, sizeof aov);
                    aov.Offset = 0;
                    aov.hEvent = ev;
                    SetLastError(0);
                    CHECK(!LockFileEx(hov, LOCKFILE_EXCLUSIVE_LOCK, 0, 8, 0, &aov) &&
                              GetLastError() == ERROR_IO_PENDING,
                          "32-bit overlapped LockFileEx did not return ERROR_IO_PENDING");
                    DWORD tr = 0;
                    SetLastError(0);
                    CHECK(!GetOverlappedResult(hov, &aov, &tr, FALSE) &&
                              GetLastError() == ERROR_IO_INCOMPLETE,
                          "32-bit GetOverlappedResult(FALSE) while pending failed");
                    CHECK(UnlockFile(h1, 0, 0, 8, 0),
                          "32-bit UnlockFile to complete pending lock failed");
                    CHECK(GetOverlappedResult(hov, &aov, &tr, TRUE),
                          "32-bit GetOverlappedResult after unlock failed");
                    CHECK(UnlockFileEx(hov, 0, 8, 0, &aov), "32-bit UnlockFileEx hov failed");

                    CHECK(LockFile(h1, 0, 0, 8, 0), "32-bit LockFile before CancelIoEx failed");
                    memset(&aov, 0, sizeof aov);
                    aov.Offset = 0;
                    aov.hEvent = ev;
                    SetLastError(0);
                    CHECK(!LockFileEx(hov, LOCKFILE_EXCLUSIVE_LOCK, 0, 8, 0, &aov) &&
                              GetLastError() == ERROR_IO_PENDING,
                          "32-bit overlapped LockFileEx before CancelIoEx failed");
                    CHECK(CancelIoEx(hov, &aov), "32-bit CancelIoEx failed");
                    SetLastError(0);
                    CHECK(
                        !GetOverlappedResult(hov, &aov, &tr, FALSE) &&
                            GetLastError() == ERROR_OPERATION_ABORTED,
                        "32-bit cancelled overlapped lock did not report ERROR_OPERATION_ABORTED");
                    UnlockFile(h1, 0, 0, 8, 0);

                    if (ev) {
                        CloseHandle(ev);
                    }

                    CloseHandle(hov);
                }

                CloseHandle(h2);
            }

            CloseHandle(h1);
            DeleteFileA(lpath);
        }

        test_wow64_ini_and_interlocked();
        test_wow64_format_and_temp_files();
        test_wow64_oleaut_bstr_ordinals();
        test_wow64_shell_folders();
        test_wow64_token_checks();
        test_wow64_stub_ordinal_stack_balance();
        test_wow64_common_dialog_rejections();
    }

    /* 8d. 32-bit user-mode security descriptors (advapi32 -> SysWOW64/ntdll),
       SuspendThread/ResumeThread + QueueUserAPC, and CryptProtectMemory. */
    {
        BYTE sid_w[64];
        DWORD cb_w = sizeof sid_w;
        CHECK(CreateWellKnownSid(WinWorldSid, NULL, sid_w, &cb_w),
              "32-bit CreateWellKnownSid failed");
        BYTE acl_buf[128];
        PACL acl = (PACL)acl_buf;
        CHECK(InitializeAcl(acl, sizeof acl_buf, ACL_REVISION) && IsValidAcl(acl),
              "32-bit InitializeAcl failed");
        CHECK(AddAccessAllowedAce(acl, ACL_REVISION, GENERIC_READ, sid_w),
              "32-bit AddAccessAllowedAce failed");
        LPVOID ace = NULL;
        CHECK(GetAce(acl, 0, &ace) && ace && ((PACCESS_ALLOWED_ACE)ace)->Mask == GENERIC_READ,
              "32-bit GetAce failed");
        SECURITY_DESCRIPTOR sd;
        CHECK(InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION) &&
                  IsValidSecurityDescriptor(&sd) &&
                  SetSecurityDescriptorDacl(&sd, TRUE, acl, FALSE),
              "32-bit SD build failed");
        DWORD rsz = 0;
        BYTE rel[256];
        MakeSelfRelativeSD(&sd, NULL, &rsz);
        CHECK(rsz > 20 && rsz <= sizeof rel && MakeSelfRelativeSD(&sd, rel, &rsz) &&
                  GetSecurityDescriptorLength(rel) == rsz && IsValidSecurityDescriptor(rel),
              "32-bit MakeSelfRelativeSD failed");
        HMODULE hadv = LoadLibraryA("advapi32.dll");
        typedef BOOL(WINAPI * pfn_sddl32_t)(LPCWSTR, DWORD, PSECURITY_DESCRIPTOR *, PULONG);
        pfn_sddl32_t p_sddl =
            hadv ? (pfn_sddl32_t)GetProcAddress(
                       hadv, "ConvertStringSecurityDescriptorToSecurityDescriptorW")
                 : NULL;
        CHECK(p_sddl != NULL, "32-bit GetProcAddress(advapi32, ConvertStringSD)");

        if (p_sddl) {
            PSECURITY_DESCRIPTOR ssd = NULL;
            ULONG ssz = 0;
            CHECK(p_sddl(L"D:(A;;GR;;;WD)", 1, &ssd, &ssz) && ssd && IsValidSecurityDescriptor(ssd),
                  "32-bit SDDL conversion failed");

            if (ssd) {
                LocalFree(ssd);
            }

            PSECURITY_DESCRIPTOR bad = NULL;
            CHECK(!p_sddl(L"D:(BAD)", 1, &bad, &ssz) && bad == NULL,
                  "32-bit malformed SDDL accepted");
        }

        /* 32-bit SuspendThread/ResumeThread + QueueUserAPC */
        g_w64_susp_cnt = 0;
        g_w64_susp_stop = 0;
        g_w64_susp_ev = CreateEventA(NULL, TRUE, FALSE, NULL);
        HANDLE sth = CreateThread(NULL, 0, w64_susp_worker, NULL, 0, NULL);
        CHECK(sth != NULL, "32-bit suspend worker create failed");

        if (sth) {
            WaitForSingleObject(g_w64_susp_ev, 5000);
            while (g_w64_susp_cnt < 2) {
                Sleep(1);
            }
            CHECK(SuspendThread(sth) == 0, "32-bit SuspendThread != 0");
            LONG snap = g_w64_susp_cnt;
            Sleep(35);
            CHECK(g_w64_susp_cnt == snap, "32-bit suspended thread advanced");
            CHECK(ResumeThread(sth) == 1, "32-bit ResumeThread != 1");
            ULONGLONG t0 = GetTickCount64();
            while (g_w64_susp_cnt <= snap + 1 && GetTickCount64() - t0 < 2000) {
                Sleep(2);
            }
            CHECK(g_w64_susp_cnt > snap + 1, "32-bit resumed thread did not advance");
            g_w64_susp_stop = 1;
            WaitForSingleObject(sth, 5000);
            CloseHandle(sth);
        }

        if (g_w64_susp_ev) {
            CloseHandle(g_w64_susp_ev);
        }

        g_w64_apc_val = 0;
        CHECK(QueueUserAPC(w64_apc_cb, GetCurrentThread(), 0x13579BDFu) != 0,
              "32-bit QueueUserAPC failed");
        CHECK(SleepEx(0, TRUE) == WAIT_IO_COMPLETION && g_w64_apc_val == 0x13579BDFu,
              "32-bit SleepEx(0, TRUE) APC delivery failed");

        /* 32-bit CryptProtectData / CryptUnprotectData and CryptProtectMemory */
        HMODULE hcr = LoadLibraryA("crypt32.dll");
        typedef BOOL(WINAPI * pfn_cpd_t)(DATA_BLOB *, LPCWSTR, DATA_BLOB *, PVOID, PVOID, DWORD,
                                         DATA_BLOB *);
        typedef BOOL(WINAPI * pfn_cud_t)(DATA_BLOB *, LPWSTR *, DATA_BLOB *, PVOID, PVOID, DWORD,
                                         DATA_BLOB *);
        typedef BOOL(WINAPI * pfn_cpm_t)(LPVOID, DWORD, DWORD);
        pfn_cpd_t p_cpd = hcr ? (pfn_cpd_t)GetProcAddress(hcr, "CryptProtectData") : NULL;
        pfn_cud_t p_cud = hcr ? (pfn_cud_t)GetProcAddress(hcr, "CryptUnprotectData") : NULL;
        pfn_cpm_t p_prot = hcr ? (pfn_cpm_t)GetProcAddress(hcr, "CryptProtectMemory") : NULL;
        pfn_cpm_t p_unprot = hcr ? (pfn_cpm_t)GetProcAddress(hcr, "CryptUnprotectMemory") : NULL;
        CHECK(p_cpd && p_cud && p_prot && p_unprot, "32-bit DPAPI exports missing");

        if (p_cpd && p_cud) {
            const char msg[] = "wow64-dpapi-secret";
            const char ent[] = "ent32";
            DATA_BLOB in_b = {(DWORD)sizeof(msg), (BYTE *)msg};
            DATA_BLOB ent_b = {(DWORD)sizeof(ent), (BYTE *)ent};
            DATA_BLOB enc_b = {0, NULL}, dec_b = {0, NULL};
            LPWSTR desc = NULL;
            CHECK(p_cpd(&in_b, L"Desc32", &ent_b, NULL, NULL, 0, &enc_b) && enc_b.pbData &&
                      enc_b.cbData > in_b.cbData,
                  "32-bit CryptProtectData failed");

            if (enc_b.pbData) {
                CHECK(p_cud(&enc_b, &desc, &ent_b, NULL, NULL, 0, &dec_b) && dec_b.pbData &&
                          dec_b.cbData == in_b.cbData &&
                          memcmp(dec_b.pbData, msg, in_b.cbData) == 0 && desc != NULL &&
                          wcscmp(desc, L"Desc32") == 0,
                      "32-bit CryptUnprotectData round-trip failed");

                if (dec_b.pbData) {
                    LocalFree(dec_b.pbData);
                }

                if (desc) {
                    LocalFree(desc);
                }

                LocalFree(enc_b.pbData);
            }
        }

        if (p_prot && p_unprot) {
            BYTE buf[32], orig[32];
            for (int i = 0; i < 32; i++) {
                buf[i] = orig[i] = (BYTE)(0x30 + i);
            }
            CHECK(p_prot(buf, 32, 0) && memcmp(buf, orig, 32) != 0,
                  "32-bit CryptProtectMemory did not encrypt");
            CHECK(p_unprot(buf, 32, 0) && memcmp(buf, orig, 32) == 0,
                  "32-bit CryptUnprotectMemory did not restore");
        }

        if (hcr) {
            FreeLibrary(hcr);
        }
    }

    test_wow64_wininet();
    test_wow64_dbghelp();
    test_wow64_shlwapi();
    test_wow64_char_lower();
    test_wow64_sensapi();

    /* Call a shared stub (Beep), a named placeholder (GetConsoleWindow),
       a marked stub without a WoW64 descriptor (SetFileApisToOEM), and real
       non-stubs twice each so the harness verifies 32-bit stub logging. */
    Beep(440, 1);
    Beep(440, 1);
    (void)GetConsoleWindow();
    (void)GetConsoleWindow();
    SetConsoleCtrlHandler(NULL, FALSE);
    SetConsoleCtrlHandler(NULL, FALSE);
    SetFileApisToOEM();
    SetFileApisToOEM();
    (void)AreFileApisANSI();
    (void)AreFileApisANSI();
    (void)IsDebuggerPresent();
    (void)IsDebuggerPresent();

    DWORD ec32 = 0, ec64 = 0;
    CHECK(run_child("wow64test.exe --child 77", &ec32) && ec32 == 77,
          "32-bit child CreateProcessA failed ec=%lu", (unsigned long)ec32);
    CHECK(run_child("hello.exe", &ec64) && ec64 == 0,
          "64-bit child CreateProcessA from 32-bit parent failed ec=%lu", (unsigned long)ec64);

    if (g_failures == 0) {
        printf("WOW64TEST PASS\n");
        return 0;
    }

    printf("WOW64TEST FAIL (%d failures)\n", g_failures);
    return 1;
}

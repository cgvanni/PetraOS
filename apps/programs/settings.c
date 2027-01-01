/* settings.c -- PetraOS Settings.
 *
 * Configures system settings (C:\PetraOS\config\*) and per-user preferences
 * (C:\Home\.petra\*), and displays live hardware and drive information.
 *
 *   settings
 * [--home|--apps|--taskbar|--display|--sound|--wifi|--network|--devices|--ai|--instructions|--privacy|
 *            --system|--compatibility|--advanced]
 *
 * This file: the state, the app list, display and sound. settings_cfg.inl: the settings files.
 * settings_pages.inl: the pages. settings_ai.inl: the pages Instructions and Compatibility.
 */
#include "ui_kit.h"
#include "ui_memo.h"
#include "ai_client.h"
#include "ai_defaults.h"
#include <winsock2.h>
#include <iphlpapi.h>
#include <tlhelp32.h>
#include "../../kernel/core/petra_dev_abi.h"
#include "../../kernel/core/bootstate.h"
#include <commdlg.h>

typedef ULONGLONG(WINAPI *FnPetraAudioQuery)(PetraAudioStateAbi *, unsigned int);
typedef ULONGLONG(WINAPI *FnPetraAudioControl)(unsigned int, unsigned int, unsigned int);
typedef ULONGLONG(WINAPI *FnPetraEnumDevices)(PetraDeviceAbi *, unsigned int);
typedef ULONGLONG(WINAPI *FnPetraDisplayQuery)(PetraDisplayStateAbi *, unsigned int);
typedef ULONGLONG(WINAPI *FnPetraDisplaySetMode)(unsigned int, unsigned int, unsigned int);
typedef ULONGLONG(WINAPI *FnPetraConfigReload)(unsigned int);
typedef ULONGLONG(WINAPI *FnPetraWifiQuery)(PetraWifiStateAbi *, unsigned int);
typedef ULONGLONG(WINAPI *FnPetraWifiControl)(unsigned int, ULONGLONG, ULONGLONG);
typedef ULONGLONG(WINAPI *FnPetraNtfsStatus)(void);
typedef ULONGLONG(WINAPI *FnPetraNtfsPromptMount)(void);
typedef ULONGLONG(WINAPI *FnPetraNtfsDisable)(void);
typedef ULONGLONG(WINAPI *FnPetraUpdateInfo)(PetraUpdateInfoAbi *, unsigned int);
typedef ULONGLONG(WINAPI *FnPetraUpdateSetState)(unsigned int);
typedef ULONGLONG(WINAPI *FnPetraUpdateDmesg)(char *, unsigned int);

#define MAX_APPS    64
#define MAX_DRIVES  16
#define MAX_DEVICES 128
#define CFG_BUF_CAP 16384

#define PETRA_DISP_HZ_CONFIRM 0x80000000u

typedef struct AppEntry {
    int enabled;
    char label[40];
    char path[260];
    char args[128];
    int missing;
} AppEntry;

typedef struct DriveStat {
    char letter;
    int has_space;
    U64 total;
    U64 freeb;
} DriveStat;

/* Window & GDI state */
static HWND g_hwnd;
static int g_cw = 960, g_ch = 650;
static HFONT g_font, g_font_bold, g_font_sm, g_font_lg;
static int g_char_w = 8, g_char_h = 16;
static int g_sm_w = 6, g_sm_h = 13;
static DWORD g_click_ms;
static int g_click_x, g_click_y;
static HDC g_bb_dc;
static HBITMAP g_bb_bmp;
static HGDIOBJ g_bb_old_bmp, g_bb_old_font;
static int g_bb_w, g_bb_h;

/* Navigation & status */
static char g_status[160];
static COLORREF g_status_col = C_SUBTEXT;

/* Applications list state */
static AppEntry g_apps[MAX_APPS];
static int g_napps;
static int g_sel = -1; /* row the keyboard acts on */

/* System info state */
static DWORD g_os_major, g_os_minor, g_os_build;
static char g_petra_ver[32], g_petra_build[32], g_petra_date[48];
static int g_scr_w, g_scr_h;
static DWORD g_cpu_count, g_page_size;
static U64 g_ram_total, g_ram_avail;
static DWORD g_ram_load;
static char g_comp_name[64], g_user_name[64];
static DriveStat g_drives[MAX_DRIVES];
static int g_ndrives;

/* Sound & Display ABI state */
static FnPetraAudioQuery g_fn_aud_query;
static FnPetraAudioControl g_fn_aud_ctl;
static FnPetraEnumDevices g_fn_enum_devs;
static FnPetraDisplayQuery g_fn_disp_query;
static FnPetraDisplaySetMode g_fn_disp_set;
static FnPetraConfigReload g_fn_cfg_reload;
static FnPetraWifiQuery g_fn_wifi_query;
static FnPetraWifiControl g_fn_wifi_ctl;
static FnPetraNtfsStatus g_fn_ntfs_status;
static FnPetraNtfsPromptMount g_fn_ntfs_prompt;
static FnPetraNtfsDisable g_fn_ntfs_disable;
static FnPetraUpdateInfo g_fn_upd_info;
static FnPetraUpdateSetState g_fn_upd_set_state;
static FnPetraUpdateDmesg g_fn_upd_dmesg;

/* Display tab state */
static PetraDisplayStateAbi g_disp;
static int g_disp_ok;
static unsigned int g_disp_sel_w, g_disp_sel_h, g_disp_sel_hz;
static unsigned int g_disp_prev_w, g_disp_prev_h, g_disp_prev_hz;
static int g_disp_confirm_open;
static int g_disp_confirm_sec;

static PetraAudioStateAbi g_aud;
static int g_aud_ok;
static RECT g_snd_track_r;
static int g_snd_drag;

/* Devices state */
static PetraDeviceAbi g_devs[MAX_DEVICES];
static int g_ndevs;

/* Modal Add/Edit dialog state */
static int g_dlg_open;
static int g_dlg_edit_idx; /* -1 = adding new, >= 0 = editing g_apps[idx] */
static int g_dlg_focus;    /* 0 = Name, 1 = Path, 2 = Args */
static char g_dlg_name[40];
static char g_dlg_path[260];
static char g_dlg_args[128];
static UiEdit g_dlg_fields[3];
static char g_dlg_err[128];
static int g_dlg_path_missing;

/* Static I/O buffers (keep stack frames well under 4 KB) */
static char g_cfg_buf[CFG_BUF_CAP];

/* ----------------------------------------------------------- helper utils */

static void inv_all(void)
{
    if (g_hwnd) {
        InvalidateRect(g_hwnd, NULL, FALSE);
    }
}

static void set_status(const char *msg, COLORREF col)
{
    scpy(g_status, msg, (int)sizeof g_status);
    g_status_col = col;

    if (g_hwnd) {
        SetTimer(g_hwnd, 3, 5000, NULL);
    }
}

static int is_builtin_terminal(const char *path) { return sicmp(path, "builtin:terminal") == 0; }

static int has_ext_ci(const char *path, const char *ext)
{
    int n = mlen(path), en = mlen(ext);
    if (n < en) {
        return 0;
    }

    return sicmp(path + n - en, ext) == 0;
}

static int is_script_path(const char *path)
{
    return has_ext_ci(path, ".cmd") || has_ext_ci(path, ".bat") || has_ext_ci(path, ".sh");
}

static void resolve_app_path(const char *raw, char *out, int cap)
{
    int has_colon = 0;
    for (int i = 0; raw[i]; i++) {
        if (raw[i] == ':') {
            has_colon = 1;
            break;
        }
    }

    if (has_colon) {
        scpy(out, raw, cap);
    } else {
        sfmt(out, cap, "C:\\PetraOS\\system\\%s", raw);
    }

    for (int i = 0; out[i]; i++) {
        if (out[i] == '/') {
            out[i] = '\\';
        }
    }
}

static void extract_parent_dir(const char *path, char *out, int cap)
{
    int sep = -1;
    for (int i = 0; path[i]; i++) {
        if (path[i] == '\\' || path[i] == '/') {
            sep = i;
        }
    }

    if (sep < 0) {
        out[0] = 0;
        return;
    }

    int n = sep;
    if (n == 2 && path[1] == ':') {
        n = 3;
    }

    if (n >= cap) {
        n = cap - 1;
    }

    if (n > 0) {
        memcpy(out, path, (size_t)n);
    }

    out[n] = 0;
}

static void label_from_path(const char *path, char *out, int cap)
{
    const char *base = path;
    for (const char *p = path; *p; p++) {
        if (*p == '\\' || *p == '/') {
            base = p + 1;
        }
    }
    int len = mlen(base);
    int dot = len;
    for (int i = len - 1; i > 0; i--) {
        if (base[i] == '.') {
            dot = i;
            break;
        }
    }

    if (dot >= cap) {
        dot = cap - 1;
    }

    for (int i = 0; i < dot; i++) {
        char c = base[i];
        out[i] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
    }
    out[dot] = 0;

    if (out[0] >= 'a' && out[0] <= 'z') {
        out[0] = (char)(out[0] - 32);
    }
}

static void fmt_bytes(U64 b, char *out, int cap)
{
    if (b >= (1ull << 30)) {
        U64 tenths = (b * 10ull) >> 30;
        sfmt(out, cap, "%u.%u GB", (unsigned)(tenths / 10ull), (unsigned)(tenths % 10ull));
    } else if (b >= (1ull << 20)) {
        U64 mb = (b + (1ull << 19)) >> 20;
        sfmt(out, cap, "%u MB", (unsigned)mb);
    } else if (b >= 1024ull) {
        U64 kb = (b + 512ull) >> 10;
        sfmt(out, cap, "%u KB", (unsigned)kb);
    } else {
        sfmt(out, cap, "%u B", (unsigned)b);
    }
}

static void trim_copy(char *dst, int cap, const char *src, int len)
{
    while (len > 0 && (*src == ' ' || *src == '\t')) {
        src++;
        len--;
    }
    while (len > 0 && (src[len - 1] == ' ' || src[len - 1] == '\t')) {
        len--;
    }

    if (len >= cap) {
        len = cap - 1;
    }

    if (len > 0) {
        memcpy(dst, src, (size_t)len);
    }

    dst[len] = 0;
}

/* ------------------------------------------------ PE inspection & config */

static int pe_file_subsystem(const char *path)
{
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return 0;
    }

    BYTE dos[64];

    DWORD got = 0;
    if (!ReadFile(h, dos, sizeof dos, &got, NULL) || got < 64 || dos[0] != 'M' || dos[1] != 'Z') {
        CloseHandle(h);
        return 0;
    }

    DWORD pe_off = (DWORD)dos[FIELD_OFFSET(IMAGE_DOS_HEADER, e_lfanew)] |
                   ((DWORD)dos[FIELD_OFFSET(IMAGE_DOS_HEADER, e_lfanew) + 1] << 8) |
                   ((DWORD)dos[FIELD_OFFSET(IMAGE_DOS_HEADER, e_lfanew) + 2] << 16) |
                   ((DWORD)dos[FIELD_OFFSET(IMAGE_DOS_HEADER, e_lfanew) + 3] << 24);
    if (pe_off < 0x40 || pe_off > 65536) {
        CloseHandle(h);
        return 0;
    }

    if (SetFilePointer(h, (LONG)pe_off, NULL, FILE_BEGIN) == INVALID_SET_FILE_POINTER) {
        CloseHandle(h);
        return 0;
    }

    BYTE hdr[96];

    got = 0;
    if (!ReadFile(h, hdr, sizeof hdr, &got, NULL) || got < 94) {
        CloseHandle(h);
        return 0;
    }

    CloseHandle(h);

    if (hdr[0] != 'P' || hdr[1] != 'E' || hdr[2] != 0 || hdr[3] != 0) {
        return 0;
    }

    WORD machine = (WORD)(hdr[FIELD_OFFSET(IMAGE_NT_HEADERS64, FileHeader.Machine)] |
                          (hdr[FIELD_OFFSET(IMAGE_NT_HEADERS64, FileHeader.Machine) + 1] << 8));

    WORD magic = (WORD)(hdr[FIELD_OFFSET(IMAGE_NT_HEADERS64, OptionalHeader.Magic)] |
                        (hdr[FIELD_OFFSET(IMAGE_NT_HEADERS64, OptionalHeader.Magic) + 1] << 8));
    if (machine != 0x8664 || magic != 0x20B) {
        return 0;
    }

    WORD subsys =
        (WORD)(hdr[FIELD_OFFSET(IMAGE_NT_HEADERS64, OptionalHeader.Subsystem)] |
               (hdr[FIELD_OFFSET(IMAGE_NT_HEADERS64, OptionalHeader.Subsystem) + 1] << 8));
    return (int)subsys;
}

static void refresh_missing_flags(void)
{
    for (int i = 0; i < g_napps; i++) {
        if (is_builtin_terminal(g_apps[i].path)) {
            g_apps[i].missing = 0;
        } else {
            char full[260];
            resolve_app_path(g_apps[i].path, full, (int)sizeof full);
            DWORD attr = GetFileAttributesA(full);
            g_apps[i].missing =
                (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) ? 1 : 0;
        }
    }
}

#include "settings_cfg.inl"

static void seed_default_apps(void)
{
    g_napps = 0;
    g_apps[0].enabled = 1;
    scpy(g_apps[0].label, "Terminal", (int)sizeof g_apps[0].label);
    scpy(g_apps[0].path, "builtin:terminal", (int)sizeof g_apps[0].path);
    g_apps[0].args[0] = 0;
    g_apps[0].missing = 0;
    g_napps = 1;

    WIN32_FIND_DATAA fd;

    HANDLE hf = FindFirstFileA("C:\\PetraOS\\system\\*.exe", &fd);
    if (hf != INVALID_HANDLE_VALUE) {
        do {
            if (g_napps >= MAX_APPS) {
                break;
            }

            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                continue;
            }

            if (sicmp(fd.cFileName, "settings.exe") == 0 || sicmp(fd.cFileName, "chat.exe") == 0) {
                continue; /* always in the menu */
            }

            char full[260];
            sfmt(full, (int)sizeof full, "C:\\PetraOS\\system\\%s", fd.cFileName);

            if (pe_file_subsystem(full) != IMAGE_SUBSYSTEM_WINDOWS_GUI) {
                continue;
            }

            AppEntry *a = &g_apps[g_napps++];
            a->enabled = 1;
            label_from_path(full, a->label, (int)sizeof a->label);
            scpy(a->path, full, (int)sizeof a->path);
            a->args[0] = 0;
            a->missing = 0;
        } while (FindNextFileA(hf, &fd));
        FindClose(hf);
    }

    g_sel = -1;
    refresh_missing_flags();
}

static void load_apps_config(void)
{
    char upath[260];
    usr_cfg_path(upath, (int)sizeof upath, "apps.cfg");

    HANDLE h = CreateFileA(upath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        seed_default_apps();
        set_status("Loaded default applications (apps.cfg will be created on change)", C_SUBTEXT);
        return;
    }

    DWORD total = 0, got = 0;
    while (total < CFG_BUF_CAP - 1 &&
           ReadFile(h, g_cfg_buf + total, (DWORD)(CFG_BUF_CAP - 1 - total), &got, NULL) &&
           got > 0) {
        total += got;
    }
    CloseHandle(h);
    g_cfg_buf[total] = 0;

    g_napps = 0;
    int pos = 0;

    if (total >= 3 && (BYTE)g_cfg_buf[0] == 0xEF && (BYTE)g_cfg_buf[1] == 0xBB &&
        (BYTE)g_cfg_buf[2] == 0xBF) {
        pos = 3;
    }

    while (pos < (int)total && g_napps < MAX_APPS) {
        int start = pos;
        while (pos < (int)total && g_cfg_buf[pos] != '\n' && g_cfg_buf[pos] != '\r') {
            pos++;
        }
        int end = pos;
        while (pos < (int)total && (g_cfg_buf[pos] == '\r' || g_cfg_buf[pos] == '\n')) {
            pos++;
        }

        while (start < end && (g_cfg_buf[start] == ' ' || g_cfg_buf[start] == '\t')) {
            start++;
        }

        if (start >= end || g_cfg_buf[start] == '#') {
            continue;
        }

        const char *s = g_cfg_buf + start;
        int len = end - start;
        int p1 = -1, p2 = -1, p3 = -1;
        for (int i = 0; i < len; i++) {
            if (s[i] == '|') {
                if (p1 < 0) {
                    p1 = i;
                } else if (p2 < 0) {
                    p2 = i;
                } else if (p3 < 0) {
                    p3 = i;
                    break;
                }
            }
        }

        if (p1 < 0 || p2 < 0) {
            continue;
        }

        char en[8];
        trim_copy(en, (int)sizeof en, s, p1);

        if ((en[0] != '0' && en[0] != '1') || en[1] != 0) {
            continue;
        }

        AppEntry tmp;
        memset(&tmp, 0, sizeof tmp);
        tmp.enabled = (en[0] == '1') ? 1 : 0;
        trim_copy(tmp.label, (int)sizeof tmp.label, s + p1 + 1, p2 - (p1 + 1));
        int path_end = p3 >= 0 ? p3 : len;
        trim_copy(tmp.path, (int)sizeof tmp.path, s + p2 + 1, path_end - (p2 + 1));

        if (p3 >= 0) {
            trim_copy(tmp.args, (int)sizeof tmp.args, s + p3 + 1, len - (p3 + 1));
        }

        if (!tmp.label[0] || !tmp.path[0]) {
            continue;
        }

        if (sicmp(tmp.path, "C:\\PetraOS\\system\\settings.exe") == 0 ||
            sicmp(tmp.path, "settings.exe") == 0 ||
            sicmp(tmp.path, "C:\\PetraOS\\system\\chat.exe") == 0 ||
            sicmp(tmp.path, "chat.exe") == 0) {
            continue;
        }

        g_apps[g_napps++] = tmp;
    }

    if (g_napps == 0) {
        seed_default_apps();
        set_status("apps.cfg had no valid entries - loaded defaults", C_YELLOW);
        return;
    }

    refresh_missing_flags();
    g_sel = -1;
    char msg[128];
    sfmt(msg, (int)sizeof msg, "Loaded %d %s from apps.cfg", g_napps,
         g_napps == 1 ? "entry" : "entries");
    set_status(msg, C_SUBTEXT);
}

static void append_sanitized(char *dst, int *pos, int cap, const char *src)
{
    for (int i = 0; src[i] && *pos + 1 < cap; i++) {
        char c = src[i];
        if (c == '|' || c == '\r' || c == '\n') {
            continue;
        }

        dst[(*pos)++] = c;
    }
    dst[*pos] = 0;
}

static void save_apps_config(void)
{
    ensure_usr_cfg_dir();
    char upath[260];
    usr_cfg_path(upath, (int)sizeof upath, "apps.cfg");

    HANDLE h =
        CreateFileA(upath, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD mask = GetLogicalDrives();
        if (!(mask & (1u << 2))) {
            set_status("Note: C: not mounted (changes not persisted)", C_YELLOW);
        } else {
            char msg[128];
            sfmt(msg, (int)sizeof msg, "Save failed (error %u)", (unsigned)GetLastError());
            set_status(msg, C_RED);
        }

        return;
    }

    const char *hdr =
        "# PetraOS Applications Menu configuration\n# Format: enabled|Label|Path|Args\n";
    int pos = mlen(hdr);
    memcpy(g_cfg_buf, hdr, (size_t)pos);

    for (int i = 0; i < g_napps && pos + 8 < CFG_BUF_CAP; i++) {
        g_cfg_buf[pos++] = g_apps[i].enabled ? '1' : '0';
        g_cfg_buf[pos++] = '|';
        append_sanitized(g_cfg_buf, &pos, CFG_BUF_CAP, g_apps[i].label);

        if (pos + 1 < CFG_BUF_CAP) {
            g_cfg_buf[pos++] = '|';
        }

        append_sanitized(g_cfg_buf, &pos, CFG_BUF_CAP, g_apps[i].path);

        if (pos + 1 < CFG_BUF_CAP) {
            g_cfg_buf[pos++] = '|';
        }

        append_sanitized(g_cfg_buf, &pos, CFG_BUF_CAP, g_apps[i].args);

        if (pos + 1 < CFG_BUF_CAP) {
            g_cfg_buf[pos++] = '\n';
        }
    }

    DWORD done = 0, w = 0;
    int ok = 1;
    while (done < (DWORD)pos) {
        if (!WriteFile(h, g_cfg_buf + done, (DWORD)pos - done, &w, NULL) || w == 0) {
            ok = 0;
            break;
        }

        done += w;
    }
    CloseHandle(h);

    if (ok) {
        notify_cfg_reload(PETRA_CFG_RELOAD_APPS);
        char msg[128];
        sfmt(msg, (int)sizeof msg, "Saved %d %s - Applications menu updated", g_napps,
             g_napps == 1 ? "entry" : "entries");
        set_status(msg, C_GREEN);
    } else {
        char msg[128];
        sfmt(msg, (int)sizeof msg, "Write error saving apps.cfg (error %u)",
             (unsigned)GetLastError());
        set_status(msg, C_RED);
    }
}

/* ----------------------------------------------------- system info query */

static void reg_read_str(HKEY hk, const char *name, char *out, DWORD cap)
{
    DWORD type = 0, sz = cap;
    out[0] = 0;

    if (RegQueryValueExA(hk, name, NULL, &type, (LPBYTE)out, &sz) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ) && sz > 0) {
        out[cap - 1] = 0;
    } else {
        out[0] = 0;
    }
}

static void refresh_system_info(void)
{
    OSVERSIONINFOA vi;
    memset(&vi, 0, sizeof vi);
    vi.dwOSVersionInfoSize = sizeof vi;
#pragma warning(push)
#pragma warning(disable : 4996)
    if (GetVersionExA(&vi)) {
        g_os_major = vi.dwMajorVersion;
        g_os_minor = vi.dwMinorVersion;
        g_os_build = vi.dwBuildNumber;
    }

#pragma warning(pop)

    g_petra_ver[0] = g_petra_build[0] = g_petra_date[0] = 0;
    {
        HKEY hk = NULL;
        if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\PetraOS", 0, KEY_READ, &hk) ==
            ERROR_SUCCESS) {
            reg_read_str(hk, "Version", g_petra_ver, (DWORD)sizeof g_petra_ver);
            reg_read_str(hk, "Build", g_petra_build, (DWORD)sizeof g_petra_build);
            reg_read_str(hk, "BuildDate", g_petra_date, (DWORD)sizeof g_petra_date);
            RegCloseKey(hk);
        }
    }

    g_scr_w = GetSystemMetrics(SM_CXSCREEN);
    g_scr_h = GetSystemMetrics(SM_CYSCREEN);

    SYSTEM_INFO si;
    memset(&si, 0, sizeof si);
    GetSystemInfo(&si);
    g_cpu_count = si.dwNumberOfProcessors ? si.dwNumberOfProcessors : 1;
    g_page_size = si.dwPageSize ? si.dwPageSize : 4096;

    MEMORYSTATUSEX ms;
    memset(&ms, 0, sizeof ms);
    ms.dwLength = sizeof ms;

    if (GlobalMemoryStatusEx(&ms)) {
        g_ram_total = ms.ullTotalPhys;
        g_ram_avail = ms.ullAvailPhys;
        g_ram_load = ms.dwMemoryLoad;
    }

    if (!GetEnvironmentVariableA("COMPUTERNAME", g_comp_name, (DWORD)sizeof g_comp_name)) {
        scpy(g_comp_name, "PETRAOS", (int)sizeof g_comp_name);
    }

    if (!GetEnvironmentVariableA("USERNAME", g_user_name, (DWORD)sizeof g_user_name)) {
        scpy(g_user_name, "user", (int)sizeof g_user_name);
    }

    DWORD mask = GetLogicalDrives();
    g_ndrives = 0;
    for (int i = 0; i < 26 && g_ndrives < MAX_DRIVES; i++) {
        if (!(mask & (1u << i))) {
            continue;
        }

        DriveStat *d = &g_drives[g_ndrives++];
        d->letter = (char)('A' + i);
        char root[4] = {d->letter, ':', '\\', 0};
        ULARGE_INTEGER av, tot, fr;

        if (GetDiskFreeSpaceExA(root, &av, &tot, &fr) && tot.QuadPart > 0) {
            d->has_space = 1;
            d->total = tot.QuadPart;
            d->freeb = av.QuadPart;
        } else {
            d->has_space = 0;
            d->total = 0;
            d->freeb = 0;
        }
    }
}

/* ----------------------------------------------------- launch & actions */

typedef struct SettingsLaunchReq {
    char full[260];
    char cwd[260];
    char cmdline[420];
    int use_cwd;
} SettingsLaunchReq;

static DWORD WINAPI settings_launch_worker(LPVOID arg)
{
    SettingsLaunchReq *req = (SettingsLaunchReq *)arg;
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    memset(&pi, 0, sizeof pi);
    si.cb = sizeof si;

    if (CreateProcessA(req->full, req->cmdline, NULL, NULL, FALSE, 0, NULL,
                       req->use_cwd ? req->cwd : NULL, &si, &pi)) {
        if (pi.hProcess) {
            CloseHandle(pi.hProcess);
        }

        if (pi.hThread) {
            CloseHandle(pi.hThread);
        }
    }

    HeapFree(GetProcessHeap(), 0, req);
    return 0;
}

static void launch_exe_path(const char *raw_path, const char *args, const char *label)
{
    SettingsLaunchReq *req = (SettingsLaunchReq *)HeapAlloc(GetProcessHeap(), 0, sizeof *req);
    if (!req) {
        set_status("Out of memory launching application", C_RED);
        return;
    }

    resolve_app_path(raw_path, req->full, (int)sizeof req->full);

    DWORD attr = GetFileAttributesA(req->full);
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) {
        char msg[128];
        sfmt(msg, (int)sizeof msg, "Not found: %s", req->full);
        set_status(msg, C_RED);
        HeapFree(GetProcessHeap(), 0, req);
        return;
    }

    extract_parent_dir(req->full, req->cwd, (int)sizeof req->cwd);
    req->use_cwd = req->cwd[0] && sicmp(req->cwd, "C:\\PetraOS\\system") != 0 &&
                   sicmp(req->cwd, "C:\\PetraOS\\system\\") != 0;

    if (args && args[0]) {
        sfmt(req->cmdline, (int)sizeof req->cmdline, "\"%s\" %s", req->full, args);
    } else {
        sfmt(req->cmdline, (int)sizeof req->cmdline, "\"%s\"", req->full);
    }

    HANDLE th = CreateThread(NULL, 0, settings_launch_worker, req, 0, NULL);
    if (th) {
        CloseHandle(th);
        char msg[128];
        sfmt(msg, (int)sizeof msg, "Launching %s...", label);
        set_status(msg, C_GREEN);
    } else {
        HeapFree(GetProcessHeap(), 0, req);
        char msg[128];
        sfmt(msg, (int)sizeof msg, "Failed to launch %s", label);
        set_status(msg, C_RED);
    }
}

static void refresh_audio_state(void)
{
    if (!g_fn_aud_query) {
        g_aud_ok = 0;
        return;
    }

    memset(&g_aud, 0, sizeof g_aud);
    g_aud_ok = g_fn_aud_query(&g_aud, (unsigned int)sizeof g_aud) ? 1 : 0;
}

static void refresh_devices(void)
{
    if (!g_fn_enum_devs) {
        g_ndevs = 0;
        return;
    }

    g_ndevs = (int)g_fn_enum_devs(g_devs, MAX_DEVICES);
    if (g_ndevs < 0) {
        g_ndevs = 0;
    }

    if (g_ndevs > MAX_DEVICES) {
        g_ndevs = MAX_DEVICES;
    }
}

static void snd_set_vol_from_x(int mx)
{
    int tw = g_snd_track_r.right - g_snd_track_r.left;
    if (tw <= 0 || !g_fn_aud_ctl) {
        return;
    }

    int rel = mx - g_snd_track_r.left;
    if (rel < 0) {
        rel = 0;
    }

    if (rel > tw) {
        rel = tw;
    }

    unsigned int v = (unsigned int)((rel * 100 + tw / 2) / tw);
    if (g_aud.master_mute && v > 0) {
        g_fn_aud_ctl(PETRA_AUDIO_CMD_MUTE, 0, 0);
    }

    g_fn_aud_ctl(PETRA_AUDIO_CMD_VOL, v, 0);
    refresh_audio_state();
    inv_all();
}

/* --------------------------------------------------- modal text editing */

static void field_init(UiEdit *f, char *buf, int cap, const char *val)
{
    ui_edit_init(f, buf, cap, val);
    f->forbid = "|";
    f->bg = C_CRUST;
}

static void dlg_update_path_status(void)
{
    char trimmed[260];
    trim_copy(trimmed, (int)sizeof trimmed, g_dlg_path, mlen(g_dlg_path));

    if (!trimmed[0] || is_builtin_terminal(trimmed)) {
        g_dlg_path_missing = 0;
        return;
    }

    char full[260];
    resolve_app_path(trimmed, full, (int)sizeof full);
    DWORD attr = GetFileAttributesA(full);
    g_dlg_path_missing =
        (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) ? 1 : 0;
}

static void open_app_dialog(int edit_idx)
{
    g_dlg_open = 1;
    g_dlg_edit_idx = edit_idx;
    g_dlg_focus = 0;
    g_dlg_err[0] = 0;

    if (edit_idx >= 0 && edit_idx < g_napps) {
        field_init(&g_dlg_fields[0], g_dlg_name, (int)sizeof g_dlg_name, g_apps[edit_idx].label);
        field_init(&g_dlg_fields[1], g_dlg_path, (int)sizeof g_dlg_path, g_apps[edit_idx].path);
        field_init(&g_dlg_fields[2], g_dlg_args, (int)sizeof g_dlg_args, g_apps[edit_idx].args);
    } else {
        field_init(&g_dlg_fields[0], g_dlg_name, (int)sizeof g_dlg_name, "");
        field_init(&g_dlg_fields[1], g_dlg_path, (int)sizeof g_dlg_path, "");
        field_init(&g_dlg_fields[2], g_dlg_args, (int)sizeof g_dlg_args, "");
    }

    dlg_update_path_status();
    inv_all();
}

static void browse_for_program(void)
{
    char file[260], init_dir[260];
    file[0] = 0;
    init_dir[0] = 0;

    if (g_dlg_path[0] && !is_builtin_terminal(g_dlg_path)) {
        char resolved[260];
        resolve_app_path(g_dlg_path, resolved, (int)sizeof resolved);

        DWORD attr = GetFileAttributesA(resolved);
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
            scpy(init_dir, resolved, (int)sizeof init_dir);
        } else {
            extract_parent_dir(resolved, init_dir, (int)sizeof init_dir);
        }
    }

    if (!init_dir[0]) {
        scpy(init_dir, "C:\\", (int)sizeof init_dir);
    }

    OPENFILENAMEA ofn;
    memset(&ofn, 0, sizeof ofn);
    ofn.lStructSize = sizeof ofn;
    ofn.hwndOwner = g_hwnd;
    ofn.lpstrFilter = "Programs & Scripts (*.exe;*.cmd;*.bat;*.sh)\0*.exe;*.cmd;*.bat;*.sh\0All "
                      "Files (*.*)\0*.*\0\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = (DWORD)sizeof file;
    ofn.lpstrInitialDir = init_dir;
    ofn.lpstrTitle = "Select Program or Script";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;

    if (GetOpenFileNameA(&ofn) && file[0]) {
        field_init(&g_dlg_fields[1], g_dlg_path, (int)sizeof g_dlg_path, file);

        if (!g_dlg_name[0]) {
            char auto_lbl[40];
            label_from_path(file, auto_lbl, (int)sizeof auto_lbl);
            field_init(&g_dlg_fields[0], g_dlg_name, (int)sizeof g_dlg_name, auto_lbl);
        }

        g_dlg_err[0] = 0;
        g_dlg_focus = 0;
        dlg_update_path_status();
        inv_all();
    }
}

static void commit_app_dialog(void)
{
    char lbl[40], path[260], args[128];
    trim_copy(lbl, (int)sizeof lbl, g_dlg_name, mlen(g_dlg_name));
    trim_copy(path, (int)sizeof path, g_dlg_path, mlen(g_dlg_path));
    trim_copy(args, (int)sizeof args, g_dlg_args, mlen(g_dlg_args));

    if (!lbl[0] || !path[0]) {
        scpy(g_dlg_err, "Display Name and Program/Script Path are required.",
             (int)sizeof g_dlg_err);
        inv_all();
        return;
    }

    if (sicmp(path, "C:\\PetraOS\\system\\settings.exe") == 0 || sicmp(path, "settings.exe") == 0) {
        scpy(g_dlg_err, "Settings is already pinned in the Applications menu.",
             (int)sizeof g_dlg_err);
        inv_all();
        return;
    }

    if (sicmp(path, "C:\\PetraOS\\system\\chat.exe") == 0 || sicmp(path, "chat.exe") == 0) {
        scpy(g_dlg_err, "Petra AI (chat.exe) is already pinned in the Applications menu.",
             (int)sizeof g_dlg_err);
        inv_all();
        return;
    }

    if (g_dlg_edit_idx >= 0 && g_dlg_edit_idx < g_napps) {
        scpy(g_apps[g_dlg_edit_idx].label, lbl, (int)sizeof g_apps[0].label);
        scpy(g_apps[g_dlg_edit_idx].path, path, (int)sizeof g_apps[0].path);
        scpy(g_apps[g_dlg_edit_idx].args, args, (int)sizeof g_apps[0].args);
        g_sel = g_dlg_edit_idx;
    } else {
        if (g_napps >= MAX_APPS) {
            scpy(g_dlg_err, "Maximum of 64 applications reached.", (int)sizeof g_dlg_err);
            inv_all();
            return;
        }

        AppEntry *a = &g_apps[g_napps];
        a->enabled = 1;
        scpy(a->label, lbl, (int)sizeof a->label);
        scpy(a->path, path, (int)sizeof a->path);
        scpy(a->args, args, (int)sizeof a->args);
        g_sel = g_napps++;
    }

    g_dlg_open = 0;
    refresh_missing_flags();
    save_apps_config();
    inv_all();
}

static void refresh_display_state(int sync_sel)
{
    if (!g_fn_disp_query) {
        g_disp_ok = 0;
        return;
    }

    PetraDisplayStateAbi st;
    memset(&st, 0, sizeof st);

    if (g_fn_disp_query(&st, (unsigned int)sizeof st)) {
        g_disp = st;
        g_disp_ok = 1;

        if (sync_sel || !g_disp_sel_w || !g_disp_sel_h || !g_disp_sel_hz) {
            g_disp_sel_w = st.cur_w;
            g_disp_sel_h = st.cur_h;
            g_disp_sel_hz = st.cur_hz;
        }
    } else {
        g_disp_ok = 0;
    }
}

static void save_display_config(unsigned int w, unsigned int h, unsigned int hz)
{
    ensure_sys_cfg_dir();

    HANDLE hf = CreateFileA(DISP_CFG_PATH, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) {
        set_status("Failed to save display.cfg", C_RED);
        return;
    }

    char buf[128];
    sfmt(buf, (int)sizeof buf, "width=%u\r\nheight=%u\r\nhz=%u\r\n", w, h, hz);
    DWORD wr = 0, need = (DWORD)mlen(buf);
    int ok = WriteFile(hf, buf, need, &wr, NULL) && wr == need;
    CloseHandle(hf);

    if (!ok) {
        set_status("Failed to write display.cfg", C_RED);
    }
}

static void disp_revert_now(void)
{
    KillTimer(g_hwnd, 2);
    g_disp_confirm_open = 0;
    g_disp_confirm_sec = 0;

    if (g_fn_disp_set && g_disp_prev_w && g_disp_prev_h) {
        g_fn_disp_set(g_disp_prev_w, g_disp_prev_h, g_disp_prev_hz);
    }

    refresh_display_state(1);
    refresh_system_info();
    inv_all();
}

static void disp_apply_mode(unsigned int w, unsigned int h, unsigned int hz)
{
    if (!g_fn_disp_set || !g_disp_ok) {
        return;
    }

    if (w == g_disp.cur_w && h == g_disp.cur_h && (hz == 0u || hz == g_disp.cur_hz)) {
        return;
    }

    g_disp_prev_w = g_disp.cur_w;
    g_disp_prev_h = g_disp.cur_h;
    g_disp_prev_hz = g_disp.cur_hz;

    if (!g_fn_disp_set(w, h, hz)) {
        refresh_display_state(1);
        set_status("Display mode change was rejected by driver", C_RED);
        inv_all();
        return;
    }

    refresh_display_state(1);
    refresh_system_info();
    g_disp_confirm_open = 1;
    g_disp_confirm_sec = 10;
    SetTimer(g_hwnd, 2, 1000, NULL);
    inv_all();
}

#include "settings_pages.inl"

/* ----------------------------------------------------------- backbuffer */

static void bb_free(void)
{
    if (g_bb_dc) {
        if (g_bb_old_font) {
            SelectObject(g_bb_dc, g_bb_old_font);
        }

        if (g_bb_old_bmp) {
            SelectObject(g_bb_dc, g_bb_old_bmp);
        }

        if (g_bb_bmp) {
            DeleteObject(g_bb_bmp);
        }

        DeleteDC(g_bb_dc);
    }

    g_bb_dc = NULL;
    g_bb_bmp = NULL;
    g_bb_old_bmp = NULL;
    g_bb_old_font = NULL;
    g_bb_w = g_bb_h = 0;
}

static HDC bb_get(HDC ref)
{
    if (g_bb_dc && g_bb_w == g_cw && g_bb_h == g_ch) {
        return g_bb_dc;
    }

    bb_free();

    if (g_cw <= 0 || g_ch <= 0 || !(g_bb_dc = CreateCompatibleDC(ref))) {
        return NULL;
    }

    if (!(g_bb_bmp = CreateCompatibleBitmap(ref, g_cw, g_ch))) {
        DeleteDC(g_bb_dc);
        g_bb_dc = NULL;
        return NULL;
    }

    g_bb_old_bmp = SelectObject(g_bb_dc, g_bb_bmp);
    g_bb_old_font = SelectObject(g_bb_dc, g_font);
    SetBkMode(g_bb_dc, TRANSPARENT);
    g_bb_w = g_cw;
    g_bb_h = g_ch;
    return g_bb_dc;
}

static void paint(HDC dst, const RECT *rc)
{
    HDC dc = bb_get(dst);
    if (!dc) {
        return;
    }

    draw_window(dc);
    BitBlt(dst, rc->left, rc->top, rc->right - rc->left, rc->bottom - rc->top, dc, rc->left,
           rc->top, SRCCOPY);
}

static LRESULT CALLBACK wndproc(HWND hw, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_SIZE:
        g_cw = LOWORD(lp);
        g_ch = HIWORD(lp);
        inv_all();
        return 0;
    case WM_GETMINMAXINFO:
        ((MINMAXINFO *)lp)->ptMinTrackSize.x = 780;
        ((MINMAXINFO *)lp)->ptMinTrackSize.y = 560;
        return 0;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hw, &ps);
        paint(dc, &ps.rcPaint);
        EndPaint(hw, &ps);
        return 0;
    }
    case WM_DISPLAYCHANGE:
        refresh_display_state(!g_disp_confirm_open);
        refresh_system_info();
        inv_all();
        return 0;
    case WM_SHIM:
        on_shim((int)wp, (char *)lp);
        inv_all();
        return 0;
    case WM_AI:
        on_ai((int)wp, (char *)lp);
        inv_all();
        return 0;
    case WM_WIFI:
        on_wifi_done((int)wp, (int)lp);
        inv_all();
        return 0;
    case WM_UPD:
        on_upd_msg((int)wp);
        inv_all();
        return 0;
    case WM_TIMER:
        if (wp == 1) {
            on_tick();
        } else if (wp == 2 && g_disp_confirm_open) {
            if (--g_disp_confirm_sec <= 0) {
                disp_revert_now();
            }

            inv_all();
        } else if (wp == 3) {
            KillTimer(hw, 3);
            g_status[0] = 0;
            inv_all();
        }

        return 0;
    case WM_MOUSEMOVE: on_mouse_move(hw, (short)LOWORD(lp), (short)HIWORD(lp)); return 0;
    case WM_LBUTTONDOWN: {
        int x = (short)LOWORD(lp), y = (short)HIWORD(lp);
        DWORD now = GetTickCount();
        int twice = now - g_click_ms < 420 && x - g_click_x < 4 && g_click_x - x < 4 &&
                    y - g_click_y < 4 && g_click_y - y < 4;
        g_click_ms = twice ? 0 : now;
        g_click_x = x;
        g_click_y = y;
        on_mouse_down(hw, x, y, twice);
        return 0;
    }
    case WM_LBUTTONUP: on_mouse_up(); return 0;
    case WM_MOUSEWHEEL:
        if (dialog_open() || g_res_open) {
            return 0;
        }

        if (g_page == PG_INSTR && instr_wheel((short)HIWORD(wp) / 120)) {
            inv_all();
            return 0;
        }

        g_pscroll -= (short)HIWORD(wp) / 120 * 60;

        if (g_pscroll < 0) {
            g_pscroll = 0;
        }

        inv_all();
        return 0;
    case WM_CHAR: {
        UiEdit *e = cur_edit();

        if (g_memo_on && !dialog_open()) {
            if (ui_memo_char(&g_memo, wp)) {
                g_memo_new = 1;
                inv_all();
            }
        } else if (e && ui_edit_char(e, wp)) {
            edit_changed();
            inv_all();
        }

        return 0;
    }
    case WM_KEYDOWN: on_key(wp); return 0;
    case WM_SYSKEYDOWN:
        if (wp == VK_UP || wp == VK_DOWN) {
            on_key(wp);
            return 0;
        }

        return DefWindowProcA(hw, msg, wp, lp);
    case WM_DESTROY:
        focus_on(NULL);
        instr_save();

        if (g_disp_confirm_open) {
            disp_revert_now();
        }

        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(hw, msg, wp, lp);
}

void entry(void)
{
    WNDCLASSEXA wc;
    RECT wr = {0, 0, g_cw, g_ch};
    MSG msg;

    g_font = ui_font_ui(14, 0);
    g_font_bold = ui_font_ui(14, 1);
    g_font_sm = ui_font_ui(11, 0);
    g_font_lg = ui_font_ui(20, 0);

    memset(&wc, 0, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
    wc.lpszClassName = "PetraSettings";
    RegisterClassExA(&wc);

    AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, FALSE);

    g_hwnd = CreateWindowExA(0, "PetraSettings", "Settings", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                             CW_USEDEFAULT, CW_USEDEFAULT, wr.right - wr.left, wr.bottom - wr.top,
                             NULL, NULL, wc.hInstance, NULL);
    if (!g_hwnd) {
        ExitProcess(1);
    }

    RECT cr;

    if (GetClientRect(g_hwnd, &cr) && cr.right > 0 && cr.bottom > 0) {
        g_cw = cr.right;
        g_ch = cr.bottom;
    }

    ui_measure_font(g_hwnd, g_font, &g_char_w, &g_char_h);
    ui_measure_font(g_hwnd, g_font_sm, &g_sm_w, &g_sm_h);

    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    if (k32) {
        g_fn_aud_query = (FnPetraAudioQuery)GetProcAddress(k32, "PetraAudioQuery");
        g_fn_aud_ctl = (FnPetraAudioControl)GetProcAddress(k32, "PetraAudioControl");
        g_fn_enum_devs = (FnPetraEnumDevices)GetProcAddress(k32, "PetraEnumDevices");
        g_fn_disp_query = (FnPetraDisplayQuery)GetProcAddress(k32, "PetraDisplayQuery");
        g_fn_disp_set = (FnPetraDisplaySetMode)GetProcAddress(k32, "PetraDisplaySetMode");
        g_fn_cfg_reload = (FnPetraConfigReload)GetProcAddress(k32, "PetraConfigReload");
        g_fn_wifi_query = (FnPetraWifiQuery)GetProcAddress(k32, "PetraWifiQuery");
        g_fn_wifi_ctl = (FnPetraWifiControl)GetProcAddress(k32, "PetraWifiControl");
        g_fn_ntfs_status = (FnPetraNtfsStatus)GetProcAddress(k32, "PetraNtfsStatus");
        g_fn_ntfs_prompt = (FnPetraNtfsPromptMount)GetProcAddress(k32, "PetraNtfsPromptMount");
        g_fn_ntfs_disable = (FnPetraNtfsDisable)GetProcAddress(k32, "PetraNtfsDisable");
        g_fn_upd_info = (FnPetraUpdateInfo)GetProcAddress(k32, "PetraUpdateInfo");
        g_fn_upd_set_state = (FnPetraUpdateSetState)GetProcAddress(k32, "PetraUpdateSetState");
        g_fn_upd_dmesg = (FnPetraUpdateDmesg)GetProcAddress(k32, "PetraUpdateDmesg");
    }

    load_apps_config();
    load_taskbar_config();
    load_env_configs();
    load_sec_config();
    refresh_display_state(1);
    refresh_audio_state();
    refresh_devices();
    refresh_system_info();

    ui_edit_init(&g_search_ed, g_search, (int)sizeof g_search, "");
    ui_edit_init(&g_key_ed, g_ai_key, (int)sizeof g_ai_key, "");
    ui_edit_init(&g_name_ed, g_ai_name, (int)sizeof g_ai_name, "");
    ui_edit_init(&g_ep_ed, g_ai_ep, (int)sizeof g_ai_ep, "");
    g_search_ed.bg = C_BASE;
    load_ai();
    instr_init();

    static const struct {
        const char *arg;
        int page;
    } k_args[] = {{"--home", PG_HOME},
                  {"--apps", PG_APPS},
                  {"--taskbar", PG_TASKBAR},
                  {"--display", PG_DISPLAY},
                  {"--sound", PG_SOUND},
                  {"--wifi", PG_WIFI},
                  {"--network", PG_NETWORK},
                  {"--devices", PG_DEVICES},
                  {"--ai", PG_AI},
                  {"--prompts", PG_INSTR},
                  {"--instructions", PG_INSTR},
                  {"--compatibility", PG_COMPAT},
                  {"--security", PG_PRIVACY},
                  {"--privacy", PG_PRIVACY},
                  {"--system", PG_SYSTEM},
                  {"--updates", PG_UPDATES},
                  {"--environment", PG_ADVANCED},
                  {"--advanced", PG_ADVANCED}};
    const char *cl = GetCommandLineA();
    char arg[260];
    int page = PG_HOME;
    next_arg(&cl, arg, (int)sizeof arg);
    while (next_arg(&cl, arg, (int)sizeof arg)) {
        for (int i = 0; i < (int)(sizeof k_args / sizeof *k_args); i++) {
            if (sicmp(arg, k_args[i].arg) == 0) {
                page = k_args[i].page;
            }
        }
    }
    open_page(page);
    ShowWindow(g_hwnd, SW_SHOW);
    UpdateWindow(g_hwnd);

    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }

    bb_free();
    DeleteObject(g_font);
    DeleteObject(g_font_bold);
    DeleteObject(g_font_sm);
    DeleteObject(g_font_lg);
    ExitProcess(0);
}

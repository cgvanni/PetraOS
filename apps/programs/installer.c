/* installer.c -- PetraOS full-screen Installer.
 *
 * Launched automatically when booted from an Installer USB image (PETRA_INSTALL
 * marker on the boot partition). Uses the narrow kernel installer service
 * (PetraInstallList / Claim / Read / Write / Flush / Release) to erase a chosen
 * internal drive, install the 5-partition A/B layout, copy the ready-made system
 * image + exFAT C: + USB firmware, verify every written byte, and make the drive
 * bootable last.
 *
 * Also supports --headless subcommands for automated QEMU verification using the
 * exact same C disk/install engine.
 */
#define _CRT_SECURE_NO_WARNINGS
#define MINI_HAVE_CRT
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>
#include <stdint.h>
#include <windows.h>
#include "ui_kit.h"
#include "../../kernel/core/bootstate.h"

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;

/* Kernel installer syscalls (resolved from built-in kernel32.dll) */
typedef ULONGLONG(WINAPI *FnInstallList)(PetraInstallDriveAbi *, unsigned int);
typedef u32(WINAPI *FnInstallClaim)(const PetraInstallClaimAbi *);
typedef u32(WINAPI *FnInstallRead)(ULONGLONG, ULONGLONG, void *);
typedef u32(WINAPI *FnInstallWrite)(ULONGLONG, ULONGLONG, const void *);
typedef u32(WINAPI *FnInstallFlush)(void);
typedef u32(WINAPI *FnInstallRelease)(void);
typedef ULONGLONG(WINAPI *FnInstallProbeFw)(PetraInstallFwAbi *, unsigned int);
typedef u32(WINAPI *FnInstallPower)(unsigned int);
typedef ULONGLONG(WINAPI *FnInstallDmesg)(char *, unsigned int);

static FnInstallList g_fn_list;
static FnInstallClaim g_fn_claim;
static FnInstallRead g_fn_read;
static FnInstallWrite g_fn_write;
static FnInstallFlush g_fn_flush;
static FnInstallRelease g_fn_release;
static FnInstallProbeFw g_fn_probe_fw;
static FnInstallPower g_fn_power;
static FnInstallDmesg g_fn_dmesg;

#define SYS_IMG_PATH "C:\\PetraOS\\install\\petraos-system.img"
#define BOOTSEL_PATH "C:\\PetraOS\\install\\bootsel.efi"

#include "installer_disk.inl"
#include "installer_run.inl"

/* ----------------------------------------------------- Palette & Layout */
/* Matches the 6 installer designs (Catppuccin Mocha dark card + lavender accent). */
#define COL_CARD_BG    RGB(26, 27, 41)
#define COL_SIDE_BG    RGB(20, 21, 34)
#define COL_LIST_BG    RGB(21, 22, 35)
#define COL_BORDER     RGB(46, 48, 68)
#define COL_DIVIDER    RGB(38, 40, 58)
#define COL_PILL_BG    RGB(54, 56, 78)
#define COL_TEXT_HI    RGB(240, 242, 250)
#define COL_TEXT_MID   RGB(166, 173, 200)
#define COL_TEXT_DIM   RGB(108, 112, 134)
#define COL_ACCENT     RGB(203, 166, 247) /* lavender/purple primary */
#define COL_ACCENT_HOV RGB(218, 188, 255)
#define COL_BLUE_ICON  RGB(137, 180, 250)
#define COL_GREEN_OK   RGB(166, 227, 161)
#define COL_AMBER      RGB(249, 226, 175)
#define COL_AMBER_BD   RGB(190, 166, 114)
#define COL_AMBER_BG   RGB(30, 29, 40)
#define COL_RED_ERR    RGB(243, 139, 168)
#define COL_BTN_BG     RGB(44, 46, 66)
#define COL_BTN_HOV    RGB(58, 61, 86)
#define COL_BTN_DIS_BG RGB(38, 40, 56)
#define COL_BTN_DIS_FG RGB(108, 112, 134)
#define COL_PART_BOOT  RGB(137, 180, 250)
#define COL_PART_SYS   RGB(203, 166, 247)
#define COL_PART_SPARE RGB(180, 190, 254)
#define COL_PART_DATA  RGB(166, 227, 161)
#define COL_PART_WIN   RGB(249, 226, 175)
#define COL_PART_OTHER RGB(108, 112, 134)

#define SIDE_W 216

enum {
    SCR_DRIVE = 0,
    SCR_FIRMWARE = 1,
    SCR_CONFIRM = 2,
    SCR_INSTALL = 3,
    SCR_DONE = 4,
    SCR_FAILED = 5
};

enum {
    BTN_NONE = 0,
    BTN_SHUTDOWN = 1,
    BTN_BACK = 2,
    BTN_CONTINUE = 3,
    BTN_CHECK_AGAIN = 4,
    BTN_ERASE_INSTALL = 5,
    BTN_RESTART = 6,
    BTN_SAVE_LOG = 7,
    BTN_CHOOSE_OTHER = 8,
    BTN_TRY_AGAIN = 9
};

typedef struct FwItem {
    PetraInstallFwAbi dev;
    int found;
    int n_req;
    int n_found;
} FwItem;

typedef struct HitBtn {
    int id;
    RECT r;
    int enabled;
} HitBtn;

static HWND g_hwnd;
static int g_cw = 900, g_ch = 580;
static HDC g_bb_dc;
static HBITMAP g_bb_bmp;
static HGDIOBJ g_bb_old_bmp;
static int g_bb_w, g_bb_h;
static HFONT g_f_title, g_f_head, g_f_body, g_f_bold, g_f_sm, g_f_sm_bold;

static int g_screen = SCR_DRIVE;
static int g_show_fw_step = 0; /* 1 iff >= 1 firmware set was missing on probe */
static char g_petra_ver[32] = "0.6.0";

static PetraInstallDriveAbi g_drives[PETRA_INSTALL_MAX_DRIVES];
static int g_ndrives;
static int g_sel_drive = -1;
static int g_drv_scroll = 0;
static RECT g_drive_rects[PETRA_INSTALL_MAX_DRIVES];

static FwItem g_fw[PETRA_INSTALL_MAX_FW];
static int g_nfw;
static int g_fw_missing_count;

static UiEdit g_erase_edit;
static char g_erase_buf[32];
static RECT g_erase_rect;

static HitBtn g_btns[8];
static int g_nbtns;
static int g_hover_btn = BTN_NONE;
static int g_hover_drv = -1;
static char g_save_log_msg[128];

/* --------------------------------------------------------- API Binding */

static int bind_installer_apis(void)
{
    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    if (!k32) {
        return 0;
    }

    g_fn_list = (FnInstallList)GetProcAddress(k32, "PetraInstallList");
    g_fn_claim = (FnInstallClaim)GetProcAddress(k32, "PetraInstallClaim");
    g_fn_read = (FnInstallRead)GetProcAddress(k32, "PetraInstallRead");
    g_fn_write = (FnInstallWrite)GetProcAddress(k32, "PetraInstallWrite");
    g_fn_flush = (FnInstallFlush)GetProcAddress(k32, "PetraInstallFlush");
    g_fn_release = (FnInstallRelease)GetProcAddress(k32, "PetraInstallRelease");
    g_fn_probe_fw = (FnInstallProbeFw)GetProcAddress(k32, "PetraInstallProbeFw");
    g_fn_power = (FnInstallPower)GetProcAddress(k32, "PetraInstallPower");
    g_fn_dmesg = (FnInstallDmesg)GetProcAddress(k32, "PetraInstallDmesg");
    return g_fn_list && g_fn_claim && g_fn_read && g_fn_write && g_fn_flush && g_fn_release;
}

static void detect_petra_version(void)
{
    HKEY hk = NULL;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\PetraOS", 0, KEY_READ, &hk) == ERROR_SUCCESS) {
        DWORD type = 0, cb = (DWORD)sizeof g_petra_ver;
        if (RegQueryValueExA(hk, "Version", NULL, &type, (LPBYTE)g_petra_ver, &cb) ==
                ERROR_SUCCESS &&
            type == REG_SZ && g_petra_ver[0]) {
            g_petra_ver[sizeof(g_petra_ver) - 1] = 0;
            RegCloseKey(hk);
            return;
        }

        RegCloseKey(hk);
    }

    const char *v = getenv("PETRA_VERSION");
    if (v && v[0]) {
        snprintf(g_petra_ver, sizeof g_petra_ver, "%s", v);
        return;
    }

    snprintf(g_petra_ver, sizeof g_petra_ver, "0.6.0");
}

/* ----------------------------------------------------- Formatting Helpers */

static void fmt_size_bytes(u64 bytes, char *out, size_t cap)
{
    const u64 TB = 1000ull * 1000ull * 1000ull * 1000ull;
    const u64 GB = 1000ull * 1000ull * 1000ull;
    const u64 MB = 1000ull * 1000ull;

    if (bytes >= TB) {
        u64 t10 = (bytes * 10ull + TB / 2ull) / TB;
        if (t10 % 10ull == 0) {
            snprintf(out, cap, "%llu TB", (unsigned long long)(t10 / 10ull));
        } else {
            snprintf(out, cap, "%llu.%llu TB", (unsigned long long)(t10 / 10ull),
                     (unsigned long long)(t10 % 10ull));
        }
    } else if (bytes >= GB) {
        u64 g = (bytes + GB / 2ull) / GB;
        snprintf(out, cap, "%llu GB", (unsigned long long)g);
    } else {
        u64 m = (bytes + MB / 2ull) / MB;
        if (m == 0) {
            m = 1;
        }

        snprintf(out, cap, "%llu MB", (unsigned long long)m);
    }
}

static void drive_friendly_name(const PetraInstallDriveAbi *d, char *out, size_t cap)
{
    const char *bus = (d->bus_kind == PETRA_BUS_NVME)   ? "NVMe SSD"
                      : (d->bus_kind == PETRA_BUS_SATA) ? "SATA SSD"
                      : (d->bus_kind == PETRA_BUS_USB)  ? "USB drive"
                                                        : "Drive";
    char m[28] = {0};

    if (d->model[0] && _strnicmp(d->model, "QEMU", 4) != 0) {
        snprintf(m, sizeof m, "%s", d->model);
        int len = (int)strlen(m);
        while (len > 0 && m[len - 1] == ' ') {
            m[--len] = 0;
        }
    }

    if (m[0] && d->loc[0]) {
        snprintf(out, cap, "%s - %s (%s, %s)", bus, m, d->name, d->loc);
    } else if (m[0]) {
        snprintf(out, cap, "%s - %s (%s)", bus, m, d->name);
    } else if (d->loc[0]) {
        snprintf(out, cap, "%s (%s, %s)", bus, d->name, d->loc);
    } else {
        snprintf(out, cap, "%s (%s)", bus, d->name);
    }
}

static int drive_is_eligible(const PetraInstallDriveAbi *d)
{
    return (d->flags & (PETRA_DRV_BOOT_DISK | PETRA_DRV_MOUNTED | PETRA_DRV_TOO_SMALL |
                        PETRA_DRV_BAD_SECTOR | PETRA_DRV_UNREADABLE)) == 0;
}

static void drive_subtitle(const PetraInstallDriveAbi *d, char *out, size_t cap,
                           int *amber_tail_pos)
{
    if (amber_tail_pos) {
        *amber_tail_pos = -1;
    }

    if (d->flags & PETRA_DRV_BOOT_DISK) {
        snprintf(out, cap, "The installer is running from this drive");
    } else if (d->flags & PETRA_DRV_MOUNTED) {
        snprintf(out, cap, "Has a mounted volume");
    } else if (d->flags & PETRA_DRV_UNREADABLE) {
        snprintf(out, cap, "Could not read this drive");
    } else if (d->flags & PETRA_DRV_BAD_SECTOR) {
        snprintf(out, cap, "4K-native drive (not supported yet)");
    } else if (d->flags & PETRA_DRV_TOO_SMALL) {
        snprintf(out, cap, "Too small (needs at least %llu GB)",
                 (unsigned long long)(PETRA_MIN_INSTALL_MB / 1024ull));
    } else if (d->part_count == 0) {
        if (d->flags & PETRA_DRV_UNKNOWN_DATA) {
            snprintf(out, cap, "Unrecognized data");
        } else {
            snprintf(out, cap, "Empty");
        }
    } else if (d->flags & PETRA_DRV_HAS_WINDOWS) {
        int n =
            snprintf(out, cap, "%u partition%s, ", d->part_count, d->part_count == 1 ? "" : "s");

        if (amber_tail_pos) {
            *amber_tail_pos = n;
        }

        snprintf(out + n, cap - (size_t)n, "Windows found");
    } else {
        snprintf(out, cap, "%u partition%s", d->part_count, d->part_count == 1 ? "" : "s");
    }
}

/* ----------------------------------------------------- Drive & FW Probing */

static void refresh_drives(void)
{
    g_ndrives = 0;
    g_sel_drive = -1;
    g_drv_scroll = 0;

    if (!g_fn_list) {
        return;
    }

    ULONGLONG r = g_fn_list(g_drives, PETRA_INSTALL_MAX_DRIVES);
    if (r == (ULONGLONG)-1) {
        return;
    }

    g_ndrives = (int)r;
    /* Only preselect automatically when exactly ONE drive is eligible (and scroll
       it into view). When two or more drives are eligible, require an explicit pick. */
    int elig_cnt = 0, elig_idx = -1;
    for (int i = 0; i < g_ndrives; i++) {
        if (drive_is_eligible(&g_drives[i])) {
            elig_cnt++;
            elig_idx = i;
        }
    }

    if (elig_cnt == 1) {
        g_sel_drive = elig_idx;

        if (elig_idx >= 5) {
            g_drv_scroll = elig_idx - 4;
        }
    }
}

static int file_exists_nonempty(const char *path)
{
    WIN32_FILE_ATTRIBUTE_DATA fad;

    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &fad)) {
        return 0;
    }

    if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        return 0;
    }

    return (fad.nFileSizeHigh > 0 || fad.nFileSizeLow > 0) ? 1 : 0;
}

static void check_fw_device_files(FwItem *it)
{
    static const char *const k_navi21[] = {"amdgpu\\sienna_cichlid_sos.bin",
                                           "amdgpu\\sienna_cichlid_ta.bin",
                                           "amdgpu\\sienna_cichlid_smc.bin",
                                           "amdgpu\\sienna_cichlid_rlc.bin",
                                           "amdgpu\\sienna_cichlid_sdma.bin",
                                           "amdgpu\\sienna_cichlid_mec.bin",
                                           "amdgpu\\sienna_cichlid_mec2.bin",
                                           "amdgpu\\sienna_cichlid_pfp.bin",
                                           "amdgpu\\sienna_cichlid_me.bin",
                                           "amdgpu\\sienna_cichlid_ce.bin",
                                           NULL};
    static const char *const k_phoenix[] = {
        "amdgpu\\psp_13_0_4_toc.bin",  "amdgpu\\psp_13_0_4_ta.bin",
        "amdgpu\\gc_11_0_1_imu.bin",   "amdgpu\\gc_11_0_1_rlc.bin",
        "amdgpu\\gc_11_0_1_pfp.bin",   "amdgpu\\gc_11_0_1_me.bin",
        "amdgpu\\gc_11_0_1_mec.bin",   "amdgpu\\sdma_6_0_1.bin",
        "amdgpu\\dcn_3_1_4_dmcub.bin", NULL};
    static const char *const k_phoenix2[] = {
        "amdgpu\\psp_13_0_11_toc.bin", "amdgpu\\psp_13_0_11_ta.bin",
        "amdgpu\\gc_11_0_4_imu.bin",   "amdgpu\\gc_11_0_4_rlc.bin",
        "amdgpu\\gc_11_0_4_pfp.bin",   "amdgpu\\gc_11_0_4_me.bin",
        "amdgpu\\gc_11_0_4_mec.bin",   "amdgpu\\sdma_6_0_1.bin",
        "amdgpu\\dcn_3_1_4_dmcub.bin", NULL};
    static const char *const k_ga102[] = {"nvidia\\ga102\\gsp\\booter_load-535.113.01.bin",
                                          "nvidia\\ga102\\gsp\\booter_unload-535.113.01.bin",
                                          "nvidia\\ga102\\gsp\\bootloader-535.113.01.bin",
                                          "nvidia\\ga102\\gsp\\gsp-535.113.01.bin", NULL};
    static const char *const k_mtk[] = {"mediatek\\WIFI_MT7922_patch_mcu_1_1_hdr.bin",
                                        "mediatek\\WIFI_RAM_CODE_MT7922_1.bin", NULL};
    static const char *const k_iwl_ax201[] = {
        "iwlwifi\\iwlwifi-Qu-b0-hr-b0-77.ucode", "iwlwifi\\iwlwifi-Qu-c0-hr-b0-77.ucode",
        "iwlwifi\\iwlwifi-QuZ-a0-hr-b0-77.ucode", "iwlwifi\\iwlwifi-QuZ-a0-jf-b0-77.ucode", NULL};

    if (it->dev.exact_file[0]) {
        char full[260];
        snprintf(full, sizeof full, "C:\\PetraOS\\firmware\\%s", it->dev.exact_file);
        it->n_req = 1;
        it->n_found = file_exists_nonempty(full) ? 1 : 0;
        it->found = (it->n_found == 1);
        return;
    }

    const char *const *list = NULL;
    switch (it->dev.dev_id) {
    case PETRA_FW_DEV_AMD_NAVI21: list = k_navi21; break;
    case PETRA_FW_DEV_AMD_PHOENIX: list = k_phoenix; break;
    case PETRA_FW_DEV_AMD_PHOENIX2: list = k_phoenix2; break;
    case PETRA_FW_DEV_NV_GA102: list = k_ga102; break;
    case PETRA_FW_DEV_MTK_MT7922: list = k_mtk; break;
    case PETRA_FW_DEV_IWL_AX201: list = k_iwl_ax201; break;
    }
    it->n_req = 0;
    it->n_found = 0;

    if (!list) {
        it->found = 1;
        return;
    }

    for (int i = 0; list[i]; i++) {
        char full[260];
        snprintf(full, sizeof full, "C:\\PetraOS\\firmware\\%s", list[i]);
        it->n_req++;

        if (file_exists_nonempty(full)) {
            it->n_found++;
        }
    }
    it->found = (it->n_found == it->n_req);
}

static void refresh_firmware(void)
{
    g_nfw = 0;
    g_fw_missing_count = 0;

    if (!g_fn_probe_fw) {
        return;
    }

    PetraInstallFwAbi raw[PETRA_INSTALL_MAX_FW];

    ULONGLONG r = g_fn_probe_fw(raw, PETRA_INSTALL_MAX_FW);
    if (r == (ULONGLONG)-1) {
        return;
    }

    g_nfw = (int)r;
    for (int i = 0; i < g_nfw; i++) {
        g_fw[i].dev = raw[i];
        check_fw_device_files(&g_fw[i]);

        if (!g_fw[i].found) {
            g_fw_missing_count++;
        }
    }
}

/* --------------------------------------------------------- Worker Thread */

static DWORD WINAPI install_thread_proc(LPVOID param)
{
    (void)param;
    execute_install_sync(SYS_IMG_PATH, BOOTSEL_PATH, g_petra_ver);
    return 0;
}

static void begin_install_async(void)
{
    if (g_sel_drive < 0 || g_sel_drive >= g_ndrives) {
        return;
    }

    EnterCriticalSection(&g_run.cs);
    g_run.running = 1;
    g_run.finished = 0;
    g_run.succeeded = 0;
    g_run.drive_erased = 0;
    g_run.failed_step = -1;
    g_run.err_code = 0;
    g_run.sys_done_bytes = 0;
    g_run.sys_total_bytes = 0;
    g_run.pct = 0;
    g_run.start_ms = GetTickCount64();
    g_run.log_len = 0;
    g_run.log_buf[0] = 0;
    snprintf(g_run.eta_text, sizeof g_run.eta_text, "0%%, estimating time left");
    g_run.fail_headline[0] = 0;
    g_run.fail_meaning[0] = 0;
    for (int i = 0; i < STEP_COUNT; i++) {
        g_run.step_state[i] = ST_PENDING;
    }
    g_run.target = g_drives[g_sel_drive];
    drive_friendly_name(&g_run.target, g_run.drive_label, sizeof g_run.drive_label);
    g_run.notify_hwnd = g_hwnd;
    LeaveCriticalSection(&g_run.cs);

    g_save_log_msg[0] = 0;
    g_screen = SCR_INSTALL;
    InvalidateRect(g_hwnd, NULL, FALSE);

    HANDLE th = CreateThread(NULL, 0, install_thread_proc, NULL, 0, NULL);
    if (th) {
        CloseHandle(th);
    } else {
        run_fail(STEP_ERASE, PETRA_INST_ERR_IO, "Could not start the installer worker thread.");
    }
}

/* ----------------------------------------------------- Drawing Primitives */

static void draw_round_fill(HDC dc, int x0, int y0, int x1, int y1, int rad, COLORREF col)
{
    HBRUSH br = CreateSolidBrush(col);
    HPEN pen = CreatePen(PS_SOLID, 1, col);
    HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pen);
    RoundRect(dc, x0, y0, x1, y1, rad * 2, rad * 2);
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(br);
    DeleteObject(pen);
}

static void draw_round_box(HDC dc, int x0, int y0, int x1, int y1, int rad, COLORREF fill,
                           COLORREF bd)
{
    HBRUSH br = CreateSolidBrush(fill);
    HPEN pen = CreatePen(PS_SOLID, 1, bd);
    HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pen);
    RoundRect(dc, x0, y0, x1, y1, rad * 2, rad * 2);
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(br);
    DeleteObject(pen);
}

static void draw_hline(HDC dc, int x0, int x1, int y, COLORREF col)
{
    HPEN pen = CreatePen(PS_SOLID, 1, col);
    HGDIOBJ op = SelectObject(dc, pen);
    MoveToEx(dc, x0, y, NULL);
    LineTo(dc, x1, y);
    SelectObject(dc, op);
    DeleteObject(pen);
}

static void draw_checkmark(HDC dc, int cx, int cy, COLORREF col)
{
    HPEN pen = CreatePen(PS_SOLID, 2, col);
    HGDIOBJ op = SelectObject(dc, pen);
    MoveToEx(dc, cx - 5, cy, NULL);
    LineTo(dc, cx - 1, cy + 4);
    LineTo(dc, cx + 6, cy - 4);
    SelectObject(dc, op);
    DeleteObject(pen);
}

static void draw_radio(HDC dc, int cx, int cy, int selected)
{
    HPEN pen = CreatePen(PS_SOLID, 1, selected ? COL_ACCENT : COL_TEXT_DIM);
    HBRUSH br = CreateSolidBrush(COL_LIST_BG);
    HGDIOBJ op = SelectObject(dc, pen), ob = SelectObject(dc, br);
    Ellipse(dc, cx - 7, cy - 7, cx + 7, cy + 7);
    SelectObject(dc, op);
    SelectObject(dc, ob);
    DeleteObject(pen);
    DeleteObject(br);

    if (selected) {
        HBRUSH dot = CreateSolidBrush(COL_ACCENT);
        HPEN dp = CreatePen(PS_SOLID, 1, COL_ACCENT);
        ob = SelectObject(dc, dot);
        op = SelectObject(dc, dp);
        Ellipse(dc, cx - 3, cy - 3, cx + 4, cy + 4);
        SelectObject(dc, ob);
        SelectObject(dc, op);
        DeleteObject(dot);
        DeleteObject(dp);
    }
}

static void draw_text_line(HDC dc, HFONT font, COLORREF col, int x, int y, const char *s)
{
    SelectObject(dc, font);
    SetTextColor(dc, col);
    SetBkMode(dc, TRANSPARENT);
    TextOutA(dc, x, y, s, (int)strlen(s));
}

static int measure_text_w(HDC dc, HFONT font, const char *s)
{
    SIZE sz = {0, 0};
    SelectObject(dc, font);
    GetTextExtentPoint32A(dc, s, (int)strlen(s), &sz);
    return sz.cx;
}

/* Copy `src` into `out`, truncating with "..." so its rendered width in `font`
   never exceeds `max_px`. */
static void fit_text_ellipsis(HDC dc, HFONT font, const char *src, int max_px, char *out,
                              size_t cap)
{
    if (!cap) {
        return;
    }

    if (!src) {
        out[0] = 0;
        return;
    }

    snprintf(out, cap, "%s", src);

    if (max_px <= 0) {
        out[0] = 0;
        return;
    }

    if (measure_text_w(dc, font, out) <= max_px) {
        return;
    }

    int ell_w = measure_text_w(dc, font, "...");
    if (ell_w >= max_px || cap < 4) {
        snprintf(out, cap, "...");
        return;
    }

    int len = (int)strlen(out);
    while (len > 0) {
        len--;
        while (len > 0 && out[len - 1] == ' ') {
            len--;
        }
        out[len] = 0;

        if (len + 3 < (int)cap) {
            memcpy(out + len, "...", 4);

            if (measure_text_w(dc, font, out) <= max_px) {
                return;
            }

            out[len] = 0;
        }
    }
    snprintf(out, cap, "...");
}

static void add_btn(HDC dc, int id, int x, int y, int w, int h, const char *label, int primary,
                    int enabled)
{
    if (g_nbtns < (int)(sizeof(g_btns) / sizeof(g_btns[0]))) {
        g_btns[g_nbtns].id = id;
        g_btns[g_nbtns].r.left = x;
        g_btns[g_nbtns].r.top = y;
        g_btns[g_nbtns].r.right = x + w;
        g_btns[g_nbtns].r.bottom = y + h;
        g_btns[g_nbtns].enabled = enabled;
        g_nbtns++;
    }

    int hov = enabled && (g_hover_btn == id);
    COLORREF bg, bd, fg;

    if (!enabled) {
        bg = COL_BTN_DIS_BG;
        bd = COL_BORDER;
        fg = COL_BTN_DIS_FG;
    } else if (primary) {
        bg = hov ? COL_ACCENT_HOV : COL_ACCENT;
        bd = bg;
        fg = C_CRUST;
    } else {
        bg = hov ? COL_BTN_HOV : COL_BTN_BG;
        bd = COL_BORDER;
        fg = COL_TEXT_HI;
    }

    draw_round_box(dc, x, y, x + w, y + h, 7, bg, bd);
    SelectObject(dc, primary ? g_f_bold : g_f_body);
    SetTextColor(dc, fg);
    SetBkMode(dc, TRANSPARENT);
    RECT tr = {x, y, x + w, y + h};
    DrawTextA(dc, label, -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}

/* ----------------------------------------------------- Screen Renderers */

static void draw_sidebar(HDC dc)
{
    /* Left sidebar panel */
    RECT sr = {0, 0, SIDE_W, g_ch};
    HBRUSH sb = CreateSolidBrush(COL_SIDE_BG);
    FillRect(dc, &sr, sb);
    DeleteObject(sb);
    HPEN divp = CreatePen(PS_SOLID, 1, COL_DIVIDER);
    HGDIOBJ op = SelectObject(dc, divp);
    MoveToEx(dc, SIDE_W - 1, 0, NULL);
    LineTo(dc, SIDE_W - 1, g_ch);
    SelectObject(dc, op);
    DeleteObject(divp);

    /* PetraOS emblem + "Install PetraOS" */
    draw_round_fill(dc, 22, 26, 40, 44, 9, COL_BLUE_ICON);
    draw_round_fill(dc, 27, 31, 35, 39, 4, COL_SIDE_BG);
    draw_text_line(dc, g_f_bold, COL_TEXT_HI, 48, 26, "Install PetraOS");

    /* Step list: omit Firmware if skipped (and not on Firmware screen) */
    const char *names[4];
    int scr_map[4];
    int nsteps = 0;
    names[nsteps] = "Drive";
    scr_map[nsteps++] = SCR_DRIVE;

    if (g_show_fw_step || g_screen == SCR_FIRMWARE) {
        names[nsteps] = "Firmware";
        scr_map[nsteps++] = SCR_FIRMWARE;
    }

    names[nsteps] = "Confirm";
    scr_map[nsteps++] = SCR_CONFIRM;
    names[nsteps] = "Install";
    scr_map[nsteps++] = SCR_INSTALL;

    int cur_rank = (g_screen == SCR_DONE) ? 99 : (g_screen == SCR_FAILED) ? SCR_INSTALL : g_screen;

    int y = 70;
    for (int i = 0; i < nsteps; i++) {
        int active = (cur_rank == scr_map[i]);
        int done = (cur_rank > scr_map[i]);

        if (active) {
            draw_round_fill(dc, 12, y - 5, SIDE_W - 12, y + 29, 7, COL_PILL_BG);
        }

        if (done) {
            draw_checkmark(dc, 29, y + 11, COL_GREEN_OK);
            draw_text_line(dc, g_f_body, COL_TEXT_MID, 50, y + 3, names[i]);
        } else {
            char num[4];
            snprintf(num, sizeof num, "%d", i + 1);
            draw_text_line(dc, active ? g_f_bold : g_f_body, active ? COL_TEXT_HI : COL_TEXT_DIM,
                           26, y + 3, num);
            draw_text_line(dc, active ? g_f_bold : g_f_body, active ? COL_TEXT_HI : COL_TEXT_MID,
                           50, y + 3, names[i]);
        }

        y += 42;
    }
}

static void draw_screen_drive(HDC dc, int cx, int cw)
{
    draw_text_line(dc, g_f_title, COL_TEXT_HI, cx, 30, "Choose a drive");
    draw_text_line(dc, g_f_body, COL_TEXT_MID, cx, 64,
                   "PetraOS uses the whole drive. Everything on it will be erased.");

    int ly = 96;
    int row_h = 62;
    int vis = g_ndrives > 5 ? 5 : g_ndrives;
    int max_sc = g_ndrives > 5 ? (g_ndrives - 5) : 0;

    if (g_drv_scroll < 0) {
        g_drv_scroll = 0;
    }

    if (g_drv_scroll > max_sc) {
        g_drv_scroll = max_sc;
    }

    int list_h = vis > 0 ? vis * row_h : 88;
    draw_round_box(dc, cx, ly, cx + cw, ly + list_h, 9, COL_LIST_BG, COL_BORDER);

    for (int i = 0; i < g_ndrives; i++) {
        g_drive_rects[i].left = g_drive_rects[i].top = g_drive_rects[i].right =
            g_drive_rects[i].bottom = 0;
    }

    if (vis == 0) {
        draw_text_line(dc, g_f_body, COL_TEXT_MID, cx + 20, ly + 34,
                       "No storage drives were detected on this PC.");
    }

    int sb_pad = max_sc > 0 ? 12 : 0;
    for (int row = 0; row < vis; row++) {
        int i = g_drv_scroll + row;
        const PetraInstallDriveAbi *d = &g_drives[i];
        int ry = ly + row * row_h;
        g_drive_rects[i].left = cx;
        g_drive_rects[i].top = ry;
        g_drive_rects[i].right = cx + cw - sb_pad;
        g_drive_rects[i].bottom = ry + row_h;

        if (row > 0) {
            draw_hline(dc, cx + 1, cx + cw - 1 - sb_pad, ry, COL_DIVIDER);
        }

        int elig = drive_is_eligible(d);
        if (elig && g_hover_drv == i && g_sel_drive != i) {
            RECT hr = {cx + 2, ry + 2, cx + cw - 2 - sb_pad, ry + row_h - 2};
            HBRUSH hb = CreateSolidBrush(RGB(30, 32, 48));
            FillRect(dc, &hr, hb);
            DeleteObject(hb);
        }

        if (elig) {
            draw_radio(dc, cx + 24, ry + row_h / 2, g_sel_drive == i);
        }

        char fname[96], ffit[96], sub[128], szs[32];
        int amber_pos = -1;
        drive_friendly_name(d, fname, sizeof fname);
        drive_subtitle(d, sub, sizeof sub, &amber_pos);
        fmt_size_bytes(d->nblocks * (u64)d->block_size, szs, sizeof szs);
        int sw = measure_text_w(dc, g_f_body, szs);
        fit_text_ellipsis(dc, g_f_bold, fname, cw - 48 - sw - 36 - sb_pad, ffit, sizeof ffit);

        draw_text_line(dc, g_f_bold, elig ? COL_TEXT_HI : COL_TEXT_DIM, cx + 48, ry + 13, ffit);

        if (amber_pos >= 0) {
            char prefix[64];
            snprintf(prefix, sizeof prefix, "%.*s", amber_pos, sub);
            draw_text_line(dc, g_f_sm, COL_TEXT_MID, cx + 48, ry + 34, prefix);
            int pw = measure_text_w(dc, g_f_sm, prefix);
            draw_text_line(dc, g_f_sm, COL_AMBER, cx + 48 + pw, ry + 34, sub + amber_pos);
        } else {
            draw_text_line(dc, g_f_sm, elig ? COL_TEXT_MID : COL_TEXT_DIM, cx + 48, ry + 34, sub);
        }

        draw_text_line(dc, g_f_body, elig ? COL_TEXT_MID : COL_TEXT_DIM, cx + cw - 20 - sb_pad - sw,
                       ry + 22, szs);
    }

    if (max_sc > 0) {
        RECT sb_r = {cx + cw - 9, ly + 8, cx + cw - 3, ly + list_h - 8};
        ui_draw_scrollbar(dc, &sb_r, g_ndrives, vis, g_drv_scroll, 0, NULL);
    }

    int any_elig = 0;
    for (int i = 0; i < g_ndrives; i++) {
        if (drive_is_eligible(&g_drives[i])) {
            any_elig = 1;
            break;
        }
    }

    int wy = ly + list_h + 18;

    if (g_sel_drive >= 0 && (g_drives[g_sel_drive].flags & PETRA_DRV_HAS_WINDOWS)) {
        draw_round_box(dc, cx, wy, cx + cw, wy + 86, 9, COL_AMBER_BG, COL_AMBER_BD);
        draw_text_line(dc, g_f_bold, COL_AMBER, cx + 18, wy + 15, "Windows is on this drive");
        RECT wr = {cx + 18, wy + 38, cx + cw - 18, wy + 78};
        SelectObject(dc, g_f_sm);
        SetTextColor(dc, COL_TEXT_MID);
        DrawTextA(dc,
                  "Installing removes Windows and all its files. If you may want it back, make a "
                  "Windows recovery USB first.",
                  -1, &wr, DT_LEFT | DT_WORDBREAK);
    } else if (!any_elig && vis > 0) {
        draw_round_box(dc, cx, wy, cx + cw, wy + 76, 9, COL_LIST_BG, COL_BORDER);
        draw_text_line(dc, g_f_bold, COL_TEXT_HI, cx + 18, wy + 15,
                       "No drive available to install onto");
        draw_text_line(
            dc, g_f_sm, COL_TEXT_MID, cx + 18, wy + 38,
            "Connect an internal NVMe or SATA drive of at least 2 GB (512-byte sectors).");
    }

    int fy = g_ch - 60;
    add_btn(dc, BTN_SHUTDOWN, cx, fy, 108, 36, "Shut down", 0, 1);
    add_btn(dc, BTN_CONTINUE, cx + cw - 108, fy, 108, 36, "Continue", 1, g_sel_drive >= 0);
}

static void draw_screen_firmware(HDC dc, int cx, int cw)
{
    draw_text_line(dc, g_f_title, COL_TEXT_HI, cx, 30, "Firmware for this PC");
    draw_text_line(dc, g_f_body, COL_TEXT_MID, cx, 64,
                   "Some hardware needs files from its maker. The installer looks for them on this "
                   "USB drive.");

    int ly = 98;
    int row_h = 66;
    int shown = g_nfw > 4 ? 4 : g_nfw;
    int list_h = shown > 0 ? shown * row_h : 66;
    draw_round_box(dc, cx, ly, cx + cw, ly + list_h, 9, COL_LIST_BG, COL_BORDER);

    for (int i = 0; i < shown; i++) {
        const FwItem *it = &g_fw[i];
        int ry = ly + i * row_h;

        if (i > 0) {
            draw_hline(dc, cx + 1, cx + cw - 1, ry, COL_DIVIDER);
        }

        draw_text_line(dc, g_f_bold, COL_TEXT_HI, cx + 20, ry + 14, it->dev.name);
        draw_text_line(dc, g_f_sm, COL_TEXT_MID, cx + 20, ry + 36, it->dev.purpose);

        if (it->found) {
            int tw = measure_text_w(dc, g_f_bold, "Found");
            draw_checkmark(dc, cx + cw - 20 - tw - 14, ry + row_h / 2, COL_GREEN_OK);
            draw_text_line(dc, g_f_bold, COL_GREEN_OK, cx + cw - 20 - tw, ry + 23, "Found");
        } else {
            int tw = measure_text_w(dc, g_f_bold, "Not found");
            draw_text_line(dc, g_f_bold, COL_AMBER, cx + cw - 20 - tw, ry + 23, "Not found");
        }
    }

    int ny = ly + list_h + 18;
    draw_round_box(dc, cx, ny, cx + cw, ny + 78, 9, COL_LIST_BG, COL_BORDER);
    char nhead[64];

    if (g_fw_missing_count == 0) {
        snprintf(nhead, sizeof nhead, "All firmware files found");
        draw_text_line(dc, g_f_bold, COL_GREEN_OK, cx + 20, ny + 16, nhead);
        draw_text_line(
            dc, g_f_sm, COL_TEXT_MID, cx + 20, ny + 40,
            "All needed firmware files are on this USB drive and will be copied during install.");
    } else {
        snprintf(nhead, sizeof nhead, "%d file set%s missing", g_fw_missing_count,
                 g_fw_missing_count == 1 ? " is" : "s are");
        draw_text_line(dc, g_f_bold, COL_TEXT_HI, cx + 20, ny + 16, nhead);
        draw_text_line(dc, g_f_sm, COL_TEXT_MID, cx + 20, ny + 40,
                       "You can add it to this USB drive from another PC, or continue and add it "
                       "after installing.");
    }

    int fy = g_ch - 60;
    add_btn(dc, BTN_BACK, cx, fy, 84, 36, "Back", 0, 1);
    add_btn(dc, BTN_CHECK_AGAIN, cx + cw - 108 - 12 - 118, fy, 118, 36, "Check again", 0, 1);
    add_btn(dc, BTN_CONTINUE, cx + cw - 108, fy, 108, 36, "Continue", 1, 1);
}

static void draw_bar_seg(HDC dc, int x0, int y0, int x1, int y1, COLORREF col, const char *label,
                         COLORREF fg)
{
    if (x1 - x0 < 4) {
        return;
    }

    draw_round_fill(dc, x0, y0, x1, y1, 5, col);
    int w = x1 - x0;

    int tw = measure_text_w(dc, g_f_sm_bold, label);
    if (tw + 8 <= w) {
        SelectObject(dc, g_f_sm_bold);
        SetTextColor(dc, fg);
        SetBkMode(dc, TRANSPARENT);
        RECT tr = {x0, y0, x1, y1};
        DrawTextA(dc, label, -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
}

static void draw_screen_confirm(HDC dc, int cx, int cw)
{
    if (g_sel_drive < 0 || g_sel_drive >= g_ndrives) {
        return;
    }

    const PetraInstallDriveAbi *d = &g_drives[g_sel_drive];
    char dname[96], dfit[96], dsz[32], suffix[40], title[144];
    drive_friendly_name(d, dname, sizeof dname);
    fmt_size_bytes(d->nblocks * (u64)d->block_size, dsz, sizeof dsz);
    snprintf(suffix, sizeof suffix, ", %s?", dsz);
    int fixed_w = measure_text_w(dc, g_f_title, "Erase ") + measure_text_w(dc, g_f_title, suffix);
    fit_text_ellipsis(dc, g_f_title, dname, cw - fixed_w, dfit, sizeof dfit);
    snprintf(title, sizeof title, "Erase %s%s", dfit, suffix);

    draw_text_line(dc, g_f_title, COL_TEXT_HI, cx, 30, title);
    draw_text_line(dc, g_f_body, COL_TEXT_MID, cx, 64,
                   (d->flags & PETRA_DRV_HAS_WINDOWS)
                       ? "This can't be undone. Windows and every file on the drive will be gone."
                       : "This can't be undone. Every file on the drive will be gone.");

    /* Partition comparison diagram card */
    int cy = 98, ch = 152;
    draw_round_box(dc, cx, cy, cx + cw, cy + ch, 9, COL_LIST_BG, COL_BORDER);

    int bx = cx + 68, bw = cw - 86, bh = 32;
    int y_now = cy + 20, y_aft = cy + 66;
    draw_text_line(dc, g_f_sm, COL_TEXT_MID, cx + 18, y_now + 8, "Now");
    draw_text_line(dc, g_f_sm, COL_TEXT_MID, cx + 18, y_aft + 8, "After");

    /* Now bar */
    if (d->shown_parts == 0) {
        const char *empty_lbl = (d->flags & PETRA_DRV_UNKNOWN_DATA) ? "Unrecognized data" : "Empty";
        draw_bar_seg(dc, bx, y_now, bx + bw, y_now + bh, COL_DIVIDER, empty_lbl, COL_TEXT_MID);
    } else {
        int np = (int)d->shown_parts;
        u64 total_p = 0;
        for (int i = 0; i < np; i++) {
            total_p += d->parts[i].len_lba;
        }

        if (!total_p) {
            total_p = 1;
        }

        int cur_x = bx;
        for (int i = 0; i < np; i++) {
            int rem_bars = np - 1 - i;
            COLORREF col = COL_PART_OTHER, fg = COL_TEXT_HI;

            if (d->parts[i].kind == PETRA_PART_WINDOWS) {
                col = COL_PART_WIN;
                fg = C_CRUST;
            }

            char seg[48], psz[24];
            fmt_size_bytes(d->parts[i].len_lba * (u64)d->block_size, psz, sizeof psz);

            if (d->parts[i].kind == PETRA_PART_WINDOWS) {
                snprintf(seg, sizeof seg, "Windows, %s", psz);
            } else {
                snprintf(seg, sizeof seg, "%s", d->parts[i].label[0] ? d->parts[i].label : "Data");
            }

            int min_w = measure_text_w(dc, g_f_sm_bold, seg) + 16;
            if (min_w < 50) {
                min_w = 50;
            }

            if (min_w > 86) {
                min_w = 86;
            }

            int w = (int)((u64)(bw - (np - 1) * 3) * d->parts[i].len_lba / total_p);
            if (w < min_w) {
                w = min_w;
            }

            int max_w = (bx + bw) - cur_x - rem_bars * 76;
            if (max_w < min_w) {
                max_w = (bx + bw) - cur_x - rem_bars * 52;
            }

            if (w > max_w) {
                w = max_w;
            }

            if (i == np - 1) {
                w = (bx + bw) - cur_x;
            }

            draw_bar_seg(dc, cur_x, y_now, cur_x + w, y_now + bh, col, seg, fg);
            cur_x += w + 3;
        }
    }

    /* After bar: Boot | System | Spare system | C:, <remaining> */
    u64 c_bytes = d->nblocks * (u64)d->block_size;
    u64 overhead = (PETRA_BOOT_PART_MB + PETRA_STATE_PART_MB + 2 * PETRA_SYS_PART_MB + 2) << 20;
    c_bytes = c_bytes > overhead ? (c_bytes - overhead) : 0;
    char c_lab[48], csz[24];
    fmt_size_bytes(c_bytes, csz, sizeof csz);
    snprintf(c_lab, sizeof c_lab, "C:, %s", csz);

    int w_boot = 62, w_sys = 86, w_spare = 112;
    int x0 = bx;
    draw_bar_seg(dc, x0, y_aft, x0 + w_boot, y_aft + bh, COL_PART_BOOT, "Boot", C_CRUST);
    x0 += w_boot + 3;
    draw_bar_seg(dc, x0, y_aft, x0 + w_sys, y_aft + bh, COL_PART_SYS, "System", C_CRUST);
    x0 += w_sys + 3;
    draw_bar_seg(dc, x0, y_aft, x0 + w_spare, y_aft + bh, COL_PART_SPARE, "Spare system", C_CRUST);
    x0 += w_spare + 3;
    draw_bar_seg(dc, x0, y_aft, bx + bw, y_aft + bh, COL_PART_DATA, c_lab, C_CRUST);

    draw_text_line(
        dc, g_f_sm, COL_TEXT_MID, bx, cy + 114,
        "Updates go to the spare system. If one doesn't start, the PC goes back to the other.");

    /* Type ERASE to continue */
    int ey = cy + ch + 28;
    draw_text_line(dc, g_f_body, COL_TEXT_MID, cx, ey, "Type ERASE to continue");
    g_erase_rect.left = cx;
    g_erase_rect.top = ey + 26;
    g_erase_rect.right = cx + 276;
    g_erase_rect.bottom = ey + 62;
    g_erase_edit.bg = COL_LIST_BG;
    ui_edit_draw(dc, g_f_body, 16, &g_erase_edit, &g_erase_rect, 1, "", COL_ACCENT);

    int match = (strcmp(g_erase_buf, "ERASE") == 0);
    int fy = g_ch - 60;
    add_btn(dc, BTN_BACK, cx, fy, 84, 36, "Back", 0, 1);
    add_btn(dc, BTN_ERASE_INSTALL, cx + cw - 148, fy, 148, 36, "Erase and install", 1, match);
}

static void draw_step_checklist(HDC dc, int cx, int y, int cw, const InstallRunState *st,
                                int failed_mode)
{
    static const char *const k_labels[STEP_COUNT] = {
        "Erase the drive and create partitions",
        "Copy the system",
        "Copy firmware",
        "Check every copied file",
        "Make the drive bootable",
    };
    int row_h = 46;
    int total_h = STEP_COUNT * row_h;
    draw_round_box(dc, cx, y, cx + cw, y + total_h, 9, COL_LIST_BG, COL_BORDER);

    for (int i = 0; i < STEP_COUNT; i++) {
        int ry = y + i * row_h;

        if (i > 0) {
            draw_hline(dc, cx + 1, cx + cw - 1, ry, COL_DIVIDER);
        }

        int s = st->step_state[i];
        COLORREF fg = COL_TEXT_DIM;
        HFONT fn = g_f_body;

        if (s == ST_DONE) {
            draw_checkmark(dc, cx + 22, ry + row_h / 2, COL_GREEN_OK);
            fg = COL_TEXT_MID;
        } else if (s == ST_ACTIVE) {
            draw_round_fill(dc, cx + 18, ry + row_h / 2 - 4, cx + 26, ry + row_h / 2 + 4, 4,
                            COL_ACCENT);
            fg = COL_TEXT_HI;
            fn = g_f_bold;
        } else if (s == ST_FAILED) {
            draw_text_line(dc, g_f_bold, COL_RED_ERR, cx + 19, ry + 13, "!");
            fg = COL_RED_ERR;
            fn = g_f_bold;
        }

        draw_text_line(dc, fn, fg, cx + 44, ry + 14, k_labels[i]);

        if (i == STEP_COPY_SYS && st->sys_total_bytes > 0 &&
            (s == ST_ACTIVE || (failed_mode && s == ST_FAILED))) {
            char detail[48];
            u64 dm = st->sys_done_bytes >> 20;
            u64 tm = st->sys_total_bytes >> 20;

            if (failed_mode && s == ST_FAILED) {
                snprintf(detail, sizeof detail, "Stopped at %llu of %llu MB",
                         (unsigned long long)dm, (unsigned long long)tm);
            } else {
                snprintf(detail, sizeof detail, "%llu of %llu MB", (unsigned long long)dm,
                         (unsigned long long)tm);
            }

            int dw = measure_text_w(dc, g_f_sm, detail);
            draw_text_line(dc, g_f_sm, COL_TEXT_MID, cx + cw - 18 - dw, ry + 15, detail);
        }
    }
}

static void draw_screen_install(HDC dc, int cx, int cw)
{
    InstallRunState snap;
    EnterCriticalSection(&g_run.cs);
    snap = g_run;
    LeaveCriticalSection(&g_run.cs);

    draw_text_line(dc, g_f_title, COL_TEXT_HI, cx, 30, "Installing PetraOS");
    draw_text_line(dc, g_f_body, COL_TEXT_MID, cx, 64,
                   "Don't turn off the PC or unplug the USB drive. Either would leave the drive "
                   "unable to start.");

    /* Progress bar */
    int py = 102;
    draw_round_fill(dc, cx, py, cx + cw, py + 7, 3, COL_DIVIDER);

    int fw = (cw * snap.pct) / 100;
    if (fw > 4) {
        draw_round_fill(dc, cx, py, cx + fw, py + 7, 3, COL_ACCENT);
    }

    draw_text_line(dc, g_f_sm, COL_TEXT_MID, cx, py + 15, snap.eta_text);

    draw_step_checklist(dc, cx, 148, cw, &snap, 0);
}

static void draw_screen_done(HDC dc, int cx, int cw)
{
    char dname[96], dfit[96], dsz[32], dline[128], vline[48], tip[220];
    drive_friendly_name(&g_run.target, dname, sizeof dname);
    fmt_size_bytes(g_run.target.nblocks * (u64)g_run.target.block_size, dsz, sizeof dsz);
    snprintf(vline, sizeof vline, "PetraOS %s", g_petra_ver);
    int vw = measure_text_w(dc, g_f_body, vline);
    int dsz_w = measure_text_w(dc, g_f_sm, ", ") + measure_text_w(dc, g_f_sm, dsz);
    fit_text_ellipsis(dc, g_f_sm, dname, cw - 40 - vw - 24 - dsz_w, dfit, sizeof dfit);
    snprintf(dline, sizeof dline, "%s, %s", dfit, dsz);
    snprintf(tip, sizeof tip,
             "Open the boot menu while it starts (often F7, F11 or F12) and choose the %s. Secure "
             "Boot must stay off.",
             dname);

    draw_text_line(dc, g_f_title, COL_TEXT_HI, cx, 30, "PetraOS is installed");
    draw_text_line(dc, g_f_body, COL_TEXT_MID, cx, 64,
                   "Restart, and unplug the USB drive when the screen goes dark.");

    int cy = 100, row_h = 66;
    draw_round_box(dc, cx, cy, cx + cw, cy + row_h * 2, 9, COL_LIST_BG, COL_BORDER);
    draw_hline(dc, cx + 1, cx + cw - 1, cy + row_h, COL_DIVIDER);

    draw_text_line(dc, g_f_bold, COL_TEXT_HI, cx + 20, cy + 14, "Installed on");
    draw_text_line(dc, g_f_sm, COL_TEXT_MID, cx + 20, cy + 36, dline);
    draw_text_line(dc, g_f_body, COL_TEXT_MID, cx + cw - 20 - vw, cy + 23, vline);

    draw_text_line(dc, g_f_bold, COL_TEXT_HI, cx + 20, cy + row_h + 14, "All files checked");
    draw_text_line(dc, g_f_sm, COL_TEXT_MID, cx + 20, cy + row_h + 36,
                   "Every copied file matches the original");
    draw_checkmark(dc, cx + cw - 26, cy + row_h + row_h / 2, COL_GREEN_OK);

    int ty = cy + row_h * 2 + 26;
    draw_text_line(dc, g_f_bold, COL_TEXT_HI, cx, ty, "If this PC doesn't start PetraOS");
    RECT tr = {cx, ty + 24, cx + cw, ty + 84};
    SelectObject(dc, g_f_body);
    SetTextColor(dc, COL_TEXT_MID);
    DrawTextA(dc, tip, -1, &tr, DT_LEFT | DT_WORDBREAK);

    int fy = g_ch - 60;
    add_btn(dc, BTN_SHUTDOWN, cx, fy, 108, 36, "Shut down", 0, 1);
    add_btn(dc, BTN_RESTART, cx + cw - 122, fy, 122, 36, "Restart now", 1, 1);
}

static void draw_screen_failed(HDC dc, int cx, int cw)
{
    InstallRunState snap;
    EnterCriticalSection(&g_run.cs);
    snap = g_run;
    LeaveCriticalSection(&g_run.cs);

    draw_text_line(dc, g_f_title, COL_TEXT_HI, cx, 30, "The installation stopped");
    draw_text_line(dc, g_f_body, COL_TEXT_MID, cx, 64, snap.fail_headline);

    draw_step_checklist(dc, cx, 98, cw, &snap, 1);

    int my = 98 + STEP_COUNT * 46 + 22;
    draw_text_line(dc, g_f_bold, COL_TEXT_HI, cx, my, "What this means");
    RECT mr = {cx, my + 24, cx + cw, my + 70};
    SelectObject(dc, g_f_body);
    SetTextColor(dc, COL_TEXT_MID);
    DrawTextA(dc, snap.fail_meaning, -1, &mr, DT_LEFT | DT_WORDBREAK);

    if (g_save_log_msg[0]) {
        draw_text_line(dc, g_f_sm, COL_GREEN_OK, cx, g_ch - 88, g_save_log_msg);
    }

    int fy = g_ch - 60;
    add_btn(dc, BTN_SHUTDOWN, cx, fy, 100, 36, "Shut down", 0, 1);
    add_btn(dc, BTN_SAVE_LOG, cx + 110, fy, 136, 36, "Save log to USB", 0, 1);
    add_btn(dc, BTN_CHOOSE_OTHER, cx + cw - 96 - 10 - 166, fy, 166, 36, "Choose another drive", 0,
            1);
    add_btn(dc, BTN_TRY_AGAIN, cx + cw - 96, fy, 96, 36, "Try again", 1, 1);
}

static void paint_all(HDC dc)
{
    g_nbtns = 0;

    /* Full card background */
    RECT cr = {0, 0, g_cw, g_ch};
    HBRUSH bg = CreateSolidBrush(COL_CARD_BG);
    FillRect(dc, &cr, bg);
    DeleteObject(bg);

    draw_sidebar(dc);

    int cx = SIDE_W + 36;
    int cw = g_cw - SIDE_W - 72;
    switch (g_screen) {
    case SCR_DRIVE: draw_screen_drive(dc, cx, cw); break;
    case SCR_FIRMWARE: draw_screen_firmware(dc, cx, cw); break;
    case SCR_CONFIRM: draw_screen_confirm(dc, cx, cw); break;
    case SCR_INSTALL: draw_screen_install(dc, cx, cw); break;
    case SCR_DONE: draw_screen_done(dc, cx, cw); break;
    case SCR_FAILED: draw_screen_failed(dc, cx, cw); break;
    }

    /* Subtle outer card border */
    HPEN bp = CreatePen(PS_SOLID, 1, COL_BORDER);
    HGDIOBJ op = SelectObject(dc, bp), ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
    Rectangle(dc, 0, 0, g_cw, g_ch);
    SelectObject(dc, op);
    SelectObject(dc, ob);
    DeleteObject(bp);
}

/* ----------------------------------------------------- Actions & Events */

static void handle_btn(int id)
{
    switch (id) {
    case BTN_SHUTDOWN:
        if (g_fn_power) {
            g_fn_power(PETRA_POWER_SHUTDOWN);
        }

        break;
    case BTN_RESTART:
        if (g_fn_power) {
            g_fn_power(PETRA_POWER_REBOOT);
        }

        break;
    case BTN_CONTINUE:
        if (g_screen == SCR_DRIVE && g_sel_drive >= 0) {
            refresh_firmware();

            if (g_fw_missing_count > 0) {
                g_show_fw_step = 1;
                g_screen = SCR_FIRMWARE;
            } else {
                g_show_fw_step = 0;
                g_erase_buf[0] = 0;
                ui_edit_init(&g_erase_edit, g_erase_buf, (int)sizeof g_erase_buf, "");
                g_screen = SCR_CONFIRM;
            }

            InvalidateRect(g_hwnd, NULL, FALSE);
        } else if (g_screen == SCR_FIRMWARE) {
            g_erase_buf[0] = 0;
            ui_edit_init(&g_erase_edit, g_erase_buf, (int)sizeof g_erase_buf, "");
            g_screen = SCR_CONFIRM;
            InvalidateRect(g_hwnd, NULL, FALSE);
        }

        break;
    case BTN_CHECK_AGAIN:
        refresh_firmware();
        InvalidateRect(g_hwnd, NULL, FALSE);
        break;
    case BTN_BACK:
        if (g_screen == SCR_FIRMWARE) {
            refresh_drives();
            g_screen = SCR_DRIVE;
        } else if (g_screen == SCR_CONFIRM) {
            if (g_show_fw_step) {
                g_screen = SCR_FIRMWARE;
            } else {
                refresh_drives();
                g_screen = SCR_DRIVE;
            }
        }

        InvalidateRect(g_hwnd, NULL, FALSE);
        break;
    case BTN_ERASE_INSTALL:
        if (g_screen == SCR_CONFIRM && strcmp(g_erase_buf, "ERASE") == 0) {
            begin_install_async();
        }

        break;
    case BTN_SAVE_LOG: {
        char p[64];

        if (save_install_log_to_usb(p, sizeof p)) {
            snprintf(g_save_log_msg, sizeof g_save_log_msg, "Saved log to %s", p);
        } else {
            snprintf(g_save_log_msg, sizeof g_save_log_msg,
                     "Could not write log to the USB drive.");
        }

        InvalidateRect(g_hwnd, NULL, FALSE);
        break;
    }
    case BTN_CHOOSE_OTHER:
        refresh_drives();
        g_screen = SCR_DRIVE;
        InvalidateRect(g_hwnd, NULL, FALSE);
        break;
    case BTN_TRY_AGAIN: {
        /* If nothing was erased yet (e.g. drive changed since selection), return
           to the Drive screen so the user re-selects and re-confirms ERASE. */
        int was_erased = 0, still_running = 0;
        EnterCriticalSection(&g_run.cs);
        was_erased = g_run.drive_erased;
        still_running = g_run.running;
        LeaveCriticalSection(&g_run.cs);

        if (still_running) {
            break;
        }

        if (!was_erased) {
            refresh_drives();
            g_screen = SCR_DRIVE;
            InvalidateRect(g_hwnd, NULL, FALSE);
            break;
        }

        /* Re-list so sig_crc matches the already-erased target drive before retrying. */
        u32 prev_idx = g_run.target.disk_idx;
        u64 prev_gen = g_run.target.gen;
        refresh_drives();
        g_sel_drive = -1;
        for (int i = 0; i < g_ndrives; i++) {
            if (g_drives[i].disk_idx == prev_idx && g_drives[i].gen == prev_gen &&
                drive_is_eligible(&g_drives[i])) {
                g_sel_drive = i;
                break;
            }
        }

        if (g_sel_drive >= 0) {
            begin_install_async();
        } else {
            g_screen = SCR_DRIVE;
            InvalidateRect(g_hwnd, NULL, FALSE);
        }

        break;
    }
    }
}

static void center_window(HWND hw)
{
    int sw = GetSystemMetrics(SM_CXSCREEN);
    int sh = GetSystemMetrics(SM_CYSCREEN);

    if (sw < 640) {
        sw = 1024;
    }

    if (sh < 480) {
        sh = 768;
    }

    int w = 900, h = 580;
    if (w > sw - 32) {
        w = sw - 32;
    }

    if (h > sh - 32) {
        h = sh - 32;
    }

    g_cw = w;
    g_ch = h;
    MoveWindow(hw, (sw - w) / 2, (sh - h) / 2, w, h, TRUE);
}

static LRESULT CALLBACK inst_wndproc(HWND hw, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE: return 0;
    case WM_DISPLAYCHANGE:
        center_window(hw);
        InvalidateRect(hw, NULL, FALSE);
        return 0;
    case WM_APP + 1: {
        int fin = 0, ok = 0;
        EnterCriticalSection(&g_run.cs);
        fin = g_run.finished;
        ok = g_run.succeeded;
        LeaveCriticalSection(&g_run.cs);

        if (g_screen == SCR_INSTALL && fin) {
            g_screen = ok ? SCR_DONE : SCR_FAILED;
        }

        InvalidateRect(hw, NULL, FALSE);
        return 0;
    }
    case WM_MOUSEMOVE: {
        int mx = (short)LOWORD(lp), my = (short)HIWORD(lp);
        int hb = BTN_NONE, hd = -1;
        for (int i = 0; i < g_nbtns; i++) {
            if (g_btns[i].enabled && mx >= g_btns[i].r.left && mx < g_btns[i].r.right &&
                my >= g_btns[i].r.top && my < g_btns[i].r.bottom) {
                hb = g_btns[i].id;
                break;
            }
        }

        if (g_screen == SCR_DRIVE) {
            for (int i = 0; i < g_ndrives; i++) {
                if (drive_is_eligible(&g_drives[i]) &&
                    g_drive_rects[i].right > g_drive_rects[i].left && mx >= g_drive_rects[i].left &&
                    mx < g_drive_rects[i].right && my >= g_drive_rects[i].top &&
                    my < g_drive_rects[i].bottom) {
                    hd = i;
                    break;
                }
            }
        }

        if (hb != g_hover_btn || hd != g_hover_drv) {
            g_hover_btn = hb;
            g_hover_drv = hd;
            InvalidateRect(hw, NULL, FALSE);
        }

        return 0;
    }
    case WM_MOUSEWHEEL: {
        if (g_screen == SCR_DRIVE && g_ndrives > 5) {
            int delta = (short)HIWORD(wp);
            g_drv_scroll += (delta > 0) ? -1 : 1;

            if (g_drv_scroll < 0) {
                g_drv_scroll = 0;
            }

            if (g_drv_scroll > g_ndrives - 5) {
                g_drv_scroll = g_ndrives - 5;
            }

            InvalidateRect(hw, NULL, FALSE);
        }

        return 0;
    }
    case WM_LBUTTONDOWN: {
        int mx = (short)LOWORD(lp), my = (short)HIWORD(lp);
        for (int i = 0; i < g_nbtns; i++) {
            if (g_btns[i].enabled && mx >= g_btns[i].r.left && mx < g_btns[i].r.right &&
                my >= g_btns[i].r.top && my < g_btns[i].r.bottom) {
                handle_btn(g_btns[i].id);
                return 0;
            }
        }

        if (g_screen == SCR_DRIVE) {
            for (int i = 0; i < g_ndrives; i++) {
                if (drive_is_eligible(&g_drives[i]) &&
                    g_drive_rects[i].right > g_drive_rects[i].left && mx >= g_drive_rects[i].left &&
                    mx < g_drive_rects[i].right && my >= g_drive_rects[i].top &&
                    my < g_drive_rects[i].bottom) {
                    g_sel_drive = i;
                    InvalidateRect(hw, NULL, FALSE);
                    return 0;
                }
            }
        }

        return 0;
    }
    case WM_KEYDOWN:
        if (g_screen == SCR_DRIVE && g_ndrives > 5) {
            if (wp == VK_DOWN && g_drv_scroll < g_ndrives - 5) {
                g_drv_scroll++;
                InvalidateRect(hw, NULL, FALSE);
                return 0;
            }

            if (wp == VK_UP && g_drv_scroll > 0) {
                g_drv_scroll--;
                InvalidateRect(hw, NULL, FALSE);
                return 0;
            }
        }

        if (g_screen == SCR_CONFIRM) {
            if (wp == VK_RETURN && strcmp(g_erase_buf, "ERASE") == 0) {
                handle_btn(BTN_ERASE_INSTALL);
                return 0;
            }

            if (ui_edit_keydown(&g_erase_edit, hw, wp, NULL)) {
                InvalidateRect(hw, NULL, FALSE);
            }

            return 0;
        }

        return 0;
    case WM_CHAR:
        if (g_screen == SCR_CONFIRM) {
            if (ui_edit_char(&g_erase_edit, wp)) {
                InvalidateRect(hw, NULL, FALSE);
            }

            return 0;
        }

        return 0;
    case WM_CLOSE:
        /* Never allow closing mid-install. */
        if (g_screen == SCR_INSTALL) {
            return 0;
        }

        DestroyWindow(hw);
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hw, &ps);

        if (!g_bb_dc || g_bb_w != g_cw || g_bb_h != g_ch) {
            if (g_bb_dc) {
                SelectObject(g_bb_dc, g_bb_old_bmp);
                DeleteObject(g_bb_bmp);
                DeleteDC(g_bb_dc);
            }

            g_bb_dc = CreateCompatibleDC(dc);
            g_bb_bmp = CreateCompatibleBitmap(dc, g_cw, g_ch);
            g_bb_old_bmp = SelectObject(g_bb_dc, g_bb_bmp);
            g_bb_w = g_cw;
            g_bb_h = g_ch;
        }

        paint_all(g_bb_dc);
        BitBlt(dc, 0, 0, g_cw, g_ch, g_bb_dc, 0, 0, SRCCOPY);
        EndPaint(hw, &ps);
        return 0;
    }
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcA(hw, msg, wp, lp);
}

/* ------------------------------------------------ Headless QEMU Driver */

static void hprint(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);

    if (n <= 0) {
        return;
    }

    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (h && h != INVALID_HANDLE_VALUE) {
        DWORD wr = 0;
        WriteFile(h, buf, (DWORD)n, &wr, NULL);
    }
}

static int run_headless(const char *cmdline)
{
    if (!bind_installer_apis()) {
        hprint("installer: kernel installer service unavailable\n");
        return 99;
    }

    if (strstr(cmdline, "--list")) {
        refresh_drives();
        hprint("DRIVES=%d\n", g_ndrives);
        for (int i = 0; i < g_ndrives; i++) {
            const PetraInstallDriveAbi *d = &g_drives[i];
            hprint("DRIVE idx=%u name=%s bus=%u bs=%u nblocks=%llu flags=0x%x parts=%u sig=0x%08x "
                   "model=%s\n",
                   d->disk_idx, d->name, d->bus_kind, d->block_size, (unsigned long long)d->nblocks,
                   d->flags, d->part_count, d->sig_crc, d->model);
        }
        return 0;
    }

    if (strstr(cmdline, "--test-safety")) {
        ULONGLONG lr = g_fn_list(g_drives, PETRA_INSTALL_MAX_DRIVES);
        if (lr == (ULONGLONG)-1) {
            u8 sec[512];
            memset(sec, 0, sizeof sec);
            PetraInstallClaimAbi cl = {0, 512, 0, 0, 0, 0};
            u32 rc_c = g_fn_claim(&cl);
            u32 rc_w = g_fn_write(0, 1, sec);
            u32 rc_f = g_fn_flush();
            hprint("SAFETY_DENIED list=-1 claim=%u write=%u flush=%u\n", rc_c, rc_w, rc_f);
            return 5;
        }

        refresh_drives();
        /* 1. Unclaimed write must fail with DENIED. */
        u8 sec[512];
        memset(sec, 0, sizeof sec);

        u32 rc = g_fn_write(0, 1, sec);
        if (rc != PETRA_INST_ERR_DENIED) {
            hprint("SAFETY_FAIL: unclaimed write returned %u\n", rc);
            return 10;
        }

        /* 2. Boot disk claim must be refused (BOOT_DISK or MOUNTED). */
        int checked_boot = 0, checked_elig = 0;
        for (int i = 0; i < g_ndrives; i++) {
            const PetraInstallDriveAbi *d = &g_drives[i];
            PetraInstallClaimAbi cl = {d->disk_idx, d->block_size, d->sig_crc,
                                       0,           d->gen,        d->nblocks};

            if (d->flags & (PETRA_DRV_BOOT_DISK | PETRA_DRV_MOUNTED)) {
                rc = g_fn_claim(&cl);
                if (rc != PETRA_INST_ERR_BOOT_DISK && rc != PETRA_INST_ERR_MOUNTED) {
                    hprint("SAFETY_FAIL: boot/mounted disk %s claim returned %u\n", d->name, rc);
                    return 11;
                }

                checked_boot++;
            } else if (d->flags & PETRA_DRV_TOO_SMALL) {
                rc = g_fn_claim(&cl);
                if (rc != PETRA_INST_ERR_TOO_SMALL) {
                    hprint("SAFETY_FAIL: too-small disk %s claim returned %u\n", d->name, rc);
                    return 12;
                }
            } else if (drive_is_eligible(d) && !checked_elig) {
                /* 3. Wrong sig_crc (changed drive) must be refused with CHANGED. */
                PetraInstallClaimAbi bad = cl;
                bad.sig_crc ^= 0x12345678u;

                rc = g_fn_claim(&bad);
                if (rc != PETRA_INST_ERR_CHANGED) {
                    hprint("SAFETY_FAIL: changed sig_crc claim returned %u\n", rc);
                    return 13;
                }

                /* 4. Valid claim -> out-of-bounds write refused -> release. */
                rc = g_fn_claim(&cl);
                if (rc != PETRA_INST_OK) {
                    hprint("SAFETY_FAIL: valid claim returned %u\n", rc);
                    return 14;
                }

                rc = g_fn_write(d->nblocks, 1, sec);
                if (rc != PETRA_INST_ERR_BOUNDS) {
                    g_fn_release();
                    hprint("SAFETY_FAIL: OOB write returned %u\n", rc);
                    return 15;
                }

                rc = g_fn_write(d->nblocks - 1, 2, sec);
                if (rc != PETRA_INST_ERR_BOUNDS) {
                    g_fn_release();
                    hprint("SAFETY_FAIL: OOB span write returned %u\n", rc);
                    return 16;
                }

                rc = g_fn_release();
                if (rc != PETRA_INST_OK) {
                    hprint("SAFETY_FAIL: release returned %u\n", rc);
                    return 17;
                }

                checked_elig++;
            }
        }
        hprint("SAFETY_OK boot_checked=%d elig_checked=%d\n", checked_boot, checked_elig);
        return (checked_boot > 0) ? 0 : 18;
    }

    const char *ins = strstr(cmdline, "--install ");
    if (ins) {
        char target_name[32];
        ins += 10;
        while (*ins == ' ') {
            ins++;
        }
        int k = 0;
        while (*ins && *ins != ' ' && k < 31) {
            target_name[k++] = *ins++;
        }
        target_name[k] = 0;

        refresh_drives();
        int idx = -1;
        for (int i = 0; i < g_ndrives; i++) {
            if (_stricmp(g_drives[i].name, target_name) == 0) {
                idx = i;
                break;
            }
        }

        if (idx < 0) {
            hprint("INSTALL_ERR: drive %s not found\n", target_name);
            return 20;
        }

        g_sel_drive = idx;
        g_run.target = g_drives[idx];
        drive_friendly_name(&g_run.target, g_run.drive_label, sizeof g_run.drive_label);
        g_run.running = 1;
        g_run.finished = 0;
        g_run.succeeded = 0;
        g_run.drive_erased = 0;
        g_run.start_ms = GetTickCount64();
        for (int i = 0; i < STEP_COUNT; i++) {
            g_run.step_state[i] = ST_PENDING;
        }

        int rc = execute_install_sync(SYS_IMG_PATH, BOOTSEL_PATH, g_petra_ver);
        if (rc == 0) {
            hprint("INSTALL_OK drive=%s ver=%s\n", g_run.target.name, g_petra_ver);
        } else {
            hprint("INSTALL_FAIL rc=%d step=%d erased=%d headline=%s | meaning=%s\n", rc,
                   g_run.failed_step, g_run.drive_erased, g_run.fail_headline, g_run.fail_meaning);

            if (strstr(cmdline, "--save-log-on-fail")) {
                char lp[64];
                int saved = save_install_log_to_usb(lp, sizeof lp);
                hprint("SAVE_LOG ok=%d path=%s\n", saved, lp);
            }
        }

        return rc;
    }

    hprint("usage: installer --headless [--list | --test-safety | --install <drive> "
           "[--save-log-on-fail]]\n");
    return 1;
}

int WINAPI WinMain(HINSTANCE hi, HINSTANCE prev, LPSTR cmdline, int show)
{
    (void)prev;
    (void)show;
    InitializeCriticalSection(&g_run.cs);
    detect_petra_version();

    if (cmdline && strstr(cmdline, "--headless")) {
        return run_headless(cmdline);
    }

    if (!bind_installer_apis()) {
        return 1;
    }

    refresh_drives();
    refresh_firmware();
    ui_edit_init(&g_erase_edit, g_erase_buf, (int)sizeof g_erase_buf, "");

    g_f_title = ui_font_ui(24, 1);
    g_f_head = ui_font_ui(16, 1);
    g_f_body = ui_font_ui(14, 0);
    g_f_bold = ui_font_ui(14, 1);
    g_f_sm = ui_font_ui(12, 0);
    g_f_sm_bold = ui_font_ui(12, 1);

    WNDCLASSA wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = inst_wndproc;
    wc.hInstance = hi;
    wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
    wc.lpszClassName = "PetraInstaller";
    RegisterClassA(&wc);

    g_hwnd = CreateWindowExA(WS_EX_TOPMOST, "PetraInstaller", "Install PetraOS",
                             WS_POPUP | WS_VISIBLE, 0, 0, 900, 580, NULL, NULL, hi, NULL);
    if (!g_hwnd) {
        return 1;
    }

    center_window(g_hwnd);
    ShowWindow(g_hwnd, SW_SHOW);
    UpdateWindow(g_hwnd);

    MSG m;
    while (GetMessageA(&m, NULL, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageA(&m);
    }
    return 0;
}

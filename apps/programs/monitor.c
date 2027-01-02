/* monitor.c - live Resource Monitor & Task Manager for PetraOS (and Windows).
 *
 * Displays:
 *   - Real-time CPU utilization % with 60-sample scrolling history graph
 *   - Real-time physical RAM usage with 60-sample history graph
 *   - Real-time GPU VRAM usage with 60-sample history graph (when GPU present)
 *   - Mounted storage volumes (GetLogicalDrives + GetDiskFreeSpaceExA)
 *   - Sortable live process table with per-process CPU%, RAM, VRAM, and Threads
 */
#include "ui_kit.h"
#include <tlhelp32.h>
#include "../../kernel/gpu/petragpu_abi.h"

#define C_ALT_ROW   RGB(27, 27, 41)
#define C_BLUE_DIM  RGB(39, 52, 82)
#define C_TEAL_DIM  RGB(34, 62, 60)
#define C_MAUVE_DIM RGB(60, 44, 78)
#define C_RED_DIM   RGB(82, 42, 54)

#define HIST_N    60
#define MAX_PROCS 64
#define MAX_VOLS  8
#define HEADER_H  40
#define VOL_ROW_H 28
#define ROW_H     25
#define SCROLL_W  10
#define STATUS_H  24

enum { SORT_PID = 0, SORT_NAME = 1, SORT_CPU = 2, SORT_RAM = 3, SORT_VRAM = 4, SORT_THREADS = 5 };

typedef struct ProcInfo {
    DWORD pid;
    DWORD threads;
    int cpu_x10; /* tenths of a percent (0..1000 = 0.0%..100.0%) */
    U64 ram;     /* resident working set bytes */
    U64 vram;    /* GPU VRAM bytes allocated */
    char name[64];
} ProcInfo;

typedef struct PrevCpu {
    DWORD pid;
    U64 time_100ns;
} PrevCpu;

typedef struct VolInfo {
    char letter;
    U64 total, freeb;
    int has_space;
} VolInfo;

typedef struct PmcEx {
    DWORD cb;
    DWORD PageFaultCount;
    SIZE_T PeakWorkingSetSize;
    SIZE_T WorkingSetSize;
    SIZE_T QuotaPeakPagedPoolUsage;
    SIZE_T QuotaPagedPoolUsage;
    SIZE_T QuotaPeakNonPagedPoolUsage;
    SIZE_T QuotaNonPagedPoolUsage;
    SIZE_T PagefileUsage;
    SIZE_T PeakPagefileUsage;
    SIZE_T PrivateUsage;
} PmcEx;

typedef BOOL(WINAPI *FnGetProcMem)(HANDLE, PmcEx *, DWORD);
typedef ULONGLONG(WINAPI *FnGpuQueryMem)(PetraGpuMemStatAbi *, ULONGLONG);

static HWND g_hwnd;
static HFONT g_font_ui, g_font_ui_bold, g_font_title;
static HFONT g_font_mono, g_font_mono_bold, g_font_pct;
static int g_cw = 960, g_ch = 640;
static int g_ui_h = 16, g_mono_w = 8, g_mono_h = 15, g_pct_h = 19;

/* Dynamic optional APIs */
static FnGetProcMem g_fn_proc_mem;
static FnGpuQueryMem g_fn_gpu_mem;

/* CPU, Memory & VRAM history (0..100) */
static int g_cpu_hist[HIST_N];
static int g_mem_hist[HIST_N];
static int g_vram_hist[HIST_N];
static int g_hist_len;
static int g_cpu_pct, g_mem_pct, g_vram_pct;
static U64 g_prev_idle, g_prev_kern, g_prev_user;
static int g_has_prev_cpu;
static U64 g_mem_total, g_mem_used, g_mem_free;
static int g_gpu_live;
static U64 g_vram_total, g_vram_used, g_vram_free, g_vram_app;
static char g_gpu_name[64];
static DWORD g_ncpus;
static DWORD g_my_pid;
static char g_simd_str[32];
static int g_paused;

/* Per-process CPU delta tracking */
static PrevCpu g_prev_procs[MAX_PROCS];
static int g_nprev_procs;
static U64 g_prev_qpc;
static U64 g_qpc_freq;

/* Volumes */
static VolInfo g_vols[MAX_VOLS];
static int g_nvols;

/* Processes */
static ProcInfo g_procs[MAX_PROCS];
static int g_nprocs;
static int g_total_threads;
static int g_sel_pid = -1;
static int g_hover_row = -1;
static int g_scroll = 0;
static int g_sort_col = SORT_PID;
static int g_sort_desc = 0;
static int g_sb_drag;
static int g_sb_drag_y, g_sb_drag_scroll;

/* Buttons & column headers */
static RECT g_btn_pause, g_btn_refresh, g_btn_kill;
static RECT g_col_rc[6];
static int g_hover_btn;      /* 1 = pause, 2 = refresh, 3 = kill */
static int g_hover_col = -1; /* 0..5 = SORT_* */
static char g_status[128];

/* ----------------------------------------------------------- helpers */

static U64 ft_u64(FILETIME ft) { return ((U64)ft.dwHighDateTime << 32) | (U64)ft.dwLowDateTime; }

static void fmt_bytes(U64 b, char *out)
{
    if (b < 1024ULL) {
        wsprintfA(out, "%u B", (unsigned)b);
    } else if (b < 1024ULL * 1024) {
        wsprintfA(out, "%u KB", (unsigned)(b / 1024));
    } else if (b < 1024ULL * 1024 * 1024) {
        unsigned mb = (unsigned)(b / (1024ULL * 1024));
        wsprintfA(out, "%u MB", mb);
    } else {
        unsigned gb = (unsigned)(b / (1024ULL * 1024 * 1024));
        unsigned d = (unsigned)((b % (1024ULL * 1024 * 1024)) * 10 / (1024ULL * 1024 * 1024));
        wsprintfA(out, "%u.%u GB", gb, d);
    }
}

static void push_hist(int *arr, int val)
{
    if (val < 0) {
        val = 0;
    }

    if (val > 100) {
        val = 100;
    }

    if (g_hist_len < HIST_N) {
        arr[g_hist_len] = val;
    } else {
        for (int i = 1; i < HIST_N; i++) {
            arr[i - 1] = arr[i];
        }
        arr[HIST_N - 1] = val;
    }
}

static void sort_procs(void)
{
    for (int i = 1; i < g_nprocs; i++) {
        ProcInfo key = g_procs[i];
        int j = i - 1;
        while (j >= 0) {
            int cmp = 0;

            if (g_sort_col == SORT_PID) {
                cmp = (g_procs[j].pid > key.pid) ? 1 : (g_procs[j].pid < key.pid ? -1 : 0);
            } else if (g_sort_col == SORT_NAME) {
                cmp = sicmp(g_procs[j].name, key.name);
            } else if (g_sort_col == SORT_CPU) {
                cmp = (g_procs[j].cpu_x10 > key.cpu_x10)
                          ? 1
                          : (g_procs[j].cpu_x10 < key.cpu_x10 ? -1 : 0);
            } else if (g_sort_col == SORT_RAM) {
                cmp = (g_procs[j].ram > key.ram) ? 1 : (g_procs[j].ram < key.ram ? -1 : 0);
            } else if (g_sort_col == SORT_VRAM) {
                cmp = (g_procs[j].vram > key.vram) ? 1 : (g_procs[j].vram < key.vram ? -1 : 0);
            } else {
                cmp = (g_procs[j].threads > key.threads)
                          ? 1
                          : (g_procs[j].threads < key.threads ? -1 : 0);
            }

            if (cmp == 0 && g_sort_col != SORT_PID) {
                cmp = (g_procs[j].pid > key.pid) ? 1 : -1;
            }

            if (g_sort_desc) {
                cmp = -cmp;
            }

            if (cmp <= 0) {
                break;
            }

            g_procs[j + 1] = g_procs[j];
            j--;
        }
        g_procs[j + 1] = key;
    }
}

static int find_sel_index(void)
{
    for (int i = 0; i < g_nprocs; i++) {
        if ((int)g_procs[i].pid == g_sel_pid) {
            return i;
        }
    }
    return -1;
}

static U64 find_prev_cpu(DWORD pid, int *found)
{
    for (int i = 0; i < g_nprev_procs; i++) {
        if (g_prev_procs[i].pid == pid) {
            *found = 1;
            return g_prev_procs[i].time_100ns;
        }
    }
    *found = 0;
    return 0;
}

/* ----------------------------------------------------------- layout */

static int graphs_top(void) { return HEADER_H + 10; }
static int graphs_h(void) { return g_ch >= 540 ? 172 : 142; }
static int vols_top(void) { return graphs_top() + graphs_h() + 10; }
static int vols_h(void) { return g_nvols > 0 ? 30 + g_nvols * VOL_ROW_H + 6 : 0; }
static int procs_top(void) { return vols_top() + (vols_h() ? vols_h() + 10 : 0); }
static int procs_hdr_y(void) { return procs_top() + 36; }
static int procs_list_y(void) { return procs_hdr_y() + 24; }
static int procs_bot(void) { return g_ch - STATUS_H - 10; }

static int procs_vis_rows(void)
{
    int h = procs_bot() - procs_list_y() - 2;
    return h >= ROW_H ? h / ROW_H : 1;
}

static void clamp_scroll(void)
{
    int vis = procs_vis_rows();

    int max_s = g_nprocs - vis;
    if (max_s < 0) {
        max_s = 0;
    }

    if (g_scroll < 0) {
        g_scroll = 0;
    }

    if (g_scroll > max_s) {
        g_scroll = max_s;
    }
}

static void ensure_sel_visible(int idx)
{
    int vis = procs_vis_rows();

    if (idx < 0) {
        return;
    }

    if (idx < g_scroll) {
        g_scroll = idx;
    } else if (idx >= g_scroll + vis) {
        g_scroll = idx - vis + 1;
    }

    clamp_scroll();
}

/* Compute process table column right-edges from list_r. */
typedef struct ColLayout {
    int pid_x0, pid_x1;
    int name_x0, name_x1;
    int cpu_x0, cpu_x1;
    int ram_x0, ram_x1;
    int vram_x0, vram_x1;
    int thr_x0, thr_x1;
    int show_vram;
} ColLayout;

static void compute_cols(int pad, int list_r, ColLayout *c)
{
    int show_vram = g_gpu_live && (list_r - pad) >= 520;
    int w_thr = 86;
    int w_vram = show_vram ? 92 : 0;
    int w_ram = 92;
    int w_cpu = 74;
    int w_pid = 64;

    c->show_vram = show_vram;
    c->thr_x1 = list_r;
    c->thr_x0 = c->thr_x1 - w_thr;
    c->vram_x1 = c->thr_x0;
    c->vram_x0 = c->vram_x1 - w_vram;
    c->ram_x1 = c->vram_x0;
    c->ram_x0 = c->ram_x1 - w_ram;
    c->cpu_x1 = c->ram_x0;
    c->cpu_x0 = c->cpu_x1 - w_cpu;
    c->pid_x0 = pad + 1;
    c->pid_x1 = c->pid_x0 + w_pid;
    c->name_x0 = c->pid_x1;

    c->name_x1 = c->cpu_x0;
    if (c->name_x1 < c->name_x0 + 60) {
        c->name_x1 = c->name_x0 + 60;
    }
}

/* ----------------------------------------------------------- sampling */

static void sample_all(void)
{
    FILETIME fi, fk, fu;

    if (GetSystemTimes(&fi, &fk, &fu)) {
        U64 idle = ft_u64(fi), kern = ft_u64(fk), user = ft_u64(fu);

        if (g_has_prev_cpu) {
            U64 di = idle - g_prev_idle;

            U64 dt = (kern - g_prev_kern) + (user - g_prev_user);
            if (dt > 0) {
                g_cpu_pct = di >= dt ? 0 : (int)((dt - di) * 100 / dt);
            }
        }

        g_prev_idle = idle;
        g_prev_kern = kern;
        g_prev_user = user;
        g_has_prev_cpu = 1;
    }

    MEMORYSTATUSEX ms;
    memset(&ms, 0, sizeof ms);
    ms.dwLength = sizeof ms;

    if (GlobalMemoryStatusEx(&ms)) {
        g_mem_total = ms.ullTotalPhys;
        g_mem_free = ms.ullAvailPhys;
        g_mem_used = g_mem_total > g_mem_free ? g_mem_total - g_mem_free : 0;
        g_mem_pct = g_mem_total > 0 ? (int)(g_mem_used * 100 / g_mem_total) : (int)ms.dwMemoryLoad;
    }

    PetraGpuMemStatAbi gm;
    memset(&gm, 0, sizeof gm);

    if (g_fn_gpu_mem && g_fn_gpu_mem(&gm, sizeof gm) && gm.live && gm.vram_total > 0) {
        g_gpu_live = 1;
        g_vram_total = gm.vram_total;
        g_vram_used = gm.vram_used;
        g_vram_free = gm.vram_free;
        g_vram_app = gm.vram_app;
        g_vram_pct = (int)(g_vram_used * 100 / g_vram_total);
        scpy(g_gpu_name, gm.name, sizeof g_gpu_name);
    } else {
        g_gpu_live = 0;
        g_vram_pct = 0;
    }

    push_hist(g_cpu_hist, g_cpu_pct);
    push_hist(g_mem_hist, g_mem_pct);
    push_hist(g_vram_hist, g_vram_pct);

    if (g_hist_len < HIST_N) {
        g_hist_len++;
    }

    DWORD mask = GetLogicalDrives();
    g_nvols = 0;
    for (int i = 0; i < 26 && g_nvols < MAX_VOLS; i++) {
        if (!(mask & (1u << i))) {
            continue;
        }

        VolInfo *v = &g_vols[g_nvols++];
        v->letter = (char)('A' + i);
        char root[4] = {v->letter, ':', '\\', 0};
        ULARGE_INTEGER av, tot, fr;
        v->has_space = GetDiskFreeSpaceExA(root, &av, &tot, &fr) != 0 && tot.QuadPart > 0;
        v->total = v->has_space ? tot.QuadPart : 0;
        v->freeb = v->has_space ? av.QuadPart : 0;
    }

    LARGE_INTEGER qnow;
    U64 now_qpc = 0, dt_wall_100ns = 0;

    if (g_qpc_freq > 0 && QueryPerformanceCounter(&qnow)) {
        now_qpc = (U64)qnow.QuadPart;
        if (g_prev_qpc > 0 && now_qpc > g_prev_qpc) {
            dt_wall_100ns = (now_qpc - g_prev_qpc) * 10000000ULL / g_qpc_freq;
        }
    }

    PrevCpu next_prev[MAX_PROCS];
    int next_nprev = 0;

    g_nprocs = 0;
    g_total_threads = 0;

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32 pe;
        memset(&pe, 0, sizeof pe);
        pe.dwSize = sizeof pe;

        if (Process32First(snap, &pe)) {
            do {
                if (g_nprocs >= MAX_PROCS) {
                    break;
                }

                ProcInfo *p = &g_procs[g_nprocs++];
                memset(p, 0, sizeof *p);
                p->pid = pe.th32ProcessID;
                p->threads = pe.cntThreads;
                scpy(p->name, pe.szExeFile, sizeof p->name);
                g_total_threads += (int)pe.cntThreads;

                HANDLE hp = (p->pid == g_my_pid)
                                ? GetCurrentProcess()
                                : OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p->pid);
                if (hp) {
                    FILETIME fc, fe, pfk, pfu;

                    if (GetProcessTimes(hp, &fc, &fe, &pfk, &pfu)) {
                        U64 t100 = ft_u64(pfk) + ft_u64(pfu);
                        int had = 0;

                        U64 prev_t = find_prev_cpu(p->pid, &had);
                        if (had && dt_wall_100ns > 0 && t100 >= prev_t) {
                            U64 d = t100 - prev_t;
                            U64 denom = dt_wall_100ns * (U64)g_ncpus;

                            int pct10 = denom > 0 ? (int)(d * 1000ULL / denom) : 0;
                            if (pct10 > 1000) {
                                pct10 = 1000;
                            }

                            p->cpu_x10 = pct10;
                        }

                        if (next_nprev < MAX_PROCS) {
                            next_prev[next_nprev].pid = p->pid;
                            next_prev[next_nprev].time_100ns = t100;
                            next_nprev++;
                        }
                    }

                    if (g_fn_proc_mem) {
                        PmcEx pmc;
                        memset(&pmc, 0, sizeof pmc);
                        pmc.cb = sizeof pmc;

                        if (g_fn_proc_mem(hp, &pmc, sizeof pmc)) {
                            p->ram = (U64)pmc.WorkingSetSize;
                        }
                    }

                    if (p->pid != g_my_pid) {
                        CloseHandle(hp);
                    }
                }

                if (g_gpu_live) {
                    for (unsigned k = 0; k < gm.nprocs && k < PETRAGPU_MEMSTAT_MAX_PROCS; k++) {
                        if (gm.proc_pid[k] == p->pid) {
                            p->vram = gm.proc_vram[k];
                            break;
                        }
                    }
                }
            } while (Process32Next(snap, &pe));
        }

        CloseHandle(snap);
    }

    for (int i = 0; i < next_nprev; i++) {
        g_prev_procs[i] = next_prev[i];
    }
    g_nprev_procs = next_nprev;

    if (now_qpc > 0) {
        g_prev_qpc = now_qpc;
    }

    if (!g_gpu_live && g_sort_col == SORT_VRAM) {
        g_sort_col = SORT_PID;
        g_sort_desc = 0;
    }

    sort_procs();

    if (find_sel_index() < 0) {
        g_sel_pid = g_nprocs > 0 ? (int)g_procs[0].pid : -1;
    }

    clamp_scroll();
}

static void inv_all(void);
static void inv_btns(void);
static void inv_rows(void);
static void inv_row(int idx);
static void inv_status(void);

static void end_selected_task(void)
{
    if (g_sel_pid < 0) {
        return;
    }

    if ((DWORD)g_sel_pid == g_my_pid) {
        scpy(g_status, "Cannot end Resource Monitor itself (close window instead)",
             sizeof g_status);
        inv_status();
        return;
    }

    const char *pname = "process";
    for (int i = 0; i < g_nprocs; i++) {
        if ((int)g_procs[i].pid == g_sel_pid) {
            pname = g_procs[i].name;
            break;
        }
    }
    char prompt[160];
    sfmt(prompt, sizeof prompt, "Terminate \"%s\" (PID %d)?", pname, g_sel_pid);

    if (MessageBoxA(g_hwnd, prompt, "End Task", MB_YESNO) != IDYES) {
        return;
    }

    HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, (DWORD)g_sel_pid);
    if (h && TerminateProcess(h, 1)) {
        CloseHandle(h);
        sfmt(g_status, sizeof g_status, "Terminated %s (PID %d)", pname, g_sel_pid);
        sample_all();
        inv_all();
    } else {
        if (h) {
            CloseHandle(h);
        }

        sfmt(g_status, sizeof g_status, "Cannot terminate PID %d (error %u)", g_sel_pid,
             (unsigned)GetLastError());
        inv_status();
    }
}

/* ----------------------------------------------------------- back buffer */

enum { DIRTY_BTNS = 1, DIRTY_ROWS = 2, DIRTY_ROW = 4, DIRTY_STATUS = 8, DIRTY_ALL = 15 };

static HDC g_bb_dc;
static HBITMAP g_bb_bmp;
static HGDIOBJ g_bb_old_bmp, g_bb_old_font;
static int g_bb_w, g_bb_h;
static unsigned g_dirty = DIRTY_ALL;
static int g_dirty_r0 = -1, g_dirty_r1 = -1;

static void bb_free(void)
{
    if (!g_bb_dc) {
        return;
    }

    SelectObject(g_bb_dc, g_bb_old_font);
    SelectObject(g_bb_dc, g_bb_old_bmp);
    DeleteObject(g_bb_bmp);
    DeleteDC(g_bb_dc);
    g_bb_dc = NULL;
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
    g_bb_old_font = SelectObject(g_bb_dc, g_font_ui);
    SetBkMode(g_bb_dc, TRANSPARENT);
    g_bb_w = g_cw;
    g_bb_h = g_ch;
    g_dirty = DIRTY_ALL;
    return g_bb_dc;
}

static void inv_all(void)
{
    g_dirty = DIRTY_ALL;
    g_dirty_r0 = g_dirty_r1 = -1;

    if (g_hwnd) {
        InvalidateRect(g_hwnd, NULL, FALSE);
    }
}

static void inv_btns(void)
{
    int pt = procs_top();
    RECT r = {12, pt + 4, g_cw - 12, pt + 34};
    g_dirty |= DIRTY_BTNS;

    if (g_hwnd) {
        InvalidateRect(g_hwnd, &r, FALSE);
    }
}

static void inv_rows(void)
{
    RECT r = {13, procs_list_y(), g_cw - 13, procs_bot() - 1};
    g_dirty |= DIRTY_ROWS;
    g_dirty_r0 = g_dirty_r1 = -1;

    if (g_hwnd) {
        InvalidateRect(g_hwnd, &r, FALSE);
    }
}

static void inv_row(int idx)
{
    int ly = procs_list_y();

    int vis = procs_vis_rows();
    if (idx < 0 || idx < g_scroll || idx >= g_scroll + vis) {
        return;
    }

    if (!(g_dirty & DIRTY_ROWS)) {
        if (g_dirty_r0 < 0 || g_dirty_r0 == idx) {
            g_dirty_r0 = idx;
        } else if (g_dirty_r1 < 0 || g_dirty_r1 == idx) {
            g_dirty_r1 = idx;
        } else {
            inv_rows();
            return;
        }

        g_dirty |= DIRTY_ROW;
    }

    int ry = ly + (idx - g_scroll) * ROW_H;
    RECT r = {13, ry, g_cw - 13, ry + ROW_H};

    if (g_hwnd) {
        InvalidateRect(g_hwnd, &r, FALSE);
    }
}

static void inv_status(void)
{
    RECT r = {0, g_ch - STATUS_H, g_cw, g_ch};
    g_dirty |= DIRTY_STATUS;

    if (g_hwnd) {
        InvalidateRect(g_hwnd, &r, FALSE);
    }
}

/* ----------------------------------------------------------- drawing */

static void draw_graph_card(HDC dc, int x0, int y0, int x1, int y1, const char *title,
                            const char *big_val, const char *sub, const int *hist,
                            COLORREF line_col, COLORREF fill_col, int alert)
{
    if (x1 - x0 < 90 || y1 - y0 < 80) {
        return;
    }

    round_r(dc, x0, y0, x1, y1, 6, C_MANTLE, C_SURFACE0);

    /* Right-aligned percentage value (plain bold monospace, no decorative pill) */
    SelectObject(dc, g_font_pct);
    int vw = ui_text_w(dc, big_val, g_mono_w + 1);
    ui_draw_right(dc, x1 - 14, y0 + 8, x0 + 60, big_val, alert ? C_RED : C_TEXT);

    /* Card title */
    SelectObject(dc, g_font_ui_bold);
    ui_draw_ellipsis(dc, x0 + 14, y0 + 10, (x1 - 14 - vw) - (x0 + 14) - 8, title, C_TEXT);

    /* Subtitle */
    SelectObject(dc, g_font_ui);
    ui_draw_ellipsis(dc, x0 + 14, y0 + 30, (x1 - 14) - (x0 + 14), sub, C_SUBTEXT);

    /* Plot area */
    int gx0 = x0 + 12, gy0 = y0 + 50, gx1 = x1 - 12, gy1 = y1 - 12;

    int gw = gx1 - gx0, gh = gy1 - gy0;
    if (gw < 24 || gh < 24) {
        return;
    }

    fill_r(dc, gx0, gy0, gx1, gy1, C_CRUST);

    /* Horizontal grid lines at 25%, 50%, 75% */
    for (int q = 1; q <= 3; q++) {
        int gy = gy0 + gh * q / 4;
        fill_r(dc, gx0 + 1, gy, gx1 - 1, gy + 1, C_SURFACE0);
    }

    if (g_hist_len > 0) {
        for (int i = 0; i < g_hist_len; i++) {
            int slot = HIST_N - g_hist_len + i;
            int rx0 = gx0 + 1 + slot * (gw - 2) / HIST_N;

            int rx1 = gx0 + 1 + (slot + 1) * (gw - 2) / HIST_N;
            if (rx1 <= rx0) {
                rx1 = rx0 + 1;
            }

            int bh = hist[i] * (gh - 3) / 100;
            if (bh > 0) {
                fill_r(dc, rx0, gy1 - 1 - bh, rx1, gy1 - 1, fill_col);
            }
        }
        HGDIOBJ oldp = SelectObject(dc, ui_pen(line_col, 2));
        for (int i = 0; i < g_hist_len; i++) {
            int slot = HIST_N - g_hist_len + i;
            int px = gx0 + 1 + slot * (gw - 2) / HIST_N + (gw - 2) / (HIST_N * 2);
            int py = gy1 - 2 - hist[i] * (gh - 4) / 100;

            if (i == 0) {
                MoveToEx(dc, px, py, NULL);
            } else {
                LineTo(dc, px, py);
            }
        }
        SelectObject(dc, oldp);
    }

    frame_r(dc, gx0, gy0, gx1, gy1, C_SURFACE0);
}

static void draw_volumes_card(HDC dc, int pad)
{
    if (g_nvols <= 0) {
        return;
    }

    int vt = vols_top(), vb = vt + vols_h();

    int cx0 = pad, cx1 = g_cw - pad;
    if (cx1 - cx0 < 120) {
        return;
    }

    round_r(dc, cx0, vt, cx1, vb, 6, C_MANTLE, C_SURFACE0);
    SelectObject(dc, g_font_ui_bold);
    ui_draw_ellipsis(dc, cx0 + 14, vt + 7, (cx1 - cx0) - 120, "Storage", C_TEXT);
    SelectObject(dc, g_font_ui);

    char cnt[32];
    sfmt(cnt, sizeof cnt, "%d volumes", g_nvols);
    ui_draw_right(dc, cx1 - 14, vt + 7, cx0 + 120, cnt, C_OVERLAY1);

    char ustr[24], tstr[24], fstr[24], lbl[8];
    char info_buf[MAX_VOLS][96], short_buf[MAX_VOLS][64];
    int pcts[MAX_VOLS];
    int inner_r = cx1 - 14;
    int bx0 = cx0 + 54;

    int avail_w = inner_r - bx0;
    if (avail_w < 60) {
        return;
    }

    SelectObject(dc, g_font_mono);
    int use_short = 0, max_w = 0;
    for (int i = 0; i < g_nvols; i++) {
        const VolInfo *v = &g_vols[i];
        if (v->has_space) {
            U64 used = v->total > v->freeb ? v->total - v->freeb : 0;
            pcts[i] = (int)(used * 100 / v->total);
            fmt_bytes(used, ustr);
            fmt_bytes(v->total, tstr);
            fmt_bytes(v->freeb, fstr);
            sfmt(info_buf[i], sizeof info_buf[i], "%s / %s (%d%%)  %s free", ustr, tstr, pcts[i],
                 fstr);
            sfmt(short_buf[i], sizeof short_buf[i], "%s / %s (%d%%)", ustr, tstr, pcts[i]);
        } else {
            pcts[i] = -1;
            scpy(info_buf[i], "Read-only volume", sizeof info_buf[i]);
            scpy(short_buf[i], "Read-only", sizeof short_buf[i]);
        }

        int w = ui_text_w(dc, info_buf[i], g_mono_w);
        if (w > max_w) {
            max_w = w;
        }
    }

    if (max_w > avail_w - 96) {
        use_short = 1;
        max_w = 0;
        for (int i = 0; i < g_nvols; i++) {
            int w = ui_text_w(dc, short_buf[i], g_mono_w);
            if (w > max_w) {
                max_w = w;
            }
        }
    }

    if (max_w > avail_w - 56) {
        max_w = avail_w - 56;
    }

    if (max_w < 40) {
        max_w = 40;
    }

    int shared_bx1 = inner_r - max_w - 14;

    for (int i = 0; i < g_nvols; i++) {
        const VolInfo *v = &g_vols[i];
        int vy = vt + 30 + i * VOL_ROW_H;
        int ty = vy + (VOL_ROW_H - g_mono_h) / 2;

        sfmt(lbl, sizeof lbl, "%c:\\", v->letter);
        SelectObject(dc, g_font_mono_bold);
        SetTextColor(dc, v->has_space ? C_YELLOW : C_TEAL);
        TextOutA(dc, cx0 + 14, ty, lbl, 3);
        SelectObject(dc, g_font_mono);

        const char *shown = use_short ? short_buf[i] : info_buf[i];

        if (shared_bx1 >= bx0 + 36) {
            int bar_y0 = vy + 10, bar_y1 = vy + VOL_ROW_H - 10;
            round_r(dc, bx0, bar_y0, shared_bx1, bar_y1, 3, C_CRUST, C_SURFACE0);

            if (v->has_space && pcts[i] > 0) {
                COLORREF bcol = pcts[i] >= 85 ? C_RED : (pcts[i] >= 70 ? C_YELLOW : C_TEAL);

                int fw = (shared_bx1 - bx0 - 2) * pcts[i] / 100;
                if (fw < 3) {
                    fw = 3;
                }

                if (fw > shared_bx1 - bx0 - 2) {
                    fw = shared_bx1 - bx0 - 2;
                }

                round_fill(dc, bx0 + 1, bar_y0 + 1, bx0 + 1 + fw, bar_y1 - 1, 2, bcol);
            }
        }

        ui_draw_right(dc, inner_r, ty, bx0, shown, v->has_space ? C_SUBTEXT : C_OVERLAY1);
    }
    SelectObject(dc, g_font_ui);
}

static void layout_proc_btns(HDC dc, int pad, int pt)
{
    SelectObject(dc, g_font_ui);
    int bh = 24, by = pt + 6;
    int kw = ui_text_w(dc, "End Task", 7) + 22;
    int rw = ui_text_w(dc, "Refresh", 7) + 20;
    const char *plbl = g_paused ? "Resume" : "Pause";
    int pw = ui_text_w(dc, plbl, 7) + 20;

    if (kw < 74) {
        kw = 74;
    }

    if (rw < 66) {
        rw = 66;
    }

    if (pw < 62) {
        pw = 62;
    }

    g_btn_kill.right = g_cw - pad - 12;
    g_btn_kill.left = g_btn_kill.right - kw;
    g_btn_kill.top = by;
    g_btn_kill.bottom = by + bh;

    g_btn_refresh.right = g_btn_kill.left - 8;
    g_btn_refresh.left = g_btn_refresh.right - rw;
    g_btn_refresh.top = by;
    g_btn_refresh.bottom = by + bh;

    g_btn_pause.right = g_btn_refresh.left - 8;
    g_btn_pause.left = g_btn_pause.right - pw;
    g_btn_pause.top = by;
    g_btn_pause.bottom = by + bh;
}

static void draw_proc_btns(HDC dc, int pad, int pt)
{
    layout_proc_btns(dc, pad, pt);
    fill_r(dc, g_btn_pause.left - 4, pt + 4, g_btn_kill.right + 2, pt + 32, C_MANTLE);

    SelectObject(dc, g_font_ui);
    const char *plbl = g_paused ? "Resume" : "Pause";
    ui_draw_btn(dc, &g_btn_pause, plbl, g_ui_h, UI_BTN_DEFAULT, g_hover_btn == 1, 1, g_paused);
    ui_draw_btn(dc, &g_btn_refresh, "Refresh", g_ui_h, UI_BTN_DEFAULT, g_hover_btn == 2, 1, 0);

    int can_kill = g_sel_pid >= 0 && (DWORD)g_sel_pid != g_my_pid;
    ui_draw_btn(dc, &g_btn_kill, "End Task", g_ui_h, UI_BTN_DANGER, g_hover_btn == 3, can_kill, 0);
}

static void draw_proc_row(HDC dc, int idx, int pad, int ly, int list_r)
{
    const ProcInfo *p = &g_procs[idx];
    ColLayout col;
    compute_cols(pad, list_r, &col);

    int ry = ly + (idx - g_scroll) * ROW_H;
    int ty_ui = ry + (ROW_H - g_ui_h) / 2;
    int ty_mono = ry + (ROW_H - g_mono_h) / 2;
    int is_sel = (int)p->pid == g_sel_pid;

    fill_r(dc, pad + 1, ry, list_r, ry + ROW_H, (idx & 1) ? C_ALT_ROW : C_MANTLE);

    if (is_sel) {
        round_fill(dc, pad + 4, ry + 1, list_r - 4, ry + ROW_H - 1, 4, C_SURFACE1);
    } else if (idx == g_hover_row) {
        round_fill(dc, pad + 4, ry + 1, list_r - 4, ry + ROW_H - 1, 4, C_SURFACE0);
    }

    char buf[32];
    SelectObject(dc, g_font_mono);
    wsprintfA(buf, "%u", (unsigned)p->pid);
    ui_draw_ellipsis(dc, col.pid_x0 + 13, ty_mono, col.pid_x1 - col.pid_x0 - 16, buf, C_SUBTEXT);

    SelectObject(dc, g_font_ui);
    ui_draw_ellipsis(dc, col.name_x0 + 6, ty_ui, col.name_x1 - col.name_x0 - 12, p->name,
                     p->pid == g_my_pid ? C_BLUE : C_TEXT);

    SelectObject(dc, g_font_mono);
    wsprintfA(buf, "%d.%d%%", p->cpu_x10 / 10, p->cpu_x10 % 10);
    COLORREF cpu_fg = p->cpu_x10 >= 500
                          ? C_RED
                          : (p->cpu_x10 >= 100 ? C_PEACH : (p->cpu_x10 > 0 ? C_TEXT : C_OVERLAY1));
    ui_draw_right(dc, col.cpu_x1 - 10, ty_mono, col.cpu_x0 + 4, buf, cpu_fg);

    if (p->ram > 0) {
        fmt_bytes(p->ram, buf);
    } else {
        scpy(buf, "-", sizeof buf);
    }

    ui_draw_right(dc, col.ram_x1 - 10, ty_mono, col.ram_x0 + 4, buf,
                  p->ram > 0 ? C_TEXT : C_OVERLAY1);

    if (col.show_vram) {
        if (p->vram > 0) {
            fmt_bytes(p->vram, buf);
        } else {
            scpy(buf, "-", sizeof buf);
        }

        ui_draw_right(dc, col.vram_x1 - 10, ty_mono, col.vram_x0 + 4, buf,
                      p->vram > 0 ? C_MAUVE : C_OVERLAY0);
    }

    wsprintfA(buf, "%u", (unsigned)p->threads);
    ui_draw_right(dc, col.thr_x1 - 14, ty_mono, col.thr_x0 + 4, buf, C_SUBTEXT);
    SelectObject(dc, g_font_ui);
}

static void draw_col_hdr(HDC dc, int col_id, const RECT *r, const char *name, int right_align,
                         int right_pad)
{
    char lbl[32];

    if (g_sort_col == col_id) {
        sfmt(lbl, sizeof lbl, "%s %c", name, g_sort_desc ? 'v' : '^');
    } else {
        scpy(lbl, name, sizeof lbl);
    }

    int ty = r->top + (r->bottom - r->top - g_ui_h) / 2;
    COLORREF fg =
        (g_sort_col == col_id) ? C_TEXT : (g_hover_col == col_id ? C_SUBTEXT : C_OVERLAY1);
    SelectObject(dc, g_sort_col == col_id ? g_font_ui_bold : g_font_ui);

    if (right_align) {
        ui_draw_right(dc, r->right - right_pad, ty, r->left + 4, lbl, fg);
    } else {
        ui_draw_ellipsis(dc, r->left + right_pad, ty, r->right - r->left - right_pad - 4, lbl, fg);
    }

    SelectObject(dc, g_font_ui);
}

static void paint(HDC dst, const RECT *rc)
{
    HDC dc = bb_get(dst);
    if (!dc) {
        return;
    }

    unsigned dirty = g_dirty;
    int r0 = g_dirty_r0, r1 = g_dirty_r1;
    g_dirty = 0;
    g_dirty_r0 = g_dirty_r1 = -1;

    if (dirty) {
        int pad = 12;
        int pt = procs_top(), pb = procs_bot();
        int hy = procs_hdr_y(), ly = procs_list_y();
        int vis = procs_vis_rows();
        clamp_scroll();
        int need_sb = g_nprocs > vis;
        int list_r = g_cw - pad - 1 - (need_sb ? SCROLL_W : 0);

        if (dirty == DIRTY_ALL) {
            fill_r(dc, 0, 0, g_cw, g_ch, C_BASE);

            /* Top header (clean, minimal, no decorative dots or rainbow bars) */
            fill_r(dc, 0, 0, g_cw, HEADER_H, C_MANTLE);
            fill_r(dc, 0, HEADER_H - 1, g_cw, HEADER_H, C_SURFACE0);

            SelectObject(dc, g_font_title);
            int title_y = (HEADER_H - g_ui_h) / 2 - 1;
            SetTextColor(dc, C_TEXT);
            TextOutA(dc, 14, title_y, "Resource Monitor", 16);
            int title_r = 14 + ui_text_w(dc, "Resource Monitor", 8) + 20;

            /* Subtle right-aligned system metadata */
            U64 up_s = GetTickCount64() / 1000;
            char meta[128];

            if (g_gpu_live && g_gpu_name[0]) {
                sfmt(meta, sizeof meta, "%u CPUs (%s)   |   %s   |   Up %02u:%02u:%02u",
                     (unsigned)g_ncpus, g_simd_str, g_gpu_name, (unsigned)(up_s / 3600),
                     (unsigned)((up_s / 60) % 60), (unsigned)(up_s % 60));
            } else {
                sfmt(meta, sizeof meta, "%u CPUs (%s)   |   Up %02u:%02u:%02u", (unsigned)g_ncpus,
                     g_simd_str, (unsigned)(up_s / 3600), (unsigned)((up_s / 60) % 60),
                     (unsigned)(up_s % 60));
            }

            SelectObject(dc, g_font_ui);
            ui_draw_right(dc, g_cw - 14, (HEADER_H - g_ui_h) / 2, title_r, meta, C_SUBTEXT);

            /* Resource graph cards: 3-column (CPU | Memory | VRAM) if GPU live, else 2-column */
            int gt = graphs_top(), gb = gt + graphs_h();
            int gap = 10;
            int total_w = g_cw - 2 * pad;
            char big[32], sub[96], ustr[24], tstr[24], fstr[24];

            if (g_gpu_live) {
                int cw3 = (total_w - 2 * gap) / 3;
                int x0 = pad;
                int x1 = x0 + cw3;
                int x2 = x1 + gap;
                int x3 = x2 + cw3;
                int x4 = x3 + gap;
                int x5 = g_cw - pad;

                wsprintfA(big, "%d%%", g_cpu_pct);
                sfmt(sub, sizeof sub, "%u CPUs, %d threads", (unsigned)g_ncpus, g_total_threads);
                draw_graph_card(dc, x0, gt, x1, gb, "CPU", big, sub, g_cpu_hist,
                                g_cpu_pct >= 85 ? C_RED : C_BLUE,
                                g_cpu_pct >= 85 ? C_RED_DIM : C_BLUE_DIM, g_cpu_pct >= 85);

                fmt_bytes(g_mem_used, ustr);
                fmt_bytes(g_mem_total, tstr);
                fmt_bytes(g_mem_free, fstr);
                wsprintfA(big, "%d%%", g_mem_pct);
                sfmt(sub, sizeof sub, "%s / %s (%s free)", ustr, tstr, fstr);
                draw_graph_card(dc, x2, gt, x3, gb, "Memory", big, sub, g_mem_hist,
                                g_mem_pct >= 85 ? C_RED : C_TEAL,
                                g_mem_pct >= 85 ? C_RED_DIM : C_TEAL_DIM, g_mem_pct >= 85);

                fmt_bytes(g_vram_used, ustr);
                fmt_bytes(g_vram_total, tstr);
                fmt_bytes(g_vram_free, fstr);
                wsprintfA(big, "%d%%", g_vram_pct);
                sfmt(sub, sizeof sub, "%s / %s (%s free)", ustr, tstr, fstr);
                draw_graph_card(dc, x4, gt, x5, gb, "GPU VRAM", big, sub, g_vram_hist,
                                g_vram_pct >= 90 ? C_RED : C_MAUVE,
                                g_vram_pct >= 90 ? C_RED_DIM : C_MAUVE_DIM, g_vram_pct >= 90);
            } else {
                int mid = g_cw / 2;
                wsprintfA(big, "%d%%", g_cpu_pct);
                sfmt(sub, sizeof sub, "%u logical CPUs, %d threads", (unsigned)g_ncpus,
                     g_total_threads);
                draw_graph_card(dc, pad, gt, mid - 5, gb, "CPU", big, sub, g_cpu_hist,
                                g_cpu_pct >= 85 ? C_RED : C_BLUE,
                                g_cpu_pct >= 85 ? C_RED_DIM : C_BLUE_DIM, g_cpu_pct >= 85);

                fmt_bytes(g_mem_used, ustr);
                fmt_bytes(g_mem_total, tstr);
                fmt_bytes(g_mem_free, fstr);
                wsprintfA(big, "%d%%", g_mem_pct);
                sfmt(sub, sizeof sub, "%s / %s used (%s free)", ustr, tstr, fstr);
                draw_graph_card(dc, mid + 5, gt, g_cw - pad, gb, "Memory", big, sub, g_mem_hist,
                                g_mem_pct >= 85 ? C_RED : C_TEAL,
                                g_mem_pct >= 85 ? C_RED_DIM : C_TEAL_DIM, g_mem_pct >= 85);
            }

            /* Storage volumes card */
            draw_volumes_card(dc, pad);

            /* Processes card */
            if (pb > pt + 64) {
                round_r(dc, pad, pt, g_cw - pad, pb, 6, C_MANTLE, C_SURFACE0);
                layout_proc_btns(dc, pad, pt);

                char ptitle[64];
                wsprintfA(ptitle, "Processes (%d)", g_nprocs);
                SelectObject(dc, g_font_ui_bold);
                ui_draw_ellipsis(dc, pad + 14, pt + 10, g_btn_pause.left - (pad + 20), ptitle,
                                 C_TEXT);
                SelectObject(dc, g_font_ui);

                /* Sortable column header */
                fill_r(dc, pad + 1, hy, g_cw - pad - 1, ly, C_CRUST);
                fill_r(dc, pad + 1, ly - 1, g_cw - pad - 1, ly, C_SURFACE0);

                ColLayout col;
                compute_cols(pad, list_r, &col);
                g_col_rc[SORT_PID].left = col.pid_x0;
                g_col_rc[SORT_PID].right = col.pid_x1;
                g_col_rc[SORT_NAME].left = col.name_x0;
                g_col_rc[SORT_NAME].right = col.name_x1;
                g_col_rc[SORT_CPU].left = col.cpu_x0;
                g_col_rc[SORT_CPU].right = col.cpu_x1;
                g_col_rc[SORT_RAM].left = col.ram_x0;
                g_col_rc[SORT_RAM].right = col.ram_x1;
                g_col_rc[SORT_VRAM].left = col.vram_x0;
                g_col_rc[SORT_VRAM].right = col.vram_x1;
                g_col_rc[SORT_THREADS].left = col.thr_x0;
                g_col_rc[SORT_THREADS].right = col.thr_x1;
                for (int i = 0; i < 6; i++) {
                    g_col_rc[i].top = hy;
                    g_col_rc[i].bottom = ly;
                }

                draw_col_hdr(dc, SORT_PID, &g_col_rc[SORT_PID], "PID", 0, 13);
                draw_col_hdr(dc, SORT_NAME, &g_col_rc[SORT_NAME], "Name", 0, 6);
                draw_col_hdr(dc, SORT_CPU, &g_col_rc[SORT_CPU], "CPU", 1, 10);
                draw_col_hdr(dc, SORT_RAM, &g_col_rc[SORT_RAM], "RAM", 1, 10);

                if (col.show_vram) {
                    draw_col_hdr(dc, SORT_VRAM, &g_col_rc[SORT_VRAM], "VRAM", 1, 10);
                }

                draw_col_hdr(dc, SORT_THREADS, &g_col_rc[SORT_THREADS], "Threads", 1, 14);
            }
        }

        if ((dirty & DIRTY_BTNS) && pb > pt + 40) {
            draw_proc_btns(dc, pad, pt);
        }

        if ((dirty & DIRTY_ROWS) && pb > ly + 4) {
            if (dirty != DIRTY_ALL) {
                fill_r(dc, pad + 1, ly, g_cw - pad - 1, pb - 1, C_MANTLE);
            }

            for (int r = 0; r < vis && g_scroll + r < g_nprocs; r++) {
                draw_proc_row(dc, g_scroll + r, pad, ly, list_r);
            }

            if (need_sb) {
                RECT sbr = {list_r, ly, g_cw - pad - 1, pb - 1};
                ui_draw_scrollbar(dc, &sbr, g_nprocs, vis, g_scroll, g_sb_drag, NULL);
            }
        } else if ((dirty & DIRTY_ROW) && pb > ly + 4) {
            if (r0 >= g_scroll && r0 < g_scroll + vis && r0 < g_nprocs) {
                draw_proc_row(dc, r0, pad, ly, list_r);
            }

            if (r1 >= g_scroll && r1 < g_scroll + vis && r1 < g_nprocs && r1 != r0) {
                draw_proc_row(dc, r1, pad, ly, list_r);
            }
        }

        if (dirty & DIRTY_STATUS) {
            int sy = g_ch - STATUS_H;
            int sty = sy + (STATUS_H - g_ui_h) / 2;
            fill_r(dc, 0, sy, g_cw, g_ch, C_CRUST);
            fill_r(dc, 0, sy, g_cw, sy + 1, C_SURFACE0);
            SelectObject(dc, g_font_ui);
            const char *rtxt = g_paused ? "Paused" : "500 ms";
            int rw = ui_text_w(dc, rtxt, 7);
            ui_draw_right(dc, g_cw - 14, sty, g_cw - 14 - rw - 6, rtxt,
                          g_paused ? C_YELLOW : C_OVERLAY1);
            const char *ltxt = g_status[0] ? g_status
                                           : "Space Pause   |   Del End Task   |   F5 Refresh   |  "
                                             " Click column headers to sort";
            ui_draw_ellipsis(dc, 14, sty, g_cw - 14 - rw - 28, ltxt, C_SUBTEXT);
        }
    }

    int bx0 = rc && rc->left > 0 ? rc->left : 0;
    int by0 = rc && rc->top > 0 ? rc->top : 0;
    int bx1 = rc && rc->right < g_cw ? rc->right : g_cw;

    int by1 = rc && rc->bottom < g_ch ? rc->bottom : g_ch;
    if (bx1 > bx0 && by1 > by0) {
        BitBlt(dst, bx0, by0, bx1 - bx0, by1 - by0, dc, bx0, by0, SRCCOPY);
    }
}

/* ----------------------------------------------------------- events */

static int hit_proc(int x, int y)
{
    int pad = 12;
    int vis = procs_vis_rows();

    int list_r = g_cw - pad - 1 - (g_nprocs > vis ? SCROLL_W : 0);
    if (x < pad + 1 || x >= list_r || y < procs_list_y() || y >= procs_bot()) {
        return -1;
    }

    int idx = g_scroll + (y - procs_list_y()) / ROW_H;
    return (idx >= 0 && idx < g_nprocs) ? idx : -1;
}

static int hit_col_hdr(int x, int y)
{
    for (int i = 0; i < 6; i++) {
        if (g_col_rc[i].right <= g_col_rc[i].left) {
            continue;
        }

        if (pt_in(&g_col_rc[i], x, y)) {
            return i;
        }
    }
    return -1;
}

static int g_tracking_leave = 0;

static LRESULT CALLBACK wndproc(HWND hw, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_ERASEBKGND: return 1;

    case WM_SIZE:
        g_cw = LOWORD(lp);
        g_ch = HIWORD(lp);
        clamp_scroll();
        inv_all();
        return 0;

    case WM_TIMER:
        if (IsIconic(hw) || g_paused) {
            return 0;
        }

        sample_all();
        inv_all();
        return 0;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hw, &ps);
        paint(dc, &ps.rcPaint);
        EndPaint(hw, &ps);
        return 0;
    }

    case WM_MOUSEMOVE: {
        ui_track_mouse_leave(hw, &g_tracking_leave);
        int x = (short)LOWORD(lp), y = (short)HIWORD(lp);

        if (g_sb_drag) {
            int vis = procs_vis_rows();
            int sbh = procs_bot() - 1 - procs_list_y();

            int max_s = g_nprocs - vis;
            if (max_s > 0 && sbh > 24) {
                int th = sbh * vis / g_nprocs;
                if (th < 22) {
                    th = 22;
                }

                int dy = y - g_sb_drag_y;
                int old_s = g_scroll;
                g_scroll = g_sb_drag_scroll + dy * max_s / (sbh - th);
                clamp_scroll();

                if (g_scroll != old_s) {
                    inv_rows();
                }
            }

            return 0;
        }

        int hb = pt_in(&g_btn_pause, x, y)     ? 1
                 : pt_in(&g_btn_refresh, x, y) ? 2
                 : pt_in(&g_btn_kill, x, y)    ? 3
                                               : 0;
        int hc = hit_col_hdr(x, y);
        int hr = hit_proc(x, y);

        if (hb != g_hover_btn) {
            g_hover_btn = hb;
            inv_btns();
        }

        if (hc != g_hover_col) {
            g_hover_col = hc;
            inv_all();
        }

        if (hr != g_hover_row) {
            int old_hr = g_hover_row;
            g_hover_row = hr;
            inv_row(old_hr);
            inv_row(g_hover_row);
        }

        return 0;
    }

    case WM_MOUSELEAVE:
        g_tracking_leave = 0;

        if (g_hover_btn || g_hover_row >= 0 || g_hover_col >= 0) {
            g_hover_btn = 0;
            g_hover_row = -1;
            g_hover_col = -1;
            inv_all();
        }

        return 0;

    case WM_LBUTTONDOWN: {
        int x = (short)LOWORD(lp), y = (short)HIWORD(lp);
        if (pt_in(&g_btn_pause, x, y)) {
            g_paused = !g_paused;
            inv_all();
            return 0;
        }

        if (pt_in(&g_btn_refresh, x, y)) {
            g_status[0] = 0;
            sample_all();
            inv_all();
            return 0;
        }

        if (pt_in(&g_btn_kill, x, y)) {
            end_selected_task();
            return 0;
        }

        int hc = hit_col_hdr(x, y);
        if (hc >= 0) {
            if (g_sort_col == hc) {
                g_sort_desc = !g_sort_desc;
            } else {
                g_sort_col = hc;
                g_sort_desc = (hc >= SORT_CPU);
            }

            sort_procs();
            inv_all();
            return 0;
        }

        int pad = 12, vis = procs_vis_rows();

        int list_r = g_cw - pad - 1 - (g_nprocs > vis ? SCROLL_W : 0);
        if (g_nprocs > vis && x >= list_r && x < g_cw - pad && y >= procs_list_y() &&
            y < procs_bot()) {
            g_sb_drag = 1;
            g_sb_drag_y = y;
            g_sb_drag_scroll = g_scroll;
            SetCapture(hw);
            inv_rows();
            return 0;
        }

        int hr = hit_proc(x, y);
        if (hr >= 0 && (int)g_procs[hr].pid != g_sel_pid) {
            int old_sel = find_sel_index();
            g_sel_pid = (int)g_procs[hr].pid;
            inv_row(old_sel);
            inv_row(hr);
            inv_btns();
        }

        return 0;
    }

    case WM_LBUTTONUP:
        if (g_sb_drag) {
            g_sb_drag = 0;
            ReleaseCapture();
            inv_rows();
        }

        return 0;

    case WM_MOUSEWHEEL: {
        short delta = (short)HIWORD(wp);
        int old_s = g_scroll;
        g_scroll -= (delta / 120) * 2;
        clamp_scroll();

        if (g_scroll != old_s) {
            inv_rows();
        }

        return 0;
    }

    case WM_KEYDOWN: {
        if (wp == VK_F5) {
            g_status[0] = 0;
            sample_all();
            inv_all();
            return 0;
        }

        if (wp == VK_SPACE) {
            g_paused = !g_paused;
            inv_all();
            return 0;
        }

        if (wp == VK_DELETE) {
            end_selected_task();
            return 0;
        }

        if (wp == VK_ESCAPE) {
            DestroyWindow(hw);
            return 0;
        }

        int cur = find_sel_index();
        int vis = procs_vis_rows();
        int nxt = cur;

        if (wp == VK_UP && cur > 0) {
            nxt = cur - 1;
        } else if (wp == VK_DOWN && cur + 1 < g_nprocs) {
            nxt = cur + 1;
        } else if (wp == VK_PRIOR && g_nprocs > 0) {
            nxt = cur > vis ? cur - vis : 0;
        } else if (wp == VK_NEXT && g_nprocs > 0) {
            nxt = cur + vis < g_nprocs ? cur + vis : g_nprocs - 1;
        } else if (wp == VK_HOME && g_nprocs > 0) {
            nxt = 0;
        } else if (wp == VK_END && g_nprocs > 0) {
            nxt = g_nprocs - 1;
        }

        if (nxt >= 0 && nxt != cur) {
            int old_s = g_scroll;
            g_sel_pid = (int)g_procs[nxt].pid;
            ensure_sel_visible(nxt);

            if (g_scroll != old_s) {
                inv_rows();
            } else {
                inv_row(cur);
                inv_row(nxt);
            }

            inv_btns();
        }

        return 0;
    }

    case WM_DESTROY:
        KillTimer(hw, 1);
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

    SYSTEM_INFO si;
    GetSystemInfo(&si);
    g_ncpus = si.dwNumberOfProcessors ? si.dwNumberOfProcessors : 1;
    g_my_pid = GetCurrentProcessId();

    LARGE_INTEGER qf;

    if (QueryPerformanceFrequency(&qf) && qf.QuadPart > 0) {
        g_qpc_freq = (U64)qf.QuadPart;
    }

    if (IsProcessorFeaturePresent(41)) {
        scpy(g_simd_str, "AVX-512", sizeof g_simd_str);
    } else if (IsProcessorFeaturePresent(40)) {
        scpy(g_simd_str, "AVX2", sizeof g_simd_str);
    } else if (IsProcessorFeaturePresent(39)) {
        scpy(g_simd_str, "AVX", sizeof g_simd_str);
    } else {
        scpy(g_simd_str, "SSE2", sizeof g_simd_str);
    }

    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    if (k32) {
        g_fn_proc_mem = (FnGetProcMem)GetProcAddress(k32, "K32GetProcessMemoryInfo");
    }

    if (!g_fn_proc_mem) {
        HMODULE psapi = LoadLibraryA("psapi.dll");
        if (psapi) {
            g_fn_proc_mem = (FnGetProcMem)GetProcAddress(psapi, "GetProcessMemoryInfo");
        }
    }

    HMODULE pgpu = LoadLibraryA("petragpu.dll");
    if (pgpu) {
        g_fn_gpu_mem = (FnGpuQueryMem)GetProcAddress(pgpu, "PetraGpuQueryMem");
    }

    g_font_ui = ui_font_ui(13, 0);
    g_font_ui_bold = ui_font_ui(13, 1);
    g_font_title = ui_font_ui(15, 1);
    g_font_mono = ui_font_mono(13, 0);
    g_font_mono_bold = ui_font_mono(13, 1);
    g_font_pct = ui_font_mono(16, 1);

    memset(&wc, 0, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
    wc.lpszClassName = "PetraMonitor";
    RegisterClassExA(&wc);

    AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, FALSE);

    g_hwnd = CreateWindowExA(
        0, "PetraMonitor", "Resource Monitor", WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT,
        CW_USEDEFAULT, wr.right - wr.left, wr.bottom - wr.top, NULL, NULL, wc.hInstance, NULL);
    if (!g_hwnd) {
        ExitProcess(1);
    }

    {
        RECT cr;

        if (GetClientRect(g_hwnd, &cr) && cr.right > 0 && cr.bottom > 0) {
            g_cw = cr.right;
            g_ch = cr.bottom;
        }
    }
    int dummy_w = 0;
    ui_measure_font(g_hwnd, g_font_ui, &dummy_w, &g_ui_h);
    ui_measure_font(g_hwnd, g_font_mono, &g_mono_w, &g_mono_h);
    ui_measure_font(g_hwnd, g_font_pct, &dummy_w, &g_pct_h);

    sample_all();
    SetTimer(g_hwnd, 1, 500, NULL);
    ShowWindow(g_hwnd, SW_SHOW);
    UpdateWindow(g_hwnd);

    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }

    bb_free();
    DeleteObject(g_font_ui);
    DeleteObject(g_font_ui_bold);
    DeleteObject(g_font_title);
    DeleteObject(g_font_mono);
    DeleteObject(g_font_mono_bold);
    DeleteObject(g_font_pct);
    ExitProcess(0);
}

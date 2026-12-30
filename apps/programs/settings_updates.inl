/* settings_updates.inl -- Updates page in PetraOS Settings (System > Updates).
 *
 * Included by settings_pages.inl. Runs C:\PetraOS\system\updater.exe on user
 * click only (never automatically), streams progress over a pipe on a worker
 * thread, and reads/controls the installed A/B drive state via PetraUpdate*.
 */

#define UPD_CANCEL_FILE "C:\\Home\\.petra\\update.cancel"
#define UPD_LOG_FILE    "C:\\Home\\petraos-update-log.txt"

enum { UPD_MODE_IDLE = 0, UPD_MODE_CHECKING, UPD_MODE_FOUND, UPD_MODE_INSTALLING, UPD_MODE_ERROR };

enum {
    UPD_PHASE_MANIFEST = 0,
    UPD_PHASE_DOWNLOAD,
    UPD_PHASE_VERIFY,
    UPD_PHASE_COPY,
    UPD_PHASE_DONE
};

#define UPD_MAX_NOTES 12

static PetraUpdateInfoAbi g_upd_info;
static int g_upd_info_ok;
static int g_upd_mode = UPD_MODE_IDLE;
static int g_upd_phase = UPD_PHASE_MANIFEST;
static U64 g_upd_done_bytes;
static U64 g_upd_total_bytes;
static volatile LONG g_upd_busy;
static int g_upd_later; /* user clicked "Later" on Ready banner -> stay on Ready with hint */

static char g_upd_last_check[64];
static char g_upd_found_ver[32];
static U64 g_upd_found_size;
static char g_upd_found_date[32];
static char g_upd_found_notes[UPD_MAX_NOTES][160];
static int g_upd_nnotes;
static char g_upd_err_msg[256];
static char g_upd_err_code[32];

static CRITICAL_SECTION g_upd_cs;
static int g_upd_cs_init;

static void upd_ensure_cs(void)
{
    if (!g_upd_cs_init) {
        InitializeCriticalSection(&g_upd_cs);
        g_upd_cs_init = 1;
    }
}

static void upd_refresh_info(void)
{
    upd_ensure_cs();

    if (g_fn_upd_info && g_fn_upd_info(&g_upd_info, (unsigned int)sizeof g_upd_info)) {
        g_upd_info_ok = 1;
    } else {
        memset(&g_upd_info, 0, sizeof g_upd_info);
        g_upd_info.running_slot = PETRA_SLOT_NONE;
        g_upd_info.spare_slot = PETRA_SLOT_NONE;
        g_upd_info.active_slot = PETRA_SLOT_NONE;
        g_upd_info.last_failed_slot = PETRA_SLOT_NONE;
        g_upd_info_ok = 0;
    }
}

static const char *upd_running_ver(void)
{
    if (g_upd_info_ok && g_upd_info.installed && g_upd_info.running_slot < 2 &&
        g_upd_info.slot[g_upd_info.running_slot].version[0]) {
        return g_upd_info.slot[g_upd_info.running_slot].version;
    }

    return g_petra_ver[0] ? g_petra_ver : "0.6.0";
}

static void upd_format_now_checked(char *out, int cap)
{
    SYSTEMTIME st;
    GetLocalTime(&st);
    int hr = st.wHour;
    const char *ap = hr >= 12 ? "PM" : "AM";

    int h12 = hr % 12;
    if (h12 == 0) {
        h12 = 12;
    }

    sfmt(out, cap, "Checked today at %d:%02d %s", h12, (int)st.wMinute, ap);
}

static void upd_format_date(const char *iso, char *out, int cap)
{
    static const char *const months[12] = {"January",   "February", "March",    "April",
                                           "May",       "June",     "July",     "August",
                                           "September", "October",  "November", "December"};

    if (mlen(iso) >= 10 && iso[4] == '-' && iso[7] == '-') {
        int m = (iso[5] - '0') * 10 + (iso[6] - '0');

        int d = (iso[8] - '0') * 10 + (iso[9] - '0');
        if (m >= 1 && m <= 12 && d >= 1 && d <= 31) {
            sfmt(out, cap, "%s %d", months[m - 1], d);
            return;
        }
    }

    scpy(out, iso, cap);
}

static U64 upd_parse_u64(const char *s)
{
    U64 v = 0;
    while (*s == ' ') {
        s++;
    }
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (U64)(*s - '0');
        s++;
    }
    return v;
}

static int upd_pfx(const char *s, const char *p)
{
    while (*p) {
        if (*s++ != *p++) {
            return 0;
        }
    }
    return 1;
}

static void upd_parse_line(const char *line, int is_install)
{
    EnterCriticalSection(&g_upd_cs);

    if (!is_install) {
        if (upd_pfx(line, "UPTODATE")) {
            g_upd_mode = UPD_MODE_IDLE;
            upd_format_now_checked(g_upd_last_check, (int)sizeof g_upd_last_check);
        } else if (upd_pfx(line, "FOUND_VER ")) {
            scpy(g_upd_found_ver, line + 10, (int)sizeof g_upd_found_ver);
            g_upd_found_size = 0;
            g_upd_found_date[0] = 0;
            g_upd_nnotes = 0;
        } else if (upd_pfx(line, "FOUND_SIZE ")) {
            g_upd_found_size = upd_parse_u64(line + 11);
        } else if (upd_pfx(line, "FOUND_DATE ")) {
            scpy(g_upd_found_date, line + 11, (int)sizeof g_upd_found_date);
        } else if (upd_pfx(line, "FOUND_NOTE ")) {
            if (g_upd_nnotes < UPD_MAX_NOTES) {
                scpy(g_upd_found_notes[g_upd_nnotes], line + 11, (int)sizeof g_upd_found_notes[0]);
                g_upd_nnotes++;
            }
        } else if (upd_pfx(line, "FOUND_DONE")) {
            g_upd_mode = UPD_MODE_FOUND;
            upd_format_now_checked(g_upd_last_check, (int)sizeof g_upd_last_check);
        } else if (upd_pfx(line, "CANCELED")) {
            g_upd_mode = UPD_MODE_IDLE;
        } else if (upd_pfx(line, "ERROR ")) {
            const char *p = line + 6;
            int k = 0;
            while (*p && *p != ' ' && k + 1 < (int)sizeof g_upd_err_code) {
                g_upd_err_code[k++] = *p++;
            }
            g_upd_err_code[k] = 0;
            while (*p == ' ') {
                p++;
            }
            scpy(g_upd_err_msg, p, (int)sizeof g_upd_err_msg);
            g_upd_mode = UPD_MODE_ERROR;
        }
    } else {
        if (upd_pfx(line, "PHASE manifest")) {
            g_upd_phase = UPD_PHASE_MANIFEST;
        } else if (upd_pfx(line, "PHASE download")) {
            g_upd_phase = UPD_PHASE_DOWNLOAD;
            g_upd_done_bytes = 0;
            g_upd_total_bytes = g_upd_found_size;
        } else if (upd_pfx(line, "PHASE verify")) {
            g_upd_phase = UPD_PHASE_VERIFY;
            g_upd_done_bytes = g_upd_total_bytes;
        } else if (upd_pfx(line, "PHASE copy")) {
            g_upd_phase = UPD_PHASE_COPY;
            g_upd_done_bytes = 0;
            g_upd_total_bytes = g_upd_found_size;
        } else if (upd_pfx(line, "PROGRESS download ")) {
            const char *p = line + 18;
            U64 a = upd_parse_u64(p);
            while (*p && *p != ' ') {
                p++;
            }
            U64 b = upd_parse_u64(p);
            g_upd_phase = UPD_PHASE_DOWNLOAD;
            g_upd_done_bytes = a;

            if (b) {
                g_upd_total_bytes = b;
            }
        } else if (upd_pfx(line, "PROGRESS copy ")) {
            const char *p = line + 14;
            U64 a = upd_parse_u64(p);
            while (*p && *p != ' ') {
                p++;
            }
            U64 b = upd_parse_u64(p);
            g_upd_phase = UPD_PHASE_COPY;
            g_upd_done_bytes = a;

            if (b) {
                g_upd_total_bytes = b;
            }
        } else if (upd_pfx(line, "READY ")) {
            g_upd_phase = UPD_PHASE_DONE;
            g_upd_mode = UPD_MODE_IDLE;
            g_upd_later = 0;
        } else if (upd_pfx(line, "CANCELED")) {
            g_upd_mode = g_upd_found_ver[0] ? UPD_MODE_FOUND : UPD_MODE_IDLE;
        } else if (upd_pfx(line, "ERROR ")) {
            const char *p = line + 6;
            int k = 0;
            while (*p && *p != ' ' && k + 1 < (int)sizeof g_upd_err_code) {
                g_upd_err_code[k++] = *p++;
            }
            g_upd_err_code[k] = 0;
            while (*p == ' ') {
                p++;
            }
            scpy(g_upd_err_msg, p, (int)sizeof g_upd_err_msg);
            g_upd_mode = UPD_MODE_ERROR;
        }
    }

    LeaveCriticalSection(&g_upd_cs);
    PostMessageA(g_hwnd, WM_UPD, 0, 0);
}

static DWORD WINAPI upd_worker_thread(LPVOID param)
{
    int is_install = (int)(INT_PTR)param;
    DeleteFileA(UPD_CANCEL_FILE);

    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof sa);
    sa.nLength = sizeof sa;
    sa.bInheritHandle = TRUE;

    HANDLE hRd = NULL, hWr = NULL;
    if (!CreatePipe(&hRd, &hWr, &sa, 0)) {
        upd_parse_line("ERROR io Could not start the updater process.", is_install);
        InterlockedExchange(&g_upd_busy, 0);
        PostMessageA(g_hwnd, WM_UPD, 1, 0);
        return 0;
    }

    SetHandleInformation(hRd, HANDLE_FLAG_INHERIT, 0);

    char cmd[512];
    const char *ver = upd_running_ver();
    sfmt(cmd, (int)sizeof cmd,
         "\"C:\\PetraOS\\system\\updater.exe\" %s --current %s --cancel-file %s",
         is_install ? "install" : "check", ver, UPD_CANCEL_FILE);

    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    memset(&pi, 0, sizeof pi);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = hWr;
    si.hStdError = hWr;

    BOOL ok = CreateProcessA("C:\\PetraOS\\system\\updater.exe", cmd, NULL, NULL, TRUE,
                             CREATE_NO_WINDOW, NULL, "C:\\", &si, &pi);
    CloseHandle(hWr);

    if (!ok) {
        CloseHandle(hRd);
        upd_parse_line("ERROR io Could not launch C:\\PetraOS\\system\\updater.exe.", is_install);
        InterlockedExchange(&g_upd_busy, 0);
        PostMessageA(g_hwnd, WM_UPD, 1, 0);
        return 0;
    }

    char line[512];
    int lpos = 0;
    char buf[256];
    DWORD got = 0;
    int saw_terminal = 0;
    while (ReadFile(hRd, buf, sizeof buf, &got, NULL) && got > 0) {
        for (DWORD i = 0; i < got; i++) {
            char c = buf[i];
            if (c == '\r') {
                continue;
            }

            if (c == '\n') {
                line[lpos] = 0;

                if (lpos > 0) {
                    if (upd_pfx(line, "UPTODATE") || upd_pfx(line, "FOUND_DONE") ||
                        upd_pfx(line, "READY ") || upd_pfx(line, "CANCELED") ||
                        upd_pfx(line, "ERROR ")) {
                        saw_terminal = 1;
                    }

                    upd_parse_line(line, is_install);
                }

                lpos = 0;
            } else if (lpos + 1 < (int)sizeof line) {
                line[lpos++] = c;
            }
        }
    }

    if (lpos > 0) {
        line[lpos] = 0;

        if (upd_pfx(line, "UPTODATE") || upd_pfx(line, "FOUND_DONE") || upd_pfx(line, "READY ") ||
            upd_pfx(line, "CANCELED") || upd_pfx(line, "ERROR ")) {
            saw_terminal = 1;
        }

        upd_parse_line(line, is_install);
    }

    WaitForSingleObject(pi.hProcess, 5000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(hRd);
    DeleteFileA(UPD_CANCEL_FILE);

    if (!saw_terminal) {
        upd_parse_line("ERROR io Updater stopped unexpectedly. Nothing on this PC changed.",
                       is_install);
    }

    InterlockedExchange(&g_upd_busy, 0);
    PostMessageA(g_hwnd, WM_UPD, 1, 0);
    return 0;
}

static void upd_start_worker(int is_install)
{
    upd_ensure_cs();

    if (InterlockedCompareExchange(&g_upd_busy, 1, 0) != 0) {
        return;
    }

    EnterCriticalSection(&g_upd_cs);
    g_upd_err_msg[0] = 0;
    g_upd_err_code[0] = 0;

    if (is_install) {
        g_upd_mode = UPD_MODE_INSTALLING;
        g_upd_phase = UPD_PHASE_MANIFEST;
        g_upd_done_bytes = 0;
        g_upd_total_bytes = g_upd_found_size;
    } else {
        g_upd_mode = UPD_MODE_CHECKING;
    }

    LeaveCriticalSection(&g_upd_cs);

    HANDLE th = CreateThread(NULL, 0, upd_worker_thread, (LPVOID)(INT_PTR)is_install, 0, NULL);
    if (th) {
        CloseHandle(th);
    } else {
        InterlockedExchange(&g_upd_busy, 0);
        g_upd_mode = UPD_MODE_ERROR;
        scpy(g_upd_err_msg, "Could not create background thread.", (int)sizeof g_upd_err_msg);
    }
}

static void upd_request_cancel(void)
{
    ensure_usr_cfg_dir();

    HANDLE h = CreateFileA(UPD_CANCEL_FILE, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
    }
}

static void upd_save_log(void)
{
    CreateDirectoryA("C:\\Home", NULL);

    HANDLE h = CreateFileA(UPD_LOG_FILE, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        set_status("Could not save update log to C:\\Home\\petraos-update-log.txt", C_RED);
        return;
    }

    char hdr[512];
    sfmt(hdr, (int)sizeof hdr,
         "PetraOS Update Diagnostic Log\r\n"
         "Running: slot %c (%s)\r\n"
         "Active: slot %c, seq=%llu\r\n"
         "Last failed: slot %c, version=%s, reason=%u\r\n"
         "Slot A: state=%u tries=%u ver=%s\r\n"
         "Slot B: state=%u tries=%u ver=%s\r\n\r\n--- dmesg ---\r\n",
         g_upd_info.running_slot == 0 ? 'A' : 'B', upd_running_ver(),
         g_upd_info.active_slot == 0 ? 'A' : 'B', (U64)g_upd_info.seq,
         g_upd_info.last_failed_slot == 0 ? 'A' : (g_upd_info.last_failed_slot == 1 ? 'B' : '-'),
         g_upd_info.last_failed_ver[0] ? g_upd_info.last_failed_ver : "-",
         (unsigned)g_upd_info.last_failed_reason, (unsigned)g_upd_info.slot[0].state,
         (unsigned)g_upd_info.slot[0].tries_left, g_upd_info.slot[0].version,
         (unsigned)g_upd_info.slot[1].state, (unsigned)g_upd_info.slot[1].tries_left,
         g_upd_info.slot[1].version);
    DWORD wr = 0;
    WriteFile(h, hdr, (DWORD)mlen(hdr), &wr, NULL);

    if (g_fn_upd_dmesg) {
        char *dbuf = (char *)HeapAlloc(GetProcessHeap(), 0, 32768);
        if (dbuf) {
            ULONGLONG n = g_fn_upd_dmesg(dbuf, 32768);
            if (n > 0 && n <= 32768) {
                WriteFile(h, dbuf, (DWORD)n, &wr, NULL);
            }

            HeapFree(GetProcessHeap(), 0, dbuf);
        }
    }

    CloseHandle(h);
    set_status("Saved update log to C:\\Home\\petraos-update-log.txt", C_GREEN);
}

static void on_upd_msg(int done)
{
    if (done) {
        upd_refresh_info();
    }
}

/* ----------------------------------------------------------- Updates UI drawing */

static void draw_dot(HDC dc, int cx, int cy, int r, COLORREF col)
{
    round_fill(dc, cx - r, cy - r, cx + r, cy + r, r, col);
}

static void draw_check_mark(HDC dc, int x, int y, COLORREF c)
{
    int i;
    for (i = 0; i < 4; i++) {
        fill_r(dc, x + i, y + 4 + i, x + i + 2, y + 6 + i, c);
    }
    for (i = 0; i < 6; i++) {
        fill_r(dc, x + 3 + i, y + 7 - i, x + 5 + i, y + 9 - i, c);
    }
}

/* Draw word-wrapped text and return the bottom Y coordinate. */
static int draw_wrapped(HDC dc, HFONT f, int x, int y, int max_w, int line_h, const char *s,
                        COLORREF col)
{
    SelectObject(dc, f);
    SetTextColor(dc, col);
    while (*s) {
        const char *p = s, *last_sp = NULL;
        int len = 0;
        while (*p && *p != '\n') {
            if (*p == ' ') {
                last_sp = p;
            }

            SIZE sz;
            GetTextExtentPoint32A(dc, s, (int)(p - s) + 1, &sz);

            if (sz.cx > max_w && p > s) {
                break;
            }

            p++;
        }

        if (*p && *p != '\n' && last_sp && last_sp > s) {
            len = (int)(last_sp - s);
            p = last_sp + 1;
        } else {
            len = (int)(p - s);

            if (*p == '\n') {
                p++;
            }
        }

        TextOutA(dc, x, y, s, len);
        y += line_h;
        s = p;
        while (*s == ' ') {
            s++;
        }
    }
    return y;
}

static int draw_on_this_drive(HDC dc, int x, int y, int w, int mode_kind, const char *replacing_ver)
{
    /* mode_kind: 0=normal(State A/F), 1=installing(State C), 2=ready(State D), 3=failed(State E),
     * 4=usb(State G) */
    y = heading(dc, x, y, "On this drive");

    const char *cur_ver = upd_running_ver();
    char cur_title[64];
    sfmt(cur_title, (int)sizeof cur_title, "PetraOS %s", cur_ver);

    if (mode_kind == 4) {
        round_r(dc, x, y, x + w, y + 64, 9, C_MANTLE, C_SURFACE0);
        text_fit(dc, g_font_bold, x + 18, y + 12, w - 36, cur_title, C_TEXT);
        text_fit(dc, g_font_sm, x + 18, y + 36, w - 36, "Running now", C_SUBTEXT);
        return y + 76;
    }

    int spare = g_upd_info.spare_slot;
    const PetraSlotInfo *sp = (spare < 2) ? &g_upd_info.slot[spare] : NULL;
    int show_row2 = 0;
    char r2_title[64], r2_sub[96], r2_btn[48];
    int r2_btn_id = 0;
    r2_title[0] = r2_sub[0] = r2_btn[0] = 0;

    if (mode_kind == 1) {
        show_row2 = 1;

        if (sp && sp->version[0]) {
            sfmt(r2_title, (int)sizeof r2_title, "PetraOS %s", sp->version);
        } else {
            scpy(r2_title, "Spare system", (int)sizeof r2_title);
        }

        sfmt(r2_sub, (int)sizeof r2_sub, "Will be replaced by %s",
             replacing_ver && replacing_ver[0] ? replacing_ver : "the update");
    } else if (mode_kind == 2 && sp) {
        show_row2 = 1;
        sfmt(r2_title, (int)sizeof r2_title, "PetraOS %s", sp->version[0] ? sp->version : "update");
        scpy(r2_sub, "Starts at the next restart", (int)sizeof r2_sub);
        scpy(r2_btn, "Cancel update", (int)sizeof r2_btn);
        r2_btn_id = ID_UPD_CANCEL_STAGED;
    } else if (mode_kind == 3) {
        show_row2 = 1;
        const char *fv = g_upd_info.last_failed_ver[0]
                             ? g_upd_info.last_failed_ver
                             : (sp && sp->version[0] ? sp->version : "update");
        sfmt(r2_title, (int)sizeof r2_title, "PetraOS %s", fv);
        scpy(r2_sub, "Failed to start. Won't be used unless you try it again", (int)sizeof r2_sub);
        scpy(r2_btn, "Remove", (int)sizeof r2_btn);
        r2_btn_id = ID_UPD_REMOVE_FAILED;
    } else if (sp && sp->state == PETRA_SLOT_GOOD && sp->version[0]) {
        show_row2 = 1;
        sfmt(r2_title, (int)sizeof r2_title, "PetraOS %s", sp->version);
        scpy(r2_sub, "Spare. Kept so you can go back", (int)sizeof r2_sub);
        sfmt(r2_btn, (int)sizeof r2_btn, "Go back to %s", sp->version);
        r2_btn_id = ID_UPD_GOBACK;
    }

    int rh = 64;
    int total_h = show_row2 ? rh * 2 : rh;
    round_r(dc, x, y, x + w, y + total_h, 9, C_MANTLE, C_SURFACE0);
    text_fit(dc, g_font_bold, x + 18, y + 12, w - 36, cur_title, C_TEXT);
    text_fit(dc, g_font_sm, x + 18, y + 36, w - 36, "Running now", C_SUBTEXT);

    if (show_row2) {
        fill_r(dc, x + 1, y + rh, x + w - 1, y + rh + 1, C_SURFACE0);
        int bw = r2_btn[0] ? btn_w(dc, r2_btn, 0) : 0;
        int tw = w - 36 - (bw ? bw + 16 : 0);
        text_fit(dc, g_font_bold, x + 18, y + rh + 12, tw, r2_title, C_TEXT);
        text_fit(dc, g_font_sm, x + 18, y + rh + 36, tw, r2_sub, C_SUBTEXT);

        if (r2_btn[0]) {
            button(dc, x + w - 16 - bw, y + rh + (rh - 30) / 2, r2_btn, 0, r2_btn_id, 0);
        }
    }

    return y + total_h + 12;
}

static int page_updates(HDC dc, int x, int y, int w)
{
    y = title(dc, x, y, "Updates");

    /* Snapshot live state under critical section. */
    upd_ensure_cs();
    EnterCriticalSection(&g_upd_cs);
    int mode = g_upd_mode;
    int phase = g_upd_phase;
    U64 done_b = g_upd_done_bytes;
    U64 total_b = g_upd_total_bytes;
    char fver[32], fdate[32], emsg[256], last_chk[64];
    U64 fsize = g_upd_found_size;
    int nnotes = g_upd_nnotes;
    char notes[UPD_MAX_NOTES][160];
    scpy(fver, g_upd_found_ver, (int)sizeof fver);
    scpy(fdate, g_upd_found_date, (int)sizeof fdate);
    scpy(emsg, g_upd_err_msg, (int)sizeof emsg);
    scpy(last_chk, g_upd_last_check, (int)sizeof last_chk);
    for (int i = 0; i < nnotes; i++) {
        scpy(notes[i], g_upd_found_notes[i], (int)sizeof notes[0]);
    }
    LeaveCriticalSection(&g_upd_cs);

    const char *cur_ver = upd_running_ver();

    /* State G: Running from USB */
    if (!g_upd_info_ok || !g_upd_info.installed) {
        int ch = 84;
        int bw = btn_w(dc, "Open petraos.org", 0);
        round_r(dc, x, y, x + w, y + ch, 9, C_MANTLE, C_SURFACE0);
        draw_dot(dc, x + 22, y + ch / 2, 5, C_BLUE);
        int tx = x + 40, tw = w - 58 - bw - 12;
        text_fit(dc, g_font_bold, tx, y + 16, tw, "PetraOS is running from a USB drive", C_TEXT);
        draw_wrapped(dc, g_font_sm, tx, y + 38, tw, 17,
                     "Updates here are for installed copies. For a newer version, write the new "
                     "image to the USB drive.",
                     C_SUBTEXT);
        button(dc, x + w - 16 - bw, y + (ch - 30) / 2, "Open petraos.org", 0, ID_UPD_OPEN_SITE, 0);
        y += ch + 14;
        y = draw_on_this_drive(dc, x, y, w, 4, NULL);
        return y;
    }

    /* State C: Installing */
    if (mode == UPD_MODE_INSTALLING) {
        int ch = 92;
        int bw = btn_w(dc, "Cancel", 0);
        round_r(dc, x, y, x + w, y + ch, 9, C_MANTLE, C_SURFACE0);
        draw_dot(dc, x + 22, y + 34, 5, C_MAUVE);
        int tx = x + 40, tw = w - 58 - bw - 12;
        char hdr[96], sub[128], dl_r[48], cp_r[48];
        U64 done_mb = done_b >> 20, tot_mb = total_b ? (total_b >> 20) : (fsize >> 20);

        if (tot_mb == 0 && total_b > 0) {
            tot_mb = 1;
        }

        if (phase == UPD_PHASE_MANIFEST) {
            sfmt(hdr, (int)sizeof hdr, "Preparing PetraOS %s", fver[0] ? fver : "update");
            scpy(sub, "Checking release signature. You can keep using this PC.", (int)sizeof sub);
        } else if (phase == UPD_PHASE_DOWNLOAD) {
            sfmt(hdr, (int)sizeof hdr, "Downloading PetraOS %s", fver[0] ? fver : "update");
            sfmt(sub, (int)sizeof sub, "%llu of %llu MB. You can keep using this PC.", done_mb,
                 tot_mb);
        } else if (phase == UPD_PHASE_VERIFY) {
            sfmt(hdr, (int)sizeof hdr, "Checking PetraOS %s", fver[0] ? fver : "update");
            scpy(sub, "Verifying signature and checksum. Nothing on this PC changed yet.",
                 (int)sizeof sub);
        } else {
            sfmt(hdr, (int)sizeof hdr, "Installing PetraOS %s", fver[0] ? fver : "update");
            int pct = total_b ? (int)(done_b * 100 / total_b) : 0;
            sfmt(sub, (int)sizeof sub,
                 "Copying to the spare system (%d%%). You can keep using this PC.", pct);
        }

        text_fit(dc, g_font_bold, tx, y + 14, tw, hdr, C_TEXT);
        text_fit(dc, g_font_sm, tx, y + 38, tw, sub, C_SUBTEXT);
        button(dc, x + w - 16 - bw, y + 18, "Cancel", 0, ID_UPD_CANCEL_WORK, 0);

        /* Progress bar */
        int px0 = x + 18, px1 = x + w - 18, py = y + ch - 18;
        round_fill(dc, px0, py, px1, py + 6, 3, C_SURFACE1);
        int pct = 5;

        if (phase == UPD_PHASE_DOWNLOAD && total_b) {
            pct = (int)(done_b * 55 / total_b);
        } else if (phase == UPD_PHASE_VERIFY) {
            pct = 60;
        } else if (phase == UPD_PHASE_COPY && total_b) {
            pct = 60 + (int)(done_b * 38 / total_b);
        }

        if (pct < 3) {
            pct = 3;
        }

        if (pct > 100) {
            pct = 100;
        }

        int fw = (px1 - px0) * pct / 100;
        round_fill(dc, px0, py, px0 + fw, py + 6, 3, C_MAUVE);
        y += ch + 14;

        /* 4-step checklist card */
        static const char *const k_steps[4] = {"Download from GitHub",
                                               "Check that PetraOS signed it",
                                               "Copy it to the spare system", "Restart to use it"};
        int srh = 44;
        round_r(dc, x, y, x + w, y + srh * 4, 9, C_MANTLE, C_SURFACE0);
        dl_r[0] = cp_r[0] = 0;

        if (phase == UPD_PHASE_DOWNLOAD && tot_mb) {
            sfmt(dl_r, (int)sizeof dl_r, "%llu of %llu MB", done_mb, tot_mb);
        }

        if (phase == UPD_PHASE_COPY && total_b) {
            sfmt(cp_r, (int)sizeof cp_r, "%d%%", (int)(done_b * 100 / total_b));
        }

        for (int i = 0; i < 4; i++) {
            int ry = y + i * srh;

            if (i > 0) {
                fill_r(dc, x + 1, ry, x + w - 1, ry + 1, C_SURFACE0);
            }

            int st = 0; /* 0=pending, 1=active, 2=done */

            if (i == 0) {
                st = (phase <= UPD_PHASE_DOWNLOAD) ? 1 : 2;
            } else if (i == 1) {
                st = (phase < UPD_PHASE_VERIFY) ? 0 : (phase == UPD_PHASE_VERIFY ? 1 : 2);
            } else if (i == 2) {
                st = (phase < UPD_PHASE_COPY) ? 0 : (phase == UPD_PHASE_COPY ? 1 : 2);
            } else {
                st = 0;
            }

            if (st == 1) {
                draw_dot(dc, x + 22, ry + srh / 2, 4, C_MAUVE);
            } else if (st == 2) {
                draw_check_mark(dc, x + 17, ry + srh / 2 - 5, C_GREEN);
            }

            text_fit(dc, st == 1 ? g_font_bold : g_font, x + 40, ry + (srh - g_char_h) / 2, w - 180,
                     k_steps[i], st == 1 ? C_TEXT : (st == 2 ? C_SUBTEXT : C_OVERLAY1));

            const char *rtxt = (i == 0) ? dl_r : ((i == 2) ? cp_r : "");
            if (rtxt[0]) {
                SelectObject(dc, g_font_sm);
                ui_draw_right(dc, x + w - 18, ry + (srh - g_sm_h) / 2, x + 260, rtxt, C_SUBTEXT);
            }
        }
        y += srh * 4 + 14;
        y = draw_on_this_drive(dc, x, y, w, 1, fver);
        return y;
    }

    /* State D: Ready to restart (active_slot == spare_slot) */
    if (g_upd_info.active_slot == g_upd_info.spare_slot && g_upd_info.spare_slot < 2) {
        const char *st_ver = g_upd_info.slot[g_upd_info.spare_slot].version;
        if (!st_ver[0]) {
            st_ver = "update";
        }

        int ch = 72;
        int bw1 = btn_w(dc, "Restart now", 1);
        int bw2 = btn_w(dc, "Later", 0);
        round_r(dc, x, y, x + w, y + ch, 9, C_MANTLE, C_SURFACE0);
        draw_dot(dc, x + 22, y + ch / 2, 5, C_GREEN);
        int tx = x + 40, tw = w - 58 - bw1 - bw2 - 24;
        char hdr[96];
        sfmt(hdr, (int)sizeof hdr, "PetraOS %s is ready", st_ver);
        text_fit(dc, g_font_bold, tx, y + 14, tw, hdr, C_TEXT);
        text_fit(dc, g_font_sm, tx, y + 38, tw,
                 g_upd_later ? "You can restart whenever you're ready from Start or here."
                             : "Restart to switch to it. Save your work in open programs first.",
                 C_SUBTEXT);
        button(dc, x + w - 16 - bw1, y + (ch - 30) / 2, "Restart now", 1, ID_UPD_RESTART, 0);
        button(dc, x + w - 16 - bw1 - 8 - bw2, y + (ch - 30) / 2, "Later", 0, ID_UPD_LATER, 0);
        y += ch + 14;

        y = draw_on_this_drive(dc, x, y, w, 2, NULL);
        char foot[160];
        sfmt(foot, (int)sizeof foot,
             "If %s doesn't start properly, this PC goes back to %s by itself.", st_ver, cur_ver);
        text_fit(dc, g_font_sm, x, y + 4, w, foot, C_SUBTEXT);
        return y + 28;
    }

    /* State F: Download not trusted / error */
    if (mode == UPD_MODE_ERROR) {
        int ch = 84;
        int bw = btn_w(dc, "Try again", 0);
        round_r(dc, x, y, x + w, y + ch, 9, C_MANTLE, C_RED);
        draw_dot(dc, x + 22, y + ch / 2, 5, C_RED);
        int tx = x + 40, tw = w - 58 - bw - 12;
        text_fit(dc, g_font_bold, tx, y + 14, tw, "The update wasn't installed", C_TEXT);
        draw_wrapped(dc, g_font_sm, tx, y + 36, tw, 17,
                     emsg[0] ? emsg : "Something went wrong. Nothing on this PC changed.",
                     C_SUBTEXT);
        button(dc, x + w - 16 - bw, y + (ch - 30) / 2, "Try again", 0, ID_UPD_CHECK, 0);
        y += ch + 14;
        y = draw_on_this_drive(dc, x, y, w, 0, NULL);
        return y;
    }

    /* State E: Update didn't start (rolled back by boot selector) */
    if (g_upd_info.last_failed_slot != PETRA_SLOT_NONE && mode == UPD_MODE_IDLE) {
        const char *fv = g_upd_info.last_failed_ver[0] ? g_upd_info.last_failed_ver : "update";
        char hdr[96], sub[128], try_lbl[64];
        sfmt(hdr, (int)sizeof hdr, "PetraOS %s didn't start", fv);
        sfmt(sub, (int)sizeof sub,
             "This PC went back to %s. Your files and settings weren't changed.", cur_ver);
        sfmt(try_lbl, (int)sizeof try_lbl, "Try %s again", fv);

        int ch = 84;
        int bw1 = btn_w(dc, try_lbl, 0);
        int bw2 = btn_w(dc, "Save log", 0);
        round_r(dc, x, y, x + w, y + ch, 9, C_MANTLE, C_YELLOW);
        draw_dot(dc, x + 22, y + ch / 2, 5, C_YELLOW);
        int tx = x + 40, tw = w - 58 - bw1 - bw2 - 24;
        text_fit(dc, g_font_bold, tx, y + 14, tw, hdr, C_TEXT);
        draw_wrapped(dc, g_font_sm, tx, y + 36, tw, 17, sub, C_SUBTEXT);
        button(dc, x + w - 16 - bw1, y + (ch - 30) / 2, try_lbl, 0, ID_UPD_RETRY_FAILED, 0);
        button(dc, x + w - 16 - bw1 - 8 - bw2, y + (ch - 30) / 2, "Save log", 0, ID_UPD_SAVE_LOG,
               0);
        y += ch + 14;

        y = draw_on_this_drive(dc, x, y, w, 3, NULL);
        return y;
    }

    /* State B: Update found */
    if (mode == UPD_MODE_FOUND && fver[0]) {
        int ch = 72;
        int bw1 = btn_w(dc, "Download and install", 1);
        int bw2 = btn_w(dc, "Skip", 0);
        round_r(dc, x, y, x + w, y + ch, 9, C_MANTLE, C_SURFACE0);
        draw_dot(dc, x + 22, y + ch / 2, 5, C_MAUVE);
        int tx = x + 40, tw = w - 58 - bw1 - bw2 - 24;
        char hdr[96], sub[128], pretty_date[40];
        sfmt(hdr, (int)sizeof hdr, "PetraOS %s is available", fver);

        U64 mb = (fsize + (1ull << 19)) >> 20;
        if (mb == 0 && fsize > 0) {
            mb = 1;
        }

        if (fdate[0]) {
            upd_format_date(fdate, pretty_date, (int)sizeof pretty_date);
            sfmt(sub, (int)sizeof sub, "%llu MB, released %s", mb, pretty_date);
        } else {
            sfmt(sub, (int)sizeof sub, "%llu MB", mb);
        }

        text_fit(dc, g_font_bold, tx, y + 14, tw, hdr, C_TEXT);
        text_fit(dc, g_font_sm, tx, y + 38, tw, sub, C_SUBTEXT);
        button(dc, x + w - 16 - bw1, y + (ch - 30) / 2, "Download and install", 1, ID_UPD_INSTALL,
               0);
        button(dc, x + w - 16 - bw1 - 8 - bw2, y + (ch - 30) / 2, "Skip", 0, ID_UPD_SKIP, 0);
        y += ch + 14;

        if (nnotes > 0) {
            y = heading(dc, x, y, "What's new");
            int ny = y + 16;
            /* Measure wrapped height first so card fits cleanly. */
            int measure_y = ny;
            for (int i = 0; i < nnotes; i++) {
                /* Estimate height by counting wrapped lines */
                const char *s = notes[i];
                SelectObject(dc, g_font);
                while (*s) {
                    const char *p = s, *last_sp = NULL;
                    while (*p && *p != '\n') {
                        if (*p == ' ') {
                            last_sp = p;
                        }

                        SIZE sz;
                        GetTextExtentPoint32A(dc, s, (int)(p - s) + 1, &sz);

                        if (sz.cx > w - 52 && p > s) {
                            break;
                        }

                        p++;
                    }

                    if (*p && *p != '\n' && last_sp && last_sp > s) {
                        p = last_sp + 1;
                    } else if (*p == '\n') {
                        p++;
                    }

                    measure_y += 22;
                    s = p;
                    while (*s == ' ') {
                        s++;
                    }
                }
                measure_y += 6;
            }
            int box_h = (measure_y - y) + 12;
            round_r(dc, x, y, x + w, y + box_h, 9, C_MANTLE, C_SURFACE0);
            int cy = y + 16;
            for (int i = 0; i < nnotes; i++) {
                draw_dot(dc, x + 22, cy + 8, 2, C_TEXT);
                cy = draw_wrapped(dc, g_font, x + 34, cy, w - 52, 22, notes[i], C_TEXT) + 6;
            }
            y += box_h + 12;
        }

        return y;
    }

    /* State A: Up to date / Checking */
    {
        int checking = (mode == UPD_MODE_CHECKING);
        int ch = 72;
        const char *blbl = checking ? "Cancel" : "Check for updates";
        int bw = btn_w(dc, blbl, 0);
        round_r(dc, x, y, x + w, y + ch, 9, C_MANTLE, C_SURFACE0);
        draw_dot(dc, x + 22, y + ch / 2, 5, checking ? C_MAUVE : C_GREEN);
        int tx = x + 40, tw = w - 58 - bw - 12;
        char sub[128];

        if (checking) {
            text_fit(dc, g_font_bold, tx, y + 14, tw, "Checking for updates...", C_TEXT);
            text_fit(dc, g_font_sm, tx, y + 38, tw, "Asking GitHub for the latest version.",
                     C_SUBTEXT);
            button(dc, x + w - 16 - bw, y + (ch - 30) / 2, blbl, 0, ID_UPD_CANCEL_WORK, 0);
        } else {
            text_fit(dc, g_font_bold, tx, y + 14, tw, "PetraOS is up to date", C_TEXT);

            if (last_chk[0]) {
                sfmt(sub, (int)sizeof sub, "Version %s. %s", cur_ver, last_chk);
            } else {
                sfmt(sub, (int)sizeof sub, "Version %s.", cur_ver);
            }

            text_fit(dc, g_font_sm, tx, y + 38, tw, sub, C_SUBTEXT);
            button(dc, x + w - 16 - bw, y + (ch - 30) / 2, blbl, 0, ID_UPD_CHECK, 0);
        }

        y += ch + 14;
        y = draw_on_this_drive(dc, x, y, w, 0, NULL);
        return y;
    }
}

static int upd_act(int id)
{
    switch (id) {
    case ID_UPD_CHECK: upd_start_worker(0); return 1;
    case ID_UPD_INSTALL: upd_start_worker(1); return 1;
    case ID_UPD_SKIP:
        upd_ensure_cs();
        EnterCriticalSection(&g_upd_cs);
        g_upd_mode = UPD_MODE_IDLE;
        LeaveCriticalSection(&g_upd_cs);
        return 1;
    case ID_UPD_CANCEL_WORK: upd_request_cancel(); return 1;
    case ID_UPD_LATER:
        upd_ensure_cs();
        EnterCriticalSection(&g_upd_cs);
        g_upd_later = 1;
        LeaveCriticalSection(&g_upd_cs);
        return 1;
    case ID_UPD_RESTART:
        if (g_fn_upd_set_state) {
            if (g_fn_upd_set_state(PETRA_UPD_ACT_REBOOT) != PETRA_UPD_OK) {
                set_status("Could not restart automatically. Use Start -> Restart.", C_YELLOW);
            }
        }

        return 1;
    case ID_UPD_CANCEL_STAGED:
        if (g_fn_upd_set_state && g_fn_upd_set_state(PETRA_UPD_ACT_CANCEL) == PETRA_UPD_OK) {
            g_upd_later = 0;
            upd_refresh_info();
        }

        return 1;
    case ID_UPD_GOBACK:
        if (g_fn_upd_set_state && g_fn_upd_set_state(PETRA_UPD_ACT_GO_BACK) == PETRA_UPD_OK) {
            g_upd_later = 0;
            upd_refresh_info();
        }

        return 1;
    case ID_UPD_RETRY_FAILED:
        if (g_fn_upd_set_state && g_fn_upd_set_state(PETRA_UPD_ACT_RETRY_FAILED) == PETRA_UPD_OK) {
            g_upd_later = 0;
            upd_refresh_info();
        }

        return 1;
    case ID_UPD_REMOVE_FAILED:
        if (g_fn_upd_set_state && g_fn_upd_set_state(PETRA_UPD_ACT_CLEAR_FAILED) == PETRA_UPD_OK) {
            upd_refresh_info();
        }

        return 1;
    case ID_UPD_SAVE_LOG: upd_save_log(); return 1;
    case ID_UPD_OPEN_SITE:
        launch_exe_path("C:\\PetraOS\\system\\browser.exe", "https://petraos.org", "Browser");
        return 1;
    }
    return 0;
}

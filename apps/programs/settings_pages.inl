/* settings_pages.inl -- The pages of settings.c: what they show and what a click does.
 *
 * A page is drawn from top to bottom and returns where it ends; the window scrolls it. While it
 * draws, it registers a Hot zone for everything that can be clicked. A click finds the last zone
 * below the mouse and calls act() with its id.
 */

#define SIDE_W   212
#define PAGE_MAX 700
#define ROW_H    48
#define WM_AI    (WM_APP + 1) /* wParam: AIW_*, lParam: the answer, from HeapAlloc */
#define WM_SHIM \
    (WM_APP + 2) /* shimfix has run; wParam: its exit code, lParam: its output, from HeapAlloc */
#define WM_WIFI (WM_APP + 3) /* wParam: WIFIW_*, lParam: result (1=ok, 0=fail) */
#define WM_UPD  (WM_APP + 4) /* wParam: 1 if worker exited, 0 on progress */

/* Audio backend kinds and Wi-Fi security/state codes (matching kernel/drivers/audio.h and
 * kernel/wifi/wifi.h) */
#ifndef AUDIO_BACK_USB
#define AUDIO_BACK_USB 2
#endif
#ifndef AUDIO_BACK_HDMI
#define AUDIO_BACK_HDMI 3
#endif
#ifndef WIFI_SEC_OPEN
#define WIFI_SEC_OPEN     0
#define WIFI_SEC_WEP      1
#define WIFI_SEC_WPA      2
#define WIFI_SEC_WPA2_PSK 3
#define WIFI_SEC_WPA3_SAE 4
#endif
#ifndef WIFI_STATE_SCANNING
#define WIFI_STATE_SCANNING  2
#define WIFI_STATE_AUTH      3
#define WIFI_STATE_ASSOC     4
#define WIFI_STATE_4WAY      5
#define WIFI_STATE_CONNECTED 6
#endif

enum {
    PG_HOME,
    PG_APPS,
    PG_TASKBAR,
    PG_DISPLAY,
    PG_SOUND,
    PG_WIFI,
    PG_NETWORK,
    PG_DEVICES,
    PG_AI,
    PG_INSTR,
    PG_PRIVACY,
    PG_SYSTEM,
    PG_UPDATES,
    PG_COMPAT,
    PG_ADVANCED,
    PG_COUNT
};

enum {
    ID_NONE,
    ID_PAGE,
    ID_SEARCH,
    ID_VOL,
    ID_MUTE,
    ID_TEST_SOUND,
    ID_OUT,
    ID_WIFI_SCAN,
    ID_WIFI_DISCONNECT,
    ID_WIFI_CONNECT,
    ID_WIFI_OTHER,
    ID_WDLG_FIELD,
    ID_WDLG_SAVE,
    ID_WDLG_CONNECT,
    ID_WDLG_CANCEL,
    ID_APP_ROW,
    ID_APP_ADD,
    ID_APP_SWITCH,
    ID_APP_OPEN,
    ID_APP_EDIT,
    ID_APP_REMOVE,
    ID_APP_DRAG,
    ID_APP_RESET,
    ID_TB_SWITCH,
    ID_TB_RESET,
    ID_RES_LIST,
    ID_RES_PICK,
    ID_HZ,
    ID_DISP_KEEP,
    ID_DISP_REVERT,
    ID_DEV_ALL,
    ID_AI_SWITCH,
    ID_AI_START,
    ID_AI_STOP,
    ID_AI_CHAT,
    ID_AI_MODEL,
    ID_AI_BROWSE,
    ID_AI_MODE,
    ID_AI_PROVIDER,
    ID_AI_KEY,
    ID_AI_KEY_EDIT,
    ID_AI_KEY_SAVE,
    ID_AI_KEY_CLEAR,
    ID_AI_NAME,
    ID_AI_ENDPOINT,
    ID_AI_INSECURE,
    ID_AI_TEST,
    ID_AI_BOOT,
    ID_AI_CTX,
    ID_AI_STATS,
    ID_AI_INSTR,
    ID_IN_TAB,
    ID_IN_TEXT,
    ID_IN_SAVE,
    ID_IN_RESET,
    ID_IN_NUM,
    ID_CO_FIX,
    ID_CO_ASK,
    ID_CO_RUN,
    ID_CO_ADD,
    ID_CO_EDIT,
    ID_CO_REMOVE,
    ID_CO_SRC,
    ID_CO_PICK,
    ID_CO_AI,
    ID_CO_SAVE,
    ID_CO_CANCEL,
    ID_CO_FIELD,
    ID_PRIV_W,
    ID_PRIV_C,
    ID_PRIV_TX,
    ID_PRIV_WIN_ON,
    ID_PRIV_WIN_OFF,
    ID_PRIV_ADD,
    ID_PRIV_EDIT,
    ID_PRIV_REMOVE,
    ID_PRIV_RESET,
    ID_MONITOR,
    ID_FILES,
    ID_SCOPE,
    ID_PATH_ROW,
    ID_PATH_ADD,
    ID_PATH_EDIT,
    ID_PATH_UP,
    ID_PATH_REMOVE,
    ID_VAR_ROW,
    ID_VAR_ADD,
    ID_VAR_EDIT,
    ID_VAR_REMOVE,
    ID_ENV_RESET,
    ID_CFG_FOLDER,
    ID_DLG_BROWSE,
    ID_DLG_SAVE,
    ID_DLG_CANCEL,
    ID_DLG_FIELD,
    ID_EDLG_SAVE,
    ID_EDLG_CANCEL,
    ID_EDLG_FIELD,
    ID_UPD_CHECK,
    ID_UPD_INSTALL,
    ID_UPD_SKIP,
    ID_UPD_CANCEL_WORK,
    ID_UPD_LATER,
    ID_UPD_RESTART,
    ID_UPD_CANCEL_STAGED,
    ID_UPD_GOBACK,
    ID_UPD_RETRY_FAILED,
    ID_UPD_REMOVE_FAILED,
    ID_UPD_SAVE_LOG,
    ID_UPD_OPEN_SITE,
    ID_AI_ALLOW_BASE /* reserves [ID_AI_ALLOW_BASE, ID_AI_ALLOW_BASE + AIP_COUNT) */
};
enum { AIW_STATUS, AIW_START, AIW_STOP, AIW_TEST };
enum { WIFIW_SCAN = 1, WIFIW_CONNECT = 2, WIFIW_DISCONNECT = 3 };

typedef struct Hot {
    RECT r;
    int id, arg;
} Hot;

static Hot g_hot[320];
static int g_nhot, g_hov_id, g_hov_arg = -1;
static int g_mx = -1, g_my = -1, g_draw_mx,
           g_draw_my; /* the mouse, and what pages see of it (nothing below a dialog) */
static int g_page, g_pscroll, g_page_h;
static int g_psb_drag, g_psb_y, g_psb_s;
static RECT g_psb;
static int g_app_drag = -1, g_apps_y0;
static int g_res_open, g_dev_all;
static RECT g_res_r;

static char g_search[60], g_ai_key[260], g_ai_name[80], g_ai_ep[260];
static UiEdit g_search_ed, g_key_ed, g_name_ed, g_ep_ed, *g_focus;
static int g_key_open;

/* What runs, for Home */
static int g_cpu_pct, g_has_prev, g_nprog, g_ntotal_proc;
static U64 g_prev_idle, g_prev_all;

/* Petra AI */
static AiCfgText g_ai_cfg;
static AiModel g_models[24];
static int g_nmodels, g_model_sel;
static char g_ai_modes[16], g_ai_prov[32], g_ai_state[16], g_ai_loaded[120], g_ai_note[200];
static int g_ai_note_ok, g_ai_testing, g_ai_live_ctx;
static volatile LONG g_ai_polling;

/* Network */
static struct {
    int up;
    char iface[24], name[96], ip[20], mask[20], gw[20], dns[20], mac[24];
    int mbps, dhcp, prefix, mtu;
} g_net;

/* Wi-Fi */
static PetraWifiStateAbi g_wifi;
static int g_wifi_ok;
static volatile LONG g_wifi_busy;
static int g_wifi_op;
static char g_wifi_target[36];
static char g_wifi_msg[128];
static int g_wifi_msg_ok;

/* Wi-Fi Connect modal dialog */
static int g_wdlg_open;
static int g_wdlg_hidden;
static int g_wdlg_focus;
static int g_wdlg_save;
static char g_wdlg_ssid[36];
static char g_wdlg_pass[68];
static char g_wdlg_err[128];
static UiEdit g_wdlg_ed[2];

/* ----------------------------------------------------------- building blocks */

static void hot(int x0, int y0, int x1, int y1, int id, int arg)
{
    Hot *h;

    if (g_nhot == (int)(sizeof g_hot / sizeof *g_hot)) {
        return;
    }

    h = &g_hot[g_nhot++];
    h->r.left = x0;
    h->r.top = y0;
    h->r.right = x1;
    h->r.bottom = y1;
    h->id = id;
    h->arg = arg;
}
static int over(int x0, int y0, int x1, int y1)
{
    return g_draw_mx >= x0 && g_draw_mx < x1 && g_draw_my >= y0 && g_draw_my < y1;
}

static void text(HDC dc, HFONT f, int x, int y, const char *s, COLORREF c)
{
    SelectObject(dc, f);
    SetTextColor(dc, c);
    TextOutA(dc, x, y, s, mlen(s));
}
static void text_fit(HDC dc, HFONT f, int x, int y, int w, const char *s, COLORREF c)
{
    SelectObject(dc, f);
    ui_draw_ellipsis(dc, x, y, w, s, c);
}
static int width(HDC dc, HFONT f, const char *s)
{
    SelectObject(dc, f);
    return ui_text_w(dc, s, 8);
}

/* Text with line breaks between words; returns the y below it. */
static int para(HDC dc, int x, int y, int w, const char *s, COLORREF c)
{
    SelectObject(dc, g_font);
    SetTextColor(dc, c);
    while (*s) {
        int n = 0, fit = 0;
        for (;;) {
            while (s[n] && s[n] != ' ') {
                n++;
            }

            if (fit && ui_text_wn(dc, s, n, 8) > w) {
                break;
            }

            fit = n;

            if (!s[n]) {
                break;
            }

            n++;
        }
        TextOutA(dc, x, y, s, fit);
        y += 20;
        s += fit;
        while (*s == ' ') {
            s++;
        }
    }
    return y;
}

static void card(HDC dc, int x, int y, int w, int h)
{
    round_r(dc, x, y, x + w, y + h, 9, C_MANTLE, C_SURFACE0);
}
static void line(HDC dc, int x, int y, int w)
{
    fill_r(dc, x + 1, y, x + w - 1, y + 1, C_SURFACE0);
}

static int btn_w(HDC dc, const char *label, int primary)
{
    return width(dc, primary ? g_font_bold : g_font, label) + 26;
}

static int button(HDC dc, int x, int y, const char *label, int primary, int id, int arg)
{
    int w = btn_w(dc, label, primary), h = over(x, y, x + w, y + 30);

    if (primary) {
        round_fill(dc, x, y, x + w, y + 30, 7, h ? C_LAVENDER : C_MAUVE);
    } else {
        round_r(dc, x, y, x + w, y + 30, 7, h ? C_SURFACE1 : C_SURFACE0, C_SURFACE1);
    }

    text(dc, primary ? g_font_bold : g_font, x + 13, y + (30 - g_char_h) / 2, label,
         primary ? C_CRUST : C_TEXT);
    hot(x, y, x + w, y + 30, id, arg);
    return w;
}

/* A word that can be clicked; right = its right edge. Returns its left edge. */
static int link_r(HDC dc, int right, int y, const char *label, int id, int arg)
{
    int w = width(dc, g_font_sm, label), x = right - w, h = over(x - 6, y - 5, right + 6, y + 21);

    if (h) {
        round_fill(dc, x - 6, y - 4, right + 6, y + 20, 5, C_SURFACE1);
    }

    text(dc, g_font_sm, x, y + (16 - g_sm_h) / 2, label, h ? C_TEXT : C_MAUVE);
    hot(x - 6, y - 5, right + 6, y + 21, id, arg);
    return x - 16;
}

static void toggle(HDC dc, int x, int y, int on, int id, int arg)
{
    int kx = on ? x + 22 : x + 4;
    COLORREF track = on ? C_MAUVE : (over(x, y, x + 40, y + 22) ? C_SURFACE2 : C_SURFACE1);
    round_fill(dc, x, y, x + 40, y + 22, 11, track);
    round_fill(dc, kx, y + 4, kx + 14, y + 18, 7, on ? C_CRUST : C_TEXT);
    hot(x - 6, y - 8, x + 46, y + 30, id, arg);
}

static void radio(HDC dc, int cx, int cy, int on)
{
    round_r(dc, cx - 8, cy - 8, cx + 8, cy + 8, 8, C_CRUST, on ? C_MAUVE : C_OVERLAY1);

    if (on) {
        round_fill(dc, cx - 4, cy - 4, cx + 5, cy + 5, 4, C_MAUVE);
    }
}

/* Buttons of which one is chosen, next to each other. Stops before max_right when > 0. */
static void segments_clamped(HDC dc, int x, int y, int max_right, const char *const *names, int n,
                             int cur, int id)
{
    int i;
    for (i = 0; i < n; i++) {
        int on = (i == cur);
        int w = width(dc, g_font_bold, names[i]) + 26;
        HFONT font = on ? g_font_bold : g_font;
        COLORREF bg = on ? C_SURFACE1 : (over(x, y, x + w, y + 30) ? C_SURFACE0 : C_MANTLE);
        COLORREF bd = on ? C_MAUVE : C_SURFACE1;

        if (max_right > 0 && x + w > max_right) {
            break;
        }

        round_r(dc, x, y, x + w, y + 30, 7, bg, bd);
        text(dc, font, x + (w - width(dc, font, names[i])) / 2, y + (30 - g_char_h) / 2, names[i],
             C_TEXT);
        hot(x, y, x + w, y + 30, id, i);
        x += w + 8;
    }
}

static void segments(HDC dc, int x, int y, const char *const *names, int n, int cur, int id)
{
    segments_clamped(dc, x, y, 0, names, n, cur, id);
}

static void draw_chevron_right(HDC dc, int x, int y, COLORREF c)
{
    int k;
    for (k = 0; k < 5; k++) {
        fill_r(dc, x + k, y + k, x + 2 + k, y + 1 + k, c);
        fill_r(dc, x + k, y + 9 - k, x + 2 + k, y + 10 - k, c);
    }
}

static void draw_chevron_down(HDC dc, int x, int y, COLORREF c)
{
    int k;
    for (k = 0; k < 5; k++) {
        fill_r(dc, x + k, y + k, x + 2 + k, y + 1 + k, c);
        fill_r(dc, x + 9 - k, y + k, x + 11 - k, y + 1 + k, c);
    }
}

static void draw_drag_grip(HDC dc, int x, int y, COLORREF c)
{
    int row, col;
    for (row = 0; row < 3; row++) {
        for (col = 0; col < 2; col++) {
            int dx = x + col * 5;
            int dy = y + row * 5;
            fill_r(dc, dx, dy, dx + 2, dy + 2, c);
        }
    }
}

static int title(HDC dc, int x, int y, const char *s)
{
    text(dc, g_font_lg, x, y, s, C_TEXT);
    return y + 44;
}
static int heading(HDC dc, int x, int y, const char *s)
{
    text(dc, g_font_bold, x, y + 10, s, C_SUBTEXT);
    return y + 38;
}

static int cfg_footer(HDC dc, int x, int y, int w, const char *path)
{
    char t[300];
    sfmt(t, sizeof t, "Config: %s", path);
    text_fit(dc, g_font_sm, x, y + 14, w, t, C_OVERLAY0);
    return y + 32;
}

/* A name on the left and a value on the right. */
static void kv(HDC dc, int x, int y, int w, const char *k, const char *v)
{
    int kw = width(dc, g_font, k), vw = width(dc, g_font, v), room = w - 48 - kw;
    text(dc, g_font, x + 16, y + (42 - g_char_h) / 2, k, C_SUBTEXT);

    if (vw > room) {
        vw = room;
    }

    text_fit(dc, g_font, x + w - 16 - vw, y + (42 - g_char_h) / 2, vw + 2, v, C_TEXT);
}

static void two_lines(HDC dc, int x, int y, int w, const char *a, const char *b, COLORREF bc)
{
    if (!b[0]) {
        text_fit(dc, g_font, x, y + (ROW_H - g_char_h) / 2, w, a, C_TEXT);
        return;
    }

    text_fit(dc, g_font, x, y + 6, w, a, C_TEXT);
    text_fit(dc, g_font_sm, x, y + 26, w, b, bc);
}

static void slider(HDC dc, int x, int y, int w)
{
    int ok = g_aud_ok && g_aud.ndevs > 0;
    int vol = (ok && !g_aud.master_mute) ? (int)g_aud.master_vol : 0;
    int knob_x = x + 7 + (w - 14) * vol / 100;
    COLORREF knob_col = g_snd_drag ? C_LAVENDER : (ok ? C_TEXT : C_OVERLAY0);
    round_fill(dc, x, y + 7, x + w, y + 13, 3, C_SURFACE1);

    if (vol) {
        round_fill(dc, x, y + 7, knob_x, y + 13, 3, C_MAUVE);
    }

    round_fill(dc, knob_x - 8, y + 2, knob_x + 8, y + 18, 8, knob_col);
    g_snd_track_r.left = x;
    g_snd_track_r.right = x + w;
    g_snd_track_r.top = y - 4;
    g_snd_track_r.bottom = y + 24;

    if (ok) {
        hot(x - 4, y - 6, x + w + 4, y + 26, ID_VOL, 0);
    }
}

static void vol_text(char *out, int cap)
{
    if (!g_aud_ok || !g_aud.ndevs) {
        scpy(out, "No output", cap);
    } else if (g_aud.master_mute) {
        scpy(out, "Muted", cap);
    } else {
        sfmt(out, cap, "%u%%", g_aud.master_vol);
    }
}

static const char *plural(int n) { return n == 1 ? "" : "s"; }

/* The drives with how full they are. */
static int drives_card(HDC dc, int x, int y, int w, int notes)
{
    int i, rh = notes ? 72 : 56, h = g_ndrives * rh;
    card(dc, x, y, w, h);
    for (i = 0; i < g_ndrives; i++, y += rh) {
        const DriveStat *d = &g_drives[i];
        const char *vol_lbl = "Drive";
        const char *vol_note = "";
        char nm[32], fr[80], a[24], b[24];
        int fw;

        if (d->letter == 'C') {
            vol_lbl = "PetraOS";
            vol_note = "exFAT (read-write) - System & user files";
        } else if (d->letter == 'W') {
            vol_lbl = "Windows";
            vol_note = "NTFS (read-only) - Windows host volume";
        }

        if (i) {
            line(dc, x, y, w);
        }

        sfmt(nm, sizeof nm, "%c: %s", d->letter, vol_lbl);
        text(dc, g_font, x + 16, y + 10, nm, C_TEXT);

        if (!d->has_space) {
            scpy(fr, "Size unknown", sizeof fr);
        } else {
            fmt_bytes(d->freeb, a, sizeof a);
            fmt_bytes(d->total, b, sizeof b);
            sfmt(fr, sizeof fr, "%s free of %s", a, b);
        }

        SelectObject(dc, g_font_sm);
        ui_draw_right(dc, x + w - 16, y + 13, x + 120, fr, C_SUBTEXT);
        round_fill(dc, x + 16, y + 36, x + w - 16, y + 42, 3, C_SURFACE0);

        fw = d->has_space && d->total ? (int)((d->total - d->freeb) * (U64)(w - 32) / d->total) : 0;
        if (fw > 5) {
            round_fill(dc, x + 16, y + 36, x + 16 + fw, y + 42, 3,
                       d->freeb < d->total / 10 ? C_PEACH : C_MAUVE);
        }

        if (notes) {
            text(dc, g_font_sm, x + 16, y + 49, vol_note, C_OVERLAY1);
        }
    }
    return y;
}

/* ----------------------------------------------------------- data */

typedef struct VisPids {
    DWORD pids[64];
    int count;
} VisPids;

static BOOL CALLBACK count_window(HWND h, LPARAM lp)
{
    VisPids *v = (VisPids *)lp;
    DWORD pid = 0;
    int i;
    GetWindowThreadProcessId(h, &pid);

    if (IsWindowVisible(h) && v->count < (int)(sizeof v->pids / sizeof *v->pids)) {
        for (i = 0; i < v->count; i++) {
            if (v->pids[i] == pid) {
                return TRUE;
            }
        }
        v->pids[v->count++] = pid;
    }

    return TRUE;
}

static void sample_home(void)
{
    FILETIME fi, fk, fu;
    VisPids vis;
    HANDLE snap;
    PROCESSENTRY32 pe;
    memset(&vis, 0, sizeof vis);

    if (GetSystemTimes(&fi, &fk, &fu)) {
        U64 idle = (U64)fi.dwHighDateTime << 32 | fi.dwLowDateTime;

        U64 all = ((U64)fk.dwHighDateTime << 32 | fk.dwLowDateTime) +
                  ((U64)fu.dwHighDateTime << 32 | fu.dwLowDateTime);
        if (g_has_prev && all > g_prev_all) {
            U64 di = idle - g_prev_idle, da = all - g_prev_all;
            g_cpu_pct = di >= da ? 0 : (int)((da - di) * 100 / da);
        }

        g_prev_idle = idle;
        g_prev_all = all;
        g_has_prev = 1;
    }

    EnumWindows(count_window, (LPARAM)&vis);
    g_nprog = 0;
    g_ntotal_proc = 0;

    snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return;
    }

    memset(&pe, 0, sizeof pe);
    pe.dwSize = sizeof pe;

    if (Process32First(snap, &pe)) {
        do {
            int i, has_window = (pe.th32ProcessID == GetCurrentProcessId());

            if (pe.th32ProcessID) {
                g_ntotal_proc++;
            }

            for (i = 0; i < vis.count; i++) {
                if (vis.pids[i] == pe.th32ProcessID) {
                    has_window = 1;
                }
            }

            if (!has_window && pe.th32ProcessID) {
                g_nprog++;
            }
        } while (Process32Next(snap, &pe));
    }

    CloseHandle(snap);
}

static void ip_text(const SOCKET_ADDRESS *a, char *out, int cap)
{
    const unsigned char *b;

    if (!a->lpSockaddr || a->lpSockaddr->sa_family != AF_INET) {
        return;
    }

    b = (const unsigned char *)&((const struct sockaddr_in *)a->lpSockaddr)->sin_addr;
    sfmt(out, cap, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
}

static void refresh_network(void)
{
    typedef ULONG(WINAPI * GetAddrs)(ULONG, ULONG, PVOID, PIP_ADAPTER_ADDRESSES, PULONG);
    static U64 buf[1024];
    ULONG sz = sizeof buf;
    HMODULE m = LoadLibraryA("iphlpapi.dll");
    GetAddrs fn = m ? (GetAddrs)(void *)GetProcAddress(m, "GetAdaptersAddresses") : NULL;
    const IP_ADAPTER_ADDRESSES *head, *cur, *a = NULL;
    int i;
    memset(&g_net, 0, sizeof g_net);

    if (!fn || fn(AF_INET, GAA_FLAG_INCLUDE_GATEWAYS, NULL, (PIP_ADAPTER_ADDRESSES)buf, &sz)) {
        return;
    }

    head = (const IP_ADAPTER_ADDRESSES *)buf;
    for (cur = head; cur; cur = cur->Next) {
        if (cur->OperStatus == IfOperStatusUp && cur->FirstUnicastAddress) {
            a = cur;
            break;
        }
    }

    if (!a) {
        for (cur = head; cur; cur = cur->Next) {
            if (cur->OperStatus == IfOperStatusUp) {
                a = cur;
                break;
            }
        }
    }

    if (!a) {
        a = head;
    }

    if (!a) {
        return;
    }

    if (a->AdapterName && a->AdapterName[0]) {
        scpy(g_net.iface, a->AdapterName, sizeof g_net.iface);
    } else {
        scpy(g_net.iface, "eth0", sizeof g_net.iface);
    }

    for (i = 0; a->Description && a->Description[i] && i + 1 < (int)sizeof g_net.name; i++) {
        g_net.name[i] = (char)a->Description[i];
    }
    g_net.up = a->OperStatus == IfOperStatusUp;
    g_net.mbps = (int)(a->TransmitLinkSpeed / 1000000);
    g_net.dhcp = (a->Flags & IP_ADAPTER_DHCP_ENABLED) != 0;
    g_net.mtu = (int)a->Mtu;

    if (a->PhysicalAddressLength >= 6) {
        const BYTE *mac = a->PhysicalAddress;
        sfmt(g_net.mac, sizeof g_net.mac, "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2],
             mac[3], mac[4], mac[5]);
    }

    if (a->FirstUnicastAddress) {
        unsigned int pfx = a->FirstUnicastAddress->OnLinkPrefixLength;
        unsigned int msk = pfx >= 32 ? 0xFFFFFFFFu : pfx ? (~0u << (32 - pfx)) : 0u;
        ip_text(&a->FirstUnicastAddress->Address, g_net.ip, sizeof g_net.ip);
        g_net.prefix = (int)pfx;

        if (pfx) {
            sfmt(g_net.mask, sizeof g_net.mask, "%u.%u.%u.%u", (msk >> 24) & 0xFF,
                 (msk >> 16) & 0xFF, (msk >> 8) & 0xFF, msk & 0xFF);
        }
    }

    if (a->FirstDnsServerAddress) {
        ip_text(&a->FirstDnsServerAddress->Address, g_net.dns, sizeof g_net.dns);
    }

    if (a->FirstGatewayAddress) {
        ip_text(&a->FirstGatewayAddress->Address, g_net.gw, sizeof g_net.gw);
    }
}

static void zero_secret(void *p, size_t n)
{
    volatile unsigned char *v = (volatile unsigned char *)p;
    while (n--) {
        *v++ = 0;
    }
}

static void refresh_wifi_state(void)
{
    if (!g_fn_wifi_query) {
        g_wifi_ok = 0;
        return;
    }

    memset(&g_wifi, 0, sizeof g_wifi);

    g_wifi_ok = g_fn_wifi_query(&g_wifi, (unsigned int)sizeof g_wifi) ? 1 : 0;
    if (g_wifi_ok) {
        g_wifi.iface[sizeof(g_wifi.iface) - 1] = 0;
        g_wifi.model[sizeof(g_wifi.model) - 1] = 0;
        g_wifi.mac[sizeof(g_wifi.mac) - 1] = 0;
        g_wifi.ssid[sizeof(g_wifi.ssid) - 1] = 0;

        if (g_wifi.nscans > PETRA_WIFI_MAX_SCANS) {
            g_wifi.nscans = PETRA_WIFI_MAX_SCANS;
        }

        for (unsigned int i = 0; i < g_wifi.nscans; i++) {
            g_wifi.scans[i].ssid[sizeof(g_wifi.scans[i].ssid) - 1] = 0;
        }
    }
}

typedef struct WifiWorkReq {
    int op;
    PetraWifiConnectAbi conn;
} WifiWorkReq;

static DWORD WINAPI wifi_worker_thread(LPVOID arg)
{
    WifiWorkReq *req = (WifiWorkReq *)arg;
    ULONGLONG rc = 0;
    int op = req->op;

    if (g_fn_wifi_ctl) {
        if (op == WIFIW_SCAN) {
            rc = g_fn_wifi_ctl(PETRA_WIFI_CMD_SCAN, 0, 0);
        } else if (op == WIFIW_CONNECT) {
            rc = g_fn_wifi_ctl(PETRA_WIFI_CMD_CONNECT, (ULONGLONG)(ULONG_PTR)&req->conn, 0);
        } else if (op == WIFIW_DISCONNECT) {
            rc = g_fn_wifi_ctl(PETRA_WIFI_CMD_DISCONNECT, 0, 0);
        }
    }

    zero_secret(&req->conn, sizeof req->conn);
    HeapFree(GetProcessHeap(), 0, req);

    if (!PostMessageA(g_hwnd, WM_WIFI, (WPARAM)op, (LPARAM)(rc ? 1 : 0))) {
        InterlockedExchange(&g_wifi_busy, 0);
    }

    return 0;
}

static void wifi_start_op(int op, const char *ssid, const char *pass, int save)
{
    WifiWorkReq *req;
    HANDLE th;

    if (!g_fn_wifi_ctl) {
        return;
    }

    if (InterlockedExchange(&g_wifi_busy, 1)) {
        return;
    }

    req = (WifiWorkReq *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *req);
    if (!req) {
        InterlockedExchange(&g_wifi_busy, 0);
        return;
    }

    req->op = op;

    if (op == WIFIW_CONNECT) {
        scpy(req->conn.ssid, ssid ? ssid : "", (int)sizeof req->conn.ssid);
        scpy(req->conn.pass, pass ? pass : "", (int)sizeof req->conn.pass);
        req->conn.save = save ? 1u : 0u;
        scpy(g_wifi_target, req->conn.ssid, (int)sizeof g_wifi_target);
    }

    g_wifi_op = op;
    g_wifi_msg[0] = 0;

    th = CreateThread(NULL, 0, wifi_worker_thread, req, 0, NULL);
    if (th) {
        CloseHandle(th);
    } else {
        zero_secret(&req->conn, sizeof req->conn);
        HeapFree(GetProcessHeap(), 0, req);
        InterlockedExchange(&g_wifi_busy, 0);
    }
}

static void on_wifi_done(int op, int ok)
{
    g_wifi_op = 0;
    InterlockedExchange(&g_wifi_busy, 0);
    refresh_wifi_state();
    refresh_network();
    g_wifi_msg_ok = ok;

    if (op == WIFIW_SCAN) {
        if (ok) {
            sfmt(g_wifi_msg, sizeof g_wifi_msg, "Found %u network%s.", g_wifi.nscans,
                 plural((int)g_wifi.nscans));
        } else {
            scpy(g_wifi_msg, "Wi-Fi scan failed.", sizeof g_wifi_msg);
        }
    } else if (op == WIFIW_CONNECT) {
        if (ok) {
            sfmt(g_wifi_msg, sizeof g_wifi_msg, "Connected to %s.",
                 g_wifi.ssid[0] ? g_wifi.ssid : g_wifi_target);
        } else {
            sfmt(g_wifi_msg, sizeof g_wifi_msg,
                 "Could not connect to %s. Check password and signal.", g_wifi_target);
        }
    } else if (op == WIFIW_DISCONNECT) {
        scpy(g_wifi_msg, ok ? "Disconnected." : "Disconnect failed.", sizeof g_wifi_msg);
    }
}

static void close_wifi_dialog(void)
{
    g_wdlg_open = 0;
    g_wdlg_err[0] = 0;
    zero_secret(g_wdlg_pass, sizeof g_wdlg_pass);
    ui_edit_init(&g_wdlg_ed[1], g_wdlg_pass, (int)sizeof g_wdlg_pass, "");
}

static void open_wifi_dialog(const char *ssid, int hidden)
{
    g_wdlg_open = 1;
    g_wdlg_hidden = hidden;
    g_wdlg_save = 1;
    g_wdlg_err[0] = 0;
    zero_secret(g_wdlg_pass, sizeof g_wdlg_pass);
    ui_edit_init(&g_wdlg_ed[0], g_wdlg_ssid, (int)sizeof g_wdlg_ssid, ssid ? ssid : "");
    ui_edit_init(&g_wdlg_ed[1], g_wdlg_pass, (int)sizeof g_wdlg_pass, "");
    g_wdlg_ed[0].bg = C_CRUST;
    g_wdlg_ed[1].bg = C_CRUST;
    g_wdlg_focus = hidden ? 0 : 1;
    inv_all();
}

static void commit_wifi_dialog(void)
{
    char ssid[36];
    trim_copy(ssid, (int)sizeof ssid, g_wdlg_ssid, mlen(g_wdlg_ssid));

    int ssid_len = mlen(ssid);
    if (ssid_len == 0 || ssid_len > 32) {
        scpy(g_wdlg_err, "Network name (SSID) must be 1 to 32 characters.", sizeof g_wdlg_err);
        inv_all();
        return;
    }

    int pass_len = mlen(g_wdlg_pass);
    if (!g_wdlg_hidden && pass_len == 0) {
        scpy(g_wdlg_err, "Password is required for WPA2-PSK networks.", sizeof g_wdlg_err);
        inv_all();
        return;
    }

    if (pass_len > 0 && (pass_len < 8 || pass_len > 63)) {
        scpy(g_wdlg_err, "WPA2 passphrase must be 8 to 63 characters.", sizeof g_wdlg_err);
        inv_all();
        return;
    }

    wifi_start_op(WIFIW_CONNECT, ssid, g_wdlg_pass, g_wdlg_save);
    close_wifi_dialog();
}

static void load_ai(void)
{
    ai_cfg_read(&g_ai_cfg);
    ai_mode(&g_ai_cfg, g_ai_modes, sizeof g_ai_modes);
    ai_cfg_get(&g_ai_cfg, "provider", g_ai_prov, sizeof g_ai_prov);

    if (g_focus != &g_name_ed) {
        char v[80];
        ai_cfg_get(&g_ai_cfg, "model", v, sizeof v);
        ui_edit_init(&g_name_ed, g_ai_name, sizeof g_ai_name, v);
    }

    if (g_focus != &g_ep_ed) {
        char v[260];
        ai_cfg_get(&g_ai_cfg, "endpoint", v, sizeof v);
        ui_edit_init(&g_ep_ed, g_ai_ep, sizeof g_ai_ep, v);
    }

    g_nmodels =
        ai_models(&g_ai_cfg, g_models, (int)(sizeof g_models / sizeof *g_models), &g_model_sel);
}

static void set_ai(const char *key, const char *val)
{
    ai_cfg_read(&g_ai_cfg); /* the chat window writes this file, too */
    ai_cfg_set(&g_ai_cfg, key, val);

    if (!ai_cfg_write(&g_ai_cfg)) {
        set_status("The setting could not be saved", C_RED);
    }

    load_ai();
}

static DWORD WINAPI ai_thread(LPVOID arg)
{
    int what = (int)(INT_PTR)arg;

    char *b = (char *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, 8192);
    if (b) {
        if (what == AIW_STATUS) {
            ai_ask("{\"op\":\"status\"}\n", 0, b, 8192);
        } else if (what == AIW_START) {
            ai_ask("{\"op\":\"start\"}\n", 1, b, 8192);
        } else if (what == AIW_TEST) {
            ai_ask("{\"op\":\"test\"}\n", 1, b, 8192);
        } else if (ai_ask("{\"op\":\"stop\"}\n", 0, b, 8192)) {
            ai_ask("{\"op\":\"shutdown\"}\n", 0, b, 8192);
        }

        if (!PostMessageA(g_hwnd, WM_AI, (WPARAM)what, (LPARAM)b)) {
            HeapFree(GetProcessHeap(), 0, b);
        }
    }

    if (what == AIW_STATUS) {
        InterlockedExchange(&g_ai_polling, 0);
    }

    return 0;
}

static void ai_do(int what)
{
    HANDLE h;

    if (what == AIW_STATUS && InterlockedExchange(&g_ai_polling, 1)) {
        return;
    }

    h = CreateThread(NULL, 0, ai_thread, (LPVOID)(INT_PTR)what, 0, NULL);
    if (h) {
        CloseHandle(h);
    } else if (what == AIW_STATUS) {
        g_ai_polling = 0;
    }
}

static void on_ai(int what, char *b)
{
    char e[300];
    int bad = ai_json_str(b, "error", e, sizeof e);

    if (what == AIW_STATUS) {
        char mp[260];

        if (!ai_json_str(b, "local_state", g_ai_state, sizeof g_ai_state)) {
            scpy(g_ai_state, "stopped", sizeof g_ai_state);
        }

        if (ai_json_str(b, "local_model", mp, sizeof mp) && mp[0]) {
            ai_model_name(mp, g_ai_loaded, sizeof g_ai_loaded);
        } else {
            g_ai_loaded[0] = 0;
        }

        g_ai_live_ctx = ai_json_int(b, "local_ctx", 0);
    } else if (what == AIW_TEST) {
        g_ai_testing = 0;
        g_ai_note_ok = !bad && ai_has(b, "\"done\":true");

        if (bad) {
            scpy(g_ai_note, e, sizeof g_ai_note);
        } else {
            scpy(g_ai_note, g_ai_note_ok ? "Connection OK" : "No response from AI service",
                 sizeof g_ai_note);
        }
    } else {
        if (bad || (!b[0] && what == AIW_START)) {
            set_status(bad ? e : "Failed to start AI service (ai.exe)", C_RED);
        }

        ai_do(AIW_STATUS);
    }

    HeapFree(GetProcessHeap(), 0, b);
}

/* ----------------------------------------------------------- pages */

static void home_row_value(int page, char *out, int cap)
{
    if (page == PG_DISPLAY) {
        if (g_disp_ok) {
            sfmt(out, cap, "%u x %u, %u Hz", g_disp.cur_w, g_disp.cur_h, g_disp.cur_hz);
        } else {
            sfmt(out, cap, "%d x %d", g_scr_w, g_scr_h);
        }
    } else if (page == PG_NETWORK) {
        if (g_net.up) {
            sfmt(out, cap, "%s (%s)", g_net.iface, g_net.ip);
        } else {
            scpy(out, "No link", cap);
        }
    } else {
        const char *st = "Running";

        if (!g_tb_cfg.petra_ai) {
            st = "Off";
        } else if (!g_ai_state[0] || !sicmp(g_ai_state, "stopped")) {
            st = "Stopped";
        } else if (!sicmp(g_ai_state, "loading")) {
            st = "Loading";
        }

        scpy(out, st, cap);
    }
}

static int page_home(HDC dc, int x, int y, int w)
{
    int i, idle = g_cpu_pct <= 5, c3 = w / 3;
    char v[3][40], t[80];
    const char *sub[3] = {"RAM in use", "CPU load", "processes"};
    y = title(dc, x, y, "Home");
    fmt_bytes(g_ram_total > g_ram_avail ? g_ram_total - g_ram_avail : 0, v[0], sizeof v[0]);
    sfmt(v[1], sizeof v[1], "%d%%", g_cpu_pct);

    if (g_ntotal_proc) {
        sfmt(v[2], sizeof v[2], "%d (%d bg)", g_ntotal_proc, g_nprog);
    } else {
        scpy(v[2], "0", sizeof v[2]);
    }

    card(dc, x, y, w, 126);
    round_fill(dc, x + 18, y + 22, x + 28, y + 32, 5, idle ? C_GREEN : C_YELLOW);
    text(dc, g_font_bold, x + 38, y + 18, "System Status", C_TEXT);
    for (i = 0; i < 3; i++) {
        text(dc, g_font_lg, x + 18 + i * c3, y + 54, v[i], C_TEXT);
        text(dc, g_font_sm, x + 18 + i * c3, y + 88, sub[i], C_OVERLAY1);
    }
    y += 140;

    card(dc, x, y, w, 4 * ROW_H);
    text(dc, g_font, x + 16, y + (ROW_H - g_char_h) / 2, "Volume", C_TEXT);
    vol_text(t, sizeof t);
    SelectObject(dc, g_font);
    ui_draw_right(dc, x + w - 16, y + (ROW_H - g_char_h) / 2, x + w - 100, t, C_SUBTEXT);
    slider(dc, x + 140, y + 14, w - 140 - 100);
    for (i = 0; i < 3; i++) {
        static const int k_go[3] = {PG_DISPLAY, PG_NETWORK, PG_AI};
        static const char *const k_nm[3] = {"Display", "Network", "Petra AI"};

        int ry = y + (i + 1) * ROW_H;
        if (over(x, ry, x + w, ry + ROW_H)) {
            round_fill(dc, x + 5, ry + 5, x + w - 5, ry + ROW_H - 4, 7, C_SURFACE0);
        }

        line(dc, x, ry, w);
        home_row_value(k_go[i], t, (int)sizeof t);
        text(dc, g_font, x + 16, ry + (ROW_H - g_char_h) / 2, k_nm[i], C_TEXT);
        SelectObject(dc, g_font);
        ui_draw_right(dc, x + w - 36, ry + (ROW_H - g_char_h) / 2, x + 140, t, C_SUBTEXT);
        draw_chevron_right(dc, x + w - 24, ry + 19, C_OVERLAY1);
        hot(x, ry, x + w, ry + ROW_H, ID_PAGE, k_go[i]);
    }
    y += 4 * ROW_H + 14;
    return drives_card(dc, x, y, w, 0);
}

static int page_apps(HDC dc, int x, int y, int w)
{
    static const COLORREF k_tint[] = {C_TEAL, C_BLUE,  C_PEACH,  C_GREEN,
                                      C_RED,  C_MAUVE, C_YELLOW, C_LAVENDER};
    int i, bw = btn_w(dc, "Add app", 1);
    button(dc, x + w - bw, y - 1, "Add app", 1, ID_APP_ADD, 0);
    y = title(dc, x, y, "Apps");
    y = para(dc, x, y - 6, w,
             "The switch shows an app in the menu and in Super+Space. Drag the dots to change the "
             "order.",
             C_SUBTEXT) +
        10;
    card(dc, x, y, w, g_napps ? g_napps * ROW_H : ROW_H);

    if (!g_napps) {
        text(dc, g_font, x + 16, y + (ROW_H - g_char_h) / 2, "No apps yet.", C_OVERLAY1);
    }

    g_apps_y0 = y;
    for (i = 0; i < g_napps; i++, y += ROW_H) {
        const AppEntry *a = &g_apps[i];
        int h = (over(x, y, x + w, y + ROW_H) && g_app_drag < 0) || g_app_drag == i, k,
            r = x + w - 72;
        char sub[300], L[2] = {ch_up(a->label[0]), 0};
        unsigned hash = 0;
        COLORREF tint;
        for (k = 0; a->label[k]; k++) {
            hash = hash * 31 + (unsigned char)a->label[k];
        }
        tint = a->missing ? C_OVERLAY1 : k_tint[hash % (sizeof k_tint / sizeof *k_tint)];

        if (h || i == g_sel) {
            round_fill(dc, x + 5, y + 4, x + w - 5, y + ROW_H - 3, 7, C_SURFACE0);
        }

        if (i) {
            line(dc, x, y, w);
        }

        hot(x, y, x + w, y + ROW_H, ID_APP_ROW, i);
        draw_drag_grip(dc, x + 14, y + 17, h ? C_SUBTEXT : C_SURFACE2);
        hot(x, y, x + 30, y + ROW_H, ID_APP_DRAG, i);
        round_r(dc, x + 34, y + 9, x + 64, y + 39, 7, C_CRUST, tint);
        text(dc, g_font_bold, x + 49 - width(dc, g_font_bold, L) / 2, y + 9 + (30 - g_char_h) / 2,
             L, tint);

        if (a->missing) {
            sfmt(sub, sizeof sub, "File not found: %s", a->path);
        } else {
            scpy(sub, is_builtin_terminal(a->path) ? "Built in" : a->path, sizeof sub);
        }

        toggle(dc, x + w - 56, y + 13, a->enabled, ID_APP_SWITCH, i);

        if (h && g_app_drag < 0) {
            r = link_r(dc, r, y + 16, "Remove", ID_APP_REMOVE, i);
            r = link_r(dc, r, y + 16, a->missing ? "Locate" : "Edit", ID_APP_EDIT, i);

            if (!a->missing && !is_builtin_terminal(a->path) && !is_script_path(a->path)) {
                r = link_r(dc, r, y + 16, "Open", ID_APP_OPEN, i);
            }
        } else if (a->missing) {
            r = link_r(dc, r, y + 16, "Locate", ID_APP_EDIT, i);
        }

        two_lines(dc, x + 76, y, r - x - 84, a->label, sub, a->missing ? C_RED : C_OVERLAY1);
    }

    if (!g_napps) {
        y += ROW_H;
    }

    y += 14;
    button(dc, x, y, "Reset to Defaults", 0, ID_APP_RESET, 0);
    return cfg_footer(dc, x, y + 30, w, "C:\\Home\\.petra\\apps.cfg");
}

enum {
    TB_CLOCK_24H = 0,
    TB_SECONDS,
    TB_DATE,
    TB_CPU,
    TB_MEM,
    TB_NET,
    TB_AUDIO,
    TB_SCREENSHOT,
    TB_RECORD,
    TB_COUNT
};

typedef struct TbItem {
    const char *name;
    int *val;
    int is_widget;
    const char *preview_label; /* NULL for clock options or dynamic CPU/RAM labels */
} TbItem;

static const TbItem k_tb[TB_COUNT] = {{"24-hour time", &g_tb_cfg.clock_24h, 0, NULL},
                                      {"Seconds", &g_tb_cfg.show_seconds, 0, NULL},
                                      {"Date", &g_tb_cfg.show_date, 0, NULL},
                                      {"CPU", &g_tb_cfg.show_cpu, 1, NULL},
                                      {"RAM", &g_tb_cfg.show_mem, 1, NULL},
                                      {"Network", &g_tb_cfg.show_net, 1, "Net"},
                                      {"Volume", &g_tb_cfg.show_audio, 1, "Vol"},
                                      {"Screenshot button", &g_tb_cfg.show_screenshot, 1, "Shot"},
                                      {"Record button", &g_tb_cfg.show_record, 1, "Rec"}};

static int page_taskbar(HDC dc, int x, int y, int w)
{
    int i, c, hour, max_rows = 0, half = (w - 14) / 2, r, ty;
    char clk[60], t[40], cpu_s[20], ram_s[24];
    SYSTEMTIME st;
    static const char *const k_day[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char *const k_mon[] = {"",    "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    y = title(dc, x, y, "Taskbar");

    text(dc, g_font_sm, x, y - 4, "Taskbar preview", C_OVERLAY1);
    y += 16;
    round_r(dc, x, y, x + w, y + 44, 9, C_CRUST, C_SURFACE1);
    ty = y + (44 - g_char_h) / 2;
    round_fill(dc, x + 14, y + 17, x + 24, y + 27, 5, C_BLUE);
    text(dc, g_font_bold, x + 32, ty, "Applications", C_TEXT);
    GetLocalTime(&st);
    clk[0] = 0;

    if (g_tb_cfg.show_date) {
        sfmt(clk, sizeof clk, "%s %d %s   ", k_day[st.wDayOfWeek % 7], st.wDay,
             k_mon[st.wMonth % 13]);
    }

    hour = st.wHour;

    if (!g_tb_cfg.clock_24h) {
        hour = hour % 12;
        if (hour == 0) {
            hour = 12;
        }
    }

    if (g_tb_cfg.show_seconds) {
        sfmt(t, sizeof t, g_tb_cfg.clock_24h ? "%02d:%02d:%02d" : "%d:%02d:%02d", hour, st.wMinute,
             st.wSecond);
    } else {
        sfmt(t, sizeof t, g_tb_cfg.clock_24h ? "%02d:%02d" : "%d:%02d", hour, st.wMinute);
    }

    scat(clk, t, sizeof clk);

    if (!g_tb_cfg.clock_24h) {
        scat(clk, st.wHour < 12 ? " AM" : " PM", sizeof clk);
    }

    r = x + w - 16 - width(dc, g_font, clk);
    text(dc, g_font, r, ty, clk, C_TEXT);
    r -= 6;
    sfmt(cpu_s, sizeof cpu_s, "CPU %d%%", g_cpu_pct);
    fmt_bytes(g_ram_total > g_ram_avail ? g_ram_total - g_ram_avail : 0, ram_s, sizeof ram_s);
    for (i = 0; i < TB_COUNT; i++) { /* right to left: meters, then the buttons */
        const char *s;
        int bw;

        if (!k_tb[i].is_widget || !*k_tb[i].val) {
            continue;
        }

        if (i == TB_CPU) {
            s = cpu_s;
        } else if (i == TB_MEM) {
            s = ram_s;
        } else {
            s = k_tb[i].preview_label;
        }

        bw = width(dc, g_font_sm, s) + 14;
        if (r - bw - 8 < x + 132) {
            break; /* don't collide with "Applications" at narrow widths */
        }

        r -= bw + 8;
        round_fill(dc, r, y + 11, r + bw, y + 33, 5, C_SURFACE0);
        text(dc, g_font_sm, r + 7, y + 11 + (22 - g_sm_h) / 2, s, C_SUBTEXT);
    }
    y += 58;

    for (c = 0; c < 2; c++) {
        int cx = x + c * (half + 14);
        int count = 0, row = 0;
        for (i = 0; i < TB_COUNT; i++) {
            if (k_tb[i].is_widget == c) {
                count++;
            }
        }

        if (count > max_rows) {
            max_rows = count;
        }

        card(dc, cx, y, half, 42 + count * 42);
        text(dc, g_font_bold, cx + 16, y + 13, c ? "Status Widgets" : "Clock", C_SUBTEXT);
        for (i = 0; i < TB_COUNT; i++) {
            int ry;

            if (k_tb[i].is_widget != c) {
                continue;
            }

            ry = y + 42 + row * 42;
            line(dc, cx, ry, half);
            text(dc, g_font, cx + 16, ry + (42 - g_char_h) / 2, k_tb[i].name, C_TEXT);
            toggle(dc, cx + half - 56, ry + 10, *k_tb[i].val, ID_TB_SWITCH, i);
            row++;
        }
    }
    y += 42 + max_rows * 42 + 14;
    button(dc, x, y, "Reset", 0, ID_TB_RESET, 0);
    return cfg_footer(dc, x, y + 30, w, "C:\\Home\\.petra\\taskbar.cfg");
}

static int page_display(HDC dc, int x, int y, int w)
{
    char t[80], nm[PETRA_DISP_MAX_RATES][16];
    const char *names[PETRA_DISP_MAX_RATES];
    const char *backend;
    int i, n = 0, cur = -1, cx = x + w / 2;
    y = title(dc, x, y, "Display");
    card(dc, x, y, w, 190);
    round_r(dc, cx - 110, y + 22, cx + 110, y + 146, 8, C_CRUST, C_SURFACE2);
    round_fill(dc, cx - 102, y + 30, cx + 102, y + 138, 4, RGB(46, 40, 78));
    fill_r(dc, cx - 12, y + 146, cx + 12, y + 158, C_SURFACE2);
    round_fill(dc, cx - 40, y + 157, cx + 40, y + 163, 3, C_SURFACE2);
    sfmt(t, sizeof t, "%u x %u", g_disp_ok ? g_disp.cur_w : (unsigned)g_scr_w,
         g_disp_ok ? g_disp.cur_h : (unsigned)g_scr_h);
    text(dc, g_font_lg, cx - width(dc, g_font_lg, t) / 2, y + 56, t, C_TEXT);

    if (g_disp_ok) {
        sfmt(t, sizeof t, g_disp.monitor[0] ? "%u Hz, %s" : "%u Hz", g_disp.cur_hz, g_disp.monitor);
        text(dc, g_font, cx - width(dc, g_font, t) / 2, y + 92, t, C_SUBTEXT);
    }

    y += 204;

    if (!g_disp_ok) {
        return para(dc, x, y, w, "Display settings are unavailable on this system.", C_SUBTEXT);
    }

    int nr = 0, rate_wrap = 0, rate_h = 54;
    for (i = 0; i < (int)g_disp.nrates && i < PETRA_DISP_MAX_RATES; i++) {
        sfmt(nm[i], sizeof nm[i], "%u Hz", g_disp.rates[i]);
        names[i] = nm[i];

        if (g_disp.rates[i] == g_disp.cur_hz) {
            cur = i;
        }

        n += width(dc, g_font_bold, nm[i]) + 34;
    }

    nr = i;
    if (nr && n > w - 150) {
        rate_wrap = 1;
        rate_h = 84;
    }

    card(dc, x, y, w, 2 * 54 + rate_h);
    text(dc, g_font, x + 16, y + (54 - g_char_h) / 2, "Resolution", C_TEXT);
    sfmt(t, sizeof t, "%u x %u%s", g_disp.cur_w, g_disp.cur_h,
         g_disp.cur_w == g_disp.native_w && g_disp.cur_h == g_disp.native_h ? " (native)" : "");
    g_res_r.left = x + w - 256;
    g_res_r.right = x + w - 16;
    g_res_r.top = y + 11;
    g_res_r.bottom = y + 43;
    round_r(dc, g_res_r.left, g_res_r.top, g_res_r.right, g_res_r.bottom, 7,
            over(g_res_r.left, g_res_r.top, g_res_r.right, g_res_r.bottom) ? C_SURFACE1
                                                                           : C_SURFACE0,
            C_SURFACE1);
    text(dc, g_font, g_res_r.left + 12, y + (54 - g_char_h) / 2, t, C_TEXT);
    draw_chevron_down(dc, g_res_r.right - 24, y + 25, C_SUBTEXT);
    hot(g_res_r.left, g_res_r.top, g_res_r.right, g_res_r.bottom, ID_RES_LIST, 0);
    y += 54;

    line(dc, x, y, w);
    text(dc, g_font, x + 16, y + (rate_wrap ? 12 : (54 - g_char_h) / 2), "Refresh rate", C_TEXT);

    if (nr) {
        if (rate_wrap) {
            segments_clamped(dc, x + 16, y + 42, x + w - 16, names, nr, cur, ID_HZ);
        } else {
            segments(dc, x + w - 16 - n + 8, y + 12, names, nr, cur, ID_HZ);
        }
    } else {
        sfmt(t, sizeof t, "%u Hz", g_disp.cur_hz);
        SelectObject(dc, g_font);
        ui_draw_right(dc, x + w - 16, y + (54 - g_char_h) / 2, x + 200, t, C_SUBTEXT);
    }

    y += rate_h;

    line(dc, x, y, w);
    backend = "CPU Framebuffer (no GPU driver)";

    if (g_disp.gpu_active) {
        backend = g_disp.link_info[0] ? g_disp.link_info : "AMD GPU (DCN)";
    }

    kv(dc, x, y + 6, w, "Backend / Link", backend);
    y += 54 + 12;
    y = para(dc, x, y, w,
             "Mode changes apply immediately and revert after 10 seconds if not confirmed.",
             C_OVERLAY1);
    return cfg_footer(dc, x, y, w, DISP_CFG_PATH);
}

static void draw_res_list(HDC dc)
{
    int i, n = (int)g_disp.nres < PETRA_DISP_MAX_RES ? (int)g_disp.nres : PETRA_DISP_MAX_RES,
           y = g_res_r.bottom + 4, h = n * 32 + 10;
    char t[48];

    if (y + h > g_ch - 8) {
        y = g_ch - 8 - h;
    }

    if (y < 8) {
        y = 8;
    }

    round_r(dc, g_res_r.left, y, g_res_r.right, y + h, 8, C_MANTLE, C_SURFACE2);
    for (i = 0, y += 5; i < n; i++, y += 32) {
        int cur = g_disp.res[i].width == g_disp.cur_w && g_disp.res[i].height == g_disp.cur_h;

        if (over(g_res_r.left, y, g_res_r.right, y + 32)) {
            round_fill(dc, g_res_r.left + 5, y + 1, g_res_r.right - 5, y + 31, 6, C_SURFACE0);
        }

        sfmt(t, sizeof t, "%u x %u%s", g_disp.res[i].width, g_disp.res[i].height,
             g_disp.res[i].width == g_disp.native_w && g_disp.res[i].height == g_disp.native_h
                 ? " (native)"
                 : "");
        text(dc, cur ? g_font_bold : g_font, g_res_r.left + 14, y + (32 - g_char_h) / 2, t,
             cur ? C_MAUVE : C_TEXT);
        hot(g_res_r.left, y, g_res_r.right, y + 32, ID_RES_PICK, i);
    }
}

static int page_sound(HDC dc, int x, int y, int w)
{
    char t[80];
    int i, n = g_aud_ok ? (int)g_aud.ndevs : 0;

    if (n > PETRA_AUDIO_MAX_DEVS) {
        n = PETRA_AUDIO_MAX_DEVS;
    }

    y = title(dc, x, y, "Sound");
    card(dc, x, y, w, 2 * ROW_H);
    text(dc, g_font, x + 16, y + (ROW_H - g_char_h) / 2, "Volume", C_TEXT);
    vol_text(t, sizeof t);
    SelectObject(dc, g_font);
    ui_draw_right(dc, x + w - 16, y + (ROW_H - g_char_h) / 2, x + w - 100, t, C_SUBTEXT);
    slider(dc, x + 140, y + 14, w - 140 - 100);
    line(dc, x, y + ROW_H, w);
    text(dc, g_font, x + 16, y + ROW_H + (ROW_H - g_char_h) / 2, "Mute", C_TEXT);
    toggle(dc, x + w - 56, y + ROW_H + 13, g_aud_ok && g_aud.master_mute, ID_MUTE, 0);
    y = heading(dc, x, y + 2 * ROW_H, "Output Devices");

    if (!n) {
        return cfg_footer(
            dc, x, para(dc, x, y, w, "No audio outputs enumerated (HDA or USB Audio).", C_SUBTEXT),
            w, AUD_CFG_PATH);
    }

    card(dc, x, y, w, n * 56);
    for (i = 0; i < n; i++, y += 56) {
        const PetraAudioDevAbi *d = &g_aud.devs[i];

        if (i) {
            line(dc, x, y, w);
        }

        hot(x, y, x + w, y + 56, ID_OUT, i);
        radio(dc, x + 26, y + 28, d->active);
        sfmt(t, sizeof t, "%s, %u kHz, %u-bit",
             d->kind == AUDIO_BACK_USB    ? "USB Audio"
             : d->kind == AUDIO_BACK_HDMI ? "HDMI / DisplayPort"
                                          : "HDA / Built-in",
             d->rate / 1000, (unsigned)d->bits);
        two_lines(dc, x + 46, y + 4, w - 150, d->name, t, C_OVERLAY1);

        if (d->active) {
            button(dc, x + w - 16 - btn_w(dc, "Test", 0), y + 13, "Test", 0, ID_TEST_SOUND, 0);
        }
    }
    return cfg_footer(dc, x, y, w, AUD_CFG_PATH);
}

static const char *wifi_sec_label(unsigned char sec)
{
    switch (sec) {
    case WIFI_SEC_OPEN: return "Open";
    case WIFI_SEC_WEP: return "WEP";
    case WIFI_SEC_WPA: return "WPA";
    case WIFI_SEC_WPA2_PSK: return "WPA2-PSK";
    case WIFI_SEC_WPA3_SAE: return "WPA3";
    default: return "Secured";
    }
}

static void draw_signal_bars(HDC dc, int x, int y, signed char rssi)
{
    int bars = 1, i;
    COLORREF col = C_RED;

    if (rssi >= -58) {
        bars = 4;
        col = C_GREEN;
    } else if (rssi >= -68) {
        bars = 3;
        col = C_GREEN;
    } else if (rssi >= -78) {
        bars = 2;
        col = C_YELLOW;
    }

    for (i = 0; i < 4; i++) {
        int bh = 4 + i * 3;
        int bx = x + i * 4;
        fill_r(dc, bx, y + 14 - bh, bx + 3, y + 14, i < bars ? col : C_SURFACE1);
    }
}

static int page_wifi(HDC dc, int x, int y, int w)
{
    char t[180], sub[180];
    int i, busy = g_wifi_busy != 0;

    if (g_wifi_ok && g_wifi.present) {
        const char *slbl = (busy && g_wifi_op == WIFIW_SCAN) ? "Scanning..." : "Scan";
        button(dc, x + w - btn_w(dc, slbl, 1), y - 1, slbl, 1, ID_WIFI_SCAN, 0);
    }

    y = title(dc, x, y, "Wi-Fi");

    if (!g_wifi_ok || !g_wifi.present) {
        card(dc, x, y, w, 72);
        two_lines(dc, x + 16, y + 12, w - 32, "No Wi-Fi adapter detected",
                  "Supported adapters (Intel AX200/AX201) appear here when present with firmware "
                  "in C:\\PetraOS\\firmware\\iwlwifi\\.",
                  C_OVERLAY1);
        return y + 72;
    }

    {
        int connected = (g_wifi.state == WIFI_STATE_CONNECTED);
        int active_op =
            busy || (g_wifi.state >= WIFI_STATE_SCANNING && g_wifi.state <= WIFI_STATE_4WAY);
        COLORREF dot = connected ? C_GREEN : (active_op ? C_YELLOW : C_OVERLAY1);
        int right_limit = x + w - 16;

        card(dc, x, y, w, 72);
        round_fill(dc, x + 18, y + 31, x + 28, y + 41, 5, dot);

        if (busy && g_wifi_op == WIFIW_CONNECT) {
            sfmt(t, sizeof t, "Connecting to %s...", g_wifi_target);
        } else if (busy && g_wifi_op == WIFIW_SCAN) {
            scpy(t, "Scanning for networks...", sizeof t);
        } else if (connected) {
            sfmt(t, sizeof t, "Connected - %s", g_wifi.ssid);
        } else if (g_wifi.state == WIFI_STATE_AUTH || g_wifi.state == WIFI_STATE_ASSOC ||
                   g_wifi.state == WIFI_STATE_4WAY) {
            sfmt(t, sizeof t, "Connecting to %s...", g_wifi.ssid[0] ? g_wifi.ssid : "network");
        } else {
            scpy(t, "Not Connected", sizeof t);
        }

        if (connected) {
            int dw = btn_w(dc, "Disconnect", 0);
            right_limit = x + w - 16 - dw - 10;
            button(dc, x + w - 16 - dw, y + 21, "Disconnect", 0, ID_WIFI_DISCONNECT, 0);
        }

        text_fit(dc, g_font_bold, x + 40, y + 14, right_limit - (x + 40), t, C_TEXT);

        if (connected) {
            sfmt(sub, sizeof sub, "%s (%s)  |  Ch %u  |  %d dBm  |  %s", g_wifi.model, g_wifi.iface,
                 (unsigned)g_wifi.channel, (int)g_wifi.rssi, wifi_sec_label(g_wifi.sec));
        } else {
            sfmt(sub, sizeof sub, "%s (%s)  |  %s", g_wifi.model, g_wifi.iface, g_wifi.mac);
        }

        text_fit(dc, g_font_sm, x + 40, y + 38, right_limit - (x + 40), sub, C_OVERLAY1);
        y += 82;
    }

    if (g_wifi_msg[0]) {
        text_fit(dc, g_font_sm, x + 2, y, w - 4, g_wifi_msg, g_wifi_msg_ok ? C_GREEN : C_PEACH);
        y += 22;
    }

    {
        int ow = btn_w(dc, "Other Network...", 0);
        button(dc, x + w - ow, y + 4, "Other Network...", 0, ID_WIFI_OTHER, 0);
    }
    y = heading(dc, x, y, "Available Networks") + 4;

    {
        int n = (int)g_wifi.nscans;
        if (n > PETRA_WIFI_MAX_SCANS) {
            n = PETRA_WIFI_MAX_SCANS;
        }

        card(dc, x, y, w, (n ? n : 1) * ROW_H);

        if (!n) {
            text(dc, g_font, x + 16, y + (ROW_H - g_char_h) / 2,
                 busy ? "Scanning..." : "No networks found yet. Click Scan to search.", C_OVERLAY1);
            y += ROW_H;
        }

        for (i = 0; i < n; i++, y += ROW_H) {
            const PetraWifiScanAbi *s = &g_wifi.scans[i];
            const char *band = (s->freq >= 4900) ? "5 GHz" : "2.4 GHz";
            const char *name = s->ssid[0] ? s->ssid : "(Hidden network)";
            int r_end = x + w - 16;

            if (i) {
                line(dc, x, y, w);
            }

            draw_signal_bars(dc, x + 16, y + 17, s->rssi);

            if (s->connected) {
                int cw = width(dc, g_font_bold, "Connected");
                text(dc, g_font_bold, r_end - cw, y + (ROW_H - g_char_h) / 2, "Connected", C_GREEN);
                r_end -= cw + 12;
            } else if (s->sec == WIFI_SEC_OPEN || s->sec == WIFI_SEC_WPA2_PSK) {
                if (!busy) {
                    int cw = btn_w(dc, "Connect", 0);
                    button(dc, r_end - cw, y + 9, "Connect", 0, ID_WIFI_CONNECT, i);
                    r_end -= cw + 12;
                }
            } else {
                int cw = width(dc, g_font_sm, "Unsupported");
                text(dc, g_font_sm, r_end - cw, y + (ROW_H - g_sm_h) / 2, "Unsupported",
                     C_OVERLAY0);
                r_end -= cw + 12;
            }

            sfmt(sub, sizeof sub, "%s  |  %s (Ch %u)  |  %d dBm", wifi_sec_label(s->sec), band,
                 (unsigned)s->channel, (int)s->rssi);
            two_lines(dc, x + 42, y, r_end - (x + 42), name, sub, C_OVERLAY1);
        }
    }
    return cfg_footer(dc, x, y, w, "C:\\PetraOS\\config\\wifi.cfg");
}

static int page_network(HDC dc, int x, int y, int w)
{
    char t[160];
    y = title(dc, x, y, "Network");
    card(dc, x, y, w, 64);
    round_fill(dc, x + 18, y + 27, x + 28, y + 37, 5, g_net.up ? C_GREEN : C_OVERLAY1);
    sfmt(t, sizeof t, g_net.up ? "%s - Up" : "No Link", g_net.iface[0] ? g_net.iface : "eth0");
    text(dc, g_font_bold, x + 40, y + 12, t, C_TEXT);

    if (g_net.up) {
        int gbps = g_net.mbps >= 1000 && g_net.mbps % 1000 == 0;
        sfmt(t, sizeof t, "%s, %d %s, MTU %d", g_net.name, gbps ? g_net.mbps / 1000 : g_net.mbps,
             gbps ? "Gbps" : "Mbps", g_net.mtu ? g_net.mtu : 1500);
    } else {
        scpy(t, "No network interface is up or has an IPv4 lease.", sizeof t);
    }

    text_fit(dc, g_font_sm, x + 40, y + 34, w - 60, t, C_OVERLAY1);
    y += 78;

    if (!g_net.up) {
        return y;
    }

    card(dc, x, y, w, 5 * 42);

    if (g_net.prefix) {
        sfmt(t, sizeof t, "%s/%d (%s)", g_net.ip, g_net.prefix, g_net.dhcp ? "DHCP" : "Static");
    } else {
        sfmt(t, sizeof t, "%s (%s)", g_net.ip, g_net.dhcp ? "DHCP" : "Static");
    }

    kv(dc, x, y, w, "IPv4 Address", t);
    line(dc, x, y + 42, w);
    kv(dc, x, y + 42, w, "Subnet Mask", g_net.mask[0] ? g_net.mask : "None");
    line(dc, x, y + 84, w);
    kv(dc, x, y + 84, w, "Default Gateway", g_net.gw[0] ? g_net.gw : "None");
    line(dc, x, y + 126, w);
    kv(dc, x, y + 126, w, "DNS Server", g_net.dns[0] ? g_net.dns : "None");
    line(dc, x, y + 168, w);
    kv(dc, x, y + 168, w, "MAC Address", g_net.mac[0] ? g_net.mac : "Unknown");
    return y + 210;
}

static int page_devices(HDC dc, int x, int y, int w)
{
    static const char *const k_kind[] = {"",        "Display", "Audio", "USB",
                                         "Storage", "Network", "PCI"};
    int i, n = 0, bad = 0, pci = 0;
    char t[200] = "", nm[80], sub[260];
    y = title(dc, x, y, "Devices");
    for (i = 0; i < g_ndevs; i++) {
        int p = g_devs[i].category == PETRA_DEV_PCI;
        pci += p;

        if (!p || g_dev_all) {
            n++;
        }

        if (g_devs[i].flags & PETRA_DEV_FLAG_WARN) {
            if (bad++) {
                scat(t, ", ", sizeof t);
            }

            scat(t, g_devs[i].name, sizeof t);
        }
    }

    if (bad) {
        round_r(dc, x, y, x + w, y + 62, 9, C_MANTLE, C_YELLOW);
        sfmt(nm, sizeof nm, "%d device%s inactive or warning", bad, plural(bad));
        text(dc, g_font_bold, x + 16, y + 11, nm, C_YELLOW);
        text_fit(dc, g_font_sm, x + 16, y + 34, w - 32, t, C_SUBTEXT);
        y += 76;
    }

    card(dc, x, y, w, (n ? n : 1) * ROW_H);

    if (!n) {
        text(dc, g_font, x + 16, y + (ROW_H - g_char_h) / 2, "No devices detected.", C_OVERLAY1);
        y += ROW_H;
    }

    for (i = 0, n = 0; i < g_ndevs; i++) {
        const PetraDeviceAbi *d = &g_devs[i];
        int warn = (d->flags & PETRA_DEV_FLAG_WARN) != 0, sw;

        if (d->category == PETRA_DEV_PCI && !g_dev_all) {
            continue;
        }

        if (n++) {
            line(dc, x, y, w);
        }

        text(dc, g_font_sm, x + 16, y + (ROW_H - g_sm_h) / 2,
             k_kind[d->category < 7 ? d->category : 6], C_OVERLAY1);
        sw = width(dc, g_font_sm, d->status);
        {
            COLORREF st_col =
                warn ? C_YELLOW : ((d->flags & PETRA_DEV_FLAG_ACTIVE) ? C_GREEN : C_OVERLAY1);
            text(dc, g_font_sm, x + w - 16 - sw, y + (ROW_H - g_sm_h) / 2, d->status, st_col);
        }

        if (d->detail[0] && d->bus_info[0]) {
            sfmt(sub, sizeof sub, "%s  [%s]", d->detail, d->bus_info);
        } else {
            scpy(sub, d->detail[0] ? d->detail : d->bus_info, sizeof sub);
        }

        two_lines(dc, x + 92, y, w - 92 - sw - 32, d->name, sub, C_OVERLAY1);
        y += ROW_H;
    }

    if (pci) {
        y += 14;
        sfmt(nm, sizeof nm, g_dev_all ? "Hide PCI devices" : "Show %d PCI devices", pci);
        button(dc, x, y, nm, 0, ID_DEV_ALL, 0);
        y += 30;
    }

    return y;
}

enum { PROV_ANTHROPIC = 0, PROV_GEMINI = 1, PROV_OPENAI = 2, PROV_HTTP = 3, PROV_COUNT = 4 };

typedef struct AiProviderInfo {
    const char *id;
    const char *name;
    const char *model_hint;
} AiProviderInfo;

static const AiProviderInfo k_providers[PROV_COUNT] = {
    {"anthropic", "Anthropic", "Default: claude-sonnet-4-5"},
    {"gemini", "Gemini", "Default: gemini-2.5-flash"},
    {"openai", "OpenAI", "Default: gpt-4o-mini"},
    {"http", "Custom", "Model ID (optional)"}};

static const int k_ctx_vals[5] = {0, 4096, 8192, 16384, 32768};

static int page_ai(HDC dc, int x, int y, int w)
{
    static const char *const k_mode[3] = {"Local only", "Local + Ask Cloud", "Cloud first"};
    static const char *const k_mode_text[3] = {
        "All requests stay on this machine. No cloud calls are made.",
        "Runs locally by default; chat replies offer a one-click cloud fallback.",
        "Routes to your cloud provider unless the session reads protected files."};
    int i, mode = 0, prov = -1, bx, rows;
    int enabled = g_tb_cfg.petra_ai && ai_cfg_int(&g_ai_cfg, "enabled", 1);
    int stopped = !g_ai_state[0] || !sicmp(g_ai_state, "stopped");
    int loading = !sicmp(g_ai_state, "loading");
    int answering = !sicmp(g_ai_state, "answering");
    int ctx_val = ai_cfg_int(&g_ai_cfg, "ctx", 0);
    const char *state_lbl;
    COLORREF state_dot;
    char t[180], key[8];

    if (!sicmp(g_ai_modes, "cloud")) {
        mode = 2;
    } else if (!sicmp(g_ai_modes, "ask")) {
        mode = 1;
    }

    toggle(dc, x + w - 42, y + 3, enabled, ID_AI_SWITCH, 0);
    y = title(dc, x, y, "Petra AI");

    if (!enabled) {
        card(dc, x, y, w, 56);
        text_fit(dc, g_font, x + 16, y + (56 - g_char_h) / 2, w - 32,
                 "Petra AI is disabled. Super+Space still searches apps, files, and windows.",
                 C_SUBTEXT);
        return cfg_footer(dc, x, y + 56, w, AI_CFG_PATH);
    }

    if (stopped) {
        state_dot = C_OVERLAY1;
        state_lbl = (g_model_sel < 0 && mode < 2) ? "No Local Model" : "Stopped";
    } else if (loading) {
        state_dot = C_YELLOW;
        state_lbl = "Loading Model...";
    } else {
        state_dot = C_GREEN;
        state_lbl = answering ? "Generating" : "Running";
    }

    card(dc, x, y, w, 68);
    round_fill(dc, x + 18, y + 29, x + 28, y + 39, 5, state_dot);
    text(dc, g_font_bold, x + 40, y + 14, state_lbl, C_TEXT);

    if (g_model_sel < 0) {
        scpy(t, "No .gguf file found in C:\\models or C:\\Home\\models.", sizeof t);
    } else if (stopped) {
        if (ctx_val) {
            sfmt(t, sizeof t, "%s  |  %d context (starts on demand)", g_models[g_model_sel].name,
                 ctx_val);
        } else {
            sfmt(t, sizeof t, "%s  |  starts on demand", g_models[g_model_sel].name);
        }
    } else if (loading) {
        sfmt(t, sizeof t, "Loading %s...", g_models[g_model_sel].name);
    } else {
        const char *mname = g_ai_loaded[0] ? g_ai_loaded : g_models[g_model_sel].name;

        if (g_ai_live_ctx) {
            sfmt(t, sizeof t, "%s  |  %d context%s", mname, g_ai_live_ctx,
                 (ctx_val && ctx_val != g_ai_live_ctx) ? " (restart to apply new size)" : "");
        } else {
            sfmt(t, sizeof t, "%s", mname);
        }
    }

    bx = x + w - 16 - btn_w(dc, "Open Chat", 1);
    button(dc, bx, y + 19, "Open Chat", 1, ID_AI_CHAT, 0);

    if (!stopped || (g_model_sel >= 0 && mode < 2)) {
        const char *s = stopped ? "Start" : "Stop";
        bx -= btn_w(dc, s, 0) + 8;
        button(dc, bx, y + 19, s, 0, stopped ? ID_AI_START : ID_AI_STOP, 0);
    }

    text_fit(dc, g_font_sm, x + 40, y + 37, bx - x - 50, t, C_OVERLAY1);
    y += 68;

    y = heading(dc, x, y, "Local Model");
    rows = g_nmodels ? g_nmodels : 1;
    card(dc, x, y, w, (rows + 1) * ROW_H);

    if (!g_nmodels) {
        two_lines(dc, x + 16, y, w - 32, "No GGUF models found",
                  "Place a .gguf file in C:\\models or browse below.", C_OVERLAY1);
        y += ROW_H;
    }

    for (i = 0; i < g_nmodels; i++, y += ROW_H) {
        if (i) {
            line(dc, x, y, w);
        }

        hot(x, y, x + w, y + ROW_H, ID_AI_MODEL, i);
        radio(dc, x + 26, y + ROW_H / 2, i == g_model_sel);

        if (g_models[i].mb) {
            char sz[32];
            fmt_bytes((U64)g_models[i].mb << 20, sz, sizeof sz);
            sfmt(t, sizeof t, "%s  |  %s", sz, g_models[i].path);
        } else {
            scpy(t, g_models[i].path, sizeof t);
        }

        two_lines(dc, x + 46, y, w - 62, g_models[i].name, t, C_OVERLAY1);
    }
    line(dc, x, y, w);
    button(dc, x + 16, y + 9, "Browse .gguf...", 0, ID_AI_BROWSE, 0);
    y += ROW_H;

    y = heading(dc, x, y, "Routing & Cloud Provider");
    for (i = 0; i < PROV_COUNT; i++) {
        if (!sicmp(g_ai_prov, k_providers[i].id)) {
            prov = i;
        }
    }
    card(dc, x, y, w, 86 + (mode ? (prov == PROV_HTTP ? 6 : 4) * 54 : 0));
    segments(dc, x + 16, y + 14, k_mode, 3, mode, ID_AI_MODE);
    text_fit(dc, g_font_sm, x + 16, y + 56, w - 32, k_mode_text[mode], C_SUBTEXT);
    y += 86;

    if (mode) {
        const char *prov_names[PROV_COUNT];
        const char *mhint =
            (prov >= 0 && prov < PROV_COUNT) ? k_providers[prov].model_hint : "Model ID (optional)";
        int ty = (54 - g_char_h) / 2, ex = x + 112, ew;
        RECT r;
        for (i = 0; i < PROV_COUNT; i++) {
            prov_names[i] = k_providers[i].name;
        }
        line(dc, x, y, w);
        text(dc, g_font, x + 16, y + ty, "Provider", C_TEXT);
        segments(dc, ex, y + 12, prov_names, PROV_COUNT, prov, ID_AI_PROVIDER);
        y += 54;

        if (prov == PROV_HTTP) {
            line(dc, x, y, w);
            text(dc, g_font, x + 16, y + ty, "Endpoint", C_TEXT);
            r.left = ex;
            r.right = x + w - 16;
            r.top = y + 11;
            r.bottom = y + 43;
            ui_edit_draw(dc, g_font, g_char_h, &g_ep_ed, &r, g_focus == &g_ep_ed,
                         "http://127.0.0.1:8080/v1/chat/completions",
                         g_focus == &g_ep_ed ? C_MAUVE : 0);
            hot(r.left, r.top, r.right, r.bottom, ID_AI_ENDPOINT, 0);
            y += 54;
            line(dc, x, y, w);
            two_lines(dc, x + 16, y + 3, w - 90, "Allow Self-Signed TLS",
                      "Skip certificate verification for local HTTPS servers", C_OVERLAY1);
            toggle(dc, x + w - 56, y + 16, ai_cfg_int(&g_ai_cfg, "insecure", 0), ID_AI_INSECURE, 0);
            y += 54;
        }

        line(dc, x, y, w);
        text(dc, g_font, x + 16, y + ty, "API Key", C_TEXT);
        ai_cfg_get(&g_ai_cfg, "api_key", key, sizeof key);

        if (key[0] && !g_key_open) {
            int cw = btn_w(dc, "Clear", 0), rw = btn_w(dc, "Replace", 0);
            text(dc, g_font, ex, y + ty, "Configured", C_GREEN);
            button(dc, x + w - 16 - cw, y + 12, "Clear", 0, ID_AI_KEY_CLEAR, 0);
            button(dc, x + w - 16 - cw - 8 - rw, y + 12, "Replace", 0, ID_AI_KEY, 0);
        } else {
            ew = x + w - 16 - btn_w(dc, "Save", 1) - 8;
            r.left = ex;
            r.right = ew;
            r.top = y + 11;
            r.bottom = y + 43;
            ui_edit_draw(dc, g_font, g_char_h, &g_key_ed, &r, g_focus == &g_key_ed,
                         prov == PROV_HTTP ? "Optional bearer token" : "Paste API key",
                         g_focus == &g_key_ed ? C_MAUVE : 0);
            hot(r.left, r.top, r.right, r.bottom, ID_AI_KEY_EDIT, 0);
            button(dc, ew + 8, y + 12, "Save", 1, ID_AI_KEY_SAVE, 0);
        }

        y += 54;
        line(dc, x, y, w);
        text(dc, g_font, x + 16, y + ty, "Model", C_TEXT);
        r.left = ex;
        r.right = x + w - 16;
        r.top = y + 11;
        r.bottom = y + 43;
        ui_edit_draw(dc, g_font, g_char_h, &g_name_ed, &r, g_focus == &g_name_ed, mhint,
                     g_focus == &g_name_ed ? C_MAUVE : 0);
        hot(r.left, r.top, r.right, r.bottom, ID_AI_NAME, 0);
        y += 54;
        line(dc, x, y, w);
        i = button(dc, x + 16, y + 12, g_ai_testing ? "Testing..." : "Test Connection", 0,
                   ID_AI_TEST, 0);

        if (g_ai_note[0]) {
            text_fit(dc, g_font_sm, x + 28 + i, y + (54 - g_sm_h) / 2, w - 44 - i, g_ai_note,
                     g_ai_note_ok ? C_GREEN : C_PEACH);
        }

        y += 54;
    }

    y = heading(dc, x, y, "Agent Permissions");
    card(dc, x, y, w, AIP_COUNT * 54);
    for (i = 0; i < AIP_COUNT; i++, y += 54) {
        static const char *const k_allow[3] = {"Off", "Ask", "Allow"};
        int sw = 0, k;
        for (k = 0; k < 3; k++) {
            sw += width(dc, g_font_bold, k_allow[k]) + 34;
        }

        if (i) {
            line(dc, x, y, w);
        }

        two_lines(dc, x + 16, y + 3, w - sw - 40, k_ai_permissions[i].name,
                  k_ai_permissions[i].what, C_OVERLAY1);
        segments(dc, x + w - 8 - sw, y + 12, k_allow, 3,
                 ai_cfg_permission(&g_ai_cfg, k_ai_permissions[i].id), ID_AI_ALLOW_BASE + i);
    }
    y = para(dc, x, y + 10, w,
             "Ask shows an approval card before each tool call. Settings, Chat, and password "
             "fields are excluded from UI tools.",
             C_OVERLAY1);

    if (mode) {
        y = para(dc, x, y, w,
                 "In cloud mode, non-tainted tool output may be sent to your provider. Reading "
                 "protected files locks the session local.",
                 C_OVERLAY1);
    }

    y = heading(dc, x, y, "Options");
    card(dc, x, y, w, 3 * 56 + (g_nmodels ? 56 : 0));
    two_lines(dc, x + 16, y + 4, w - 160, "System Prompts & Limits",
              "Edit prompts, max output tokens, context limits, and temperature", C_OVERLAY1);
    button(dc, x + w - 16 - btn_w(dc, "Edit", 0), y + 13, "Edit", 0, ID_AI_INSTR, 0);
    y += 56;

    if (g_nmodels) {
        static const char *const k_ctx[5] = {"Auto", "4K", "8K", "16K", "32K"};
        int sw = 0, k, cur = -1, ctx = ai_cfg_int(&g_ai_cfg, "ctx", 0);
        for (k = 0; k < 5; k++) {
            sw += width(dc, g_font_bold, k_ctx[k]) + 34;

            if (ctx == k_ctx_vals[k]) {
                cur = k;
            }
        }
        line(dc, x, y, w);
        two_lines(dc, x + 16, y + 4, w - sw - 40, "Context Window",
                  "Token capacity for local models (Auto uses model default)", C_OVERLAY1);
        segments(dc, x + w - 8 - sw, y + 13, k_ctx, 5, cur, ID_AI_CTX);
        y += 56;
    }

    line(dc, x, y, w);
    two_lines(dc, x + 16, y + 4, w - 90, "Show Performance Stats",
              "Display tok/s, token counts, and context usage in Chat", C_OVERLAY1);
    toggle(dc, x + w - 56, y + 17, ai_cfg_int(&g_ai_cfg, "show_stats", 1), ID_AI_STATS, 0);
    y += 56;
    line(dc, x, y, w);
    two_lines(dc, x + 16, y + 4, w - 90, "Autostart Local Model",
              "Preload the local model at boot (keeps weights in memory)", C_OVERLAY1);
    toggle(dc, x + w - 56, y + 17, g_tb_cfg.petra_ai_autostart, ID_AI_BOOT, 0);
    return cfg_footer(dc, x, y + 56, w, AI_CFG_PATH);
}

static int page_privacy(HDC dc, int x, int y, int w)
{
    int i, n = g_sec_cfg.npaths;
    unsigned int nst = g_fn_ntfs_status ? (unsigned int)g_fn_ntfs_status() : 0u;
    int w_mounted = (nst & PETRA_NTFS_STATUS_MOUNTED) != 0;
    int w_always = (nst & PETRA_NTFS_STATUS_ALWAYS) != 0;
    int w_cand = (nst & PETRA_NTFS_STATUS_CANDIDATE) != 0;

    if (n < MAX_PRIV_PATHS) {
        button(dc, x + w - btn_w(dc, "Add Path", 1), y - 1, "Add Path", 1, ID_PRIV_ADD, 0);
    }

    y = title(dc, x, y, "Security");
    y = para(dc, x, y - 6, w,
             "Processes that read protected paths are tainted until exit: outbound network "
             "connections and cloud AI access are blocked.",
             C_SUBTEXT) +
        10;
    card(dc, x, y, w, 3 * 56 + n * ROW_H);
    {
        const char *sub =
            w_mounted ? (w_always ? "Mounted read-only automatically at startup (W:\\)"
                                  : "Mounted read-only for this session only (W:\\)")
                      : (w_always ? "Set to mount at startup (no NTFS drive currently mounted)"
                                  : (w_cand ? "Off by default - not mounted until you turn it on"
                                            : "Off by default - no NTFS drive detected"));

        if (w_always && !w_mounted) {
            int bw_off = btn_w(dc, "Turn off", 0);
            int bw_on = btn_w(dc, "Mount", 1);
            two_lines(dc, x + 16, y + 4, w - bw_off - bw_on - 44,
                      "Windows NTFS Drive (W:, read-only)", sub, C_OVERLAY1);
            button(dc, x + w - bw_off - 16, y + 13, "Turn off", 0, ID_PRIV_WIN_OFF, 0);
            button(dc, x + w - bw_off - bw_on - 24, y + 13, "Mount", 1, ID_PRIV_WIN_ON, 0);
        } else {
            const char *blbl = (w_mounted || w_always) ? "Turn off" : "Turn on";
            int bw = btn_w(dc, blbl, !(w_mounted || w_always));
            two_lines(dc, x + 16, y + 4, w - bw - 36, "Windows NTFS Drive (W:, read-only)", sub,
                      C_OVERLAY1);

            if (w_mounted || w_always) {
                button(dc, x + w - bw - 16, y + 13, blbl, 0, ID_PRIV_WIN_OFF, 0);
            } else {
                button(dc, x + w - bw - 16, y + 13, blbl, 1, ID_PRIV_WIN_ON, 0);
            }
        }

        y += 56;
        line(dc, x, y, w);
    }
    two_lines(dc, x + 16, y + 4, w - 90, "Protect Windows NVMe (W:\\)",
              "Disable to run networked apps (e.g. Brave) located on W:\\", C_OVERLAY1);
    toggle(dc, x + w - 56, y + 17, g_sec_cfg.protect_nvme, ID_PRIV_W, 0);
    y += 56;
    line(dc, x, y, w);
    two_lines(dc, x + 16, y + 4, w - 90, "Protect Private Directory (C:\\private)",
              "Taints processes reading C:\\private (blocks sockets & cloud AI)", C_OVERLAY1);
    toggle(dc, x + w - 56, y + 17, g_sec_cfg.protect_private, ID_PRIV_C, 0);
    y += 56;
    for (i = 0; i < n; i++, y += ROW_H) {
        int r = x + w - 20;
        line(dc, x, y, w);
        r = link_r(dc, r, y + 16, "Remove", ID_PRIV_REMOVE, i);
        r = link_r(dc, r, y + 16, "Edit", ID_PRIV_EDIT, i);
        two_lines(dc, x + 16, y, r - x - 24, g_sec_cfg.paths[i], "", C_TEXT);
    }
    y = heading(dc, x, y, "Sandboxing");
    card(dc, x, y, w, 56);
    two_lines(dc, x + 16, y + 4, w - 90, "Transactional Sandboxes (tx)",
              "Isolate sandboxed programs (tx run) until changes are committed", C_OVERLAY1);
    toggle(dc, x + w - 56, y + 17, g_sec_cfg.sandbox_tx, ID_PRIV_TX, 0);
    y += 70;
    button(dc, x, y, "Reset Defaults", 0, ID_PRIV_RESET, 0);
    y = para(dc, x, y + 40, w,
             "Tip: run 'privacy' in Terminal to list currently tainted processes.", C_OVERLAY1);
    return cfg_footer(dc, x, y, w, SYS_PRIV_CFG_PATH);
}

static int page_system(HDC dc, int x, int y, int w)
{
    char v[6][96], a[32], b[32];
    static const char *const k[6] = {"Version", "CPU",         "RAM",
                                     "Display", "Host / User", "Win32 Compat"};
    int i;
    y = title(dc, x, y, "System");
    sfmt(v[0], sizeof v[0], "PetraOS %s%s%s", g_petra_ver, g_petra_build[0] ? ", build " : "",
         g_petra_build);

    if (g_petra_date[0]) {
        scat(v[0], ", ", sizeof v[0]);
        scat(v[0], g_petra_date, sizeof v[0]);
    }

    sfmt(v[1], sizeof v[1], "%u logical thread%s", (unsigned)g_cpu_count, plural((int)g_cpu_count));
    fmt_bytes(g_ram_total > g_ram_avail ? g_ram_total - g_ram_avail : 0, a, sizeof a);
    fmt_bytes(g_ram_total, b, sizeof b);
    sfmt(v[2], sizeof v[2], "%s / %s (%u%%)", a, b, (unsigned)g_ram_load);
    sfmt(v[3], sizeof v[3], "%d x %d", g_scr_w, g_scr_h);
    sfmt(v[4], sizeof v[4], "%s / %s", g_comp_name, g_user_name);
    sfmt(v[5], sizeof v[5], "Windows %u.%u (Build %u)", (unsigned)g_os_major, (unsigned)g_os_minor,
         (unsigned)g_os_build);
    card(dc, x, y, w, 6 * 42);
    for (i = 0; i < 6; i++, y += 42) {
        if (i) {
            line(dc, x, y, w);
        }

        kv(dc, x, y, w, k[i], v[i]);
    }
    y = heading(dc, x, y, "Volumes");
    y = drives_card(dc, x, y, w, 1) + 14;
    i = button(dc, x, y, "Open Resource Monitor", 0, ID_MONITOR, 0);
    button(dc, x + i + 8, y, "Open Files", 0, ID_FILES, 0);
    return y + 30;
}

static int page_advanced(HDC dc, int x, int y, int w)
{
    static const char *const k_scope[2] = {"System", "User"};
    const EnvStore *st = cur_env_store();
    const char *cfg_path = g_env_scope ? "C:\\Home\\.petra\\env.cfg" : SYS_ENV_CFG_PATH;
    int i, bw;
    y = title(dc, x, y, "Environment");
    segments(dc, x, y, k_scope, 2, g_env_scope, ID_SCOPE);
    SelectObject(dc, g_font_sm);
    ui_draw_right(dc, x + w, y + 8, x + 200, cfg_path, C_OVERLAY1);
    y += 38;

    bw = btn_w(dc, "Add Directory", 0);

    if (st->npaths < MAX_PATH_ENTRIES) {
        button(dc, x + w - bw, y + 6, "Add Directory", 0, ID_PATH_ADD, 0);
    }

    y = heading(dc, x, y + 2, "PATH") + 4;
    card(dc, x, y, w, (st->npaths ? st->npaths : 1) * 42);

    if (!st->npaths) {
        text(dc, g_font, x + 16, y + (42 - g_char_h) / 2,
             g_env_scope ? "None (inherits System PATH)" : "None", C_OVERLAY1);
        y += 42;
    }

    for (i = 0; i < st->npaths; i++, y += 42) {
        int r = x + w - 20;

        if (i) {
            line(dc, x, y, w);
        }

        hot(x, y, x + w, y + 42, ID_PATH_ROW, i);

        if (over(x, y, x + w, y + 42)) {
            r = link_r(dc, r, y + 13, "Remove", ID_PATH_REMOVE, i);
            r = link_r(dc, r, y + 13, "Edit", ID_PATH_EDIT, i);

            if (i) {
                r = link_r(dc, r, y + 13, "Move up", ID_PATH_UP, i);
            }
        }

        text_fit(dc, g_font, x + 16, y + (42 - g_char_h) / 2, r - x - 24, st->paths[i], C_TEXT);
    }

    bw = btn_w(dc, "Add Variable", 0);

    if (st->nvars < MAX_ENV_VARS) {
        button(dc, x + w - bw, y + 8, "Add Variable", 0, ID_VAR_ADD, 0);
    }

    y = heading(dc, x, y + 4, "Environment Variables") + 4;
    card(dc, x, y, w, (st->nvars ? st->nvars : 1) * 42);

    if (!st->nvars) {
        text(dc, g_font, x + 16, y + (42 - g_char_h) / 2, "None", C_OVERLAY1);
        y += 42;
    }

    for (i = 0; i < st->nvars; i++, y += 42) {
        int r = x + w - 20;

        if (i) {
            line(dc, x, y, w);
        }

        hot(x, y, x + w, y + 42, ID_VAR_ROW, i);

        if (over(x, y, x + w, y + 42)) {
            r = link_r(dc, r, y + 13, "Remove", ID_VAR_REMOVE, i);
            r = link_r(dc, r, y + 13, "Edit", ID_VAR_EDIT, i);
        }

        text_fit(dc, g_font_bold, x + 16, y + (42 - g_char_h) / 2, 170, st->vars[i].key, C_TEXT);
        text_fit(dc, g_font, x + 196, y + (42 - g_char_h) / 2, r - x - 204, st->vars[i].val,
                 C_SUBTEXT);
    }

    y += 14;
    card(dc, x, y, w, 56);
    two_lines(dc, x + 16, y + 4, w - 160, "Config Directory",
              g_env_scope ? "C:\\Home\\.petra" : "C:\\PetraOS\\config", C_OVERLAY1);
    button(dc, x + w - 16 - btn_w(dc, "Show in Files", 0), y + 13, "Show in Files", 0,
           ID_CFG_FOLDER, 0);
    y += 70;
    button(dc, x, y, "Reset Scope", 0, ID_ENV_RESET, 0);
    return cfg_footer(dc, x, y + 30, w, cfg_path);
}

#include "settings_ai.inl"

#include "settings_updates.inl"

/* ----------------------------------------------------------- sidebar and search */

static const char *const k_page_name[PG_COUNT] = {
    "Home",     "Apps",    "Taskbar", "Display",       "Sound",
    "Wi-Fi",    "Network", "Devices", "Petra AI",      "Prompts",
    "Security", "System",  "Updates", "Compatibility", "Environment"};

static const struct {
    const char *label;
    int page;
} k_index[] = {{"CPU and RAM usage", PG_HOME},
               {"Running processes", PG_HOME},
               {"Add app to Applications menu", PG_APPS},
               {"Reorder apps", PG_APPS},
               {"Remove app from menu", PG_APPS},
               {"24-hour clock", PG_TASKBAR},
               {"Clock seconds", PG_TASKBAR},
               {"CPU and RAM widgets on taskbar", PG_TASKBAR},
               {"Screenshot and record buttons", PG_TASKBAR},
               {"Display resolution", PG_DISPLAY},
               {"Refresh rate (Hz)", PG_DISPLAY},
               {"GPU backend / monitor", PG_DISPLAY},
               {"Volume", PG_SOUND},
               {"Audio outputs (HDA, USB)", PG_SOUND},
               {"Mute", PG_SOUND},
               {"Wi-Fi networks and WPA2 connect", PG_WIFI},
               {"Wireless adapter (wlan0)", PG_WIFI},
               {"Hidden Wi-Fi network", PG_WIFI},
               {"IPv4 address and subnet mask", PG_NETWORK},
               {"Gateway, DNS, MAC address", PG_NETWORK},
               {"Network link (eth0, wlan0)", PG_NETWORK},
               {"PCI devices", PG_DEVICES},
               {"Drivers and hardware", PG_DEVICES},
               {"USB devices", PG_DEVICES},
               {"Local GGUF model", PG_AI},
               {"Cloud AI, API key, Custom HTTP endpoint", PG_AI},
               {"Enable or disable Petra AI", PG_AI},
               {"Start or stop local AI model", PG_AI},
               {"Agent tool permissions", PG_AI},
               {"Local context window", PG_AI},
               {"Chat performance stats", PG_AI},
               {"System prompts", PG_INSTR},
               {"Max output tokens", PG_INSTR},
               {"History context limit", PG_INSTR},
               {"Temperature", PG_INSTR},
               {"Max tool steps", PG_INSTR},
               {"Crash diagnostics", PG_COMPAT},
               {"Win32 DLL shims", PG_COMPAT},
               {"Protected paths", PG_PRIVACY},
               {"Windows NVMe (W:\\) protection", PG_PRIVACY},
               {"Network taint and privacy isolation", PG_PRIVACY},
               {"Transactional sandboxes (tx)", PG_PRIVACY},
               {"Volumes and disk space", PG_SYSTEM},
               {"PetraOS version and Win32 compat", PG_SYSTEM},
               {"Check for updates and rollback", PG_UPDATES},
               {"System updates (A/B slots)", PG_UPDATES},
               {"PATH directories", PG_ADVANCED},
               {"Environment variables", PG_ADVANCED},
               {"Config directories", PG_ADVANCED}};

static int search_hit(int i)
{
    char all[120];
    int a, k, n = mlen(g_search);
    sfmt(all, sizeof all, "%s %s", k_index[i].label, k_page_name[k_index[i].page]);
    for (a = 0; all[a]; a++) {
        for (k = 0; k < n && all[a + k] && ch_up(all[a + k]) == ch_up(g_search[k]); k++) {
        }

        if (k == n) {
            return 1;
        }
    }
    return 0;
}

static int page_results(HDC dc, int x, int y, int w)
{
    int i, n = 0, count = (int)(sizeof k_index / sizeof *k_index);
    y = title(dc, x, y, "Results");
    for (i = 0; i < count; i++) {
        n += search_hit(i);
    }

    if (!n) {
        return para(dc, x, y, w, "No setting matches that. Try a shorter word.", C_SUBTEXT);
    }

    card(dc, x, y, w, n * 42);
    for (i = 0, n = 0; i < count; i++) {
        if (!search_hit(i)) {
            continue;
        }

        if (over(x, y, x + w, y + 42)) {
            round_fill(dc, x + 5, y + 4, x + w - 5, y + 39, 7, C_SURFACE0);
        }

        if (n++) {
            line(dc, x, y, w);
        }

        text(dc, g_font, x + 16, y + (42 - g_char_h) / 2, k_index[i].label, C_TEXT);
        SelectObject(dc, g_font);
        ui_draw_right(dc, x + w - 16, y + (42 - g_char_h) / 2, x + 300,
                      k_page_name[k_index[i].page], C_OVERLAY1);
        hot(x, y, x + w, y + 42, ID_PAGE, k_index[i].page);
        y += 42;
    }
    return y;
}

static void icon(HDC dc, int page, int x, int y, COLORREF c, COLORREF bg)
{
    int i;
    switch (page) {
    case PG_HOME: /* House */
        for (i = 0; i < 7; i++) {
            fill_r(dc, x + 7 - i, y + 1 + i, x + 9 - i, y + 2 + i, c);
            fill_r(dc, x + 7 + i, y + 1 + i, x + 9 + i, y + 2 + i, c);
        }
        frame_r(dc, x + 3, y + 7, x + 13, y + 15, c);
        fill_r(dc, x + 4, y + 7, x + 12, y + 8, bg);
        break;
    case PG_APPS: /* 2x2 app grid */
        for (i = 0; i < 4; i++) {
            int gx = x + 2 + (i % 2) * 7;
            int gy = y + 2 + (i / 2) * 7;
            frame_r(dc, gx, gy, gx + 5, gy + 5, c);
        }
        break;
    case PG_TASKBAR: /* Window with bottom bar */
        frame_r(dc, x + 1, y + 3, x + 15, y + 14, c);
        fill_r(dc, x + 2, y + 10, x + 14, y + 11, c);
        break;
    case PG_DISPLAY: /* Monitor */
        frame_r(dc, x + 1, y + 2, x + 15, y + 11, c);
        fill_r(dc, x + 7, y + 11, x + 9, y + 13, c);
        fill_r(dc, x + 5, y + 13, x + 11, y + 14, c);
        break;
    case PG_SOUND: /* Speaker and sound waves */
        fill_r(dc, x + 2, y + 6, x + 5, y + 11, c);
        for (i = 0; i < 4; i++) {
            fill_r(dc, x + 5 + i, y + 5 - i, x + 6 + i, y + 12 + i, c);
        }
        fill_r(dc, x + 11, y + 6, x + 12, y + 11, c);
        fill_r(dc, x + 13, y + 4, x + 14, y + 13, c);
        break;
    case PG_WIFI: /* Wireless arcs + dot */
        fill_r(dc, x + 4, y + 3, x + 13, y + 4, c);
        fill_r(dc, x + 2, y + 4, x + 4, y + 5, c);
        fill_r(dc, x + 13, y + 4, x + 15, y + 5, c);
        fill_r(dc, x + 5, y + 7, x + 12, y + 8, c);
        fill_r(dc, x + 4, y + 8, x + 5, y + 9, c);
        fill_r(dc, x + 12, y + 8, x + 13, y + 9, c);
        fill_r(dc, x + 7, y + 11, x + 10, y + 14, c);
        break;
    case PG_NETWORK: /* Network tree */
        frame_r(dc, x + 6, y + 1, x + 11, y + 5, c);
        fill_r(dc, x + 8, y + 5, x + 9, y + 8, c);
        fill_r(dc, x + 3, y + 8, x + 14, y + 9, c);
        fill_r(dc, x + 3, y + 8, x + 4, y + 11, c);
        fill_r(dc, x + 13, y + 8, x + 14, y + 11, c);
        frame_r(dc, x + 1, y + 11, x + 6, y + 15, c);
        frame_r(dc, x + 11, y + 11, x + 16, y + 15, c);
        break;
    case PG_DEVICES: /* Microchip */
        frame_r(dc, x + 4, y + 4, x + 13, y + 13, c);
        for (i = 0; i < 2; i++) {
            int o = 6 + i * 4;
            fill_r(dc, x + o, y + 1, x + o + 1, y + 4, c);
            fill_r(dc, x + o, y + 13, x + o + 1, y + 16, c);
            fill_r(dc, x + 1, y + o, x + 4, y + o + 1, c);
            fill_r(dc, x + 13, y + o, x + 16, y + o + 1, c);
        }
        break;
    case PG_AI: /* Four-point sparkle */
        for (i = -7; i <= 7; i++) {
            int a = 7 - (i < 0 ? -i : i);
            int k = a * a / 14;
            fill_r(dc, x + 8 - k, y + 8 + i, x + 9 + k, y + 9 + i, c);
            fill_r(dc, x + 8 + i, y + 8 - k, x + 9 + i, y + 9 + k, c);
        }
        break;
    case PG_PRIVACY: /* Shield */
        fill_r(dc, x + 2, y + 2, x + 14, y + 3, c);
        fill_r(dc, x + 2, y + 2, x + 3, y + 9, c);
        fill_r(dc, x + 13, y + 2, x + 14, y + 9, c);
        for (i = 0; i < 6; i++) {
            fill_r(dc, x + 2 + i, y + 9 + i, x + 4 + i, y + 10 + i, c);
            fill_r(dc, x + 12 - i, y + 9 + i, x + 14 - i, y + 10 + i, c);
        }
        break;
    case PG_INSTR: /* Document */
        frame_r(dc, x + 2, y + 1, x + 14, y + 16, c);
        for (i = 0; i < 4; i++) {
            int right = x + (i == 3 ? 9 : 11);
            fill_r(dc, x + 5, y + 4 + i * 3, right, y + 5 + i * 3, c);
        }
        break;
    case PG_COMPAT: /* Overlapping layers */
        frame_r(dc, x + 1, y + 1, x + 10, y + 10, c);
        fill_r(dc, x + 6, y + 6, x + 16, y + 16, bg);
        frame_r(dc, x + 7, y + 7, x + 16, y + 16, c);
        break;
    case PG_SYSTEM: /* Info circle */
        round_r(dc, x + 1, y + 1, x + 16, y + 16, 8, bg, c);
        fill_r(dc, x + 8, y + 4, x + 9, y + 6, c);
        fill_r(dc, x + 8, y + 7, x + 9, y + 12, c);
        break;
    case PG_UPDATES: /* Download arrow to tray */
        fill_r(dc, x + 8, y + 2, x + 9, y + 11, c);
        for (i = 0; i < 4; i++) {
            fill_r(dc, x + 5 + i, y + 8 + i, x + 6 + i, y + 9 + i, c);
            fill_r(dc, x + 11 - i, y + 8 + i, x + 12 - i, y + 9 + i, c);
        }
        fill_r(dc, x + 2, y + 14, x + 15, y + 15, c);
        break;
    default: /* Code brackets (Environment) */
        for (i = 0; i < 4; i++) {
            fill_r(dc, x + 5 - i, y + 5 + i, x + 6 - i, y + 6 + i, c);
            fill_r(dc, x + 2 + i, y + 8 + i, x + 3 + i, y + 9 + i, c);
            fill_r(dc, x + 11 + i, y + 5 + i, x + 12 + i, y + 6 + i, c);
            fill_r(dc, x + 14 - i, y + 8 + i, x + 15 - i, y + 9 + i, c);
        }
        fill_r(dc, x + 8, y + 3, x + 9, y + 14, c);
        break;
    }
}

static void draw_sidebar(HDC dc)
{
    static const struct {
        const char *group;
        int page;
    } k_nav[] = {{NULL, PG_HOME},    {"Desktop", -1},    {NULL, PG_APPS},       {NULL, PG_TASKBAR},
                 {"Hardware", -1},   {NULL, PG_DISPLAY}, {NULL, PG_SOUND},      {NULL, PG_WIFI},
                 {NULL, PG_NETWORK}, {NULL, PG_DEVICES}, {"AI & Security", -1}, {NULL, PG_AI},
                 {NULL, PG_INSTR},   {NULL, PG_PRIVACY}, {"System", -1},        {NULL, PG_SYSTEM},
                 {NULL, PG_UPDATES}, {NULL, PG_COMPAT},  {NULL, PG_ADVANCED}};
    RECT r = {12, 14, SIDE_W - 12, 46};
    int i, y = 58, tight = g_ch < 660, rh = tight ? 29 : 34;
    fill_r(dc, 0, 0, SIDE_W, g_ch, C_MANTLE);
    fill_r(dc, SIDE_W, 0, SIDE_W + 1, g_ch, C_SURFACE0);
    hot(0, 0, SIDE_W, g_ch, ID_NONE, 0);
    ui_edit_draw(dc, g_font, g_char_h, &g_search_ed, &r, g_focus == &g_search_ed, "Find a setting",
                 g_focus == &g_search_ed ? C_MAUVE : 0);
    hot(r.left, r.top, r.right, r.bottom, ID_SEARCH, 0);
    for (i = 0; i < (int)(sizeof k_nav / sizeof *k_nav); i++) {
        int p = k_nav[i].page;
        int on;
        COLORREF bg;

        if (k_nav[i].group) {
            text(dc, g_font_sm, 22, y + (tight ? 3 : 8), k_nav[i].group, C_OVERLAY1);
            y += tight ? 20 : 27;
            continue;
        }

        on = (p == g_page && !g_search[0]);
        bg = on ? C_SURFACE1 : C_MANTLE;

        if (!on && over(10, y, SIDE_W - 10, y + rh - 2)) {
            bg = C_SURFACE0;
        }

        if (bg != C_MANTLE) {
            round_fill(dc, 10, y, SIDE_W - 10, y + rh - 2, 7, bg);
        }

        icon(dc, p, 20, y + (rh - 18) / 2, on ? C_MAUVE : C_SUBTEXT, bg);
        text(dc, on ? g_font_bold : g_font, 46, y + (rh - 2 - g_char_h) / 2, k_page_name[p],
             on ? C_TEXT : C_SUBTEXT);
        hot(10, y, SIDE_W - 10, y + rh, ID_PAGE, p);
        y += rh;
    }
}

/* ----------------------------------------------------------- dialogs */

static int dialog_begin(HDC dc, int w, int h, const char *ttl, int *px)
{
    int x = (g_cw - w) / 2, y = (g_ch - h) / 2;

    if (y < 4) {
        y = 4;
    }

    round_fill(dc, x + 6, y + 8, x + w + 6, y + h + 8, 11, C_CRUST);
    round_r(dc, x, y, x + w, y + h, 11, C_MANTLE, C_SURFACE2);
    text(dc, g_font_bold, x + 22, y + 19, ttl, C_TEXT);
    *px = x + 22;
    return y + 50;
}

static int dialog_field(HDC dc, int x, int y, int w, const char *label, UiEdit *e, const char *hint,
                        int focus, int id, int arg)
{
    RECT r = {x, y + 21, x + w, y + 53};
    text(dc, g_font, x, y, label, C_SUBTEXT);
    ui_edit_draw(dc, g_font, g_char_h, e, &r, focus, hint, focus ? C_MAUVE : 0);
    hot(r.left, r.top, r.right, r.bottom, id, arg);
    return y + 66;
}

static void dialog_buttons(HDC dc, int right, int y, const char *ok, int id_ok, const char *no,
                           int id_no)
{
    int w = btn_w(dc, ok, 1);
    button(dc, right - w, y, ok, 1, id_ok, 0);
    button(dc, right - w - 8 - btn_w(dc, no, 0), y, no, 0, id_no, 0);
}

static void draw_app_dialog(HDC dc)
{
    int x, w = 480, bw = btn_w(dc, "Browse...", 0),
           y = dialog_begin(dc, w + 44, 324, g_dlg_edit_idx >= 0 ? "Edit App" : "Add App", &x);
    int y1;
    y = dialog_field(dc, x, y, w, "Display Name", &g_dlg_fields[0], "Brave Browser",
                     g_dlg_focus == 0, ID_DLG_FIELD, 0);
    y1 = y;
    y = dialog_field(dc, x, y, w - bw - 8, "Executable / Script Path", &g_dlg_fields[1],
                     "C:\\Apps\\app.exe", g_dlg_focus == 1, ID_DLG_FIELD, 1);
    button(dc, x + w - bw, y1 + 22, "Browse...", 0, ID_DLG_BROWSE, 0);
    y = dialog_field(dc, x, y, w, "Arguments (optional)", &g_dlg_fields[2], "--fullscreen",
                     g_dlg_focus == 2, ID_DLG_FIELD, 2);

    if (g_dlg_err[0]) {
        text_fit(dc, g_font_sm, x, y - 4, w, g_dlg_err, C_RED);
    } else if (g_dlg_path_missing) {
        text_fit(dc, g_font_sm, x, y - 4, w, "File not found at this path.", C_YELLOW);
    }

    dialog_buttons(dc, x + w, y + 20, "Save", ID_DLG_SAVE, "Cancel", ID_DLG_CANCEL);
}

typedef struct EnvDlgDesc {
    const char *add_title;
    const char *edit_title;
    const char *f0_label;
    const char *f0_hint;
    int has_second_field;
} EnvDlgDesc;

static const EnvDlgDesc k_edlg_desc[EDLG_KIND_COUNT] = {
    {"Add PATH Directory", "Edit PATH Directory", "Directory Path", "C:\\Apps\\Tools", 0},
    {"Add Environment Variable", "Edit Environment Variable", "Name", "EDITOR", 1},
    {"Add Protected Path", "Edit Protected Path", "Path Prefix", "W:\\Users\\Name\\Documents", 0}};

static void draw_env_dialog(HDC dc)
{
    const EnvDlgDesc *d = &k_edlg_desc[g_edlg_kind];
    const char *ttl = g_edlg_edit_idx >= 0 ? d->edit_title : d->add_title;
    int x, w = 440;
    int y = dialog_begin(dc, w + 44, d->has_second_field ? 258 : 192, ttl, &x);
    y = dialog_field(dc, x, y, w, d->f0_label, &g_edlg_fields[0], d->f0_hint, g_edlg_focus == 0,
                     ID_EDLG_FIELD, 0);

    if (d->has_second_field) {
        y = dialog_field(dc, x, y, w, "Value", &g_edlg_fields[1], "C:\\PetraOS\\system\\edit.exe",
                         g_edlg_focus == 1, ID_EDLG_FIELD, 1);
    }

    if (g_edlg_err[0]) {
        text_fit(dc, g_font_sm, x, y - 4, w, g_edlg_err, C_RED);
    }

    dialog_buttons(dc, x + w, y + 20, "Save", ID_EDLG_SAVE, "Cancel", ID_EDLG_CANCEL);
}

static void draw_keep_dialog(HDC dc)
{
    char t[96];
    int x, w = 380, y = dialog_begin(dc, w + 44, 160, "Keep display mode?", &x);
    sfmt(t, sizeof t, "%u x %u, %u Hz", g_disp.cur_w, g_disp.cur_h, g_disp.cur_hz);
    text(dc, g_font, x, y, t, C_TEXT);
    sfmt(t, sizeof t, "Reverts in %d second%s.", g_disp_confirm_sec, plural(g_disp_confirm_sec));
    text(dc, g_font, x, y + 22, t, C_SUBTEXT);
    dialog_buttons(dc, x + w, y + 60, "Keep", ID_DISP_KEEP, "Revert", ID_DISP_REVERT);
}

static void draw_wifi_dialog(HDC dc)
{
    char ttl[64];
    int x, w = 420;
    int h = g_wdlg_hidden ? 276 : 216;
    int y;

    if (g_wdlg_hidden) {
        scpy(ttl, "Connect to Network", sizeof ttl);
    } else {
        sfmt(ttl, sizeof ttl, "Connect to %s", g_wdlg_ssid);
    }

    y = dialog_begin(dc, w + 44, h, ttl, &x);

    if (g_wdlg_hidden) {
        y = dialog_field(dc, x, y, w, "Network Name (SSID)", &g_wdlg_ed[0], "MyWiFi",
                         g_wdlg_focus == 0, ID_WDLG_FIELD, 0);
    }

    y = dialog_field(dc, x, y, w, g_wdlg_hidden ? "Password (blank for Open)" : "WPA2 Password",
                     &g_wdlg_ed[1], "Enter Wi-Fi password", g_wdlg_focus == 1, ID_WDLG_FIELD, 1);
    text(dc, g_font, x, y + 2, "Save network for automatic reconnect", C_SUBTEXT);
    toggle(dc, x + w - 40, y, g_wdlg_save, ID_WDLG_SAVE, 0);
    y += 32;

    if (g_wdlg_err[0]) {
        text_fit(dc, g_font_sm, x, y - 4, w, g_wdlg_err, C_RED);
    }

    dialog_buttons(dc, x + w, y + 14, "Connect", ID_WDLG_CONNECT, "Cancel", ID_WDLG_CANCEL);
}

static int dialog_open(void)
{
    return g_dlg_open || g_edlg_open || g_sdlg_open || g_wdlg_open || g_disp_confirm_open;
}

/* ----------------------------------------------------------- the window */

static void draw_window(HDC dc)
{
    static int (*const k_pages[PG_COUNT])(HDC, int, int, int) = {
        page_home,    page_apps,    page_taskbar, page_display, page_sound,
        page_wifi,    page_network, page_devices, page_ai,      page_instr,
        page_privacy, page_system,  page_updates, page_compat,  page_advanced};
    int x = SIDE_W + 36, w = g_cw - x - 36, max, pass, y;

    if (w > PAGE_MAX) {
        x += (w - PAGE_MAX) / 2;
        w = PAGE_MAX;
    }

    if (w < 300) {
        w = 300;
    }

    g_draw_mx = dialog_open() || g_res_open || g_mx < SIDE_W ? -1 : g_mx;
    g_draw_my = g_my;
    for (pass = 0; pass < 2;
         pass++) { /* again when the page got shorter than the scroll position */
        g_nhot = 0;
        fill_r(dc, 0, 0, g_cw, g_ch, C_BASE);
        y = g_search[0] ? page_results(dc, x, 26 - g_pscroll, w)
                        : k_pages[g_page](dc, x, 26 - g_pscroll, w);
        g_page_h = y + g_pscroll + 28;

        max = g_page_h > g_ch ? g_page_h - g_ch : 0;
        if (g_pscroll <= max) {
            break;
        }

        g_pscroll = max;
    }

    if (max) {
        RECT tr = {g_cw - 12, 4, g_cw - 2, g_ch - 4};
        ui_draw_scrollbar(dc, &tr, g_page_h, g_ch, g_pscroll, g_psb_drag, &g_psb);
    } else {
        memset(&g_psb, 0, sizeof g_psb);
    }

    g_draw_mx = dialog_open() || g_res_open ? -1 : g_mx;
    draw_sidebar(dc);

    if (g_status[0] &&
        (g_status_col == C_RED || g_status_col == C_YELLOW)) { /* only what went wrong */
        int tw = width(dc, g_font, g_status) + 32, cx = SIDE_W + (g_cw - SIDE_W) / 2;
        if (tw > g_cw - SIDE_W - 24) {
            tw = g_cw - SIDE_W - 24;
        }

        round_r(dc, cx - tw / 2, g_ch - 52, cx + tw / 2, g_ch - 16, 9, C_CRUST, g_status_col);
        text_fit(dc, g_font, cx - tw / 2 + 16, g_ch - 52 + (36 - g_char_h) / 2, tw - 30, g_status,
                 g_status_col);
    }

    g_draw_mx = g_mx;

    if (g_res_open) {
        g_nhot = 0;
        draw_res_list(dc);
    }

    if (dialog_open()) {
        g_nhot = 0;

        if (g_disp_confirm_open) {
            draw_keep_dialog(dc);
        } else if (g_dlg_open) {
            draw_app_dialog(dc);
        } else if (g_sdlg_open) {
            draw_shim_dialog(dc);
        } else if (g_wdlg_open) {
            draw_wifi_dialog(dc);
        } else {
            draw_env_dialog(dc);
        }
    }
}

/* ----------------------------------------------------------- actions */

static void focus_on(UiEdit *e);

static void open_page(int p)
{
    focus_on(NULL);
    instr_save();
    g_page = p;
    g_pscroll = 0;
    g_res_open = 0;
    g_sel = -1;
    g_focus = NULL;
    g_key_open = 0;
    ui_edit_set(&g_search_ed, "", 0);
    KillTimer(g_hwnd, 1);
    switch (p) {
    case PG_HOME:
        refresh_system_info();
        refresh_audio_state();
        refresh_network();
        sample_home();
        ai_do(AIW_STATUS);
        break;
    case PG_APPS: refresh_missing_flags(); break;
    case PG_TASKBAR:
        load_taskbar_config();
        refresh_system_info();
        sample_home();
        break;
    case PG_DISPLAY: refresh_display_state(1); break;
    case PG_SOUND: refresh_audio_state(); break;
    case PG_WIFI: refresh_wifi_state(); break;
    case PG_NETWORK: refresh_network(); break;
    case PG_DEVICES: refresh_devices(); break;
    case PG_AI:
        g_ai_note[0] = 0;
        load_taskbar_config();
        load_ai();
        ai_do(AIW_STATUS);
        break;
    case PG_INSTR:
        load_ai();
        instr_load(g_in_tab);
        break;
    case PG_COMPAT: load_compat(); break;
    case PG_PRIVACY: load_sec_config(); break;
    case PG_SYSTEM: refresh_system_info(); break;
    case PG_UPDATES:
        refresh_system_info();
        upd_refresh_info();
        break;
    case PG_ADVANCED: load_env_configs(); break;
    }

    if (p == PG_HOME || p == PG_TASKBAR || p == PG_SOUND || p == PG_WIFI || p == PG_NETWORK ||
        p == PG_DEVICES || p == PG_AI || p == PG_SYSTEM || p == PG_COMPAT) {
        SetTimer(g_hwnd, 1, p == PG_TASKBAR ? 1000 : 2000, NULL);
    }
}

static void on_tick(void)
{
    if (dialog_open() || g_search[0]) {
        return;
    }

    switch (g_page) {
    case PG_HOME:
        refresh_system_info();
        refresh_network();
        sample_home();
        ai_do(AIW_STATUS);

        if (!g_snd_drag) {
            refresh_audio_state();
        }

        break;
    case PG_TASKBAR:
        refresh_system_info();
        sample_home();
        break;
    case PG_SOUND:
        if (!g_snd_drag) {
            refresh_audio_state();
        }

        break;
    case PG_WIFI: refresh_wifi_state(); break;
    case PG_NETWORK: refresh_network(); break;
    case PG_DEVICES: refresh_devices(); break;
    case PG_AI: ai_do(AIW_STATUS); break;
    case PG_SYSTEM: refresh_system_info(); break;
    case PG_COMPAT: load_compat(); break;
    }
    inv_all();
}

static void move_app(int from, int to)
{
    AppEntry t;

    if (from < 0 || to < 0 || from >= g_napps || to >= g_napps) {
        return;
    }

    t = g_apps[from];
    for (; from < to; from++) {
        g_apps[from] = g_apps[from + 1];
    }
    for (; from > to; from--) {
        g_apps[from] = g_apps[from - 1];
    }
    g_apps[to] = t;
}

static void browse_for_model(void)
{
    static char file[260];
    OPENFILENAMEA ofn;
    memset(&ofn, 0, sizeof ofn);
    file[0] = 0;
    ofn.lStructSize = sizeof ofn;
    ofn.hwndOwner = g_hwnd;
    ofn.lpstrFilter = "AI models (*.gguf)\0*.gguf\0\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = (DWORD)sizeof file;
    ofn.lpstrTitle = "Choose a model";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;

    if (GetOpenFileNameA(&ofn) && file[0]) {
        set_ai("local_model", file);
    }
}

/* Leaving a text box saves it; the search box has nothing to save. */
static void focus_on(UiEdit *e)
{
    UiEdit *prev = g_focus;
    if (prev == e) {
        if (e) {
            g_memo_on = 0;
        }

        return;
    }

    if (prev == &g_key_ed) {
        g_key_open = 0;
        memset(g_ai_key, 0, sizeof g_ai_key);
        ui_edit_init(&g_key_ed, g_ai_key, (int)sizeof g_ai_key, "");
    } else if (prev == &g_name_ed) {
        char old[80];
        ai_cfg_get(&g_ai_cfg, "model", old, sizeof old);

        if (sicmp(old, g_ai_name)) {
            set_ai("model", g_ai_name);
        }
    } else if (prev == &g_ep_ed) {
        char old[260];
        ai_cfg_get(&g_ai_cfg, "endpoint", old, sizeof old);

        if (sicmp(old, g_ai_ep)) {
            set_ai("endpoint", g_ai_ep);
        }
    } else if (prev) {
        instr_leave(prev);
    }

    if (e) {
        g_memo_on = 0;
    }

    g_focus = e;
}

static void save_key(void)
{
    char k[260];
    trim_copy(k, (int)sizeof k, g_ai_key, mlen(g_ai_key));

    if (k[0]) {
        set_ai("api_key", k);
    }

    memset(k, 0, sizeof k);
    ui_edit_init(&g_key_ed, g_ai_key, (int)sizeof g_ai_key, "");
    memset(g_ai_key, 0, sizeof g_ai_key);
    g_key_open = 0;
    g_ai_note[0] = 0;
}

static int is_inline_edit_zone(int id)
{
    return id == ID_SEARCH || id == ID_AI_KEY_EDIT || id == ID_AI_NAME || id == ID_AI_ENDPOINT ||
           id == ID_IN_NUM;
}

static int is_edit_zone(int id)
{
    return is_inline_edit_zone(id) || id == ID_CO_FIELD || id == ID_DLG_FIELD ||
           id == ID_EDLG_FIELD || id == ID_WDLG_FIELD;
}

static void act(int id, int arg)
{
    EnvStore *st = cur_env_store();
    int i;

    if (!is_inline_edit_zone(id) && id != ID_AI_KEY_SAVE) {
        focus_on(NULL);
    }

    if (id != ID_IN_TEXT) {
        g_memo_on = 0;
    }

    if (id >= ID_AI_ALLOW_BASE && id < ID_AI_ALLOW_BASE + AIP_COUNT) {
        static const char *const k_perm_vals[3] = {"off", "ask", "yes"};
        char key[32];
        sfmt(key, sizeof key, "allow.%s", k_ai_permissions[id - ID_AI_ALLOW_BASE].id);
        set_ai(key, k_perm_vals[arg]);
        inv_all();
        return;
    }

    switch (id) {
    case ID_AI_CTX:
        if (arg > 0 && arg < (int)(sizeof k_ctx_vals / sizeof *k_ctx_vals)) {
            char v[12];
            sfmt(v, sizeof v, "%d", k_ctx_vals[arg]);
            set_ai("ctx", v);
        } else {
            set_ai("ctx", "");
        }

        break;
    case ID_AI_STATS:
        set_ai("show_stats", ai_cfg_int(&g_ai_cfg, "show_stats", 1) ? "0" : "");
        break;
    case ID_AI_INSTR: open_page(PG_INSTR); break;
    case ID_IN_TAB:
        instr_save();
        instr_load(arg);
        break;
    case ID_IN_TEXT: g_memo_on = 1; break;
    case ID_IN_SAVE: instr_save(); break;
    case ID_IN_RESET: instr_reset(); break;
    case ID_IN_NUM: focus_on(&g_in_ed[arg]); break;
    case ID_CO_FIX: open_shim_dialog(g_prob[arg].dll, g_prob[arg].fn, "0", 0); break;
    case ID_CO_ASK: ask_petra(arg); break;
    case ID_CO_RUN: launch_exe_path(g_prob[arg].path, "", g_prob[arg].exe); break;
    case ID_CO_ADD: open_shim_dialog("", "", "0", 0); break;
    case ID_CO_EDIT: open_shim_dialog(g_shim[arg].dll, g_shim[arg].fn, g_shim[arg].ret, 1); break;
    case ID_CO_REMOVE:
        run_shimfix("--remove --dll %s --fn %s", g_shim[arg].dll, g_shim[arg].fn, "");
        break;
    case ID_CO_SRC:
        launch_exe_path("C:\\PetraOS\\system\\edit.exe", g_shim[arg].src, "Edit");
        break;
    case ID_CO_PICK:
        if (arg >= 0 && arg < (int)(sizeof k_shim_preset_val / sizeof *k_shim_preset_val)) {
            ui_edit_set(&g_sdlg_ed[2], k_shim_preset_val[arg], 0);
        }

        break;
    case ID_CO_AI: commit_shim_dialog(1); break;
    case ID_CO_SAVE: commit_shim_dialog(0); break;
    case ID_CO_CANCEL: g_sdlg_open = 0; break;
    case ID_CO_FIELD: g_sdlg_focus = arg; break;
    case ID_PAGE: open_page(arg); break;
    case ID_SEARCH: focus_on(&g_search_ed); break;
    case ID_MUTE:
        if (!g_fn_aud_ctl || !g_aud_ok) {
            break;
        }

        g_fn_aud_ctl(PETRA_AUDIO_CMD_MUTE, g_aud.master_mute ? 0u : 1u, 0);
        refresh_audio_state();
        save_audio_config();
        break;
    case ID_TEST_SOUND:
        if (g_fn_aud_ctl) {
            g_fn_aud_ctl(PETRA_AUDIO_CMD_BEEP, 523u, 260u);
        }

        break;
    case ID_OUT:
        if (!g_fn_aud_ctl || g_aud.devs[arg].active) {
            break;
        }

        g_fn_aud_ctl(PETRA_AUDIO_CMD_SELECT, (unsigned int)g_aud.devs[arg].id, 0);
        refresh_audio_state();
        save_audio_config();
        break;

    case ID_WIFI_SCAN: wifi_start_op(WIFIW_SCAN, NULL, NULL, 0); break;
    case ID_WIFI_DISCONNECT: wifi_start_op(WIFIW_DISCONNECT, NULL, NULL, 0); break;
    case ID_WIFI_CONNECT:
        if (arg >= 0 && arg < (int)g_wifi.nscans && arg < PETRA_WIFI_MAX_SCANS) {
            const PetraWifiScanAbi *s = &g_wifi.scans[arg];
            if (!s->ssid[0]) {
                open_wifi_dialog("", 1);
            } else if (s->sec == WIFI_SEC_OPEN) {
                wifi_start_op(WIFIW_CONNECT, s->ssid, "", 1);
            } else {
                open_wifi_dialog(s->ssid, 0);
            }
        }

        break;
    case ID_WIFI_OTHER: open_wifi_dialog("", 1); break;
    case ID_WDLG_FIELD: g_wdlg_focus = arg; break;
    case ID_WDLG_SAVE: g_wdlg_save = !g_wdlg_save; break;
    case ID_WDLG_CONNECT: commit_wifi_dialog(); break;
    case ID_WDLG_CANCEL: close_wifi_dialog(); break;

    case ID_APP_ROW: g_sel = arg; break;
    case ID_APP_ADD:
        if (g_napps < MAX_APPS) {
            open_app_dialog(-1);
        } else {
            set_status("The menu is full (64 apps)", C_YELLOW);
        }

        break;
    case ID_APP_SWITCH:
        g_apps[arg].enabled = !g_apps[arg].enabled;
        save_apps_config();
        break;
    case ID_APP_OPEN: launch_exe_path(g_apps[arg].path, g_apps[arg].args, g_apps[arg].label); break;
    case ID_APP_EDIT:
        open_app_dialog(arg);

        if (g_apps[arg].missing) {
            g_dlg_focus = 1;
        }

        break;
    case ID_APP_REMOVE:
        for (i = arg; i + 1 < g_napps; i++) {
            g_apps[i] = g_apps[i + 1];
        }
        g_napps--;

        if (g_sel >= g_napps) {
            g_sel = g_napps - 1;
        }

        save_apps_config();
        break;
    case ID_APP_RESET:
        if (MessageBoxA(g_hwnd,
                        "Reset the Applications menu to default system apps? Custom entries will "
                        "be removed from apps.cfg; executables on disk are not deleted.",
                        "Settings", MB_YESNO | MB_ICONQUESTION) != IDYES) {
            break;
        }

        seed_default_apps();
        save_apps_config();
        break;

    case ID_TB_SWITCH:
        *k_tb[arg].val = !*k_tb[arg].val;
        save_taskbar_config();
        break;
    case ID_TB_RESET: {
        int ai = g_tb_cfg.petra_ai, boot = g_tb_cfg.petra_ai_autostart; /* not of this page */
        tb_cfg_reset_defaults(&g_tb_cfg);
        g_tb_cfg.petra_ai = ai;
        g_tb_cfg.petra_ai_autostart = boot;
        save_taskbar_config();
        break;
    }
    case ID_RES_LIST: g_res_open = 1; break;
    case ID_RES_PICK:
        g_res_open = 0;
        disp_apply_mode(g_disp.res[arg].width, g_disp.res[arg].height, g_disp.cur_hz);
        break;
    case ID_HZ: disp_apply_mode(g_disp.cur_w, g_disp.cur_h, g_disp.rates[arg]); break;
    case ID_DISP_REVERT: disp_revert_now(); break;
    case ID_DISP_KEEP:
        KillTimer(g_hwnd, 2);
        g_disp_confirm_open = 0;
        g_disp_confirm_sec = 0;

        if (g_fn_disp_set && g_disp_ok &&
            !g_fn_disp_set(g_disp.cur_w, g_disp.cur_h, g_disp.cur_hz | PETRA_DISP_HZ_CONFIRM)) {
            disp_revert_now();
            break;
        }

        refresh_display_state(1);

        if (g_disp_ok) {
            save_display_config(g_disp.cur_w, g_disp.cur_h, g_disp.cur_hz);
        }

        break;
    case ID_DEV_ALL: g_dev_all = !g_dev_all; break;

    case ID_AI_SWITCH: {
        int en = !(g_tb_cfg.petra_ai && ai_cfg_int(&g_ai_cfg, "enabled", 1));
        g_tb_cfg.petra_ai = en;
        save_taskbar_config(); /* the menu and Super+Space */
        set_ai("enabled", en ? "" : "0");

        if (!en) {
            ai_do(AIW_STOP);
        }

        break;
    }
    case ID_AI_START:
        scpy(g_ai_state, "loading", sizeof g_ai_state);
        ai_do(AIW_START);
        break;
    case ID_AI_STOP: ai_do(AIW_STOP); break;
    case ID_AI_CHAT: launch_exe_path("C:\\PetraOS\\system\\chat.exe", "", "Petra AI"); break;
    case ID_AI_MODEL: set_ai("local_model", g_models[arg].path); break;
    case ID_AI_BROWSE: browse_for_model(); break;
    case ID_AI_MODE: {
        static const char *const k[3] = {"local", "ask", "cloud"};

        if (arg && (!g_ai_prov[0] || !sicmp(g_ai_prov, "local"))) {
            set_ai("provider", "anthropic");
        }

        set_ai("local_only", ""); /* the older form of this setting */
        set_ai("mode", k[arg]);
        break;
    }
    case ID_AI_PROVIDER:
        if (!sicmp(g_ai_prov, k_providers[arg].id)) {
            break;
        }

        set_ai("provider",
               k_providers[arg].id); /* clear provider-specific credentials and endpoint */
        set_ai("api_key", "");
        set_ai("model", "");
        set_ai("endpoint", "");
        set_ai("insecure", "");
        g_ai_note[0] = 0;
        break;
    case ID_AI_KEY:
        g_key_open = 1;
        ui_edit_init(&g_key_ed, g_ai_key, (int)sizeof g_ai_key, "");
        focus_on(&g_key_ed);
        break;
    case ID_AI_KEY_EDIT: focus_on(&g_key_ed); break;
    case ID_AI_KEY_SAVE:
        save_key();
        focus_on(NULL);
        break;
    case ID_AI_KEY_CLEAR:
        set_ai("api_key", "");
        g_key_open = 0;
        g_ai_note[0] = 0;
        break;
    case ID_AI_NAME: focus_on(&g_name_ed); break;
    case ID_AI_ENDPOINT: focus_on(&g_ep_ed); break;
    case ID_AI_INSECURE: set_ai("insecure", ai_cfg_int(&g_ai_cfg, "insecure", 0) ? "" : "1"); break;
    case ID_AI_TEST:
        if (g_ai_testing) {
            break;
        }

        g_ai_testing = 1;
        g_ai_note[0] = 0;
        ai_do(AIW_TEST);
        break;
    case ID_AI_BOOT:
        g_tb_cfg.petra_ai_autostart = !g_tb_cfg.petra_ai_autostart;
        save_taskbar_config();
        break;

    case ID_PRIV_W:
        g_sec_cfg.protect_nvme = !g_sec_cfg.protect_nvme;
        save_sec_config();
        break;
    case ID_PRIV_C:
        g_sec_cfg.protect_private = !g_sec_cfg.protect_private;
        save_sec_config();
        break;
    case ID_PRIV_TX:
        g_sec_cfg.sandbox_tx = !g_sec_cfg.sandbox_tx;
        save_sec_config();
        break;
    case ID_PRIV_WIN_ON:
        if (g_fn_ntfs_prompt) {
            ULONGLONG r = g_fn_ntfs_prompt();
            refresh_system_info();

            if (r == PETRA_NTFS_PROMPT_MOUNTED) {
                set_status("Windows NTFS drive (W:) mounted read-only", C_GREEN);
            } else if (r == PETRA_NTFS_PROMPT_SAVE_FAILED) {
                set_status("Mounted for this session (could not save Always setting)", C_YELLOW);
            } else if (r == PETRA_NTFS_PROMPT_NOT_FOUND) {
                set_status("No NTFS (Windows) drive found", C_YELLOW);
            } else if (r == PETRA_NTFS_PROMPT_DENIED) {
                set_status("Use the mouse or keyboard directly to turn on Windows drive", C_YELLOW);
            }
        }

        break;
    case ID_PRIV_WIN_OFF:
        if (g_fn_ntfs_disable) {
            ULONGLONG r = g_fn_ntfs_disable();
            refresh_system_info();

            if (r == PETRA_NTFS_DISABLE_OFF) {
                set_status("Windows NTFS drive (W:) turned off and unmounted", C_GREEN);
            } else if (r == PETRA_NTFS_DISABLE_BUSY) {
                set_status("Saved off - close programs using W: or restart to unmount", C_YELLOW);
            } else if (r == PETRA_NTFS_DISABLE_SAVE_FAILED) {
                set_status("Could not update startup consent (ntfs.cfg)", C_RED);
            }
        }

        break;
    case ID_PRIV_ADD: open_env_dialog(EDLG_PRIV_PATH, -1); break;
    case ID_PRIV_EDIT: open_env_dialog(EDLG_PRIV_PATH, arg); break;
    case ID_PRIV_REMOVE:
        for (i = arg; i + 1 < g_sec_cfg.npaths; i++) {
            scpy(g_sec_cfg.paths[i], g_sec_cfg.paths[i + 1], (int)sizeof g_sec_cfg.paths[0]);
        }
        g_sec_cfg.npaths--;
        save_sec_config();
        break;
    case ID_PRIV_RESET:
        if (g_sec_cfg.npaths && MessageBoxA(g_hwnd,
                                            "Reset Security to defaults (W:\\ and C:\\private) and "
                                            "remove custom protected paths?",
                                            "Settings", MB_YESNO | MB_ICONWARNING) != IDYES) {
            break;
        }

        sec_cfg_reset_defaults(&g_sec_cfg);
        save_sec_config();

        if (g_fn_ntfs_disable) {
            ULONGLONG r = g_fn_ntfs_disable();
            refresh_system_info();

            if (r == PETRA_NTFS_DISABLE_BUSY) {
                set_status("Defaults saved - close programs using W: or restart to unmount",
                           C_YELLOW);
            } else if (r == PETRA_NTFS_DISABLE_SAVE_FAILED) {
                set_status("Could not update NTFS startup consent (ntfs.cfg)", C_RED);
            }
        }

        break;

    case ID_MONITOR:
        launch_exe_path("C:\\PetraOS\\system\\monitor.exe", "", "Resource Monitor");
        break;
    case ID_FILES: launch_exe_path("C:\\PetraOS\\system\\files.exe", "", "Files"); break;
    case ID_CFG_FOLDER:
        launch_exe_path("C:\\PetraOS\\system\\files.exe",
                        g_env_scope ? "C:\\Home\\.petra" : "C:\\PetraOS\\config", "Files");
        break;
    case ID_SCOPE: g_env_scope = arg; break;
    case ID_PATH_ADD: open_env_dialog(EDLG_PATH, -1); break;
    case ID_PATH_EDIT: open_env_dialog(EDLG_PATH, arg); break;
    case ID_PATH_UP: {
        char t[260];
        scpy(t, st->paths[arg - 1], (int)sizeof t);
        scpy(st->paths[arg - 1], st->paths[arg], (int)sizeof st->paths[0]);
        scpy(st->paths[arg], t, (int)sizeof st->paths[0]);
        save_env_config(g_env_scope);
        break;
    }
    case ID_PATH_REMOVE:
        for (i = arg; i + 1 < st->npaths; i++) {
            scpy(st->paths[i], st->paths[i + 1], (int)sizeof st->paths[0]);
        }
        st->npaths--;
        save_env_config(g_env_scope);
        break;
    case ID_VAR_ADD: open_env_dialog(EDLG_VAR, -1); break;
    case ID_VAR_EDIT: open_env_dialog(EDLG_VAR, arg); break;
    case ID_VAR_REMOVE:
        for (i = arg; i + 1 < st->nvars; i++) {
            st->vars[i] = st->vars[i + 1];
        }
        st->nvars--;
        save_env_config(g_env_scope);
        break;
    case ID_ENV_RESET:
        if (MessageBoxA(g_hwnd,
                        g_env_scope ? "Clear all User PATH entries and environment variables in "
                                      "C:\\Home\\.petra\\env.cfg?"
                                    : "Reset System PATH to defaults and clear all System "
                                      "environment variables in C:\\PetraOS\\config\\env.cfg?",
                        "Settings", MB_YESNO | MB_ICONWARNING) != IDYES) {
            break;
        }

        if (g_env_scope) {
            memset(&g_env_usr, 0, sizeof g_env_usr);
        } else {
            env_seed_sys_defaults(&g_env_sys);
        }

        save_env_config(g_env_scope);
        break;

    case ID_DLG_BROWSE: browse_for_program(); break;
    case ID_DLG_SAVE: commit_app_dialog(); break;
    case ID_DLG_CANCEL: g_dlg_open = 0; break;
    case ID_DLG_FIELD: g_dlg_focus = arg; break;
    case ID_EDLG_SAVE: commit_env_dialog(); break;
    case ID_EDLG_CANCEL: g_edlg_open = 0; break;
    case ID_EDLG_FIELD: g_edlg_focus = arg; break;
    default: upd_act(id); break;
    }
    inv_all();
}

/* The text box that has the keyboard, or NULL. */
static UiEdit *cur_edit(void)
{
    if (g_disp_confirm_open) {
        return NULL;
    }

    if (g_dlg_open) {
        return &g_dlg_fields[g_dlg_focus];
    }

    if (g_edlg_open) {
        return &g_edlg_fields[g_edlg_focus];
    }

    if (g_sdlg_open) {
        return &g_sdlg_ed[g_sdlg_focus];
    }

    if (g_wdlg_open) {
        return &g_wdlg_ed[g_wdlg_focus];
    }

    return g_focus;
}

static void edit_changed(void)
{
    g_dlg_err[0] = g_edlg_err[0] = g_sdlg_err[0] = g_wdlg_err[0] = 0;

    if (g_dlg_open && g_dlg_focus == 1) {
        dlg_update_path_status();
    }

    if (g_focus == &g_search_ed) {
        g_pscroll = 0;
    }
}

static int on_dialog_key(WPARAM vk, UiEdit *e)
{
    int cancel_id, save_id, field_count;
    int *focus_idx;

    if (g_dlg_open) {
        cancel_id = ID_DLG_CANCEL;
        save_id = ID_DLG_SAVE;
        field_count = 3;
        focus_idx = &g_dlg_focus;
    } else if (g_sdlg_open) {
        cancel_id = ID_CO_CANCEL;
        save_id = ID_CO_SAVE;
        field_count = 3;
        focus_idx = &g_sdlg_focus;
    } else if (g_wdlg_open) {
        cancel_id = ID_WDLG_CANCEL;
        save_id = ID_WDLG_CONNECT;
        field_count = g_wdlg_hidden ? 2 : 1;
        focus_idx = &g_wdlg_focus;
    } else {
        cancel_id = ID_EDLG_CANCEL;
        save_id = ID_EDLG_SAVE;
        field_count = (g_edlg_kind == EDLG_VAR) ? 2 : 1;
        focus_idx = &g_edlg_focus;
    }

    if (vk == VK_ESCAPE) {
        act(cancel_id, 0);
        return 1;
    }

    if (vk == VK_RETURN) {
        act(save_id, 0);
        return 1;
    }

    if (vk == VK_TAB) {
        if (field_count > 1) {
            int step = (GetKeyState(VK_SHIFT) & 0x8000) ? (field_count - 1) : 1;
            e->anchor = e->cur;
            *focus_idx = (*focus_idx + step) % field_count;
            ui_edit_select_all(cur_edit());
            inv_all();
        }

        return 1;
    }

    return 0;
}

static void on_key(WPARAM vk)
{
    UiEdit *e = cur_edit();
    int changed = 0, i;
    int ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;

    if (g_disp_confirm_open) { /* a blank screen must not be kept by a blind Enter */
        if (vk == VK_RETURN || vk == VK_ESCAPE) {
            act(ID_DISP_REVERT, 0);
        }

        return;
    }

    if (g_dlg_open || g_edlg_open || g_sdlg_open || g_wdlg_open) {
        if (on_dialog_key(vk, e)) {
            return;
        }

        if (e && ui_edit_keydown(e, g_hwnd, vk, &changed)) {
            if (changed) {
                edit_changed();
            }

            inv_all();
        }

        return;
    }

    if (ctrl && vk == 'F') {
        focus_on(&g_search_ed);
        inv_all();
        return;
    }

    if (vk == VK_F5) {
        open_page(g_page);
        inv_all();
        return;
    }

    if (g_memo_on && !g_res_open) {
        if (vk == VK_ESCAPE) {
            g_memo_on = 0;
        } else if (ctrl && vk == 'S') {
            instr_save();
        } else {
            int len = g_memo.len;

            if (vk == VK_RETURN) {
                ui_memo_insert(&g_memo, "\n", 1);
            } else if (!ui_memo_key(&g_memo, g_hwnd, vk)) {
                return;
            }

            if (len != g_memo.len || vk == VK_RETURN || (ctrl && (vk == 'V' || vk == 'X'))) {
                g_memo_new = 1;
            }
        }

        inv_all();
        return;
    }

    if (vk == VK_ESCAPE) {
        if (g_res_open) {
            g_res_open = 0;
        } else if (g_focus == &g_search_ed || g_search[0]) {
            ui_edit_set(&g_search_ed, "", 0);
            focus_on(NULL);
        } else if (g_focus) {
            g_key_open = 0;
            focus_on(NULL);
        } else {
            DestroyWindow(g_hwnd);
            return;
        }

        inv_all();
        return;
    } else if (vk == VK_RETURN && g_focus) {
        if (g_focus == &g_key_ed) {
            save_key();
        }

        if (g_focus == &g_search_ed) {
            for (i = 0; i < (int)(sizeof k_index / sizeof *k_index); i++) {
                if (g_search[0] && search_hit(i)) {
                    open_page(k_index[i].page);
                    break;
                }
            }
        }

        focus_on(NULL);
        inv_all();
        return;
    } else if (vk == VK_TAB && g_focus && g_focus != &g_search_ed) {
        int rev = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        UiEdit *list[4];
        int n = 0, cur = -1;

        if (g_page == PG_INSTR) {
            int cnt = (g_in_tab == IN_TOOLS) ? 1 : IN_FLD_COUNT;
            for (i = 0; i < cnt; i++) {
                list[n++] = &g_in_ed[i];
            }
        } else if (g_page == PG_AI) {
            char ktmp[8];
            ai_cfg_get(&g_ai_cfg, "api_key", ktmp, sizeof ktmp);

            if (!sicmp(g_ai_prov, "http")) {
                list[n++] = &g_ep_ed;
            }

            if (!ktmp[0] || g_key_open) {
                list[n++] = &g_key_ed;
            }

            list[n++] = &g_name_ed;
        }

        for (i = 0; i < n; i++) {
            if (list[i] == g_focus) {
                cur = i;
            }
        }

        if (n > 1 && cur >= 0) {
            focus_on(list[(cur + (rev ? n - 1 : 1)) % n]);

            if (g_focus) {
                ui_edit_select_all(g_focus);
            }

            inv_all();
            return;
        }
    } else if (vk == VK_PRIOR || vk == VK_NEXT) {
        g_pscroll += vk == VK_NEXT ? g_ch - 60 : 60 - g_ch;

        if (g_pscroll < 0) {
            g_pscroll = 0;
        }

        inv_all();
        return;
    } else if (!g_focus && g_page != PG_APPS && !g_search[0] &&
               (vk == VK_UP || vk == VK_DOWN || vk == VK_HOME || vk == VK_END)) {
        if (vk == VK_UP) {
            g_pscroll -= 48;
        } else if (vk == VK_DOWN) {
            g_pscroll += 48;
        } else if (vk == VK_HOME) {
            g_pscroll = 0;
        } else {
            g_pscroll = g_page_h > g_ch ? g_page_h - g_ch : 0;
        }

        if (g_pscroll < 0) {
            g_pscroll = 0;
        }

        inv_all();
        return;
    } else if (!g_focus && g_page == PG_APPS && !g_search[0]) {
        int alt = GetKeyState(VK_MENU) & 0x8000, was = g_sel;

        if (ctrl && vk == 'N') {
            act(ID_APP_ADD, 0);
        } else if (vk == VK_UP && g_sel > 0) {
            g_sel--;
        } else if (vk == VK_DOWN && g_sel + 1 < g_napps) {
            g_sel++;
        } else if (vk == VK_HOME) {
            g_sel = 0;
        } else if (vk == VK_END) {
            g_sel = g_napps - 1;
        } else if (g_sel >= 0 && g_sel < g_napps) {
            if (vk == VK_SPACE) {
                act(ID_APP_SWITCH, g_sel);
            } else if (vk == VK_RETURN) {
                act(ID_APP_EDIT, g_sel);
            } else if (vk == VK_DELETE) {
                act(ID_APP_REMOVE, g_sel);
            }
        }

        if (alt && was >= 0 && was != g_sel) {
            move_app(was, g_sel);
            save_apps_config();
        }

        if (was != g_sel && g_sel >= 0) { /* keep the row visible */
            int y = g_apps_y0 + g_sel * ROW_H;
            if (y < 20) {
                g_pscroll += y - 20;
            }

            if (y + ROW_H > g_ch - 20) {
                g_pscroll += y + ROW_H - g_ch + 20;
            }

            if (g_pscroll < 0) {
                g_pscroll = 0;
            }
        }

        inv_all();
        return;
    }

    if (e && ui_edit_keydown(e, g_hwnd, vk, &changed)) {
        if (changed) {
            edit_changed();
        }

        inv_all();
    }
}

static int hit_zone(int x, int y)
{
    int i;
    for (i = g_nhot - 1; i >= 0; i--) {
        if (pt_in(&g_hot[i].r, x, y)) {
            return i;
        }
    }
    return -1;
}

static void on_mouse_down(HWND hw, int x, int y, int twice)
{
    int h = hit_zone(x, y), id = h < 0 ? ID_NONE : g_hot[h].id, arg = h < 0 ? 0 : g_hot[h].arg;
    UiEdit *e;

    if (!dialog_open() && !g_res_open && g_psb.bottom > g_psb.top && x >= g_psb.left - 6 &&
        y >= g_psb.top && y < g_psb.bottom) {
        g_psb_drag = 1;
        g_psb_y = y;
        g_psb_s = g_pscroll;
        SetCapture(hw);
        return;
    }

    if (g_res_open && id != ID_RES_PICK) {
        g_res_open = 0;
        inv_all();
        return;
    }

    if (id == ID_VOL) {
        g_snd_drag = 1;
        SetCapture(hw);
        snd_set_vol_from_x(x);
        return;
    }

    if (id == ID_APP_DRAG) {
        g_app_drag = arg;
        g_sel = arg;
        SetCapture(hw);
        inv_all();
        return;
    }

    if (twice) {
        switch (id) {
        case ID_APP_ROW: id = ID_APP_EDIT; break;
        case ID_PATH_ROW: id = ID_PATH_EDIT; break;
        case ID_VAR_ROW: id = ID_VAR_EDIT; break;
        }
    }

    act(id, arg);

    if (id == ID_IN_TEXT) {
        ui_memo_down(&g_memo, hw, x, y);
        inv_all();
        return;
    }

    e = cur_edit();
    if (e && is_edit_zone(id)) {
        ui_edit_mousedown(e, hw, g_font, x, y, (GetKeyState(VK_SHIFT) & 0x8000) != 0);
    }
}

static void on_mouse_move(HWND hw, int x, int y)
{
    UiEdit *e = cur_edit();
    int h, id, arg;
    g_mx = x;
    g_my = y;

    if (g_snd_drag) {
        snd_set_vol_from_x(x);
        return;
    }

    if (ui_memo_move(&g_memo, x, y)) {
        inv_all();
        return;
    }

    if (g_psb_drag) {
        int track = g_ch - 8 - (g_psb.bottom - g_psb.top);
        if (track > 0) {
            g_pscroll = g_psb_s + (y - g_psb_y) * (g_page_h - g_ch) / track;
        }

        if (g_pscroll < 0) {
            g_pscroll = 0;
        }

        inv_all();
        return;
    }

    if (g_app_drag >= 0) {
        int to = y < g_apps_y0 ? 0 : (y - g_apps_y0) / ROW_H;
        if (to >= g_napps) {
            to = g_napps - 1;
        }

        if (to != g_app_drag) {
            move_app(g_app_drag, to);
            g_app_drag = g_sel = to;
            inv_all();
        }

        return;
    }

    if (e && ui_edit_mousemove(e, hw, g_font, x)) {
        inv_all();
        return;
    }

    h = hit_zone(x, y);
    id = h < 0 ? ID_NONE : g_hot[h].id;

    arg = h < 0 ? -1 : g_hot[h].arg;
    if (id != g_hov_id || arg != g_hov_arg) {
        g_hov_id = id;
        g_hov_arg = arg;
        inv_all();
    }
}

static void on_mouse_up(void)
{
    UiEdit *e = cur_edit();
    if (e) {
        ui_edit_mouseup(e);
    }

    ui_memo_up(&g_memo);

    if (g_snd_drag) {
        save_audio_config();
    }

    if (g_app_drag >= 0) {
        save_apps_config();
    }

    if (g_snd_drag || g_app_drag >= 0 || g_psb_drag) {
        ReleaseCapture();
    }

    g_snd_drag = g_psb_drag = 0;
    g_app_drag = -1;
    inv_all();
}

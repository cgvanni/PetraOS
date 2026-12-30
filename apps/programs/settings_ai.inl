/* settings_ai.inl -- Two pages of settings.c. Instructions: what each AI feature is told, and its
 * limits (ai.cfg, defaults in ai_defaults.h). Compatibility: the functions of Windows that programs
 * were missing, and the ones that shimfix.exe added; the same as shimfix, without commands.
 */

/* ----------------------------------------------------------- Instructions */

#define IN_TOOLS AIF_COUNT /* the tab after the features */

enum { IN_FLD_MAX_TOK = 0, IN_FLD_CTX = 1, IN_FLD_TEMP = 2, IN_FLD_COUNT = 3 };

static UiMemo g_memo;
static char g_memo_buf[AI_SYSTEM_CAP];
static int g_memo_on, g_memo_new; /* has the keyboard; differs from the file */
static int g_in_tab;
static UiEdit g_in_ed[IN_FLD_COUNT]; /* longest answer (tools: steps), context, temperature */
static char g_in_num[IN_FLD_COUNT][12];
static int g_in_saved;

static const char *const k_in_key[IN_FLD_COUNT] = {"max_tokens", "context", "temperature"};

static void set_ai(const char *key, const char *val);

static int str_starts_with(const char *s, const char *prefix)
{
    while (*prefix) {
        if (*s++ != *prefix++) {
            return 0;
        }
    }
    return 1;
}

static const char *instr_default(void)
{
    return g_in_tab == IN_TOOLS ? k_ai_tools_system : k_ai_features[g_in_tab].system;
}
static const char *instr_id(void)
{
    return g_in_tab == IN_TOOLS ? "tools" : k_ai_features[g_in_tab].id;
}

static void instr_load(int tab)
{
    char key[40];
    int i, nfields = (tab == IN_TOOLS) ? 1 : IN_FLD_COUNT;
    g_in_tab = tab;
    sfmt(key, sizeof key, "%s.system", instr_id());
    ai_cfg_get_text(&g_ai_cfg, key, instr_default(), g_memo_buf, sizeof g_memo_buf);
    ui_memo_set(&g_memo, g_memo_buf, sizeof g_memo_buf, g_memo_buf);
    g_memo.cur = g_memo.anchor = 0;
    g_memo_new = g_memo_on = g_in_saved = 0;
    for (i = 0; i < nfields; i++) {
        char v[12];
        sfmt(key, sizeof key, "%s.%s", instr_id(), (tab == IN_TOOLS) ? "steps" : k_in_key[i]);
        ai_cfg_get(&g_ai_cfg, key, v, sizeof v);
        ui_edit_init(&g_in_ed[i], g_in_num[i], sizeof g_in_num[i], v);
        g_in_ed[i].bg = C_CRUST;
    }
}

static void instr_init(void) { instr_load(AIF_CHAT); }

static void instr_save(void)
{
    char key[40];

    if (!g_memo_new) {
        return;
    }

    ai_cfg_read(&g_ai_cfg);
    sfmt(key, sizeof key, "%s.system", instr_id());
    ai_cfg_set_text(&g_ai_cfg, key, instr_default(), g_memo_buf);

    if (!ai_cfg_write(&g_ai_cfg)) {
        set_status("Failed to save system prompt to ai.cfg", C_RED);
        return;
    }

    g_memo_new = 0;
    g_in_saved = 1;
}

static int valid_int_field(const char *s, int min_val)
{
    int k, val = 0;

    if (!s[0]) {
        return 1;
    }

    for (k = 0; s[k]; k++) {
        if (s[k] < '0' || s[k] > '9') {
            return 0;
        }

        if (k >= 6) {
            return 0;
        }

        val = val * 10 + (s[k] - '0');
    }
    return val >= min_val;
}

static int valid_temp_field(char *s)
{
    int k, dots = 0, has_digit = 0, whole = 0, frac_nz = 0;

    if (!s[0]) {
        return 1;
    }

    for (k = 0; s[k]; k++) {
        char c = s[k];
        if (c == ',') {
            c = s[k] = '.';
        }

        if (c == '.') {
            if (++dots > 1) {
                return 0;
            }
        } else if (c >= '0' && c <= '9') {
            has_digit = 1;

            if (!dots) {
                if (whole <= 2) {
                    whole = whole * 10 + (c - '0');
                }
            } else if (c != '0') {
                frac_nz = 1;
            }
        } else {
            return 0;
        }
    }

    if (!has_digit) {
        return 0;
    }

    if (whole > 2 || (whole == 2 && frac_nz)) {
        return 0;
    }

    return 1;
}

/* A number box loses the keyboard: save it. */
static void instr_leave(UiEdit *e)
{
    int i, ok;
    char key[40], old[12];
    const char *err_msg;
    for (i = 0; i < IN_FLD_COUNT && e != &g_in_ed[i]; i++) {
    }

    if (i == IN_FLD_COUNT) {
        return;
    }

    if (i == IN_FLD_TEMP) {
        ok = valid_temp_field(g_in_num[i]);
        err_msg = "Temperature must be between 0.0 and 2.0";
    } else if (i == IN_FLD_MAX_TOK) {
        ok = valid_int_field(g_in_num[i], 1);
        err_msg = "Value must be a positive integer (>= 1)";
    } else {
        ok = valid_int_field(g_in_num[i], 0);
        err_msg = "Value must be a non-negative integer";
    }

    sfmt(key, sizeof key, "%s.%s", instr_id(), (g_in_tab == IN_TOOLS) ? "steps" : k_in_key[i]);
    ai_cfg_get(&g_ai_cfg, key, old, sizeof old);

    if (!ok) {
        set_status(err_msg, C_YELLOW);
        ui_edit_init(&g_in_ed[i], g_in_num[i], sizeof g_in_num[i], old);
        g_in_ed[i].bg = C_CRUST;
    } else if (sicmp(old, g_in_num[i])) {
        set_ai(key, g_in_num[i]);
    }
}

static void instr_reset(void)
{
    char key[40];

    if (MessageBoxA(g_hwnd,
                    "Reset this system prompt to the built-in default? Custom overrides for this "
                    "key will be removed.",
                    "Settings", MB_YESNO | MB_ICONQUESTION) != IDYES) {
        return;
    }

    g_memo_new = 0;
    sfmt(key, sizeof key, "%s.system", instr_id());
    set_ai(key, "");
    instr_load(g_in_tab);
}

static int instr_wheel(int d)
{
    if (!pt_in(&g_memo.r, g_mx, g_my) || g_memo.nlines <= g_memo.vis) {
        return 0;
    }

    if (d > 0 ? g_memo.top == 0 : g_memo.top >= g_memo.nlines - g_memo.vis) {
        return 0; /* at its end: the page scrolls */
    }

    ui_memo_wheel(&g_memo, d * 3);
    return 1;
}

static int num_row(HDC dc, int x, int y, int w, const char *name, const char *what, int i,
                   const char *hint)
{
    RECT r;
    r.left = x + w - 136;
    r.right = x + w - 16;
    r.top = y + 12;
    r.bottom = y + 44;
    two_lines(dc, x + 16, y + 4, w - 170, name, what, C_OVERLAY1);
    ui_edit_draw(dc, g_font, g_char_h, &g_in_ed[i], &r, g_focus == &g_in_ed[i], hint,
                 g_focus == &g_in_ed[i] ? C_MAUVE : 0);
    hot(r.left, r.top, r.right, r.bottom, ID_IN_NUM, i);
    return y + 56;
}

static int page_instr(HDC dc, int x, int y, int w)
{
    int i, bx = x, own;
    char key[40], t[160], h[16];
    const char *state_pfx;
    RECT r;
    y = title(dc, x, y, "System Prompts");
    y = para(dc, x, y - 6, w,
             "System prompts and generation limits for each AI feature. Changes apply to the next "
             "request.",
             C_SUBTEXT) +
        10;
    for (i = 0; i <= AIF_COUNT; i++) {
        const char *nm = (i == IN_TOOLS) ? "Tools" : k_ai_features[i].name;
        int on = (i == g_in_tab);
        int bw = width(dc, g_font_bold, nm) + 26;
        HFONT font = on ? g_font_bold : g_font;
        COLORREF bg;

        if (bx + bw > x + w) {
            bx = x;
            y += 38;
        }

        bg = on ? C_SURFACE1 : (over(bx, y, bx + bw, y + 30) ? C_SURFACE0 : C_MANTLE);
        round_r(dc, bx, y, bx + bw, y + 30, 7, bg, on ? C_MAUVE : C_SURFACE1);
        text(dc, font, bx + (bw - width(dc, font, nm)) / 2, y + (30 - g_char_h) / 2, nm, C_TEXT);
        hot(bx, y, bx + bw, y + 30, ID_IN_TAB, i);
        bx += bw + 8;
    }
    y += 42;
    text_fit(
        dc, g_font_sm, x, y, w,
        g_in_tab == IN_TOOLS
            ? "System prompt for tool calling. Enabled tool definitions are appended automatically."
            : k_ai_features[g_in_tab].what,
        C_OVERLAY1);
    y += 22;

    r.left = x;
    r.right = x + w;
    r.top = y;
    r.bottom = y + 276;
    round_r(dc, r.left, r.top, r.right, r.bottom, 9, C_CRUST, g_memo_on ? C_MAUVE : C_SURFACE1);
    hot(r.left, r.top, r.right, r.bottom, ID_IN_TEXT, 0);
    ui_memo_draw(dc, g_font, g_char_h, &g_memo, &r, g_memo_on, "Empty system prompt (none sent).");
    y += 286;
    sfmt(key, sizeof key, "%s.system", instr_id());
    own = ai_cfg_find(&g_ai_cfg, key, &i) >= 0;
    bx = x;

    if (g_memo_new) {
        bx += button(dc, bx, y, "Save", 1, ID_IN_SAVE, 0) + 8;
    }

    if (own && !g_memo_new) {
        bx += button(dc, bx, y, "Reset to Default", 0, ID_IN_RESET, 0) + 12;
    }

    if (g_memo_new) {
        state_pfx = "Unsaved  |  ";
    } else if (g_in_saved) {
        state_pfx = "Saved  |  ";
    } else if (own) {
        state_pfx = "Custom  |  ";
    } else {
        state_pfx = "Default  |  ";
    }

    sfmt(t, sizeof t, "%s%d chars (~%d tok)", state_pfx, g_memo.len, (g_memo.len + 3) / 4);
    SelectObject(dc, g_font_sm);
    ui_draw_right(dc, x + w, y + 9, bx, t, g_memo_new ? C_YELLOW : C_OVERLAY1);
    y += 44;

    if (g_in_tab == IN_TOOLS) {
        static const char *const k_perm_lbl[3] = {"Off", "Ask", "Allow"};
        static const COLORREF k_perm_col[3] = {C_OVERLAY1, C_SUBTEXT, C_GREEN};
        card(dc, x, y, w, 56);
        y = num_row(dc, x, y, w, "Max Tool Steps",
                    "Stop agent loop after this many tool calls per request", IN_FLD_MAX_TOK, "20");
        y = heading(dc, x, y, "Available Tools");
        card(dc, x, y, w, NTOOLS * ROW_H);
        for (i = 0; i < NTOOLS; i++, y += ROW_H) {
            int p = ai_cfg_permission(&g_ai_cfg, k_ai_permissions[k_tools[i].perm].id);

            if (i) {
                line(dc, x, y, w);
            }

            two_lines(dc, x + 16, y, w - 120, k_tools[i].name, k_tools[i].what, C_OVERLAY1);
            SelectObject(dc, g_font_sm);
            ui_draw_right(dc, x + w - 16, y + (ROW_H - g_sm_h) / 2, x + w - 100, k_perm_lbl[p],
                          k_perm_col[p]);
        }
        y = para(dc, x, y + 12, w, "Configure tool permissions on the Petra AI page.", C_OVERLAY1);
        return cfg_footer(dc, x, y, w, AI_CFG_PATH);
    }

    card(dc, x, y, w, IN_FLD_COUNT * 56);
    sfmt(h, sizeof h, "%d", k_ai_features[g_in_tab].max_tokens);
    y = num_row(dc, x, y, w, "Max Output Tokens", "Maximum tokens generated per reply",
                IN_FLD_MAX_TOK, h);
    line(dc, x, y, w);
    y = num_row(dc, x, y, w, "History Context Limit",
                "Max conversation tokens sent; oldest turns dropped first", IN_FLD_CTX,
                "Full window");
    line(dc, x, y, w);
    y = num_row(dc, x, y, w, "Temperature", "Sampling temperature (0.0 = greedy, up to 2.0)",
                IN_FLD_TEMP, "Default");
    return cfg_footer(dc, x, y, w, AI_CFG_PATH);
}

/* ----------------------------------------------------------- Compatibility */

typedef struct Prob {
    char exe[80], path[260], dll[80], fn[100], what[120], fault_code[24], rip[24];
    int fixed;
} Prob;
typedef struct Shim {
    char dll[80], fn[100], ret[32], src[260];
} Shim;

static Prob g_prob[8];
static Shim g_shim[60];
static int g_nprob, g_nshim;
static int g_shim_busy;
static char g_shim_note[200];
static int g_shim_ok;
static int g_sdlg_open, g_sdlg_focus, g_sdlg_edit;
static UiEdit g_sdlg_ed[3];
static char g_sdlg_t[3][100], g_sdlg_err[128];

static const char *const k_shim_preset_val[4] = {"0", "1", "-1", "0x80004001"};

/* The functions in the source files of shimfix: "SHIM_EXPORT unsigned long long NAME(" ... "return
 * N;" */
static void load_shims(void)
{
    static const char k_head[] = "SHIM_EXPORT unsigned long long ";
    static WIN32_FIND_DATAA fd;
    HANDLE hf = FindFirstFileA("C:\\PetraOS\\shims\\*_shim.c", &fd), h;
    g_nshim = 0;

    if (hf == INVALID_HANDLE_VALUE) {
        return;
    }

    do {
        char path[300];
        DWORD n = 0, got = 0;
        int i, k, stem = mlen(fd.cFileName) - (int)(sizeof("_shim.c") - 1);

        if (stem < 1) {
            continue;
        }

        sfmt(path, sizeof path, "C:\\PetraOS\\shims\\%s", fd.cFileName);

        h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) {
            continue;
        }

        while (n < CFG_BUF_CAP - 1 && ReadFile(h, g_cfg_buf + n, CFG_BUF_CAP - 1 - n, &got, NULL) &&
               got) {
            n += got;
        }
        CloseHandle(h);
        g_cfg_buf[n] = 0;
        for (i = 0; g_cfg_buf[i] && g_nshim < (int)(sizeof g_shim / sizeof *g_shim); i++) {
            Shim *s = &g_shim[g_nshim];
            const char *p;

            if (!str_starts_with(g_cfg_buf + i, k_head)) {
                continue;
            }

            i += (int)(sizeof k_head - 1);
            for (k = 0; g_cfg_buf[i] && g_cfg_buf[i] != '(' && k + 1 < (int)sizeof s->fn; i++) {
                s->fn[k++] = g_cfg_buf[i];
            }
            s->fn[k] = 0;
            scpy(s->dll, fd.cFileName,
                 stem + 1 < (int)sizeof s->dll ? stem + 1 : (int)sizeof s->dll);
            scat(s->dll, ".dll", sizeof s->dll);
            scpy(s->src, path, sizeof s->src);
            for (p = g_cfg_buf + i;
                 *p && !(p[0] == '\n' && p[1] == '}') && !str_starts_with(p, "return"); p++) {
            }
            k = 0;

            if (str_starts_with(p, "return")) {
                for (p += (int)(sizeof("return") - 1); *p == ' '; p++) {
                }
                while (*p && *p != ';' && *p != '\n' && k + 1 < (int)sizeof s->ret) {
                    s->ret[k++] = *p++;
                }
            }

            s->ret[k] = 0;
            while (k > 1 && (s->ret[k - 1] == 'L' || s->ret[k - 1] == 'U')) {
                s->ret[--k] = 0;
            }
            g_nshim++;
        }
    } while (FindNextFileA(hf, &fd));
    FindClose(hf);
}

static int is_dup_problem(const Prob *p, int count)
{
    int k;
    for (k = 0; k < count; k++) {
        if (sicmp(g_prob[k].exe, p->exe) == 0 && sicmp(g_prob[k].fn, p->fn) == 0 &&
            sicmp(g_prob[k].what, p->what) == 0) {
            return 1;
        }
    }
    return 0;
}

static void load_compat(void)
{
    typedef U64(WINAPI * DiagFn)(unsigned int, char *, unsigned int);
    static char b[16384];
    static DiagFn fn;
    unsigned int i;
    int k;

    if (!fn) {
        fn = (DiagFn)(void *)GetProcAddress(GetModuleHandleA("kernel32.dll"), "PetraDiagQuery");
    }

    load_shims();
    g_nprob = 0;
    for (i = 0; fn && i < 8 && fn(i, b, sizeof b); i++) {
        Prob *p = &g_prob[g_nprob];
        memset(p, 0, sizeof *p);
        ai_json_str(b, "exe", p->exe, sizeof p->exe);
        ai_json_str(b, "path", p->path, sizeof p->path);
        ai_json_str(b, "dll", p->dll, sizeof p->dll);
        ai_json_str(b, "fn", p->fn, sizeof p->fn);
        ai_json_str(b, "what", p->what, sizeof p->what);
        ai_json_str(b, "fault_code", p->fault_code, sizeof p->fault_code);
        ai_json_str(b, "rip", p->rip, sizeof p->rip);

        if (is_dup_problem(p, g_nprob)) {
            continue;
        }

        for (k = 0; p->fn[0] && k < g_nshim; k++) {
            if (!sicmp(g_shim[k].dll, p->dll) && !sicmp(g_shim[k].fn, p->fn)) {
                p->fixed = 1;
            }
        }
        g_nprob++;
    }
}

typedef struct ShimReq {
    char cmd[400];
} ShimReq;

static DWORD WINAPI shim_thread(LPVOID arg)
{
    ShimReq *q = (ShimReq *)arg;
    SECURITY_ATTRIBUTES sa;
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    HANDLE r = NULL, w = NULL;
    DWORD code = 99, got, n = 0;
    char *out = (char *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, 4096);
    memset(&sa, 0, sizeof sa);
    sa.nLength = sizeof sa;
    sa.bInheritHandle = TRUE;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;

    if (out && CreatePipe(&r, &w, &sa, 0)) {
        SetHandleInformation(r, HANDLE_FLAG_INHERIT, 0);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = si.hStdError = w;

        if (CreateProcessA(NULL, q->cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si,
                           &pi)) {
            char drop[256];
            CloseHandle(w);
            w = NULL;
            for (;;) {
                char *dst = (n < 4000) ? (out + n) : drop;

                DWORD want = (n < 4000) ? (4000 - n) : (DWORD)sizeof drop;
                if (!ReadFile(r, dst, want, &got, NULL) || !got) {
                    break;
                }

                if (n < 4000) {
                    n += got;
                }
            }
            WaitForSingleObject(pi.hProcess, INFINITE);
            GetExitCodeProcess(pi.hProcess, &code);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }

        if (w) {
            CloseHandle(w);
        }

        CloseHandle(r);
    }

    HeapFree(GetProcessHeap(), 0, q);

    if (!PostMessageA(g_hwnd, WM_SHIM, code, (LPARAM)out) && out) {
        HeapFree(GetProcessHeap(), 0, out);
    }

    return 0;
}

static void run_shimfix(const char *fmt, const char *dll, const char *fn, const char *ret)
{
    ShimReq *q;
    HANDLE h;
    char a[300];

    if (g_shim_busy) {
        set_status("Shim operation already in progress...", C_YELLOW);
        return;
    }

    q = (ShimReq *)HeapAlloc(GetProcessHeap(), 0, sizeof *q);
    if (!q) {
        return;
    }

    sfmt(a, sizeof a, fmt, dll, fn, ret);
    sfmt(q->cmd, sizeof q->cmd, "C:\\PetraOS\\system\\shimfix.exe %s", a);
    g_shim_busy = 1;
    g_shim_note[0] = 0;

    h = CreateThread(NULL, 0, shim_thread, q, 0, NULL);
    if (h) {
        CloseHandle(h);
    } else {
        g_shim_busy = 0;
        HeapFree(GetProcessHeap(), 0, q);
    }
}

static void on_shim(int code, char *out)
{
    int i, off = 0, n = out ? mlen(out) : 0;
    g_shim_busy = 0;
    g_shim_ok = (code == 0);

    if (code == 0) {
        scpy(g_shim_note, "Shim compiled and installed for newly launched processes.",
             sizeof g_shim_note);

        if (out && ai_has(out, "shimfix: removed")) {
            scpy(g_shim_note, "Shim removed.", sizeof g_shim_note);
        }

        if (out && ai_has(out, "gave no usable value")) {
            scpy(g_shim_note, "AI returned no valid return constant; defaulted to return 0.",
                 sizeof g_shim_note);
        }
    } else if (!n) {
        scpy(g_shim_note, "Failed to launch shimfix.exe.", sizeof g_shim_note);
    } else { /* prefer first compiler/tool error line over generic exit line */
        int best_off = -1, line_start = 0;
        while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r')) {
            out[--n] = 0;
        }
        for (i = 0; i <= n; i++) {
            if (i == n || out[i] == '\n') {
                char saved = out[i];
                out[i] = 0;

                if (best_off < 0 &&
                    (ai_has(out + line_start, "error:") || ai_has(out + line_start, "failed") ||
                     ai_has(out + line_start, "shimfix:"))) {
                    best_off = line_start;
                }

                out[i] = saved;
                off = line_start;
                line_start = i + 1;
            }
        }

        if (best_off >= 0) {
            off = best_off;
        }

        if (str_starts_with(out + off, "shimfix: ")) {
            off += (int)(sizeof("shimfix: ") - 1);
        }

        for (i = off; out[i] && out[i] != '\r' && out[i] != '\n'; i++) {
        }
        out[i] = 0;
        scpy(g_shim_note, out + off, sizeof g_shim_note);
    }

    if (out) {
        HeapFree(GetProcessHeap(), 0, out);
    }

    load_compat();
}

static void open_shim_dialog(const char *dll, const char *fn, const char *ret, int edit)
{
    const char *v[3];
    int i;
    v[0] = dll;
    v[1] = fn;
    v[2] = ret;
    for (i = 0; i < 3; i++) {
        ui_edit_init(&g_sdlg_ed[i], g_sdlg_t[i], sizeof g_sdlg_t[i], v[i]);
        g_sdlg_ed[i].forbid = " \"'|&<>\\/";
        g_sdlg_ed[i].bg = C_CRUST;
    }
    g_sdlg_open = 1;
    g_sdlg_edit = edit;
    g_sdlg_focus = dll[0] ? 2 : 0;
    g_sdlg_err[0] = 0;
}

static void commit_shim_dialog(int ai)
{
    const char *p = g_sdlg_t[2];
    int num;

    if (!g_sdlg_t[0][0] || !g_sdlg_t[1][0]) {
        scpy(g_sdlg_err, "DLL name and export function are required.", sizeof g_sdlg_err);
        return;
    }

    if (*p == '-') {
        p++;
    }

    num = *p >= '0' && *p <= '9';
    for (; *p; p++) {
        if (!((*p >= '0' && *p <= '9') || (ch_up(*p) >= 'A' && ch_up(*p) <= 'F') ||
              ch_up(*p) == 'X')) {
            num = 0;
        }
    }

    if (!ai && !num) {
        scpy(g_sdlg_err, "Return value must be an integer (e.g. 0, 1, -1, 0x80004001).",
             sizeof g_sdlg_err);
        return;
    }

    if (g_shim_busy) {
        scpy(g_sdlg_err, "Another shim operation is still running.", sizeof g_sdlg_err);
        return;
    }

    g_sdlg_open = 0;

    if (ai) {
        run_shimfix("--ai --dll %s --fn %s", g_sdlg_t[0], g_sdlg_t[1], "");
    } else {
        run_shimfix("--dll %s --fn %s --ret %s", g_sdlg_t[0], g_sdlg_t[1], g_sdlg_t[2]);
    }
}

/* Opens the chat with a question about problem i. */
static void ask_petra(int i)
{
    static char q[900];

    const Prob *p = &g_prob[i];
    if (p->fn[0]) {
        sfmt(q, sizeof q,
             "--ask \"The program %s does not work: PetraOS does not have the function %s of %s. "
             "What does this function do, and which value lets the program go on without it? Then "
             "add it.\"",
             p->exe, p->fn, p->dll);
    } else {
        sfmt(q, sizeof q,
             "--ask \"The program %s crashed on PetraOS: %s. What could be the reason, and what "
             "can I do?\"",
             p->exe, p->what);
    }

    launch_exe_path("C:\\PetraOS\\system\\chat.exe", q, "Petra AI");
}

static int button_right(HDC dc, int right, int y, const char *label, int primary, int id, int arg)
{
    int x = right - btn_w(dc, label, primary);
    button(dc, x, y, label, primary, id, arg);
    return x - 8;
}

static int page_compat(HDC dc, int x, int y, int w)
{
    char a[260], b[320];
    int i;
    button(dc, x + w - btn_w(dc, "Add Shim", 0), y - 1, "Add Shim", 0, ID_CO_ADD, 0);
    y = title(dc, x, y, "Compatibility");
    y = para(dc, x, y - 6, w,
             "Missing Win32 imports and process faults since boot. Shims are compiled to "
             "C:\\PetraOS\\shims.",
             C_SUBTEXT) +
        6;

    if (g_shim_busy || g_shim_note[0]) {
        const char *note_txt = g_shim_busy ? "Compiling shim..." : g_shim_note;
        COLORREF note_col = g_shim_busy ? C_SUBTEXT : (g_shim_ok ? C_GREEN : C_PEACH);
        text_fit(dc, g_font, x, y + 2, w, note_txt, note_col);
        y += 26;
    }

    y = heading(dc, x, y - 8, "Diagnostics Since Boot");
    card(dc, x, y, w, (g_nprob ? g_nprob : 1) * 56);

    if (!g_nprob) {
        text(dc, g_font, x + 16, y + (56 - g_char_h) / 2,
             "No missing imports or faults recorded since boot.", C_OVERLAY1);
        y += 56;
    }

    for (i = 0; i < g_nprob; i++, y += 56) {
        const Prob *p = &g_prob[i];
        int bx = x + w - 16;

        if (i) {
            line(dc, x, y, w);
        }

        if (p->fn[0] && !p->fixed) {
            bx = button_right(dc, bx, y + 13, "Add Shim", 1, ID_CO_FIX, i);
        }

        if (p->fixed) {
            bx = button_right(dc, bx, y + 13, "Relaunch", 0, ID_CO_RUN, i);
        } else if (g_tb_cfg.petra_ai) {
            bx = button_right(dc, bx, y + 13, "Ask AI", 0, ID_CO_ASK, i);
        }

        if (p->fn[0]) {
            sfmt(a, sizeof a, "%s - %s!%s", p->exe, p->dll, p->fn);
            sfmt(b, sizeof b, p->fixed ? "Shimmed  |  %s" : "Unimplemented import  |  %s",
                 p->path[0] ? p->path : p->dll);
        } else {
            sfmt(a, sizeof a, "%s - %s", p->exe, p->what[0] ? p->what : "Fault");

            if (p->fault_code[0] && p->rip[0]) {
                sfmt(b, sizeof b, "Code %s  |  RIP %s  |  %s", p->fault_code, p->rip, p->path);
            } else {
                scpy(b, p->path[0] ? p->path : p->what, sizeof b);
            }
        }

        two_lines(dc, x + 16, y + 4, bx - x - 28, a, b, p->fixed ? C_GREEN : C_OVERLAY1);
    }
    y = heading(dc, x, y, "Active DLL Shims");
    card(dc, x, y, w, (g_nshim ? g_nshim : 1) * ROW_H);

    if (!g_nshim) {
        text(dc, g_font, x + 16, y + (ROW_H - g_char_h) / 2, "None", C_OVERLAY1);
        y += ROW_H;
    }

    for (i = 0; i < g_nshim; i++, y += ROW_H) {
        int r = x + w - 20;

        if (i) {
            line(dc, x, y, w);
        }

        r = link_r(dc, r, y + 16, "Remove", ID_CO_REMOVE, i);
        r = link_r(dc, r, y + 16, "Edit", ID_CO_EDIT, i);
        r = link_r(dc, r, y + 16, "Source", ID_CO_SRC, i);
        sfmt(b, sizeof b, "%s  ->  return %s", g_shim[i].dll, g_shim[i].ret);
        two_lines(dc, x + 16, y, r - x - 24, g_shim[i].fn, b, C_OVERLAY1);
    }
    y = para(dc, x, y + 12, w, "Shims apply to non-PetraOS executables at PE import resolution.",
             C_OVERLAY1);
    return cfg_footer(dc, x, y, w, "C:\\PetraOS\\shims");
}

static int dialog_begin(HDC dc, int w, int h, const char *ttl, int *px);
static int dialog_field(HDC dc, int x, int y, int w, const char *label, UiEdit *e, const char *hint,
                        int focus, int id, int arg);
static void dialog_buttons(HDC dc, int right, int y, const char *ok, int id_ok, const char *no,
                           int id_no);

static void draw_shim_dialog(HDC dc)
{
    static const char *const k_pick[4] = {"0 (FALSE)", "1 (TRUE)", "-1 (INVALID)",
                                          "0x80004001 (E_NOTIMPL)"};
    int x, i, cur = -1, w = 520;
    int y = dialog_begin(dc, w + 44, 350, g_sdlg_edit ? "Edit DLL Shim" : "Add DLL Shim", &x);
    for (i = 0; i < 4; i++) {
        if (sicmp(g_sdlg_t[2], k_shim_preset_val[i]) == 0) {
            cur = i;
            break;
        }
    }
    y = dialog_field(dc, x, y, w, "DLL", &g_sdlg_ed[0], "kernel32.dll", g_sdlg_focus == 0,
                     ID_CO_FIELD, 0);
    y = dialog_field(dc, x, y, w, "Export / Function", &g_sdlg_ed[1], "GetTapeStatus",
                     g_sdlg_focus == 1, ID_CO_FIELD, 1);
    y = dialog_field(dc, x, y, w, "Return Value", &g_sdlg_ed[2], "0", g_sdlg_focus == 2,
                     ID_CO_FIELD, 2);
    segments(dc, x, y - 4, k_pick, 4, cur, ID_CO_PICK);
    y += 34;

    if (g_sdlg_err[0]) {
        text_fit(dc, g_font_sm, x, y, w, g_sdlg_err, C_RED);
    }

    if (g_tb_cfg.petra_ai) {
        button(dc, x, y + 24, "AI Suggest", 0, ID_CO_AI, 0);
    }

    dialog_buttons(dc, x + w, y + 24, "Save", ID_CO_SAVE, "Cancel", ID_CO_CANCEL);
}

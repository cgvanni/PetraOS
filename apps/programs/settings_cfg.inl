/* settings_cfg.inl -- Reads and writes the settings files of the taskbar, sound, environment and
 * privacy for apps/programs/settings.c, and holds the state of its folder/variable dialog.
 */

#define SYS_CFG_DIR       "C:\\PetraOS\\config"
#define DISP_CFG_PATH     "C:\\PetraOS\\config\\display.cfg"
#define AUD_CFG_PATH      "C:\\PetraOS\\config\\audio.cfg"
#define SYS_ENV_CFG_PATH  "C:\\PetraOS\\config\\env.cfg"
#define SYS_PRIV_CFG_PATH "C:\\PetraOS\\config\\privacy.cfg"

#define MAX_PATH_ENTRIES 32
#define MAX_ENV_VARS     32
#define MAX_PRIV_PATHS   16

typedef struct TbCfg {
    int clock_24h;
    int show_seconds;
    int show_date;
    int show_cpu;
    int show_mem;
    int show_net;
    int show_audio;
    int show_screenshot;
    int show_record;
    int petra_ai; /* 0: no Petra AI in the menu and in Super+Space */
    int petra_ai_autostart;
} TbCfg;

typedef struct EnvVarItem {
    char key[64];
    char val[192];
} EnvVarItem;

typedef struct EnvStore {
    char paths[MAX_PATH_ENTRIES][260];
    int npaths;
    EnvVarItem vars[MAX_ENV_VARS];
    int nvars;
} EnvStore;

typedef struct SecCfg {
    int protect_nvme;
    int protect_private;
    int sandbox_tx;
    char paths[MAX_PRIV_PATHS][260];
    int npaths;
} SecCfg;

static TbCfg g_tb_cfg = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0};

static EnvStore g_env_sys;
static EnvStore g_env_usr;
static int g_env_scope = 0; /* 0 = System, 1 = User */

static SecCfg g_sec_cfg = {1, 1, 1, {{0}}, 0};

/* Environment / Security Add/Edit modal dialog */
enum { EDLG_PATH = 0, EDLG_VAR = 1, EDLG_PRIV_PATH = 2, EDLG_KIND_COUNT = 3 };

static int g_edlg_open;
static int g_edlg_kind;     /* EDLG_PATH, EDLG_VAR, or EDLG_PRIV_PATH */
static int g_edlg_edit_idx; /* -1 = add */
static int g_edlg_focus;    /* 0 or 1 */
static char g_edlg_f0[260];
static char g_edlg_f1[192];
static UiEdit g_edlg_fields[2];
static char g_edlg_err[128];

/* ----------------------------------------------------- config directory utils */

static void get_user_cfg_dir(char *out, int cap)
{
    /* CFG-5: always match the kernel's fixed C:\Home\.petra path regardless of inherited
     * %USERPROFILE%. */
    scpy(out, "C:\\Home\\.petra", cap);
}

static void usr_cfg_path(char *out, int cap, const char *file)
{
    char dir[220];
    get_user_cfg_dir(dir, (int)sizeof dir);
    sfmt(out, cap, "%s\\%s", dir, file);
}

static void ensure_sys_cfg_dir(void)
{
    CreateDirectoryA("C:\\PetraOS", NULL);
    CreateDirectoryA(SYS_CFG_DIR, NULL);
}

static void ensure_usr_cfg_dir(void)
{
    char dir[220];
    CreateDirectoryA("C:\\Home", NULL);
    get_user_cfg_dir(dir, (int)sizeof dir);
    CreateDirectoryA(dir, NULL);
}

static void notify_cfg_reload(unsigned int mask)
{
    if (g_fn_cfg_reload) {
        g_fn_cfg_reload(mask);
    }
}

static int write_text_file(const char *path, const char *data, int len)
{
    HANDLE h =
        CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return 0;
    }

    DWORD done = 0, w = 0;
    int ok = 1;
    while (done < (DWORD)len) {
        if (!WriteFile(h, data + done, (DWORD)len - done, &w, NULL) || w == 0) {
            ok = 0;
            break;
        }

        done += w;
    }
    CloseHandle(h);
    return ok;
}

/* ----------------------------------------------------- Audio persistence */

static void save_audio_config(void)
{
    if (!g_aud_ok) {
        return;
    }

    ensure_sys_cfg_dir();
    const char *dev_name = "";
    for (unsigned int i = 0; i < g_aud.ndevs && i < PETRA_AUDIO_MAX_DEVS; i++) {
        if (g_aud.devs[i].active) {
            dev_name = g_aud.devs[i].name;
            break;
        }
    }
    char buf[256];
    sfmt(buf, (int)sizeof buf,
         "# PetraOS System Audio Configuration\r\ndevice=%s\r\nvolume=%u\r\nmute=%u\r\n", dev_name,
         g_aud.master_vol, g_aud.master_mute ? 1u : 0u);

    if (write_text_file(AUD_CFG_PATH, buf, mlen(buf))) {
        notify_cfg_reload(PETRA_CFG_RELOAD_AUDIO);
    } else {
        set_status("Failed to save audio.cfg", C_RED);
    }
}

/* ----------------------------------------------------- Taskbar config */

static void tb_cfg_reset_defaults(TbCfg *c)
{
    c->clock_24h = 1;
    c->show_seconds = 1;
    c->show_date = 1;
    c->show_cpu = 1;
    c->show_mem = 1;
    c->show_net = 1;
    c->show_audio = 1;
    c->show_screenshot = 1;
    c->show_record = 1;
    c->petra_ai = 1;
    c->petra_ai_autostart = 0;
}

static void parse_tb_cfg(TbCfg *c, const char *buf, int total)
{
    int pos = 0;

    if (total >= 3 && (BYTE)buf[0] == 0xEF && (BYTE)buf[1] == 0xBB && (BYTE)buf[2] == 0xBF) {
        pos = 3;
    }

    while (pos < total) {
        int start = pos;
        while (pos < total && buf[pos] != '\r' && buf[pos] != '\n') {
            pos++;
        }
        int end = pos;
        while (pos < total && (buf[pos] == '\r' || buf[pos] == '\n')) {
            pos++;
        }
        while (start < end && (buf[start] == ' ' || buf[start] == '\t')) {
            start++;
        }
        while (end > start && (buf[end - 1] == ' ' || buf[end - 1] == '\t')) {
            end--;
        }

        if (start >= end || buf[start] == '#') {
            continue;
        }

        const char *s = buf + start;
        int len = end - start, eq = -1;
        for (int i = 0; i < len; i++) {
            if (s[i] == '=') {
                eq = i;
                break;
            }
        }

        if (eq <= 0) {
            continue;
        }

        char k[32], v[16];
        trim_copy(k, (int)sizeof k, s, eq);
        trim_copy(v, (int)sizeof v, s + eq + 1, len - eq - 1);
        int bv = (v[0] == '1' || v[0] == 't' || v[0] == 'T' || v[0] == 'y' || v[0] == 'Y') ? 1 : 0;

        if (sicmp(k, "clock_24h") == 0) {
            c->clock_24h = bv;
        } else if (sicmp(k, "show_seconds") == 0) {
            c->show_seconds = bv;
        } else if (sicmp(k, "show_date") == 0) {
            c->show_date = bv;
        } else if (sicmp(k, "show_cpu") == 0) {
            c->show_cpu = bv;
        } else if (sicmp(k, "show_mem") == 0) {
            c->show_mem = bv;
        } else if (sicmp(k, "show_net") == 0) {
            c->show_net = bv;
        } else if (sicmp(k, "show_audio") == 0) {
            c->show_audio = bv;
        } else if (sicmp(k, "show_screenshot") == 0) {
            c->show_screenshot = bv;
        } else if (sicmp(k, "show_record") == 0) {
            c->show_record = bv;
        } else if (sicmp(k, "petra_ai") == 0) {
            c->petra_ai = bv;
        } else if (sicmp(k, "petra_ai_autostart") == 0) {
            c->petra_ai_autostart = bv;
        }
    }
}

static void load_taskbar_config(void)
{
    tb_cfg_reset_defaults(&g_tb_cfg);
    char upath[260];
    usr_cfg_path(upath, (int)sizeof upath, "taskbar.cfg");
    const char *try_paths[2] = {"C:\\PetraOS\\config\\taskbar.cfg", upath};
    for (int i = 0; i < 2; i++) {
        HANDLE h = CreateFileA(try_paths[i], GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h == INVALID_HANDLE_VALUE) {
            continue;
        }

        DWORD tot = 0, got = 0;
        while (tot < 2047 && ReadFile(h, g_cfg_buf + tot, 2047 - tot, &got, NULL) && got > 0) {
            tot += got;
        }
        CloseHandle(h);
        g_cfg_buf[tot] = 0;
        parse_tb_cfg(&g_tb_cfg, g_cfg_buf, (int)tot);
    }
}

static void save_taskbar_config(void)
{
    ensure_usr_cfg_dir();
    char upath[260];
    usr_cfg_path(upath, (int)sizeof upath, "taskbar.cfg");
    char buf[512];
    sfmt(buf, (int)sizeof buf,
         "# PetraOS User Taskbar Configuration\r\n"
         "clock_24h=%d\r\nshow_seconds=%d\r\nshow_date=%d\r\n"
         "show_cpu=%d\r\nshow_mem=%d\r\nshow_net=%d\r\n"
         "show_audio=%d\r\nshow_screenshot=%d\r\nshow_record=%d\r\n"
         "petra_ai=%d\r\npetra_ai_autostart=%d\r\n",
         g_tb_cfg.clock_24h, g_tb_cfg.show_seconds, g_tb_cfg.show_date, g_tb_cfg.show_cpu,
         g_tb_cfg.show_mem, g_tb_cfg.show_net, g_tb_cfg.show_audio, g_tb_cfg.show_screenshot,
         g_tb_cfg.show_record, g_tb_cfg.petra_ai, g_tb_cfg.petra_ai_autostart);

    if (write_text_file(upath, buf, mlen(buf))) {
        notify_cfg_reload(PETRA_CFG_RELOAD_TASKBAR);
        set_status("Taskbar settings saved", C_GREEN);
    } else {
        set_status("Failed to save taskbar.cfg", C_RED);
    }
}

/* ----------------------------------------------------- Environment / PATH config */

static EnvStore *cur_env_store(void) { return g_env_scope ? &g_env_usr : &g_env_sys; }

static void env_seed_sys_paths(EnvStore *st)
{
    scpy(st->paths[0], "C:\\PetraOS\\system", (int)sizeof st->paths[0]);
    scpy(st->paths[1], "C:\\Windows\\System32", (int)sizeof st->paths[1]);
    scpy(st->paths[2], "C:\\", (int)sizeof st->paths[2]);
    st->npaths = 3;
}

static void env_seed_sys_defaults(EnvStore *st)
{
    memset(st, 0, sizeof *st);
    env_seed_sys_paths(st);
}

static void env_load_file(EnvStore *st, const char *path, int is_sys)
{
    memset(st, 0, sizeof *st);

    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        if (is_sys) {
            env_seed_sys_defaults(st);
        }

        return;
    }

    DWORD tot = 0, got = 0;
    while (tot < CFG_BUF_CAP - 1 &&
           ReadFile(h, g_cfg_buf + tot, (DWORD)(CFG_BUF_CAP - 1 - tot), &got, NULL) && got > 0) {
        tot += got;
    }
    CloseHandle(h);
    g_cfg_buf[tot] = 0;

    int saw_path = 0, pos = 0;

    if (tot >= 3 && (BYTE)g_cfg_buf[0] == 0xEF && (BYTE)g_cfg_buf[1] == 0xBB &&
        (BYTE)g_cfg_buf[2] == 0xBF) {
        pos = 3;
    }

    while (pos < (int)tot) {
        int start = pos;
        while (pos < (int)tot && g_cfg_buf[pos] != '\r' && g_cfg_buf[pos] != '\n') {
            pos++;
        }
        int end = pos;
        while (pos < (int)tot && (g_cfg_buf[pos] == '\r' || g_cfg_buf[pos] == '\n')) {
            pos++;
        }
        while (start < end && (g_cfg_buf[start] == ' ' || g_cfg_buf[start] == '\t')) {
            start++;
        }
        while (end > start && (g_cfg_buf[end - 1] == ' ' || g_cfg_buf[end - 1] == '\t')) {
            end--;
        }

        if (start >= end || g_cfg_buf[start] == '#') {
            continue;
        }

        const char *s = g_cfg_buf + start;
        int len = end - start, eq = -1;
        for (int i = 0; i < len; i++) {
            if (s[i] == '=') {
                eq = i;
                break;
            }
        }

        if (eq <= 0) {
            continue;
        }

        char key[64];
        trim_copy(key, (int)sizeof key, s, eq);
        const char *val = s + eq + 1;
        int vlen = len - eq - 1;

        if (sicmp(key, "PATH") == 0) {
            saw_path = 1;
            st->npaths = 0;
            int p = 0;
            while (p < vlen && st->npaths < MAX_PATH_ENTRIES) {
                while (p < vlen && (val[p] == ';' || val[p] == ' ')) {
                    p++;
                }
                int s0 = p;
                while (p < vlen && val[p] != ';') {
                    p++;
                }
                char seg[260];
                trim_copy(seg, (int)sizeof seg, val + s0, p - s0);

                if (seg[0]) {
                    scpy(st->paths[st->npaths++], seg, (int)sizeof st->paths[0]);
                }
            }
        } else if (st->nvars < MAX_ENV_VARS) {
            int slot = -1;
            for (int i = 0; i < st->nvars; i++) {
                if (sicmp(st->vars[i].key, key) == 0) {
                    slot = i;
                    break;
                }
            }

            if (slot < 0) {
                slot = st->nvars++;
            }

            scpy(st->vars[slot].key, key, (int)sizeof st->vars[slot].key);
            trim_copy(st->vars[slot].val, (int)sizeof st->vars[slot].val, val, vlen);
        }
    }

    if (is_sys && !saw_path) {
        env_seed_sys_paths(st);
    }
}

static void load_env_configs(void)
{
    char upath[260];
    usr_cfg_path(upath, (int)sizeof upath, "env.cfg");
    env_load_file(&g_env_sys, SYS_ENV_CFG_PATH, 1);
    env_load_file(&g_env_usr, upath, 0);
}

static void save_env_config(int is_user)
{
    EnvStore *st = is_user ? &g_env_usr : &g_env_sys;
    char path[260];

    if (is_user) {
        ensure_usr_cfg_dir();
        usr_cfg_path(path, (int)sizeof path, "env.cfg");
    } else {
        ensure_sys_cfg_dir();
        scpy(path, SYS_ENV_CFG_PATH, (int)sizeof path);
    }

    const char *hdr = is_user ? "# PetraOS User Environment & PATH Additions\r\n"
                              : "# PetraOS System Environment & PATH Configuration\r\n";
    int pos = mlen(hdr);
    memcpy(g_cfg_buf, hdr, (size_t)pos);

    if (st->npaths > 0) {
        const char *pfx = "PATH=";
        memcpy(g_cfg_buf + pos, pfx, 5);
        pos += 5;
        for (int i = 0; i < st->npaths && pos + 8 < CFG_BUF_CAP; i++) {
            if (i > 0) {
                g_cfg_buf[pos++] = ';';
            }

            for (int k = 0; st->paths[i][k] && pos + 4 < CFG_BUF_CAP; k++) {
                char c = st->paths[i][k];
                if (c != '\r' && c != '\n' && c != ';') {
                    g_cfg_buf[pos++] = c;
                }
            }
        }
        g_cfg_buf[pos++] = '\r';
        g_cfg_buf[pos++] = '\n';
    }

    for (int i = 0; i < st->nvars && pos + 8 < CFG_BUF_CAP; i++) {
        for (int k = 0; st->vars[i].key[k] && pos + 4 < CFG_BUF_CAP; k++) {
            char c = st->vars[i].key[k];
            if (c != '\r' && c != '\n' && c != '=') {
                g_cfg_buf[pos++] = c;
            }
        }
        g_cfg_buf[pos++] = '=';
        for (int k = 0; st->vars[i].val[k] && pos + 4 < CFG_BUF_CAP; k++) {
            char c = st->vars[i].val[k];
            if (c != '\r' && c != '\n') {
                g_cfg_buf[pos++] = c;
            }
        }
        g_cfg_buf[pos++] = '\r';
        g_cfg_buf[pos++] = '\n';
    }
    g_cfg_buf[pos] = 0;

    if (write_text_file(path, g_cfg_buf, pos)) {
        notify_cfg_reload(PETRA_CFG_RELOAD_ENV);
        set_status("Environment saved - applies to all new processes", C_GREEN);
    } else {
        set_status("Failed to save env.cfg", C_RED);
    }
}

/* ----------------------------------------------------- Security / Privacy config */

static void sec_cfg_reset_defaults(SecCfg *c)
{
    memset(c, 0, sizeof *c);
    c->protect_nvme = 1;
    c->protect_private = 1;
    c->sandbox_tx = 1;
}

static void load_sec_config(void)
{
    sec_cfg_reset_defaults(&g_sec_cfg);

    HANDLE h = CreateFileA(SYS_PRIV_CFG_PATH, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return;
    }

    DWORD tot = 0, got = 0;
    while (tot < CFG_BUF_CAP - 1 &&
           ReadFile(h, g_cfg_buf + tot, (DWORD)(CFG_BUF_CAP - 1 - tot), &got, NULL) && got > 0) {
        tot += got;
    }
    CloseHandle(h);
    g_cfg_buf[tot] = 0;

    int pos = 0;

    if (tot >= 3 && (BYTE)g_cfg_buf[0] == 0xEF && (BYTE)g_cfg_buf[1] == 0xBB &&
        (BYTE)g_cfg_buf[2] == 0xBF) {
        pos = 3;
    }

    while (pos < (int)tot) {
        int start = pos;
        while (pos < (int)tot && g_cfg_buf[pos] != '\r' && g_cfg_buf[pos] != '\n') {
            pos++;
        }
        int end = pos;
        while (pos < (int)tot && (g_cfg_buf[pos] == '\r' || g_cfg_buf[pos] == '\n')) {
            pos++;
        }
        while (start < end && (g_cfg_buf[start] == ' ' || g_cfg_buf[start] == '\t')) {
            start++;
        }
        while (end > start && (g_cfg_buf[end - 1] == ' ' || g_cfg_buf[end - 1] == '\t')) {
            end--;
        }

        if (start >= end || g_cfg_buf[start] == '#') {
            continue;
        }

        const char *s = g_cfg_buf + start;
        int len = end - start, eq = -1;
        for (int i = 0; i < len; i++) {
            if (s[i] == '=') {
                eq = i;
                break;
            }
        }

        if (eq <= 0) {
            continue;
        }

        char k[32], v[260];
        trim_copy(k, (int)sizeof k, s, eq);
        trim_copy(v, (int)sizeof v, s + eq + 1, len - eq - 1);
        int bv = (v[0] == '1' || v[0] == 't' || v[0] == 'T' || v[0] == 'y' || v[0] == 'Y') ? 1 : 0;

        if (sicmp(k, "protect_nvme") == 0) {
            g_sec_cfg.protect_nvme = bv;
        } else if (sicmp(k, "protect_private") == 0) {
            g_sec_cfg.protect_private = bv;
        } else if (sicmp(k, "sandbox_tx") == 0) {
            g_sec_cfg.sandbox_tx = bv;
        } else if (sicmp(k, "path") == 0 && v[0] && g_sec_cfg.npaths < MAX_PRIV_PATHS) {
            scpy(g_sec_cfg.paths[g_sec_cfg.npaths++], v, (int)sizeof g_sec_cfg.paths[0]);
        }
    }
}

static void save_sec_config(void)
{
    ensure_sys_cfg_dir();
    const char *hdr = "# PetraOS Security - Privacy Path Tags Configuration\r\n"
                      "# Processes reading enabled paths are blocked from outbound internet and "
                      "forced to local AI.\r\n";
    int pos = mlen(hdr);
    memcpy(g_cfg_buf, hdr, (size_t)pos);
    char line[320];
    sfmt(line, (int)sizeof line, "protect_nvme=%d\r\nprotect_private=%d\r\nsandbox_tx=%d\r\n",
         g_sec_cfg.protect_nvme ? 1 : 0, g_sec_cfg.protect_private ? 1 : 0,
         g_sec_cfg.sandbox_tx ? 1 : 0);

    int ln = mlen(line);
    if (pos + ln < CFG_BUF_CAP) {
        memcpy(g_cfg_buf + pos, line, (size_t)ln);
        pos += ln;
    }

    for (int i = 0; i < g_sec_cfg.npaths && pos + 16 < CFG_BUF_CAP; i++) {
        const char *pfx = "path=";
        memcpy(g_cfg_buf + pos, pfx, 5);
        pos += 5;
        for (int k = 0; g_sec_cfg.paths[i][k] && pos + 4 < CFG_BUF_CAP; k++) {
            char c = g_sec_cfg.paths[i][k];
            if (c != '\r' && c != '\n') {
                g_cfg_buf[pos++] = c;
            }
        }
        g_cfg_buf[pos++] = '\r';
        g_cfg_buf[pos++] = '\n';
    }
    g_cfg_buf[pos] = 0;

    if (write_text_file(SYS_PRIV_CFG_PATH, g_cfg_buf, pos)) {
        notify_cfg_reload(PETRA_CFG_RELOAD_PRIVACY);
        set_status("Security settings saved - applies immediately", C_GREEN);
    } else {
        load_sec_config(); /* show what really is protected */
        set_status("The protection could not be changed (privacy.cfg)", C_RED);
    }
}

/* ----------------------------------------------------- Env / Security Add/Edit Modal */

static void open_env_dialog(int kind, int edit_idx)
{
    EnvStore *st = cur_env_store();
    g_edlg_open = 1;
    g_edlg_kind = kind;
    g_edlg_edit_idx = edit_idx;
    g_edlg_focus = 0;
    g_edlg_err[0] = 0;
    switch (kind) {
    case EDLG_PRIV_PATH: {
        const char *v =
            (edit_idx >= 0 && edit_idx < g_sec_cfg.npaths) ? g_sec_cfg.paths[edit_idx] : "";
        ui_edit_init(&g_edlg_fields[0], g_edlg_f0, (int)sizeof g_edlg_f0, v);
        g_edlg_fields[0].forbid = "";
        g_edlg_fields[0].bg = C_CRUST;
        break;
    }
    case EDLG_PATH: {
        const char *v = (edit_idx >= 0 && edit_idx < st->npaths) ? st->paths[edit_idx] : "";
        ui_edit_init(&g_edlg_fields[0], g_edlg_f0, (int)sizeof g_edlg_f0, v);
        g_edlg_fields[0].forbid = ";";
        g_edlg_fields[0].bg = C_CRUST;
        break;
    }
    case EDLG_VAR: {
        const char *k = (edit_idx >= 0 && edit_idx < st->nvars) ? st->vars[edit_idx].key : "";
        const char *v = (edit_idx >= 0 && edit_idx < st->nvars) ? st->vars[edit_idx].val : "";
        ui_edit_init(&g_edlg_fields[0], g_edlg_f0, 64, k);
        g_edlg_fields[0].forbid = "= ";
        g_edlg_fields[0].bg = C_CRUST;
        ui_edit_init(&g_edlg_fields[1], g_edlg_f1, (int)sizeof g_edlg_f1, v);
        g_edlg_fields[1].bg = C_CRUST;
        break;
    }
    }
    inv_all();
}

static void commit_env_dialog(void)
{
    EnvStore *st = cur_env_store();

    if (g_edlg_kind == EDLG_PRIV_PATH) {
        char p[260];
        trim_copy(p, (int)sizeof p, g_edlg_f0, mlen(g_edlg_f0));

        if (!p[0]) {
            scpy(g_edlg_err, "Protected path is required.", (int)sizeof g_edlg_err);
            inv_all();
            return;
        }

        char d = p[0];
        if (!(((d >= 'A' && d <= 'Z') || (d >= 'a' && d <= 'z')) && p[1] == ':')) {
            scpy(g_edlg_err, "Path must start with a drive letter (e.g. C:\\secrets or W:\\Users).",
                 (int)sizeof g_edlg_err);
            inv_all();
            return;
        }

        if (g_edlg_edit_idx >= 0 && g_edlg_edit_idx < g_sec_cfg.npaths) {
            scpy(g_sec_cfg.paths[g_edlg_edit_idx], p, (int)sizeof g_sec_cfg.paths[0]);
        } else if (g_sec_cfg.npaths < MAX_PRIV_PATHS) {
            scpy(g_sec_cfg.paths[g_sec_cfg.npaths], p, (int)sizeof g_sec_cfg.paths[0]);
            g_sec_cfg.npaths++;
        }

        g_edlg_open = 0;
        save_sec_config();
        inv_all();
        return;
    }

    if (g_edlg_kind == EDLG_PATH) {
        char p[260];
        trim_copy(p, (int)sizeof p, g_edlg_f0, mlen(g_edlg_f0));

        if (!p[0]) {
            scpy(g_edlg_err, "Directory path is required.", (int)sizeof g_edlg_err);
            inv_all();
            return;
        }

        if (g_edlg_edit_idx >= 0 && g_edlg_edit_idx < st->npaths) {
            scpy(st->paths[g_edlg_edit_idx], p, (int)sizeof st->paths[0]);
        } else if (st->npaths < MAX_PATH_ENTRIES) {
            scpy(st->paths[st->npaths], p, (int)sizeof st->paths[0]);
            st->npaths++;
        }
    } else {
        char k[64], v[192];
        trim_copy(k, (int)sizeof k, g_edlg_f0, mlen(g_edlg_f0));
        trim_copy(v, (int)sizeof v, g_edlg_f1, mlen(g_edlg_f1));

        if (!k[0]) {
            scpy(g_edlg_err, "Variable name is required.", (int)sizeof g_edlg_err);
            inv_all();
            return;
        }

        if (sicmp(k, "PATH") == 0) {
            scpy(g_edlg_err, "Edit PATH entries in the PATH Directories view.",
                 (int)sizeof g_edlg_err);
            inv_all();
            return;
        }

        if (sicmp(k, "USERPROFILE") == 0) {
            scpy(g_edlg_err, "USERPROFILE is managed by PetraOS and cannot be overridden.",
                 (int)sizeof g_edlg_err);
            inv_all();
            return;
        }

        if (g_edlg_edit_idx >= 0 && g_edlg_edit_idx < st->nvars) {
            scpy(st->vars[g_edlg_edit_idx].key, k, (int)sizeof st->vars[0].key);
            scpy(st->vars[g_edlg_edit_idx].val, v, (int)sizeof st->vars[0].val);
        } else if (st->nvars < MAX_ENV_VARS) {
            scpy(st->vars[st->nvars].key, k, (int)sizeof st->vars[0].key);
            scpy(st->vars[st->nvars].val, v, (int)sizeof st->vars[0].val);
            st->nvars++;
        }
    }

    g_edlg_open = 0;
    save_env_config(g_env_scope);
    inv_all();
}

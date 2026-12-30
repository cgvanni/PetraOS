/* desktop_menu.inl -- Applications menu configuration parser (apps.cfg) and
 * .exe/.cmd launcher. Included directly by kernel/gui/desktop.c after menu_add().
 */

#define APPS_CFG_PATH "C:\\Home\\.petra\\apps.cfg"

static int menu_is_script(const char *path)
{
    usize n = kstrlen(path);
    if (n >= 4 && (kstricmp(path + n - 4, ".cmd") == 0 || kstricmp(path + n - 4, ".bat") == 0)) {
        return 1;
    }

    if (n >= 3 && kstricmp(path + n - 3, ".sh") == 0) {
        return 1;
    }

    return 0;
}

typedef struct MenuLaunchReq {
    char raw_path[VFS_PATH];
    char args[200];
    char label[48];
    int remote_mode;
    int injected;
} MenuLaunchReq;

static void menu_launch_thread(void *arg)
{
    MenuLaunchReq *req = (MenuLaunchReq *)arg;
    char full[VFS_PATH];
    int has_drive = 0;
    for (const char *c = req->raw_path; *c; c++) {
        if (*c == ':') {
            has_drive = 1;
            break;
        }
    }

    if (has_drive) {
        kstrlcpy(full, req->raw_path, sizeof full);
    } else {
        ksnprintf(full, sizeof full, "C:\\PetraOS\\system\\%s", req->raw_path);
    }

    for (char *c = full; *c; c++) {
        if (*c == '/') {
            *c = '\\';
        }
    }

    FsStat st;

    if (vfs_stat(full, &st) != FS_OK || (st.attr & FS_ATTR_DIR)) {
        char msg[96];
        ksnprintf(msg, sizeof msg, "Not found: %s", full);
        desktop_toast(msg, C_RED);
        pages_free(req, 1);
        thread_exit();
    }

    if (menu_is_script(full)) {
        shell_run_script_file_ex(full, 2);
        pages_free(req, 1);
        thread_exit();
    }

    char cwd[VFS_PATH];
    cwd[0] = 0;
    const char *sep = NULL;
    for (const char *c = full; *c; c++) {
        if (*c == '\\') {
            sep = c;
        }
    }

    if (sep) {
        usize dl = (usize)(sep - full);
        if (dl == 2 && full[1] == ':') {
            dl = 3;
        }

        if (dl >= sizeof cwd) {
            dl = sizeof cwd - 1;
        }

        memcpy(cwd, full, dl);
        cwd[dl] = 0;
    }

    int use_cwd = cwd[0] && kstricmp(cwd, "C:\\PetraOS\\system") != 0 &&
                  kstricmp(cwd, "C:\\PetraOS\\system\\") != 0;

    char cmdline[VFS_PATH + 212];

    if (req->args[0]) {
        ksnprintf(cmdline, sizeof cmdline, "\"%s\" %s", full, req->args);
    } else {
        ksnprintf(cmdline, sizeof cmdline, "\"%s\"", full);
    }

    ProcSpawnOpts opts;
    memset(&opts, 0, sizeof opts);
    opts.cwd = use_cwd ? cwd : NULL;

    struct Process *p = proc_spawn_ex(full, cmdline, &opts);
    if (p) {
        if (!req->injected && !req->args[0] && !s_rec_pid &&
            proc_has_trust_cap(p, TRUST_CAP_RECORDER)) {
            s_rec_pid = p->pid;
        }

        if (use_cwd && p->state != P_EXITED) {
            proc_set_env_cwd(p, cwd, NULL, 0);
        }

        proc_detach(p);
    } else {
        char msg[96];
        ksnprintf(msg, sizeof msg, "Failed to launch %s", req->label[0] ? req->label : full);
        desktop_toast(msg, C_RED);
    }

    pages_free(req, 1);
    thread_exit();
}

static void menu_launch_app(const char *raw_path, const char *args, const char *label, int injected)
{
    MenuLaunchReq *req = (MenuLaunchReq *)pages_alloc(1, 1);
    if (!req) {
        desktop_toast("Failed to launch: out of memory", C_RED);
        return;
    }

    kstrlcpy(req->raw_path, raw_path ? raw_path : "", sizeof req->raw_path);
    kstrlcpy(req->args, args ? args : "", sizeof req->args);
    kstrlcpy(req->label, label ? label : "", sizeof req->label);
    req->remote_mode = 2;
    req->injected = injected ? 1 : 0;

    if (!thread_create("applaunch", menu_launch_thread, req, NULL, as_kernel(), 0)) {
        pages_free(req, 1);
        desktop_toast("Failed to launch: too many threads", C_RED);
    }
}

static void menu_copy_trimmed(char *dst, usize cap, const char *src, usize len)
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
        memcpy(dst, src, len);
    }

    dst[len] = 0;
}

#define MENU_CFG_MAX (MENU_MAX - MENU_SYS_TAIL)

typedef struct MenuCfgEntry {
    char label[40];
    char path[VFS_PATH];
    char args[128];
    int action;
} MenuCfgEntry;

static MenuCfgEntry s_menu_cfg_cache[MENU_CFG_MAX];
static int s_menu_cfg_count;
static int s_menu_cfg_loaded;  /* 1 if s_menu_cfg_cache holds a valid parsed apps.cfg */
static int s_menu_cfg_loading; /* 1 while background reload thread is in flight */
static int s_menu_cfg_again;   /* 1 if another reload was requested while in flight */

static void menu_cfg_reload_thread(void *arg)
{
    (void)arg;

    char *buf = (char *)pages_alloc(2, 0);
    if (!buf) {
        s_menu_cfg_again = 0;
        s_menu_cfg_loading = 0;
        thread_exit();
    }

    i64 cap = 2 * PAGE_SIZE - 1;
    for (;;) {
        s_menu_cfg_again = 0;

        if (!fs_mounted()) {
            break;
        }

        i64 sz = vfs_read_file(APPS_CFG_PATH, buf, (usize)cap);

        /* Everything below runs under the BKL without blocking, so the cache update
           is atomic with respect to the WM thread. */
        if (sz <= 0) {
            s_menu_cfg_count = 0;
            s_menu_cfg_loaded = 0;
        } else {
            buf[sz] = 0;

            i64 pos = 0;

            if (sz >= 3 && (u8)buf[0] == 0xEF && (u8)buf[1] == 0xBB && (u8)buf[2] == 0xBF) {
                pos = 3;
            }

            int parsed = 0;
            int count = 0;
            int hit_cap = (sz == cap);
            char label[40], path[VFS_PATH], args[128];
            while (pos < sz) {
                i64 start = pos;
                while (pos < sz && buf[pos] != '\n' && buf[pos] != '\r') {
                    pos++;
                }
                i64 end = pos;
                int has_eol = (pos < sz);
                while (pos < sz && (buf[pos] == '\r' || buf[pos] == '\n')) {
                    pos++;
                }

                if (hit_cap && !has_eol) {
                    break; /* drop truncated trailing line at 8 KB cap */
                }

                while (start < end && (buf[start] == ' ' || buf[start] == '\t')) {
                    start++;
                }

                if (start >= end || buf[start] == '#') {
                    continue;
                }

                /* Format: enabled|Label|Path|Args (Args optional) */
                const char *s = buf + start;
                usize len = (usize)(end - start);
                const char *p1 = NULL, *p2 = NULL, *p3 = NULL;
                for (usize i = 0; i < len; i++) {
                    if (s[i] == '|') {
                        if (!p1) {
                            p1 = s + i;
                        } else if (!p2) {
                            p2 = s + i;
                        } else if (!p3) {
                            p3 = s + i;
                            break;
                        }
                    }
                }

                if (!p1 || !p2) {
                    continue;
                }

                char en_buf[8];
                menu_copy_trimmed(en_buf, sizeof en_buf, s, (usize)(p1 - s));

                if ((en_buf[0] != '0' && en_buf[0] != '1') || en_buf[1] != 0) {
                    continue;
                }

                parsed++;

                if (en_buf[0] != '1') {
                    continue;
                }

                menu_copy_trimmed(label, sizeof label, p1 + 1, (usize)(p2 - (p1 + 1)));
                const char *path_end = p3 ? p3 : (s + len);
                menu_copy_trimmed(path, sizeof path, p2 + 1, (usize)(path_end - (p2 + 1)));

                if (p3) {
                    menu_copy_trimmed(args, sizeof args, p3 + 1, (usize)((s + len) - (p3 + 1)));
                } else {
                    args[0] = 0;
                }

                if (!label[0] || !path[0]) {
                    continue;
                }

                if (kstricmp(path, "C:\\PetraOS\\system\\settings.exe") == 0 ||
                    kstricmp(path, "settings.exe") == 0) {
                    continue;
                }

                if (count >= MENU_CFG_MAX) {
                    break;
                }

                int action = ACT_RUN;

                if (kstricmp(path, "builtin:terminal") == 0) {
                    action = ACT_TERMINAL;
                    path[0] = 0;
                    args[0] = 0;
                }

                kstrlcpy(s_menu_cfg_cache[count].label, label, sizeof s_menu_cfg_cache[0].label);
                kstrlcpy(s_menu_cfg_cache[count].path, path, sizeof s_menu_cfg_cache[0].path);
                kstrlcpy(s_menu_cfg_cache[count].args, args, sizeof s_menu_cfg_cache[0].args);
                s_menu_cfg_cache[count].action = action;
                count++;
            }

            s_menu_cfg_count = parsed > 0 ? count : 0;
            s_menu_cfg_loaded = parsed > 0 ? 1 : 0;
        }

        if (!s_menu_cfg_again) {
            break;
        }
    }
    pages_free(buf, 2);
    s_menu_cfg_again = 0;
    s_menu_cfg_loading = 0;
    thread_exit();
}

static void menu_cfg_reload_async(void)
{
    if (!fs_mounted()) {
        return;
    }

    if (s_menu_cfg_loading) {
        s_menu_cfg_again = 1;
        return;
    }

    s_menu_cfg_loading = 1;
    s_menu_cfg_again = 0;

    if (!thread_create("menucfg", menu_cfg_reload_thread, NULL, NULL, as_kernel(), 0)) {
        s_menu_cfg_loading = 0;
    }
}

/* Populate s_item[] from the cached apps.cfg without blocking the WM thread.
   Returns 1 if a valid cached config is available, 0 to fall back to defaults. */
static int menu_load_config(i32 *y)
{
    if (!s_menu_cfg_loaded) {
        return 0;
    }

    for (int i = 0; i < s_menu_cfg_count; i++) {
        const MenuCfgEntry *e = &s_menu_cfg_cache[i];

        if (s_nitems >= (int)ARRAY_LEN(s_item) - MENU_SYS_TAIL) {
            break;
        }

        int sep = (s_nitems == 1 && s_item[0].action == ACT_TERMINAL && e->action != ACT_TERMINAL)
                      ? 1
                      : 0;
        menu_add(e->label, e->path, e->args, e->action, sep, app_accent(e->label), y);
    }
    return 1;
}

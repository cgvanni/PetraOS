/* win32_process.c -- kernel32.dll: access to user memory, processes, snapshots, environment, system
 * information.
 */
#include "win32_int.h"

#define ERROR_ENVVAR_NOT_FOUND 203

/* ------------------------------------------------- per-process state */
#define g_uef        (g_proc->w.uef)
#define g_ptr_cookie (g_proc->w.ptr_cookie)

#define MAX_CFG_ENV_VARS 64
typedef struct EnvCfgEntry {
    char kv[256];
    u16 klen;
} EnvCfgEntry;

typedef struct EnvCfgSnapshot {
    char sys_path[1024];
    char usr_path[1024];
    EnvCfgEntry vars[MAX_CFG_ENV_VARS];
    int nvars;
} EnvCfgSnapshot;

static EnvCfgSnapshot s_env_cfg;

static void env_cfg_parse_file(EnvCfgSnapshot *snap, const char *path, int is_user)
{
    char *buf = (char *)pages_alloc(2, 0);
    if (!buf) {
        kprintf("env: out of memory reading %s\n", path);
        return;
    }

    i64 cap = 2 * PAGE_SIZE - 1;

    i64 sz = vfs_read_file(path, buf, (usize)cap);
    if (sz <= 0) {
        pages_free(buf, 2);
        return;
    }

    buf[sz] = 0;

    int hit_cap = (sz == cap);
    if (hit_cap) {
        kprintf("env: %s reached %llu-byte read limit; trailing line skipped\n", path, (u64)cap);
    }

    i64 pos = 0;
    int var_cap_logged = 0;

    if (sz >= 3 && (u8)buf[0] == 0xEF && (u8)buf[1] == 0xBB && (u8)buf[2] == 0xBF) {
        pos = 3;
    }

    while (pos < sz) {
        i64 start = pos;
        while (pos < sz && buf[pos] != '\r' && buf[pos] != '\n') {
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
        while (end > start && (buf[end - 1] == ' ' || buf[end - 1] == '\t')) {
            end--;
        }

        if (start >= end || buf[start] == '#') {
            continue;
        }

        const char *s = buf + start;
        usize len = (usize)(end - start);
        const char *eq = NULL;
        for (usize i = 0; i < len; i++) {
            if (s[i] == '=') {
                eq = s + i;
                break;
            }
        }

        if (!eq || eq == s) {
            continue;
        }

        usize klen = (usize)(eq - s);
        while (klen > 0 && (s[klen - 1] == ' ' || s[klen - 1] == '\t')) {
            klen--;
        }

        if (!klen) {
            continue;
        }

        const char *val = eq + 1;
        usize vlen = (usize)((s + len) - val);

        if (klen == 11 && !kstrnicmp(s, "USERPROFILE", 11)) {
            kprintf("env: ignoring USERPROFILE override in %s\n", path);
            continue;
        }

        if (klen == 4 && !kstrnicmp(s, "PATH", 4)) {
            char *dst = is_user ? snap->usr_path : snap->sys_path;

            usize dcap = is_user ? sizeof(snap->usr_path) : sizeof(snap->sys_path);
            if (vlen >= dcap) {
                kprintf("env: %s PATH exceeds %u bytes (%llu); truncating to last complete entry\n",
                        path, (u32)(dcap - 1), (u64)vlen);
                vlen = dcap - 1;
                usize cut = vlen;
                while (cut > 0 && val[cut - 1] != ';') {
                    cut--;
                }

                if (cut > 0) {
                    vlen = cut - 1;
                }
            }

            memcpy(dst, val, vlen);
            dst[vlen] = 0;
            continue;
        }

        if (klen + 1 + vlen >= sizeof(snap->vars[0].kv)) {
            kprintf("env: %s variable exceeds %u bytes; skipped\n", path,
                    (u32)(sizeof(snap->vars[0].kv) - 1));
            continue;
        }

        int slot = -1;
        for (int i = 0; i < snap->nvars; i++) {
            if (snap->vars[i].klen == (u16)klen && !kstrnicmp(snap->vars[i].kv, s, klen)) {
                slot = i;
                break;
            }
        }

        if (slot < 0) {
            if (snap->nvars >= MAX_CFG_ENV_VARS) {
                if (!var_cap_logged) {
                    kprintf("env: %s reached limit of %d custom variables; extra entries skipped\n",
                            path, MAX_CFG_ENV_VARS);
                    var_cap_logged = 1;
                }

                continue;
            }

            slot = snap->nvars++;
        }

        memcpy(snap->vars[slot].kv, s, klen);
        snap->vars[slot].kv[klen] = '=';

        if (vlen) {
            memcpy(snap->vars[slot].kv + klen + 1, val, vlen);
        }

        snap->vars[slot].kv[klen + 1 + vlen] = 0;
        snap->vars[slot].klen = (u16)klen;
    }
    pages_free(buf, 2);
}

static int s_env_reload_busy;
static int s_env_reload_again;

void win32_env_reload_cfg(void)
{
    if (s_env_reload_busy) {
        s_env_reload_again = 1;
        return;
    }

    s_env_reload_busy = 1;
    do {
        s_env_reload_again = 0;

        if (!fs_mounted()) {
            memset(&s_env_cfg, 0, sizeof s_env_cfg);
            continue;
        }

        u64 snap_pages = (sizeof(EnvCfgSnapshot) + PAGE_SIZE - 1) / PAGE_SIZE;

        EnvCfgSnapshot *snap = (EnvCfgSnapshot *)pages_alloc(snap_pages, 1);
        if (!snap) {
            kprintf("env: out of memory reloading env.cfg\n");
            break;
        }

        env_cfg_parse_file(snap, "C:\\PetraOS\\config\\env.cfg", 0);
        env_cfg_parse_file(snap, "C:\\Home\\.petra\\env.cfg", 1);
        /* Atomic copy under the BKL after both blocking reads complete. */
        memcpy(&s_env_cfg, snap, sizeof s_env_cfg);
        pages_free(snap, snap_pages);
    } while (s_env_reload_again);
    s_env_reload_busy = 0;
}

static int env_cfg_has_key(const char *s, usize klen)
{
    for (int i = 0; i < s_env_cfg.nvars; i++) {
        if (s_env_cfg.vars[i].klen == (u16)klen && !kstrnicmp(s_env_cfg.vars[i].kv, s, klen)) {
            return 1;
        }
    }
    return 0;
}

static void env_append(char *env, usize *pos, const char *kv, int *overflow_logged)
{
    usize len = kstrlen(kv);
    if (*pos + len + 2 > PAGE_SIZE) {
        if (overflow_logged && !*overflow_logged) {
            kprintf("env: 4 KB process environment block full; extra variable(s) dropped\n");
            *overflow_logged = 1;
        }

        return;
    }

    memcpy(env + *pos, kv, len + 1);
    *pos += len + 1;
}

static void env_init_default(char *env)
{
    static const char *const base_c[] = {
        "COMSPEC=C:\\PetraOS\\system\\cmd.exe",
        "HOME=C:\\Home",
        "HOMEDRIVE=C:",
        "HOMEPATH=\\Home",
        "USERPROFILE=C:\\Home",
        "APPDATA=C:\\Home\\AppData\\Roaming",
        "LOCALAPPDATA=C:\\Home\\AppData\\Local",
        "PROGRAMDATA=C:\\Home\\AppData\\ProgramData",
        "TEMP=C:\\Temp",
        "TMP=C:\\Temp",
        "OS=Windows_NT",
        "USERNAME=petra",
        "COMPUTERNAME=PETRAOS",
        "PROCESSOR_ARCHITECTURE=AMD64",
        "SYSTEMDRIVE=C:",
        "SYSTEMROOT=C:\\Windows",
        "WINDIR=C:\\Windows",
    };
    static const char *const base_x[] = {
        "COMSPEC=C:\\PetraOS\\system\\cmd.exe",
        "HOME=C:\\",
        "HOMEDRIVE=C:",
        "HOMEPATH=\\",
        "USERPROFILE=C:\\",
        "APPDATA=C:\\",
        "LOCALAPPDATA=C:\\",
        "PROGRAMDATA=C:\\",
        "TEMP=C:\\",
        "TMP=C:\\",
        "OS=Windows_NT",
        "USERNAME=petra",
        "COMPUTERNAME=PETRAOS",
        "PROCESSOR_ARCHITECTURE=AMD64",
        "SYSTEMDRIVE=C:",
        "SYSTEMROOT=C:\\Windows",
        "WINDIR=C:\\Windows",
    };
    static const char icd_radv[] = "VK_ICD_FILENAMES=C:\\PetraOS\\system\\radeon_icd.x86_64.json;C:"
                                   "\\Windows\\System32\\lvp_icd.x86_64.json";
    static const char icd_radv32[] =
        "VK_ICD_FILENAMES=C:\\PetraOS\\system\\SysWOW64\\radeon_icd.i686.json";
    static const char icd_nvk[] = "VK_ICD_FILENAMES=C:\\PetraOS\\system\\nouveau_icd.x86_64.json;C:"
                                  "\\Windows\\System32\\lvp_icd.x86_64.json";
    static const char icd_nvk32[] =
        "VK_ICD_FILENAMES=C:\\PetraOS\\system\\SysWOW64\\nouveau_icd.i686.json";
    static const char icd_lvp[] = "VK_ICD_FILENAMES=C:\\Windows\\System32\\lvp_icd.x86_64.json";

    usize pos = 0;
    int overflow_logged = 0;

    /* 1. PATH = (C:\PetraOS\config\env.cfg PATH or default) + optional (;C:\Home\.petra\env.cfg
     * PATH) */
    {
        char pbuf[2060];
        const char *sp = s_env_cfg.sys_path[0] ? s_env_cfg.sys_path
                                               : "C:\\PetraOS\\system;C:\\Windows\\System32;C:\\";

        if (s_env_cfg.usr_path[0]) {
            ksnprintf(pbuf, sizeof pbuf, "PATH=%s;%s", sp, s_env_cfg.usr_path);
        } else {
            ksnprintf(pbuf, sizeof pbuf, "PATH=%s", sp);
        }

        env_append(env, &pos, pbuf, &overflow_logged);
    }

    /* 2. Built-in defaults (skip any overridden by env.cfg) */
    const char *const *base = fs_mounted() ? base_c : base_x;
    usize nbase = fs_mounted() ? ARRAY_LEN(base_c) : ARRAY_LEN(base_x);
    for (usize i = 0; i < nbase; i++) {
        const char *kv = base[i];
        const char *eq = kv;
        while (*eq && *eq != '=') {
            eq++;
        }

        if (IS_WOW64 && (usize)(eq - kv) == 22 && !kstrnicmp(kv, "PROCESSOR_ARCHITECTURE", 22)) {
            if (!env_cfg_has_key("PROCESSOR_ARCHITECTURE", 22)) {
                env_append(env, &pos, "PROCESSOR_ARCHITECTURE=x86", &overflow_logged);
            }

            if (!env_cfg_has_key("PROCESSOR_ARCHITEW6432", 22)) {
                env_append(env, &pos, "PROCESSOR_ARCHITEW6432=AMD64", &overflow_logged);
            }

            continue;
        }

        if (!env_cfg_has_key(kv, (usize)(eq - kv))) {
            env_append(env, &pos, kv, &overflow_logged);
        }
    }

    const char *icd = gpu_has_radv_icd()     ? (IS_WOW64 ? icd_radv32 : icd_radv)
                      : gpudev_has_nvk_icd() ? (IS_WOW64 ? icd_nvk32 : icd_nvk)
                                             : icd_lvp;

    if (!env_cfg_has_key("VK_ICD_FILENAMES", 16)) {
        env_append(env, &pos, icd, &overflow_logged);
    }

    if (!env_cfg_has_key("NUMBER_OF_PROCESSORS", 20)) {
        char ncpu[36];
        ksnprintf(ncpu, sizeof ncpu, "NUMBER_OF_PROCESSORS=%u", (u32)cpu_count());
        env_append(env, &pos, ncpu, &overflow_logged);
    }

    /* 3. Custom/override entries from system + user env.cfg */
    for (int i = 0; i < s_env_cfg.nvars; i++) {
        env_append(env, &pos, s_env_cfg.vars[i].kv, &overflow_logged);
    }

    env[pos] = 0;
}

void win32_reset(void)
{
    file32_proc_init();
    g_heap_top = g_heap_end = HEAP_BASE;
    memset(g_heap_free, 0, sizeof g_heap_free);
    g_valloc_next = VALLOC_BASE;
    g_proc->w.regions = NULL; /* the table of regions comes with the first VirtualAlloc */
    g_proc->w.region_prot = NULL;
    g_nregions = g_region_cap = 0;
    g_uef = 0;

    g_ptr_cookie = time_us() ^ ((u64)g_proc->pid << 32) ^ 0xA55A123498765432ull;
    if (!g_ptr_cookie) {
        g_ptr_cookie = 0x5A5A5A5A5A5A5A5Aull;
    }

    g_proc->w.std_in = H_STDIN;
    g_proc->w.std_out = H_STDOUT;
    g_proc->w.std_err = H_STDERR;
    g_mode_in = ENABLE_PROCESSED_INPUT | ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT;
    g_mode_out = ENABLE_PROCESSED_OUTPUT | ENABLE_WRAP_AT_EOL_OUTPUT;
    g_cp_in = g_cp_out = CP_UTF8; /* UTF-8 console decoder (FONT-1) */

    g_proc->w.env = page_alloc();
    if (g_proc->w.env) {
        env_init_default(g_proc->w.env);
    }
}

static void snap_proc_exit(struct Process *p);

void win32_proc_exit(struct Process *p)
{
    snap_proc_exit(p);
    vad_proc_exit(p);
    regions_proc_exit(p);
    iocp_proc_exit(p);
    pcon_proc_exit(p);
    sspi_proc_exit(p);

    if (p->w.env) {
        page_free(p->w.env);
        p->w.env = NULL;
    }

    secure_zero(p->w.mem_crypt_key, sizeof p->w.mem_crypt_key);
    p->w.mem_crypt_key_init = 0;
}

/* ------------------------------------------------ user memory helpers */

int w32_uok(u64 p, u64 n, int write) { return uok(p, n, write); }

i64 w32_ucopy(u64 p, int wide, char *buf, u64 cap) { return ucopy(p, wide, buf, cap); }

void w32_set_err(u32 e) { set_err(e); }

/* Write n chars from ASCII/Latin-1 src to validated user buffer dst (wide or ANSI).
   Caller ensures uok(dst, n << wide, 1). */
void uwrite_chars(u64 dst, const char *src, u64 n, int wide)
{
    if (wide) {
        for (u64 i = 0; i < n; i++) {
            ((u16 *)dst)[i] = (u8)src[i];
        }
    } else {
        memcpy((void *)dst, src, (usize)n);
    }
}

/* Copy NUL-terminated src to user buffer dst[cap] (chars), truncating to cap-1 + NUL.
   Returns chars written (excl. NUL), or -1 if cap == 0 or dst is not writable. */
i64 copy_out_trunc(u64 dst, u32 cap, const char *src, int wide)
{
    if (!cap) {
        return -1;
    }

    u64 len = kstrlen(src);

    u64 c = len < cap ? len : (u64)cap - 1;
    if (!uok(dst, (c + 1) << wide, 1)) {
        return -1;
    }

    uwrite_chars(dst, src, c, wide);

    if (wide) {
        ((u16 *)dst)[c] = 0;
    } else {
        ((char *)dst)[c] = 0;
    }

    return (i64)c;
}

/* Win32 length-or-copy string output: if src + NUL fits in cap, copies it and returns
   len (or len+1 when incl_nul); else returns len+1 without writing dst. */
u64 copy_out_str(u64 dst, u32 cap, const char *src, int wide, int incl_nul)
{
    u64 len = kstrlen(src);
    if (len + 1 > cap) {
        return len + 1;
    }

    if (!uok(dst, (len + 1) << wide, 1)) {
        return fail(ERROR_NOACCESS);
    }

    uwrite_chars(dst, src, len + 1, wide);
    return incl_nul ? len + 1 : len;
}

/* Does reading the char at a (sz bytes) enter a page not yet checked? */
#define NEW_PAGE(i, a, sz) ((i) == 0 || (((a) + (sz) - 1) & 0xFFF) < (sz))

/* Length in chars of the user string at p (UTF-16 if wide), or -1 if it is
   unreadable or not terminated within max chars. */
i64 ulen(u64 p, int wide, u64 max)
{
    u64 sz = wide ? 2 : 1;
    for (u64 i = 0; i <= max; i++) {
        u64 a = p + i * sz;
        if (NEW_PAGE(i, a, sz) && !uok(a, sz, 0)) {
            return -1;
        }

        if (wide ? !*(const u16 *)a : !*(const u8 *)a) {
            return (i64)i;
        }
    }
    return -1;
}

/* Copy the user string at p into buf[cap] (UTF-16 folded to Latin-1, '?'
   above 0xFF). Returns its length; -2 if it does not fit (buf then holds the
   first cap-1 chars); -1 if it is unreadable. */
i64 ucopy(u64 p, int wide, char *buf, u64 cap)
{
    u64 sz = wide ? 2 : 1;
    for (u64 i = 0; i < cap; i++) {
        u64 a = p + i * sz;
        if (NEW_PAGE(i, a, sz) && !uok(a, sz, 0)) {
            return -1;
        }

        u32 c = wide ? *(const u16 *)a : *(const u8 *)a;
        if (c && i == cap - 1) {
            buf[i] = 0;
            return -2;
        }

        buf[i] = c < 0x100 ? (char)c : '?';

        if (!c) {
            return (i64)i;
        }
    }
    return -1;
}

/* File or module name argument -> buf[MAX_PATH]. Sets the error, returns 0 on failure. */
int uname(u64 p, int wide, char *buf)
{
    i64 n = ucopy(p, wide, buf, MAX_PATH);
    if (n >= 0) {
        return 1;
    }

    set_err(n == -2 ? ERROR_FILENAME_EXCED_RANGE : ERROR_NOACCESS);
    return 0;
}

/* ------------------------------------------------------------ process */

u64 ExitProcess(u64 *a) { proc_exit((u32)a[0]); }

ProcSnap s_snaps[MAX_SNAPS];

static void snap_proc_exit(struct Process *p)
{
    for (int i = 0; i < MAX_SNAPS; i++) {
        if (s_snaps[i].used && s_snaps[i].owner == p) {
            s_snaps[i].used = 0;
        }
    }
}

u64 OpenProcess(u64 *a)
{
    u32 access = (u32)a[0];

    u32 pid = (u32)a[2];
    if (g_proc && pid != g_proc->pid) {
        Process *tgt = proc_by_pid(pid);
        if (tgt) {
            if (g_proc->tx_id != tgt->tx_id) {
                return fail(ERROR_ACCESS_DENIED);
            }

            if (tgt->trust_caps != 0 && g_proc->trust_caps == 0) {
                return fail(ERROR_ACCESS_DENIED);
            }
        }
    }

    if (access & MAXIMUM_ALLOWED) {
        access |= PROCESS_ALL_ACCESS;
    }

    u64 h = sync_open_proc_handle_ex(pid, access);
    if (h) {
        return h;
    }

    for (int i = 0; i < MAX_PROCS; i++) {
        if (g_procs[i] && g_procs[i]->pid == pid && g_procs[i]->state == P_RUNNING) {
            return fail(ERROR_NOT_ENOUGH_MEMORY);
        }
    }
    return fail(ERROR_INVALID_PARAMETER);
}

u64 TerminateProcess(u64 *a)
{
    if (a[0] == H_PROCESS) {
        proc_exit((u32)a[1]);
    }

    if (sync_terminate_proc(a[0], (u32)a[1])) {
        return 1;
    }

    return fail(ERROR_INVALID_HANDLE);
}

u64 CreateToolhelp32Snapshot(u64 *a)
{
    (void)a;
    int slot = -1;
    for (int i = 0; i < MAX_SNAPS; i++) {
        if (!s_snaps[i].used) {
            slot = i;
            break;
        }
    }

    if (slot < 0) {
        kprintf("win32: Toolhelp snapshot table full (MAX_SNAPS=%d)\n", MAX_SNAPS);
        return fail_h(ERROR_NOT_ENOUGH_MEMORY);
    }

    ProcSnap *s = &s_snaps[slot];
    memset(s, 0, sizeof *s);
    s->used = 1;
    s->owner = g_proc;
    for (int i = 0; i < MAX_PROCS; i++) {
        Process *p = g_procs[i];
        if (!p || (p->state != P_RUNNING && p->state != P_LOADING)) {
            continue;
        }

        s->e[s->count].pid = p->pid;
        s->e[s->count].parent = p->parent_pid;
        s->e[s->count].threads = (u32)(p->nthreads > 0 ? p->nthreads : 1);
        kstrlcpy(s->e[s->count].name, p->name, MAX_NAME);
        s->count++;
    }
    return H_SNAP0 + (u64)slot * 4;
}

static u64 proc32_emit(u64 *a, int first)
{
    u64 h = a[0], dst = a[1];
    if (h < H_SNAP0 || ((h - H_SNAP0) & 3)) {
        return fail(ERROR_INVALID_HANDLE);
    }

    u64 slot = (h - H_SNAP0) / 4;
    if (slot >= MAX_SNAPS || !s_snaps[slot].used || s_snaps[slot].owner != g_proc) {
        return fail(ERROR_INVALID_HANDLE);
    }

    ProcSnap *s = &s_snaps[slot];

    if (first) {
        s->idx = 0;
    }

    if (s->idx >= s->count) {
        return fail(ERROR_NO_MORE_FILES);
    }

    if (!uok(dst, sizeof(WinProcessEntry32A), 1)) {
        return fail(ERROR_NOACCESS);
    }

    u32 cb = *(const u32 *)dst;
    if (cb < (u32)sizeof(WinProcessEntry32A)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u8 pe[sizeof(WinProcessEntry32A)];
    memset(pe, 0, sizeof pe);
    *(u32 *)(pe + 0) = (u32)sizeof(WinProcessEntry32A);
    *(u32 *)(pe + 8) = s->e[s->idx].pid;
    *(u32 *)(pe + 28) = s->e[s->idx].threads;
    *(u32 *)(pe + 32) = s->e[s->idx].parent;
    kstrlcpy((char *)(pe + 44), s->e[s->idx].name, MAX_PATH);
    s->idx++;
    memcpy((void *)dst, pe, sizeof pe);
    return 1;
}

u64 Process32First(u64 *a) { return proc32_emit(a, 1); }

u64 Process32Next(u64 *a) { return proc32_emit(a, 0); }

static u64 proc32_emit_w(u64 *a, int first)
{
    u64 h = a[0], dst = a[1];
    if (h < H_SNAP0 || ((h - H_SNAP0) & 3)) {
        return fail(ERROR_INVALID_HANDLE);
    }

    u64 slot = (h - H_SNAP0) / 4;
    if (slot >= MAX_SNAPS || !s_snaps[slot].used || s_snaps[slot].owner != g_proc) {
        return fail(ERROR_INVALID_HANDLE);
    }

    ProcSnap *s = &s_snaps[slot];

    if (first) {
        s->idx = 0;
    }

    if (s->idx >= s->count) {
        return fail(ERROR_NO_MORE_FILES);
    }

    if (!uok(dst, sizeof(WinProcessEntry32W), 1)) {
        return fail(ERROR_NOACCESS);
    }

    u32 cb = *(const u32 *)dst;
    if (cb < (u32)sizeof(WinProcessEntry32W)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u8 pe[sizeof(WinProcessEntry32W)];
    memset(pe, 0, sizeof pe);
    *(u32 *)(pe + 0) = (u32)sizeof(WinProcessEntry32W);
    *(u32 *)(pe + 8) = s->e[s->idx].pid;
    *(u32 *)(pe + 28) = s->e[s->idx].threads;
    *(u32 *)(pe + 32) = s->e[s->idx].parent;
    const char *nm = s->e[s->idx].name;
    for (u32 i = 0; i < MAX_PATH - 1 && nm[i]; i++) {
        *(u16 *)(pe + 44 + 2 * i) = (u8)nm[i];
    }
    s->idx++;
    memcpy((void *)dst, pe, sizeof pe);
    return 1;
}

u64 Process32FirstW(u64 *a) { return proc32_emit_w(a, 1); }

u64 Process32NextW(u64 *a) { return proc32_emit_w(a, 0); }

/* MODULEENTRY32: 568 bytes (A) / 1080 bytes (W) on x64. */
static u64 mod32_emit(u64 *a, int first, int wide)
{
    u64 h = a[0], dst = a[1];
    u32 expect = wide ? (u32)sizeof(WinModuleEntry32W) : (u32)sizeof(WinModuleEntry32);

    if (h < H_SNAP0 || ((h - H_SNAP0) & 3)) {
        return fail(ERROR_INVALID_HANDLE);
    }

    u64 slot = (h - H_SNAP0) / 4;
    if (slot >= MAX_SNAPS || !s_snaps[slot].used || s_snaps[slot].owner != g_proc) {
        return fail(ERROR_INVALID_HANDLE);
    }

    ProcSnap *s = &s_snaps[slot];

    if (first) {
        s->mod_idx = 0;
    }

    if (s->mod_idx >= g_nmods) {
        return fail(ERROR_NO_MORE_FILES);
    }

    if (!uok(dst, expect, 1)) {
        return fail(ERROR_NOACCESS);
    }

    u32 cb = *(const u32 *)dst;
    if (cb < expect) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    const Module *m = &g_mods[s->mod_idx++];
    const char *path = m->path[0] ? m->path : m->name;
    u8 me[sizeof(WinModuleEntry32W)];
    memset(me, 0, expect);
    *(u32 *)(me + 0x00) = expect;
    *(u32 *)(me + 0x04) = 1;
    *(u32 *)(me + 0x08) = g_proc->pid;
    *(u32 *)(me + 0x0C) = 0xFFFFu;
    *(u32 *)(me + 0x10) = 0xFFFFu;
    *(u64 *)(me + 0x18) = m->base;
    *(u32 *)(me + 0x20) = (u32)m->size;
    *(u64 *)(me + 0x28) = m->base;

    if (wide) {
        for (u32 i = 0; i < MAX_MODULE_NAME32 && m->name[i]; i++) {
            *(u16 *)(me + WIN_OFF(WinModuleEntry32W, module) + 2 * i) = (u8)m->name[i];
        }
        for (u32 i = 0; i < MAX_PATH - 1 && path[i]; i++) {
            *(u16 *)(me + WIN_OFF(WinModuleEntry32W, exe_path) + 2 * i) = (u8)path[i];
        }
    } else {
        kstrlcpy((char *)(me + WIN_OFF(WinModuleEntry32, module)), m->name, MAX_MODULE_NAME32 + 1);
        kstrlcpy((char *)(me + WIN_OFF(WinModuleEntry32, exe_path)), path, MAX_PATH);
    }

    memcpy((void *)dst, me, expect);
    return 1;
}

u64 Module32First(u64 *a) { return mod32_emit(a, 1, 0); }

u64 Module32Next(u64 *a) { return mod32_emit(a, 0, 0); }

u64 Module32FirstW(u64 *a) { return mod32_emit(a, 1, 1); }

u64 Module32NextW(u64 *a) { return mod32_emit(a, 0, 1); }

u64 GetExitCodeProcess(u64 *a)
{
    u32 code = 0;

    if (!uok(a[1], 4, 1)) {
        return fail(ERROR_NOACCESS);
    }

    if (a[0] == H_PROCESS) {
        *(u32 *)a[1] = STILL_ACTIVE;
        return 1;
    }

    if (sync_get_exit_code(a[0], &code)) {
        *(u32 *)a[1] = code;
        return 1;
    }

    return fail(ERROR_INVALID_HANDLE);
}

u64 DebugBreak(u64 *a)
{
    (void)a;
    return 0;
}

u64 GetCommandLineA(u64 *a) { return INFO_CMDA; }

u64 GetCommandLineW(u64 *a) { return INFO_CMDW; }

/* STARTUPINFOA / STARTUPINFOW: 104 bytes on x64, cb = 104. */
u64 GetStartupInfoW(u64 *a)
{
    u8 si[sizeof(WinStartupInfo)];
    memset(si, 0, sizeof si);
    *(u32 *)si = sizeof si;

    if (!uput(a[0], si, sizeof si)) {
        return fail(ERROR_NOACCESS);
    }

    return 0;
}

u64 GetStartupInfoA(u64 *a) { return GetStartupInfoW(a); }

/* CreateProcessA/W(app, cmdline, pa, ta, inherit, flags, env, cwd, si, pi) */
static u64 create_process(u64 *a, int wide)
{
    char app[VFS_PATH], resolved[VFS_PATH];
    u64 papp = a[0], pcmd = a[1], ppi = a[9];
    app[0] = 0;

    if (!papp && !pcmd) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (papp && ucopy(papp, wide, app, sizeof app) < 0) {
        return fail(ERROR_NOACCESS);
    }

    if (ppi && !uok(ppi, sizeof(WinProcessInfo), 1)) {
        return fail(ERROR_NOACCESS);
    }

    char *cmd = pages_alloc(CMDLINE_MAX / PAGE_SIZE, 1);
    if (!cmd) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    if (pcmd && ucopy(pcmd, wide, cmd, CMDLINE_MAX) < 0) {
        pages_free(cmd, CMDLINE_MAX / PAGE_SIZE);
        return fail(ERROR_NOACCESS);
    }

    if (!app[0]) {
        const char *s = cmd;
        while (*s == ' ' || *s == '\t') {
            s++;
        }
        char q = *s == '"' ? *s++ : ' ';
        usize n = 0;
        while (*s && *s != q && !(q == ' ' && *s == '\t') && n + 1 < sizeof app) {
            app[n++] = *s++;
        }
        app[n] = 0;
    }

    if (!cmd[0]) {
        kstrlcpy(cmd, app, CMDLINE_MAX);
    }

    if (!vfs_find_program(app, resolved)) {
        pages_free(cmd, CMDLINE_MAX / PAGE_SIZE);
        return fail(ERROR_FILE_NOT_FOUND);
    }

    char cwd[VFS_PATH];
    char *env_copy = NULL;
    ProcSpawnOpts opts;
    memset(&opts, 0, sizeof opts);
    opts.parent = g_proc;
    opts.create_flags = (u32)a[5];

    if (a[7] && ucopy(a[7], wide, cwd, sizeof cwd) > 0) {
        opts.cwd = cwd;
    }

    if (a[6]) {
        int ewide = ((u32)a[5] & CREATE_UNICODE_ENVIRONMENT) != 0;

        env_copy = page_alloc();
        if (env_copy) {
            u64 ep = a[6];
            usize pos = 0;
            while (pos + 2 < PAGE_SIZE) {
                i64 n = ucopy(ep, ewide, env_copy + pos, PAGE_SIZE - 1 - pos);
                if (n <= 0) {
                    break;
                }

                pos += (usize)n + 1;
                ep += ((u64)n + 1) << ewide;
            }
            env_copy[pos] = 0;
            opts.env = env_copy;
            opts.env_len = pos + 1;
        }
    }

    if (a[8] && uok(a[8], sizeof(WinStartupInfo), 0)) {
        u32 flags = *(const u32 *)(a[8] + 60); /* STARTUPINFO.dwFlags */
        if (flags & STARTF_USESTDHANDLES) {
            opts.use_std = 1;
            opts.h_in = *(const u64 *)(a[8] + 80);
            opts.h_out = *(const u64 *)(a[8] + 88);
            opts.h_err = *(const u64 *)(a[8] + 96);
        }

        if (((u32)a[5] & EXTENDED_STARTUPINFO_PRESENT) && uok(a[8], sizeof(WinStartupInfoExW), 0)) {
            u64 al = *(const volatile u64 *)(a[8] + 104); /* lpAttributeList */
            if (al && uok(al, 16, 0)) {
                u32 cap = *(const volatile u32 *)(al + 0);

                u32 cnt = *(const volatile u32 *)(al + 4);
                if (cnt > cap) {
                    cnt = cap;
                }

                if (cnt > 64) {
                    cnt = 64;
                }

                if (cnt && uok(al, 16ull + (u64)cnt * 24ull, 0)) {
                    for (u32 k = 0; k < cnt; k++) {
                        const volatile u64 *ent =
                            (const volatile u64 *)(al + 16ull + (u64)k * 24ull);
                        u64 attr = ent[0];
                        u64 val_ptr = ent[1];

                        u64 cb_size = ent[2];
                        if (a[4] && attr == 0x00020002ull && val_ptr &&
                            cb_size >= 8) { /* PROC_THREAD_ATTRIBUTE_HANDLE_LIST */
                            u64 nh = cb_size / 8;
                            if (nh > 64) {
                                nh = 64;
                            }

                            if (uok(val_ptr, nh * 8, 0)) {
                                memcpy(opts.inherit_handles, (const void *)val_ptr,
                                       (usize)(nh * 8));
                                opts.n_inherit = (u32)nh;
                            }
                        } else if (attr == 0x00020016ull &&
                                   val_ptr) { /* PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE */
                            u64 hpcon = val_ptr;
                            u64 pin = 0, pout = 0, pcid = 0;

                            u32 pcgen = 0;
                            if (!pcon_lookup_pipes(g_proc, hpcon, &pin, &pout, &pcid, &pcgen) &&
                                cb_size >= 8 && uok(val_ptr, 8, 0)) {
                                hpcon = *(const volatile u64 *)val_ptr;
                                pcon_lookup_pipes(g_proc, hpcon, &pin, &pout, &pcid, &pcgen);
                            }

                            if (pcid) {
                                opts.use_std = 1;
                                opts.h_in = pin;
                                opts.h_out = pout;
                                opts.h_err = pout;
                                opts.pcon_id = pcid;
                                opts.pcon_gen = pcgen;
                            }
                        }
                    }
                }
            }
        }

        if (a[4] && !opts.n_inherit) {
            opts.inherit_all = 1;
        }
    }

    if (g_thread->fill_len) {
        if (env_copy) {
            page_free(env_copy);
        }

        pages_free(cmd, CMDLINE_MAX / PAGE_SIZE);
        return fail(ERROR_NOACCESS);
    }

    struct Process *p = proc_spawn_ex(resolved, cmd, &opts);
    pages_free(cmd, CMDLINE_MAX / PAGE_SIZE);

    if (env_copy) {
        page_free(env_copy);
    }

    if (!p) {
        return fail(ERROR_FILE_NOT_FOUND);
    }

    u32 pid = p->pid;

    u64 hproc = ppi ? sync_make_proc_handle(p) : 0;
    if (ppi && !hproc) {
        proc_kill(p, 1);
        proc_detach(p);
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    u64 hthr = ppi ? sync_make_proc_handle(p) : 0;
    proc_detach(p);

    if (ppi && vm_user_fill(ppi, sizeof(WinProcessInfo), 1)) {
        memset((void *)ppi, 0, sizeof(WinProcessInfo));
        *(u64 *)(ppi + 0) = hproc; /* hProcess */
        *(u64 *)(ppi + 8) = hthr;  /* hThread  */
        *(u32 *)(ppi + 16) = pid;  /* dwProcessId */
        *(u32 *)(ppi + 20) = pid;  /* dwThreadId  */
    } else {
        if (hproc) {
            sync_close(hproc);
        }

        if (hthr) {
            sync_close(hthr);
        }
    }

    return 1;
}

u64 CreateProcessA(u64 *a) { return create_process(a, 0); }

u64 CreateProcessW(u64 *a) { return create_process(a, 1); }

u64 EncodePointer(u64 *a) { return a[0] ^ g_ptr_cookie; }

u64 DecodePointer(u64 *a) { return a[0] ^ g_ptr_cookie; }

/* -------------------------------------------------------- environment */

/* Find entry "NAME=VALUE" in g_proc->w.env (case-insensitive). Returns pointer
   to the entry start and sets *val to VALUE, or NULL if absent. */
char *env_find(const char *name, const char **val)
{
    char *p = g_proc->w.env;

    usize nlen = kstrlen(name);
    if (!p || !nlen) {
        return NULL;
    }

    while (*p) {
        usize elen = kstrlen(p);
        if (elen > nlen && p[nlen] == '=' && !kstrnicmp(p, name, nlen)) {
            if (val) {
                *val = p + nlen + 1;
            }

            return p;
        }

        p += elen + 1;
    }
    return NULL;
}

static u64 get_env_var(u64 *a, int wide)
{
    char name[256];
    const char *val = NULL;

    if (ucopy(a[0], wide, name, sizeof name) < 0) {
        return fail(ERROR_NOACCESS);
    }

    if (!env_find(name, &val)) {
        return fail(ERROR_ENVVAR_NOT_FOUND);
    }

    if (!kstricmp(name, "USERPROFILE") || !kstricmp(name, "HOME") || !kstricmp(name, "APPDATA") ||
        !kstricmp(name, "LOCALAPPDATA") || !kstricmp(name, "PROGRAMDATA") ||
        !kstricmp(name, "TEMP") || !kstricmp(name, "TMP")) {
        if (!kstrnicmp(val, "C:\\Home", 7) || !kstrnicmp(val, "C:\\Temp", 7)) {
            win32_ensure_dir(val);
        }
    }

    return copy_out_str(a[1], (u32)a[2], val, wide, 0);
}

u64 GetEnvironmentVariableA(u64 *a) { return get_env_var(a, 0); }

u64 GetEnvironmentVariableW(u64 *a) { return get_env_var(a, 1); }

static u64 set_env_var(u64 *a, int wide)
{
    char name[256], val[512];

    char *env = g_proc->w.env, *hit, *end;
    if (!env) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    i64 nl = ucopy(a[0], wide, name, sizeof name);
    if (nl <= 0) {
        return fail(nl < 0 ? ERROR_NOACCESS : ERROR_INVALID_PARAMETER);
    }

    for (i64 i = 1; i < nl; i++) {
        if (name[i] == '=') {
            return fail(ERROR_INVALID_PARAMETER);
        }
    }

    int del = !a[1];
    if (!del && ucopy(a[1], wide, val, sizeof val) < 0) {
        return fail(ERROR_NOACCESS);
    }

    /* Remove existing entry if present. */
    if ((hit = env_find(name, NULL)) != NULL) {
        char *next = hit + kstrlen(hit) + 1;
        end = next;
        while (*end) {
            end += kstrlen(end) + 1;
        }
        end++; /* trailing NUL */
        memmove(hit, next, (usize)(end - next));
    }

    if (del) {
        return 1;
    }

    end = env;
    while (*end) {
        end += kstrlen(end) + 1;
    }

    usize need = (usize)nl + 1 + kstrlen(val) + 1;
    if ((usize)(end - env) + need + 1 > PAGE_SIZE) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    memcpy(end, name, (usize)nl);
    end += nl;
    *end++ = '=';
    usize vl = kstrlen(val);
    memcpy(end, val, vl + 1);
    end[vl + 1] = 0;
    return 1;
}

u64 SetEnvironmentVariableA(u64 *a) { return set_env_var(a, 0); }

u64 SetEnvironmentVariableW(u64 *a) { return set_env_var(a, 1); }

static u64 get_env_strings(int wide)
{
    const char *env = g_proc->w.env, *p = env;
    if (!env) {
        return 0;
    }

    while (*p) {
        p += kstrlen(p) + 1;
    }
    u64 nchars = (u64)(p - env) + 1; /* includes final double NUL */

    u64 buf = w32_valloc(nchars << wide);
    if (!buf) {
        return 0;
    }

    uwrite_chars(buf, env, nchars, wide);
    return buf;
}

u64 GetEnvironmentStringsA(u64 *a)
{
    (void)a;
    return get_env_strings(0);
}

u64 GetEnvironmentStringsW(u64 *a)
{
    (void)a;
    return get_env_strings(1);
}

u64 FreeEnvironmentStringsA(u64 *a) { return a[0] ? (u64)w32_vfree(a[0]) : 1; }

u64 FreeEnvironmentStringsW(u64 *a) { return a[0] ? (u64)w32_vfree(a[0]) : 1; }

/* --------------------------------------------------------------- misc */

/* Debug text goes to the serial port and to dmesg (so "dmesg save" keeps a
   test's failure text on a machine without a serial cable), not to the screen. */
#define DEBUG_STR_MAX 4096u

static u64 output_debug_str(u64 p, int wide)
{
    if (!p) {
        return 0;
    }

    char buf[256];
    u32 total = 0;
    while (total < DEBUG_STR_MAX) {
        u32 chunk = DEBUG_STR_MAX - total;
        if (chunk > (u32)(sizeof buf - 1)) {
            chunk = (u32)(sizeof buf - 1);
        }

        i64 n = ucopy(p, wide, buf, chunk + 1);
        if (n == -1) {
            break;
        }

        usize len = n == -2 ? chunk : (usize)n;
        if (len > 0) {
            dmesg_debug(buf, len);
        }

        total += (u32)len;

        if (n >= 0) {
            break;
        }

        p += (u64)len << wide;
    }
    return 0;
}

u64 OutputDebugStringA(u64 *a) { return output_debug_str(a[0], 0); }

u64 OutputDebugStringW(u64 *a) { return output_debug_str(a[0], 1); }

u64 GetProcessAffinityMask(u64 *a)
{
    if (a[0] != H_PROCESS) {
        return fail(ERROR_INVALID_HANDLE);
    }

    if (!uok(a[1], 8, 1) || !uok(a[2], 8, 1)) {
        return fail(ERROR_NOACCESS);
    }

    u64 mask = cpu_count() >= 64 ? ~0ull : (1ull << cpu_count()) - 1;
    *(u64 *)a[1] = mask;
    *(u64 *)a[2] = mask;
    return 1;
}

u64 IsDebuggerPresent(u64 *a) { return 0; }

u64 IsProcessorFeaturePresent(u64 *a)
{
    int r[4];
    switch ((u32)a[0]) {
    case PF_XMMI_INSTRUCTIONS_AVAILABLE:
    case PF_RDTSC_INSTRUCTION_AVAILABLE:
    case PF_PAE_ENABLED:
    case PF_XMMI64_INSTRUCTIONS_AVAILABLE:
    case PF_FASTFAIL_AVAILABLE: return 1;
    case PF_NX_ENABLED: /* EFER.NXE */ return (__readmsr(0xC0000080) & EFER_NXE) != 0;
    case PF_SSE3_INSTRUCTIONS_AVAILABLE: __cpuid(r, 1); return (u32)r[2] & 1;
    case PF_XSAVE_ENABLED: return cpu_xcr0() != 0;
    case PF_AVX_INSTRUCTIONS_AVAILABLE: /* the OS saves YMM (XCR0 bits 1, 2) */
        return (cpu_xcr0() & (XCR0_SSE | XCR0_AVX)) == (XCR0_SSE | XCR0_AVX);
    case PF_AVX2_INSTRUCTIONS_AVAILABLE:    /* CPUID.7.0:EBX bit 5 */
    case PF_AVX512F_INSTRUCTIONS_AVAILABLE: /* bit 16, and XCR0 bits 5..7 */
        __cpuidex(r, 0, 0);

        if (r[0] < 7 || (cpu_xcr0() & (XCR0_SSE | XCR0_AVX)) != (XCR0_SSE | XCR0_AVX)) {
            return 0;
        }

        __cpuidex(r, 7, 0);

        if ((u32)a[0] == PF_AVX2_INSTRUCTIONS_AVAILABLE) {
            return ((u32)r[1] >> 5) & 1;
        }

        return ((u32)r[1] >> 16 & 1) && (cpu_xcr0() & XCR0_AVX512) == XCR0_AVX512;
    }
    return 0;
}

u64 GetEnabledXStateFeatures(u64 *a) { return cpu_xcr0() ? cpu_xcr0() : (XCR0_X87 | XCR0_SSE); }

u64 GetCurrentProcessorNumber(u64 *a) { return (u32)cpu_index(); }

u64 GetSystemInfo(u64 *a) /* also GetNativeSystemInfo */
{
    u8 si[48];
    int r[4];
    __cpuid(r, 1);
    memset(si, 0, sizeof si);
    *(u16 *)(si + 0) = PROCESSOR_ARCHITECTURE_AMD64;
    *(u32 *)(si + 4) = PAGE_SIZE;
    *(u64 *)(si + 8) = USER_MIN; /* lpMinimumApplicationAddress */
    *(u64 *)(si + 16) = USER_MAX - 1;
    *(u64 *)(si + 24) =
        cpu_count() >= 64 ? ~0ull : (1ull << cpu_count()) - 1; /* dwActiveProcessorMask */
    *(u32 *)(si + 32) = (u32)cpu_count();
    *(u32 *)(si + 36) = PROCESSOR_AMD_X8664;
    *(u32 *)(si + 40) = 0x10000;                                      /* dwAllocationGranularity */
    *(u16 *)(si + 44) = (u16)((r[0] >> 8) & 15);                      /* wProcessorLevel: family */
    *(u16 *)(si + 46) = (u16)(((r[0] >> 4) & 15) << 8 | (r[0] & 15)); /* model, stepping */
    uput(a[0], si, sizeof si);
    return 0;
}

/* Exceptions are never dispatched to user mode: the filter is only stored. */
u64 SetUnhandledExceptionFilter(u64 *a)
{
    u64 old = g_uef;
    g_uef = a[0];
    return old;
}

u64 UnhandledExceptionFilter(u64 *a)
{
    if (g_uef) {
        return user_call(g_uef, a[0], 0, 0, 0);
    }

    return EXCEPTION_EXECUTE_HANDLER;
}
